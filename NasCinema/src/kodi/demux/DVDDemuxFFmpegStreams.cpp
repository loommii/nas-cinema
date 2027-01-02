// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDDemuxers/DVDDemuxFFmpeg.cpp 的流枚举与选择部分
// （:1491-2494；22.0 到 :2400 左右）。归类 b。补丁清单见 DVDDemuxFFmpeg.cpp 文件头（两个文件共用）。
// 22.0 对齐（#138 S4a）：CreateStreams changes 递增；AddStream 丢弃封面附件帧、BPS 码率、
// 声道布局直读、av_guess_frame_rate + mkv 统计帧率吸附；ParsePacket 改 av_parser_parse2；
// GetStreamCodecName 的 FF_PROFILE_DTS_* → AV_PROFILE_DTS_*；StreamSideData 去旧 API 回退。
//
// 为什么拆成两个 .cpp：上游 2570 行，单文件超出可审阅的尺度。
// 拆分边界取「生命周期/读包」与「流与元数据」两件事，两边互不引用对方的状态。

#include "kodi/demux/DVDDemuxFFmpeg.h"

#include "kodi/demux/DemuxUtils.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/platform/StringUtils.h"
#include "kodi/input/Url.h"

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include <libavcodec/defs.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
}

// 对应 DVDDemuxFFmpeg.cpp:66-82：wmv/asf 的立体模式写法映射到 matroska 的写法。
// 类型在 DVDDemuxFFmpeg.h 里前向声明（ConvertCodecToInternalStereoMode 的形参），
// 定义放在这里 —— 只有本文件用到它。
struct StereoModeConversionMap
{
  const char* name;
  const char* mode;
};

namespace
{
const StereoModeConversionMap WmvToInternalStereoModeMap[] = {
    {"SideBySideRF", "right_left"},
    {"SideBySideLF", "left_right"},
    {"OverUnderRT", "bottom_top"},
    {"OverUnderLT", "top_bottom"},
    {},
};

// 对应上游 :1896-1899：title 里带 BCP-47 子标签时用它当语言码。
// 上游调 g_LangCodeExpander（几百条映射表），这里只认「xx-YY / xx_YY 取前两位」，
// 认不出就回落到 metadata 的 language（前三位）。
std::string LanguageCodeFromTitle(const std::string& title)
{
  if (title.size() < 2)
    return std::string();

  const char first = title[0];
  const char second = title[1];
  if (first < 'a' || first > 'z' || second < 'a' || second > 'z')
    return std::string();

  if (title.size() >= 5 && (title[2] == '-' || title[2] == '_'))
    return title.substr(0, 2);

  return std::string();
}

// 22.0：只读 codecpar->coded_side_data（av_packet_side_data_get）。
// 旧的 av_stream_get_side_data 在 FFmpeg 9 已删除，回退路径随之去掉。
const uint8_t* StreamSideData(const AVStream* stream, AVPacketSideDataType type, size_t* size)
{
  const AVPacketSideData* sd = av_packet_side_data_get(
      stream->codecpar->coded_side_data, stream->codecpar->nb_coded_side_data, type);
  if (!sd)
    return nullptr;
  if (size)
    *size = sd->size;
  return sd->data;
}
} // namespace

// 对应 DVDDemuxFFmpeg.cpp:1491-1527
double CDVDDemuxFFmpeg::SelectAspect(AVStream* st, bool& forced)
{
  // matroska 的 sample_aspect_ratio 最可信
  if (m_bMatroska && st->sample_aspect_ratio.num != 0)
  {
    forced = true;
    double dar = av_q2d(st->sample_aspect_ratio);
    // 立体模式下要用编码器给的宽高比
    AVDictionaryEntry* entry = av_dict_get(st->metadata, "stereo_mode", nullptr, 0);
    if (entry)
    {
      if (strcmp(entry->value, "left_right") == 0 || strcmp(entry->value, "right_left") == 0)
        dar /= 2;
      else if (strcmp(entry->value, "top_bottom") == 0 ||
               strcmp(entry->value, "bottom_top") == 0)
        dar *= 2;
    }
    return dar;
  }

  // 流上写的是 1:1 或 0:0 时用编码器给的
  if ((st->sample_aspect_ratio.den == 1 || st->sample_aspect_ratio.den == 0) &&
      (st->sample_aspect_ratio.num == 1 || st->sample_aspect_ratio.num == 0) &&
      st->codecpar->sample_aspect_ratio.num != 0)
  {
    forced = false;
    return av_q2d(st->codecpar->sample_aspect_ratio);
  }

  if (st->sample_aspect_ratio.num != 0)
  {
    forced = true;
    return av_q2d(st->sample_aspect_ratio);
  }

  forced = false;
  return 0.0;
}

// 对应 DVDDemuxFFmpeg.cpp:1529-1587
void CDVDDemuxFFmpeg::CreateStreams(unsigned int program)
{
  // 22.0：重建后 changes 必须继续递增（消费方靠比较值发现重建）
  std::map<int, int> prevChanges;
  for (const auto& [streamIdx, stream] : m_streams)
    prevChanges[streamIdx] = stream->changes;

  // only carries on the rebuild path; on Open() m_streams is empty and there is nothing to carry
  const auto addStreamKeepingChanges = [this, &prevChanges](int streamIdx)
  {
    CDemuxStream* stream = AddStream(streamIdx);
    if (!stream)
      return;

    if (const auto it = prevChanges.find(streamIdx); it != prevChanges.end())
      stream->changes = it->second + 1;
  };

  DisposeStreams();

  // 把 ffmpeg 的流映射到我们自己的 stream map
  if (m_pFormatContext->nb_programs)
  {
    if (program < m_pFormatContext->nb_programs)
    {
      m_program = program;
      m_streamsInProgram = m_pFormatContext->programs[program]->nb_stream_indexes;
      m_pFormatContext->programs[program]->discard = AVDISCARD_NONE;
    }
    else
    {
      m_program = UINT_MAX;
    }

    // 找第一个非空节目，其余标 discard
    for (unsigned int i = 0; i < m_pFormatContext->nb_programs; i++)
    {
      if (m_program == UINT_MAX && m_pFormatContext->programs[i]->nb_stream_indexes > 0)
        m_program = i;

      if (i != m_program)
        m_pFormatContext->programs[i]->discard = AVDISCARD_ALL;
    }

    if (m_program != UINT_MAX)
    {
      m_pFormatContext->programs[m_program]->discard = AVDISCARD_NONE;

      for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes; i++)
      {
        const int streamIdx = m_pFormatContext->programs[m_program]->stream_index[i];
        m_pFormatContext->streams[streamIdx]->discard = AVDISCARD_NONE;
        addStreamKeepingChanges(streamIdx);
      }

      // 选中节目之外的流全部丢弃
      for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
      {
        m_pFormatContext->streams[i]->discard = AVDISCARD_NONE;
        if (GetStream(static_cast<int>(i)) == nullptr)
          m_pFormatContext->streams[i]->discard = AVDISCARD_ALL;
      }
    }
  }
  else
  {
    m_program = UINT_MAX;
  }

  // 没有节目（或全空）时把全部流都加上
  if (m_program == UINT_MAX)
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
      addStreamKeepingChanges(static_cast<int>(i));
  }

  // 主清单剥离后的字幕 rendition（issue #48）：ffmpeg 已经看不到它们，这里按 rendition
  // 顺序合成 STREAM_SUBTITLE 流占位。流本身不产生包（包来自独立的 HLS 字幕旁路），
  // 但 UI 选轨（uniqueId）与播放层 OpenDefaultStreams/SelectSubtitleStream 都按流找，
  // 缺了它们就会一直报「找不到该字幕流」。
  for (size_t i = 0; i < m_hlsSubtitleRenditions.size(); ++i)
  {
    const HlsSubtitleRendition& rend = m_hlsSubtitleRenditions[i];
    const int uniqueId = kHlsSubtitleStreamBase + static_cast<int>(i);
    auto* st = new CDemuxStream();
    st->type = STREAM_SUBTITLE;
    st->codec = AV_CODEC_ID_WEBVTT;
    st->uniqueId = uniqueId;
    st->demuxerId = m_demuxerId;
    st->source = STREAM_SOURCE_DEMUX;
    // ffmpeg webvtt demuxer 的包只有 cue 文本、无时间行，需要该标志驱动 InitDecoderCue；
    // 旁路里的 .vtt 是完整文本（走时间行 + X-TIMESTAMP-MAP），但置位无副作用，
    // 与 AddStream 对 WEBVTT 的处理保持一致。
    st->flags = static_cast<StreamFlags>(static_cast<int>(st->flags) |
                                         static_cast<int>(FLAG_WEBVTT_DATA_PACKETS));
    st->language = rend.language.empty() ? "und" : rend.language;
    st->name = rend.name;
    st->codecName = "webvtt";
    m_streams[uniqueId] = st;
    CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::CreateStreams - synthetic HLS subtitle stream {} ({})",
              uniqueId, KodiInput::RedactUrl(rend.uri));
  }
}

std::string CDVDDemuxFFmpeg::GetHlsSubtitlePlaylistUrl(int uniqueId) const
{
  const int index = uniqueId - kHlsSubtitleStreamBase;
  if (index < 0 || static_cast<size_t>(index) >= m_hlsSubtitleRenditions.size())
    return std::string();
  return m_hlsSubtitleRenditions[static_cast<size_t>(index)].uri;
}

double CDVDDemuxFFmpeg::GetStartTimeUs() const
{
  // 与 ConvertTimestamp 里的 starttime 同式：mpegts 走 m_startTime（秒），
  // 其余容器走 AVFormatContext::start_time（AV_TIME_BASE 单位）；都没有就是 0。
  if (m_checkTransportStream)
    return m_startTime * DVD_TIME_BASE;
  if (m_pFormatContext &&
      m_pFormatContext->start_time != static_cast<int64_t>(AV_NOPTS_VALUE))
    return static_cast<double>(m_pFormatContext->start_time);
  return 0.0;
}

// 对应 DVDDemuxFFmpeg.cpp:1589-1596
void CDVDDemuxFFmpeg::DisposeStreams()
{
  for (auto& item : m_streams)
    delete item.second;
  m_streams.clear();
  m_parsers.clear();
}

// 对应 DVDDemuxFFmpeg.cpp:1598-1977
CDemuxStream* CDVDDemuxFFmpeg::AddStream(int streamIdx)
{
  AVStream* pStream = m_pFormatContext->streams[streamIdx];
  if (!pStream || pStream->discard == AVDISCARD_ALL)
    return nullptr;

  // GoPro 的修复用 meta 轨（'fdsc'）要丢掉（上游 :1603-1610）
  if (pStream->codecpar->codec_tag == MKTAG('f', 'd', 's', 'c'))
  {
    CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream - discarding fdsc stream");
    pStream->discard = AVDISCARD_ALL;
    return nullptr;
  }

  // 22.0：FFmpeg 把图片附件（封面）当 video stream 报出来，丢掉（上游 :1838-1844）
  if ((pStream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0)
  {
    CLog::LogF(LOGDEBUG, "discarding image attachment");
    pStream->discard = AVDISCARD_ALL;
    return nullptr;
  }

  CDemuxStream* stream = nullptr;

  switch (pStream->codecpar->codec_type)
  {
    case AVMEDIA_TYPE_AUDIO:
    {
      auto* st = new CDemuxStreamAudioFFmpeg(pStream);
      stream = st;
      st->iChannels = pStream->codecpar->ch_layout.nb_channels;
      st->iSampleRate = pStream->codecpar->sample_rate;
      st->iBlockAlign = pStream->codecpar->block_align;

      // 22.0：MKV 流头缺 bitrate 时读 BPS tag
      if (pStream->codecpar->bit_rate == 0 && av_dict_get(pStream->metadata, "BPS", NULL, 0))
      {
        st->iBitRate = static_cast<int>(
            strtol(av_dict_get(pStream->metadata, "BPS", NULL, 0)->value, NULL, 10));
      }
      else
      {
        st->iBitRate = static_cast<int>(pStream->codecpar->bit_rate);
      }
      st->iBitsPerSample = pStream->codecpar->bits_per_raw_sample;
      if (st->iBitsPerSample == 0)
        st->iBitsPerSample = pStream->codecpar->bits_per_coded_sample;

      // 22.0：直接从 codecpar 的 ch_layout 描述声道布局名（上游 :1888-1890）
      // 契约没有 iChannelLayout/m_channelLayoutName，布局名落到 strAudioCodecName
      char buf[32] = {};
      av_channel_layout_describe(&pStream->codecpar->ch_layout, buf, sizeof(buf));
      st->strAudioCodecName = buf;

      if (AVDictionaryEntry* title = av_dict_get(pStream->metadata, "title", nullptr, 0))
        st->m_description = title->value;
      break;
    }
    case AVMEDIA_TYPE_VIDEO:
    {
      auto* st = new CDemuxStreamVideoFFmpeg(pStream);
      stream = st;

      st->bVFR = (strcmp(m_pFormatContext->iformat->name, "flv") == 0);

      // avi 里 h264 的 pts 一律不可信
      if (m_bAVI && pStream->codecpar->codec_id == AV_CODEC_ID_H264)
        st->bPTSInvalid = true;

      AVRational frameRate = av_guess_frame_rate(m_pFormatContext, pStream, nullptr);

      // 22.0：av_guess_frame_rate 偏好 r_frame_rate（VFR 的峰值），容器给了 avg 时以 avg 为准
      if (m_bMatroska && pStream->avg_frame_rate.num > 0 && pStream->avg_frame_rate.den > 0)
        frameRate = pStream->avg_frame_rate;

      if (frameRate.num > 0 && frameRate.den > 0)
      {
        st->iFpsRate = frameRate.num;
        st->iFpsScale = frameRate.den;
      }

      st->interlaced = pStream->codecpar->field_order == AV_FIELD_TT ||
                       pStream->codecpar->field_order == AV_FIELD_BB ||
                       pStream->codecpar->field_order == AV_FIELD_TB ||
                       pStream->codecpar->field_order == AV_FIELD_BT;

      // 22.0：mkv 的整毫秒 DefaultDuration（如 42ms = 23.976 或 24）用统计 tag 消歧
      if (m_bMatroska && pStream->codecpar->field_order == AV_FIELD_PROGRESSIVE)
      {
        const AVDictionaryEntry* statFrames =
            av_dict_get(pStream->metadata, "NUMBER_OF_FRAMES", nullptr, AV_DICT_IGNORE_SUFFIX);
        const AVDictionaryEntry* statDuration =
            av_dict_get(pStream->metadata, "DURATION", nullptr, AV_DICT_IGNORE_SUFFIX);
        if (statFrames && statDuration)
        {
          const double statsFps =
              CDVDDemuxUtils::FrameRateFromStatistics(statFrames->value, statDuration->value);
          const int declaredRate = st->iFpsRate;
          const int declaredScale = st->iFpsScale;
          if (CDVDDemuxUtils::SnapMsQuantisedFrameRate(st->iFpsRate, st->iFpsScale, statsFps))
            CLog::Log(LOGINFO,
                      "CDVDDemuxFFmpeg::AddStream - stream {}: correcting ms-quantised fps "
                      "{}/{} to {}/{} (statistics fps: {:.3f})",
                      pStream->index, declaredRate, declaredScale, st->iFpsRate, st->iFpsScale,
                      statsFps);
        }
      }

      st->iWidth = pStream->codecpar->width;
      st->iHeight = pStream->codecpar->height;
      st->fAspect = SelectAspect(pStream, st->bForcedAspect);
      if (pStream->codecpar->height)
        st->fAspect *= static_cast<double>(pStream->codecpar->width) / pStream->codecpar->height;
      st->iOrientation = 0;
      st->iBitsPerPixel = pStream->codecpar->bits_per_coded_sample;

      // 22.0：MKV 流头缺 bitrate 时读 BPS tag
      if (pStream->codecpar->bit_rate == 0 && av_dict_get(pStream->metadata, "BPS", NULL, 0))
      {
        st->iBitRate = static_cast<int>(
            strtol(av_dict_get(pStream->metadata, "BPS", NULL, 0)->value, NULL, 10));
      }
      else
      {
        st->iBitRate = static_cast<int>(pStream->codecpar->bit_rate);
      }

      st->bitDepth = 8;
      const AVPixFmtDescriptor* desc =
          av_pix_fmt_desc_get(static_cast<AVPixelFormat>(pStream->codecpar->format));
      if (desc != nullptr)
        st->bitDepth = desc->comp[0].depth;

      st->colorPrimaries = pStream->codecpar->color_primaries;
      st->colorSpace = pStream->codecpar->color_space;
      st->colorTransferCharacteristic = pStream->codecpar->color_trc;
      st->colorRange = pStream->codecpar->color_range;
      st->hdr_type = DetermineHdrType(pStream);

      // Dolby Vision 配置记录：hints.dovi（22.0 DVDDemuxFFmpeg.cpp:1977-1980；
      // CDVDVideoCodecFFmpeg 的 RPU 导出按 dv_profile 判定）
      if (st->hdr_type == StreamHdrType::HDR_TYPE_DOLBYVISION)
      {
        size_t doviSize = 0;
        if (const uint8_t* side = StreamSideData(pStream, AV_PKT_DATA_DOVI_CONF, &doviSize);
            side && doviSize >= sizeof(AVDOVIDecoderConfigurationRecord))
          st->dovi = *reinterpret_cast<const AVDOVIDecoderConfigurationRecord*>(side);
      }

      // HDR 静态元数据（渲染器的 tone map 要用）
      size_t size = 0;
      if (const uint8_t* side =
              StreamSideData(pStream, AV_PKT_DATA_MASTERING_DISPLAY_METADATA, &size);
          side && size)
      {
        st->masteringMetaData = std::make_shared<AVMasteringDisplayMetadata>(
            *reinterpret_cast<const AVMasteringDisplayMetadata*>(side));
      }

      if (const uint8_t* side = StreamSideData(pStream, AV_PKT_DATA_CONTENT_LIGHT_LEVEL, &size);
          side && size)
      {
        st->contentLightMetaData = std::make_shared<AVContentLightMetadata>(
            *reinterpret_cast<const AVContentLightMetadata*>(side));
      }

      // 手机竖拍视频的旋转角（上游 :1727-1737）
      if (const uint8_t* displayMatrix =
              StreamSideData(pStream, AV_PKT_DATA_DISPLAYMATRIX, nullptr);
          displayMatrix)
      {
        const double theta =
            av_display_rotation_get(reinterpret_cast<const int32_t*>(displayMatrix));
        if (!std::isnan(theta))
          st->iOrientation = ((static_cast<int>(-theta) % 360) + 360) % 360;
      }

      std::string stereoMode = GetStereoModeFromMetadata(pStream->metadata);
      if (stereoMode.empty())
        stereoMode = GetStereoModeFromMetadata(m_pFormatContext->metadata);
      if (!stereoMode.empty())
        st->stereo_mode = stereoMode;

      if (AVDictionaryEntry* title = av_dict_get(pStream->metadata, "title", nullptr, 0))
        st->m_description = title->value;
      break;
    }
    case AVMEDIA_TYPE_SUBTITLE:
    {
      // 字幕流要列出来（player 的选流逻辑要看到它）；解码与渲染在 player/render 一侧
      stream = new CDemuxStream();
      stream->type = STREAM_SUBTITLE;
      // ffmpeg webvtt demuxer 的包只有 cue 文本（无签名、无时间行），
      // 解码器要靠包的 dts/duration 取时间（Kodi e902da5fb0）
      if (pStream->codecpar->codec_id == AV_CODEC_ID_WEBVTT)
      {
        stream->flags = static_cast<StreamFlags>(static_cast<int>(stream->flags) |
                                                 FLAG_WEBVTT_DATA_PACKETS);
      }
      break;
    }
    case AVMEDIA_TYPE_ATTACHMENT:
    {
      // MKV 附件（字体等）：不提取，只占位
      stream = new CDemuxStream();
      stream->type = STREAM_NONE;
      break;
    }
    default:
    {
      // 跳过流分析时，未知流之后可能变成有效流（上游 :1835-1847）
      if (m_streaminfo && IsTransportStreamReady())
      {
        CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream - discarding unknown stream with id: {}",
                  pStream->index);
        pStream->discard = AVDISCARD_ALL;
        return nullptr;
      }
      stream = new CDemuxStream();
      stream->type = STREAM_NONE;
      break;
    }
  }

  // 通用字段（上游 :1850-1906）
  if (pStream->duration != static_cast<int64_t>(AV_NOPTS_VALUE))
    stream->iDuration = static_cast<int>((pStream->duration / AV_TIME_BASE) & 0xFFFFFFFF);

  stream->codec = pStream->codecpar->codec_id;
  stream->codec_fourcc = pStream->codecpar->codec_tag;
  stream->profile = pStream->codecpar->profile;
  stream->level = pStream->codecpar->level;

  stream->source = STREAM_SOURCE_DEMUX;
  stream->pPrivate = pStream;
  stream->demuxerId = m_demuxerId;
  // disposition 与 Upper-level 置的标志按位或，不能整体覆盖（会清掉 FLAG_WEBVTT_DATA_PACKETS）
  stream->flags = static_cast<StreamFlags>(static_cast<int>(stream->flags) |
                                           static_cast<int>(pStream->disposition));

  AVDictionaryEntry* langTag = av_dict_get(pStream->metadata, "language", nullptr, 0);
  if (!langTag)
  {
    // avi 的音轨语言只在 RIFF 头里（IAS1..IAS9 / ILNG）
    if ((strcmp(m_pFormatContext->iformat->name, "avi") == 0) &&
        (pStream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO))
    {
      if ((streamIdx > 0) && (streamIdx < 10))
      {
        char riff_tag_string[5] = {'I', 'A', 'S', static_cast<char>(streamIdx + '0'), '\0'};
        langTag = av_dict_get(m_pFormatContext->metadata, riff_tag_string, nullptr, 0);
        if (!langTag && (streamIdx == 1))
          langTag = av_dict_get(m_pFormatContext->metadata, "language", nullptr, 0);
      }
    }
  }

  if (langTag)
  {
    stream->language = std::string(langTag->value, 3);

    // mkv v4 的 BCP-47 语言码 ffmpeg 读不到，Kodi 的做法是允许把语言码写进 title
    if (AVDictionaryEntry* title = av_dict_get(pStream->metadata, "title", nullptr, 0))
    {
      const std::string langCode = LanguageCodeFromTitle(title->value);
      if (!langCode.empty())
        stream->language = langCode;
    }
  }

  if (stream->type != STREAM_NONE && pStream->codecpar->extradata &&
      pStream->codecpar->extradata_size > 0)
  {
    // 契约的 extraData 是 shared_ptr<uint8_t[]>；多留 padding 并清零，
    // 因为下游（DXVA 的硬解协商）会把它直接塞给 AVCodecContext
    const int total = pStream->codecpar->extradata_size;
    const size_t bytes = static_cast<size_t>(total) + AV_INPUT_BUFFER_PADDING_SIZE;
    stream->extraDataSize = total;
    stream->extraData = std::shared_ptr<uint8_t[]>(new uint8_t[bytes]());
    std::memcpy(stream->extraData.get(), pStream->codecpar->extradata, static_cast<size_t>(total));
  }

  stream->uniqueId = pStream->index;
  stream->demuxerId = m_demuxerId;

  AddStream(stream->uniqueId, stream);
  return stream;
}

// 对应 DVDDemuxFFmpeg.cpp:1979-1998
void CDVDDemuxFFmpeg::AddStream(int streamIdx, CDemuxStream* stream)
{
  auto res = m_streams.insert(std::make_pair(streamIdx, stream));
  if (res.second)
  {
    stream->uniqueId = streamIdx;
  }
  else
  {
    // 22.0：替换时 changes 必须继续递增（消费方靠比较值发现替换）
    stream->changes = res.first->second->changes + 1;
    delete res.first->second;
    res.first->second = stream;
  }
  CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream ID: {}", streamIdx);
}

// 对应 DVDDemuxFFmpeg.cpp:2133-2192
bool CDVDDemuxFFmpeg::IsProgramChange()
{
  if (m_program == UINT_MAX)
    return false;

  if (m_program == 0 && !m_pFormatContext->nb_programs)
    return false;

  if (m_program != m_newProgram)
  {
    m_program = m_newProgram;
    return true;
  }

  if (m_pFormatContext->programs[m_program]->nb_stream_indexes != m_streamsInProgram)
    return true;

  if (m_program >= m_pFormatContext->nb_programs)
    return true;

  for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes; i++)
  {
    const int idx = m_pFormatContext->programs[m_program]->stream_index[i];
    if (m_pFormatContext->streams[idx]->discard >= AVDISCARD_ALL)
      continue;

    CDemuxStream* stream = GetStream(idx);
    if (!stream)
      return true;
    if (m_pFormatContext->streams[idx]->codecpar->codec_id != stream->codec)
      return true;

    if (m_pFormatContext->streams[idx]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
    {
      auto* audiostream = dynamic_cast<CDemuxStreamAudioFFmpeg*>(stream);
      const int codecparChannels =
          m_pFormatContext->streams[idx]->codecpar->ch_layout.nb_channels;
      if (audiostream && codecparChannels != audiostream->iChannels)
        return true;
    }

    if (m_pFormatContext->streams[idx]->codecpar->extradata_size != stream->extraDataSize)
      return true;
  }

  return false;
}

// 对应 DVDDemuxFFmpeg.cpp:2288-2352
void CDVDDemuxFFmpeg::ParsePacket(AVPacket* pkt)
{
  AVStream* st = m_pFormatContext->streams[pkt->stream_index];

  if (st && st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
  {
    auto parser = m_parsers.find(st->index);
    if (parser == m_parsers.end())
    {
      m_parsers.insert(std::make_pair(st->index, std::make_unique<CDemuxParserFFmpeg>()));
      parser = m_parsers.find(st->index);

      parser->second->m_parserCtx = av_parser_init(st->codecpar->codec_id);

      const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
      if (codec == nullptr)
      {
        CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::ParsePacket - can't find decoder");
        m_parsers.erase(parser);
        return;
      }
      parser->second->m_codecCtx = avcodec_alloc_context3(codec);
    }

    CDemuxStream* stream = GetStream(st->index);
    if (!stream)
      return;

    // 没有容器级 extradata 时（mpegts 常见），从第一帧里抽（上游 :2316-2350 / 22.0 :2600-2630）
    if (parser->second->m_parserCtx && parser->second->m_parserCtx->parser &&
        parser->second->m_codecCtx && !st->codecpar->extradata)
    {
      std::shared_ptr<uint8_t[]> extraData;
      int extraDataSize = 0;
      if (CDVDDemuxUtils::GetPacketExtradata(pkt, st->codecpar, extraData, extraDataSize))
      {
        // AVCodecParameters 用 av_free 释放，必须换一份 av_malloc 的副本
        const size_t bytes =
            static_cast<size_t>(extraDataSize) + AV_INPUT_BUFFER_PADDING_SIZE;
        auto* copy = static_cast<uint8_t*>(av_mallocz(bytes));
        if (copy)
        {
          std::memcpy(copy, extraData.get(), static_cast<size_t>(extraDataSize));
          av_freep(&st->codecpar->extradata);
          st->codecpar->extradata = copy;
          st->codecpar->extradata_size = extraDataSize;
        }

        parser->second->m_codecCtx->extradata = st->codecpar->extradata;
        parser->second->m_codecCtx->extradata_size = st->codecpar->extradata_size;
        uint8_t* outbufptr = nullptr;
        int bufSize = 0;
        parser->second->m_parserCtx->flags |= PARSER_FLAG_COMPLETE_FRAMES;
        const int ret = av_parser_parse2(parser->second->m_parserCtx, parser->second->m_codecCtx,
                                         &outbufptr, &bufSize, pkt->data, pkt->size, pkt->pts,
                                         pkt->dts, pkt->pos);
        parser->second->m_codecCtx->extradata = nullptr;
        parser->second->m_codecCtx->extradata_size = 0;

        if (ret < 0)
        {
          CLog::LogF(LOGERROR, "error parsing packet: {}", ret);
          return;
        }

        if (parser->second->m_parserCtx->width != 0)
        {
          st->codecpar->width = parser->second->m_parserCtx->width;
          st->codecpar->height = parser->second->m_parserCtx->height;
        }
        else
        {
          CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::ParsePacket() invalid width/height");
        }
      }
    }
  }
}

// 对应 DVDDemuxFFmpeg.cpp:2354-2406
TRANSPORT_STREAM_STATE CDVDDemuxFFmpeg::TransportStreamAudioState()
{
  AVStream* st = nullptr;
  bool hasAudio = false;

  if (m_program != UINT_MAX)
  {
    for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes; i++)
    {
      const int idx = m_pFormatContext->programs[m_program]->stream_index[i];
      st = m_pFormatContext->streams[idx];
      if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
      {
        if (idx == m_pkt.pkt.stream_index && m_pkt.pkt.dts != AV_NOPTS_VALUE)
        {
          if (!m_startTime)
          {
            m_startTime =
                av_rescale(m_pkt.pkt.dts, st->time_base.num, st->time_base.den) - 0.000001;
            m_seekStream = idx;
          }
          return TRANSPORT_STREAM_STATE::READY;
        }
        hasAudio = true;
      }
    }
  }
  else
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
    {
      st = m_pFormatContext->streams[i];
      if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
      {
        if (static_cast<int>(i) == m_pkt.pkt.stream_index && m_pkt.pkt.dts != AV_NOPTS_VALUE)
        {
          if (!m_startTime)
          {
            m_startTime =
                av_rescale(m_pkt.pkt.dts, st->time_base.num, st->time_base.den) - 0.000001;
            m_seekStream = static_cast<int>(i);
          }
          return TRANSPORT_STREAM_STATE::READY;
        }
        hasAudio = true;
      }
    }
  }

  if (hasAudio && m_startTime)
    return TRANSPORT_STREAM_STATE::READY;

  return hasAudio ? TRANSPORT_STREAM_STATE::NOTREADY : TRANSPORT_STREAM_STATE::NONE;
}

// 对应 DVDDemuxFFmpeg.cpp:2408-2465
TRANSPORT_STREAM_STATE CDVDDemuxFFmpeg::TransportStreamVideoState()
{
  AVStream* st = nullptr;
  bool hasVideo = false;

  if (m_program == 0 && !m_pFormatContext->nb_programs)
    return TRANSPORT_STREAM_STATE::NONE;

  if (m_program != UINT_MAX)
  {
    for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes; i++)
    {
      const int idx = m_pFormatContext->programs[m_program]->stream_index[i];
      st = m_pFormatContext->streams[idx];
      if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
      {
        if (idx == m_pkt.pkt.stream_index && m_pkt.pkt.dts != AV_NOPTS_VALUE &&
            st->codecpar->extradata)
        {
          if (!m_startTime)
          {
            m_startTime =
                av_rescale(m_pkt.pkt.dts, st->time_base.num, st->time_base.den) - 0.000001;
            m_seekStream = idx;
          }
          return TRANSPORT_STREAM_STATE::READY;
        }
        hasVideo = true;
      }
    }
  }
  else
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
    {
      st = m_pFormatContext->streams[i];
      if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
      {
        if (static_cast<int>(i) == m_pkt.pkt.stream_index && m_pkt.pkt.dts != AV_NOPTS_VALUE &&
            st->codecpar->extradata)
        {
          if (!m_startTime)
          {
            m_startTime =
                av_rescale(m_pkt.pkt.dts, st->time_base.num, st->time_base.den) - 0.000001;
            m_seekStream = static_cast<int>(i);
          }
          return TRANSPORT_STREAM_STATE::READY;
        }
        hasVideo = true;
      }
    }
  }

  if (hasVideo && m_startTime)
    return TRANSPORT_STREAM_STATE::READY;

  return hasVideo ? TRANSPORT_STREAM_STATE::NOTREADY : TRANSPORT_STREAM_STATE::NONE;
}

// 对应 DVDDemuxFFmpeg.cpp:2467-2480
bool CDVDDemuxFFmpeg::IsTransportStreamReady()
{
  if (!m_checkTransportStream)
    return true;

  if (m_program == 0 && !m_pFormatContext->nb_programs)
    return false;

  TRANSPORT_STREAM_STATE state = TransportStreamVideoState();
  if (state == TRANSPORT_STREAM_STATE::NONE)
    state = TransportStreamAudioState();

  return state == TRANSPORT_STREAM_STATE::READY;
}

// 对应 DVDDemuxFFmpeg.cpp:2482-2494
void CDVDDemuxFFmpeg::ResetVideoStreams()
{
  for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
  {
    AVStream* st = m_pFormatContext->streams[i];
    if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
    {
      av_freep(&st->codecpar->extradata);
      st->codecpar->extradata_size = 0;
    }
  }
}

// 对应 DVDDemuxFFmpeg.cpp:2496-2552
// 上游从 CURL 的完整 Content-Type 里解析 channels=/rate=（audio/l16;channels=2;rate=48000）。
// input 层只给 MediaType、拿不到参数，所以保持调用方默认值 2/44100 ——
// 这与「服务端没写参数」时上游的行为一致。
void CDVDDemuxFFmpeg::GetL16Parameters(int& channels, int& samplerate)
{
  (void)channels;
  (void)samplerate;
}

// 对应 DVDDemuxFFmpeg.cpp:2251-2274
std::string CDVDDemuxFFmpeg::GetStereoModeFromMetadata(AVDictionary* pMetadata)
{
  std::string stereoMode;

  // matroska
  AVDictionaryEntry* tag = av_dict_get(pMetadata, "stereo_mode", nullptr, 0);
  if (tag && tag->value)
    stereoMode = tag->value;

  // asf / wmv
  if (stereoMode.empty())
  {
    tag = av_dict_get(pMetadata, "Stereoscopic", nullptr, 0);
    if (tag && tag->value)
    {
      tag = av_dict_get(pMetadata, "StereoscopicLayout", nullptr, 0);
      if (tag && tag->value)
        stereoMode = ConvertCodecToInternalStereoMode(tag->value, WmvToInternalStereoModeMap);
    }
  }

  return stereoMode;
}

// 对应 DVDDemuxFFmpeg.cpp:2276-2286
std::string CDVDDemuxFFmpeg::ConvertCodecToInternalStereoMode(
    const std::string& mode, const StereoModeConversionMap* conversionMap)
{
  size_t i = 0;
  while (conversionMap[i].name)
  {
    if (mode == conversionMap[i].name)
      return conversionMap[i].mode;
    i++;
  }
  return "";
}

// 对应 DVDDemuxFFmpeg.cpp:2554-2570
StreamHdrType CDVDDemuxFFmpeg::DetermineHdrType(AVStream* pStream)
{
  StreamHdrType hdrType = StreamHdrType::HDR_TYPE_NONE;

  if (StreamSideData(pStream, AV_PKT_DATA_DOVI_CONF, nullptr))
  {
    hdrType = StreamHdrType::HDR_TYPE_DOLBYVISION;
  }
  else if (pStream->codecpar->color_trc == AVCOL_TRC_SMPTE2084)
  {
    hdrType = StreamHdrType::HDR_TYPE_HDR10;
  }
  else if (pStream->codecpar->color_trc == AVCOL_TRC_ARIB_STD_B67)
  {
    hdrType = StreamHdrType::HDR_TYPE_HLG;
  }
  // SMPTE2086 会被 ffmpeg 报成 unknown，所以再用「有没有静态元数据」兜一层
  else if (StreamSideData(pStream, AV_PKT_DATA_MASTERING_DISPLAY_METADATA, nullptr))
  {
    hdrType = StreamHdrType::HDR_TYPE_HDR10;
  }

  return hdrType;
}

// 对应 DVDDemuxFFmpeg.cpp:2107-2131
std::string CDVDDemuxFFmpeg::GetStreamCodecName(int iStreamId)
{
  CDemuxStream* stream = GetStream(iStreamId);
  std::string strName;
  if (stream)
  {
    // DTS 的子类型靠 profile 区分（音轨切换菜单要用）
    if (stream->codec == AV_CODEC_ID_DTS)
    {
      if (stream->profile == AV_PROFILE_DTS_HD_MA)
        return "dtshd_ma";
      if (stream->profile == AV_PROFILE_DTS_HD_HRA)
        return "dtshd_hra";
      return "dca";
    }

    const AVCodec* codec = avcodec_find_decoder(stream->codec);
    if (codec)
      strName = avcodec_get_name(codec->id);
  }
  return strName;
}



