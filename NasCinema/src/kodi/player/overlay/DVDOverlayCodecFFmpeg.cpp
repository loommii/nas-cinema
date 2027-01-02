// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayCodecFFmpeg.cpp（b 类：复制 + 补丁）。
//
// 图像类字幕（PGS / DVD / DVB）的解码器：avcodec_decode_subtitle2 解出 AVSubtitle，
// 转成 CDVDOverlayImage（调色板 + 索引位图）交给渲染器合成。文本类不经过这里。
//
// 【与 Kodi 的偏离（全部）】
//  1. 立体模式相关分支（RENDER_STEREO_MODE_*、GetGfxContext）删掉：本项目不做 3D。
//     22.0 把这块换成「立体字幕左/右视图拆分」（DVDOverlayStereoUtils + DataCacheCore + WinSystem
//     GetGfxContext），依赖的 WinSystem/图形上下文与 DataCacheCore 本工程都没有，完整不移植；
//     仅保留 22.0 里与它无关的部分（见下）。
//  2. Endian_SwapLE32 内联成一个小函数（Kodi 在 utils/EndianSwap.h，我们不引那个头）。
//  3. 日志改 CLog，锁/工具类用本仓库的等价物。
//  4. 22.0 对齐（#138 S5a）：hints 的 colorspace/primaries/trc 传给解码上下文；真实解码器名
//     （SetName("ff-" + pCodec->name)）；bForced 只认 AV_SUBTITLE_FLAG_FORCED；PGS+HDR 的
//     m_isHDROverlay 标记。未移植：立体字幕拆分（见 1）与 m_pendingOverlay 配对逻辑。
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "kodi/player/overlay/DVDOverlayCodecFFmpeg.h"

#include "kodi/codec/DVDCodecs.h"
#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/player/overlay/DVDOverlayImage.h"
#include "kodi/platform/KodiLog.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>

namespace
{
// 小端宿主：LE32 无需交换（我们只跑 x64，同 Kodi 的 win32 分支）。
uint32_t EndianSwapLE32(uint32_t value)
{
  return value;
}
} // namespace

CDVDOverlayCodecFFmpeg::CDVDOverlayCodecFFmpeg() : CDVDOverlayCodec("FFmpeg Subtitle Decoder")
{
  m_pCodecContext = nullptr;
  m_SubtitleIndex = -1;
  m_width = 0;
  m_height = 0;
  m_StartTime = 0.0;
  m_StopTime = 0.0;
  memset(&m_Subtitle, 0, sizeof(m_Subtitle));
}

CDVDOverlayCodecFFmpeg::~CDVDOverlayCodecFFmpeg()
{
  avsubtitle_free(&m_Subtitle);
  avcodec_free_context(&m_pCodecContext);
}

bool CDVDOverlayCodecFFmpeg::Open(CDVDStreamInfo& hints, CDVDCodecOptions& /*options*/)
{
  if (hints.codec == AV_CODEC_ID_EIA_608)
    return false;

  const AVCodec* pCodec = avcodec_find_decoder(hints.codec);
  if (!pCodec)
  {
    CLog::Log(LOGDEBUG, "{} - Unable to find codec {}", __FUNCTION__, hints.codec);
    return false;
  }

  m_pCodecContext = avcodec_alloc_context3(pCodec);
  if (!m_pCodecContext)
    return false;

  m_pCodecContext->debug = 0;
  m_pCodecContext->workaround_bugs = FF_BUG_AUTODETECT;
  m_pCodecContext->codec_tag = hints.codec_tag;
  // 22.0：字幕（尤其 PGS）像素的色彩信息来自流本身，传给解码器（HDR 判断/调色用）
  m_pCodecContext->colorspace = hints.colorSpace;
  m_pCodecContext->color_primaries = hints.colorPrimaries;
  m_pCodecContext->color_trc = hints.colorTransferCharacteristic;
  m_pCodecContext->time_base.num = 1;
  m_pCodecContext->time_base.den = DVD_TIME_BASE;
  m_pCodecContext->pkt_timebase.num = 1;
  m_pCodecContext->pkt_timebase.den = DVD_TIME_BASE;

  if (hints.extradata && hints.extradataSize > 0)
  {
    m_pCodecContext->extradata_size = hints.extradataSize;
    m_pCodecContext->extradata =
        static_cast<uint8_t*>(av_mallocz(hints.extradataSize + AV_INPUT_BUFFER_PADDING_SIZE));
    memcpy(m_pCodecContext->extradata, hints.extradata.get(), hints.extradataSize);

    // extradata 是逐行的 `size: WxH` 之类文本（DVD/DVB），逐行解析出宽高。
    unsigned int parse_extrasize = static_cast<unsigned int>(hints.extradataSize);
    char* parse_extra = new char[parse_extrasize + 1];
    memcpy(parse_extra, hints.extradata.get(), parse_extrasize);
    parse_extra[parse_extrasize] = '\0';

    char* ptr = parse_extra;
    do
    {
      if (!strncmp(ptr, "size:", 5))
      {
        int width = 0, height = 0;
        sscanf(ptr, "size: %dx%d", &width, &height);
        if (width > 0 && height > 0)
        {
          m_pCodecContext->width = width;
          m_pCodecContext->height = height;
          CLog::Log(LOGDEBUG, "{} - parsed extradata: size: {} x {}", __FUNCTION__, width, height);
        }
      }
      ptr = strchr(ptr, '\n');
      if (ptr != NULL) ptr++;
    } while (ptr != NULL && ptr <= parse_extra + parse_extrasize);

    delete[] parse_extra;
  }

  if (avcodec_open2(m_pCodecContext, pCodec, NULL) < 0)
  {
    CLog::Log(LOGERROR, "{} - Unable to open codec", __FUNCTION__);
    avcodec_free_context(&m_pCodecContext);
    return false;
  }

  // 22.0：用 ffmpeg 解码器的真实名字覆盖基类默认名（如 "ff-hdmv_pgs_subtitle"）
  if (pCodec->name != nullptr)
    SetName("ff-" + std::string(pCodec->name));

  return true;
}

OverlayMessage CDVDOverlayCodecFFmpeg::Decode(DemuxPacket* pPacket)
{
  if (!m_pCodecContext || !pPacket)
    return OverlayMessage::OC_ERROR;

  int gotsub = 0, len = 0;

  avsubtitle_free(&m_Subtitle);

  AVPacket* avpkt = av_packet_alloc();
  if (!avpkt)
  {
    CLog::Log(LOGERROR, "{} - av_packet_alloc failed: {}", __FUNCTION__, strerror(errno));
    return OverlayMessage::OC_ERROR;
  }

  avpkt->data = pPacket->pData;
  avpkt->size = pPacket->iSize;
  avpkt->pts = pPacket->pts == DVD_NOPTS_VALUE ? AV_NOPTS_VALUE : (int64_t)pPacket->pts;
  avpkt->dts = pPacket->dts == DVD_NOPTS_VALUE ? AV_NOPTS_VALUE : (int64_t)pPacket->dts;

  len = avcodec_decode_subtitle2(m_pCodecContext, &m_Subtitle, &gotsub, avpkt);

  int size = avpkt->size;

  av_packet_free(&avpkt);

  if (len < 0)
  {
    CLog::Log(LOGERROR, "{} - avcodec_decode_subtitle returned failure", __FUNCTION__);
    Flush();
    return OverlayMessage::OC_ERROR;
  }

  if (len != size)
    CLog::Log(LOGWARNING, "{} - avcodec_decode_subtitle didn't consume the full packet",
              __FUNCTION__);

  if (!gotsub)
    return OverlayMessage::OC_BUFFER;

  double pts_offset = 0.0;

  if (m_pCodecContext->codec_id == AV_CODEC_ID_HDMV_PGS_SUBTITLE && m_Subtitle.format == 0)
  {
    // PGS 的 end_segments 包 pts 不准，用字幕自身的 pts 算偏移。
    if (m_Subtitle.pts != AV_NOPTS_VALUE && pPacket->pts != DVD_NOPTS_VALUE)
      pts_offset = m_Subtitle.pts - pPacket->pts;
  }

  m_StartTime = DVD_MSEC_TO_TIME(m_Subtitle.start_display_time);
  m_StopTime = DVD_MSEC_TO_TIME(m_Subtitle.end_display_time);

  // 把字幕的显示时长对齐到包的 pts
  CDVDOverlayCodec::GetAbsoluteTimes(m_StartTime, m_StopTime, pPacket);

  m_StartTime += pts_offset;
  if (m_StopTime > 0)
    m_StopTime += pts_offset;

  m_SubtitleIndex = 0;

  return OverlayMessage::OC_OVERLAY;
}

void CDVDOverlayCodecFFmpeg::Reset()
{
  Flush();
}

void CDVDOverlayCodecFFmpeg::Flush()
{
  avsubtitle_free(&m_Subtitle);
  m_SubtitleIndex = -1;

  if (m_pCodecContext)
    avcodec_flush_buffers(m_pCodecContext);
}

std::shared_ptr<CDVDOverlay> CDVDOverlayCodecFFmpeg::GetOverlay()
{
  if (m_SubtitleIndex < 0)
    return nullptr;

  if (m_Subtitle.num_rects == 0 && m_SubtitleIndex == 0)
  {
    // 空包要产出一个「空 overlay」把上一条顶掉。
    auto o = std::make_shared<CDVDOverlay>(DVDOVERLAY_TYPE_NONE);
    o->iPTSStartTime = m_StartTime;
    o->iPTSStopTime = 0;
    o->replace = true;
    m_SubtitleIndex++;
    return o;
  }

  if (m_Subtitle.format == 0)
  {
    if (m_SubtitleIndex >= static_cast<int>(m_Subtitle.num_rects))
      return nullptr;

    if (m_Subtitle.rects[m_SubtitleIndex] == NULL)
      return nullptr;

    AVSubtitleRect rect = *m_Subtitle.rects[m_SubtitleIndex];
    if (rect.data[0] == NULL)
      return nullptr;

    m_height = m_pCodecContext->height;
    m_width = m_pCodecContext->width;

    if (m_pCodecContext->codec_id == AV_CODEC_ID_DVB_SUBTITLE)
    {
      // ETSI EN 300 743 V1.3.1 §5.3.1：无 DDS 时按 720×576 假设
      if (!m_height && !m_width)
      {
        m_width = 720;
        m_height = 576;
      }
    }

    auto overlay = std::make_shared<CDVDOverlayImage>();

    overlay->iPTSStartTime = m_StartTime;
    overlay->iPTSStopTime = m_StopTime;
    overlay->replace = true;
    overlay->linesize = rect.w;
    overlay->pixels.resize(static_cast<size_t>(rect.w) * rect.h);
    overlay->palette.resize(rect.nb_colors);
    overlay->x = rect.x;
    overlay->y = rect.y;
    overlay->width = rect.w;
    overlay->height = rect.h;
    // 22.0：只认 FORCED 位（rect.flags 其它位不是「强制显示」语义）
    overlay->bForced = (rect.flags & AV_SUBTITLE_FLAG_FORCED);
    //! @todo for now, set hint for PGS+PQ for UHD Bluray, update for DVB+HLG if needed
    overlay->m_isHDROverlay = m_pCodecContext->codec_id == AV_CODEC_ID_HDMV_PGS_SUBTITLE &&
                              m_pCodecContext->color_trc == AVCOL_TRC_SMPTE2084;
    overlay->source_width = m_width;
    overlay->source_height = m_height;

    uint8_t* s = rect.data[0];
    uint8_t* t = overlay->pixels.data();

    for (int i = 0; i < rect.h; i++)
    {
      memcpy(t, s, rect.w);
      s += rect.linesize[0];
      t += overlay->linesize;
    }

    for (int i = 0; i < rect.nb_colors; i++)
      overlay->palette[i] =
          EndianSwapLE32(reinterpret_cast<const uint32_t*>(rect.data[1])[i]);

    m_SubtitleIndex++;

    return overlay;
  }

  return nullptr;
}
