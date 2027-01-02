// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。22.0rc2 上游与本文件无 diff（#138 S3b 已用 FFmpeg 9.0.2 头编译验证）。
// 源：xbmc/cores/VideoPlayer/DVDCodecs/Audio/DVDAudioCodecFFmpeg.cpp，归类 b。
// 补丁清单见 DVDAudioCodecFFmpeg.h。

#include "kodi/codec/DVDAudioCodecFFmpeg.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/player/ProcessInfo.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

extern "C" {
#include <libavutil/opt.h>
}

namespace
{
// 对应 CAEUtil::DataFormatToBits（AudioEngine 工具类未移植，只这一处用）
unsigned int DataFormatToBits(AEDataFormat format)
{
  switch (format)
  {
    case AE_FMT_U8:
      return 8;
    case AE_FMT_S16LE:
    case AE_FMT_S16BE:
    case AE_FMT_S16NE:
      return 16;
    case AE_FMT_S32LE:
    case AE_FMT_S32BE:
    case AE_FMT_S32NE:
    case AE_FMT_FLOAT:
      return 32;
    case AE_FMT_DOUBLE:
      return 64;
    default:
      return 0;
  }
}

unsigned count_bits(int64_t value)
{
  unsigned bits = 0;
  for (; value; ++bits)
    value &= value - 1;
  return bits;
}
} // namespace

CDVDAudioCodecFFmpeg::CDVDAudioCodecFFmpeg(CProcessInfo& processInfo) : m_processInfo(processInfo)
{
  m_channels = 0;
  m_layout = 0;
}

CDVDAudioCodecFFmpeg::~CDVDAudioCodecFFmpeg()
{
  Dispose();
}

// 对应 DVDAudioCodecFFmpeg.cpp:47-147
bool CDVDAudioCodecFFmpeg::Open(CDVDStreamInfo& hints, const CDVDCodecOptions& options)
{
  const AVCodec* pCodec = nullptr;
  bool allowdtshddecode = true;

  for (const auto& option : options.m_keys)
  {
    if (option.m_name == "allowdtshddecode")
      allowdtshddecode = std::atoi(option.m_value.c_str()) != 0;
  }

  if (hints.codec == AV_CODEC_ID_DTS && allowdtshddecode)
    pCodec = avcodec_find_decoder_by_name("dcadec");

  if (!pCodec)
    pCodec = avcodec_find_decoder(hints.codec);

  if (!pCodec)
  {
    CLog::LogF(LOGDEBUG, "CDVDAudioCodecFFmpeg::Open() Unable to find codec {}",
               static_cast<int>(hints.codec));
    return false;
  }

  m_pCodecContext = avcodec_alloc_context3(pCodec);
  if (!m_pCodecContext)
    return false;

  m_pCodecContext->debug = 0;
  m_pCodecContext->workaround_bugs = 1;

  m_channels = 0;
  av_channel_layout_uninit(&m_pCodecContext->ch_layout);

  if (hints.channels > 0 && hints.channellayout > 0)
  {
    m_pCodecContext->ch_layout.order = AV_CHANNEL_ORDER_NATIVE;
    m_pCodecContext->ch_layout.nb_channels = hints.channels;
    m_pCodecContext->ch_layout.u.mask = hints.channellayout;
  }
  else if (hints.channels > 0)
  {
    av_channel_layout_default(&m_pCodecContext->ch_layout, hints.channels);
  }

  m_hint_layout = m_pCodecContext->ch_layout.u.mask;

  m_pCodecContext->sample_rate = hints.samplerate;
  m_pCodecContext->block_align = hints.blockalign;
  m_pCodecContext->bit_rate = hints.bitrate;
  m_pCodecContext->bits_per_coded_sample = hints.bitspersample;

  if (m_pCodecContext->bits_per_coded_sample == 0)
    m_pCodecContext->bits_per_coded_sample = 16;

  if (hints.extradata && hints.extradataSize > 0)
  {
    // 多留 AV_INPUT_BUFFER_PADDING_SIZE 并清零：解码器的 SIMD 读会越界
    m_pCodecContext->extradata = static_cast<uint8_t*>(
        av_mallocz(static_cast<size_t>(hints.extradataSize) + AV_INPUT_BUFFER_PADDING_SIZE));
    if (m_pCodecContext->extradata)
    {
      m_pCodecContext->extradata_size = hints.extradataSize;
      memcpy(m_pCodecContext->extradata, hints.extradata.get(),
             static_cast<size_t>(hints.extradataSize));
    }
  }

  if (avcodec_open2(m_pCodecContext, pCodec, nullptr) < 0)
  {
    CLog::LogF(LOGDEBUG, "CDVDAudioCodecFFmpeg::Open() Unable to open codec");
    Dispose();
    return false;
  }

  m_pFrame = av_frame_alloc();
  if (!m_pFrame)
  {
    Dispose();
    return false;
  }

  m_iSampleFormat = AV_SAMPLE_FMT_NONE;
  // 输出格式也要复位：Reset()/Reopen() 之后解码器可能给出不同的原生格式，
  // 沿用旧的 m_outputSampleFormat 会让 GetDataFormat() 报错（t20）
  m_outputSampleFormat = AV_SAMPLE_FMT_NONE;
  m_hasDownmix = false;

  m_codecName = "ff-" + std::string(m_pCodecContext->codec->name);

  CLog::LogF(LOGINFO, "CDVDAudioCodecFFmpeg::Open() Successfully opened audio decoder {}",
             m_pCodecContext->codec->name);

  return true;
}

void CDVDAudioCodecFFmpeg::Dispose()
{
  av_frame_free(&m_pFrame);
  avcodec_free_context(&m_pCodecContext);

  if (m_swr)
  {
    swr_free(&m_swr);
    m_swr = nullptr;
  }
  if (m_interleaved)
  {
    av_freep(&m_interleaved);
    m_interleavedSize = 0;
  }
  m_iSampleFormat = AV_SAMPLE_FMT_NONE;
  m_outputSampleFormat = AV_SAMPLE_FMT_NONE;
}

// 对应 DVDAudioCodecFFmpeg.cpp:149-193
bool CDVDAudioCodecFFmpeg::AddData(const DemuxPacket& packet)
{
  if (!m_pCodecContext)
    return false;

  if (m_eof)
    Reset();

  AVPacket* avpkt = av_packet_alloc();
  if (!avpkt)
  {
    CLog::Log(LOGERROR, "CDVDAudioCodecFFmpeg::AddData - av_packet_alloc failed");
    return false;
  }

  avpkt->data = packet.pData;
  avpkt->size = packet.iSize;
  avpkt->dts = (packet.dts == DVD_NOPTS_VALUE)
                   ? AV_NOPTS_VALUE
                   : static_cast<int64_t>(packet.dts / DVD_TIME_BASE * AV_TIME_BASE);
  avpkt->pts = (packet.pts == DVD_NOPTS_VALUE)
                   ? AV_NOPTS_VALUE
                   : static_cast<int64_t>(packet.pts / DVD_TIME_BASE * AV_TIME_BASE);
  avpkt->side_data = static_cast<AVPacketSideData*>(packet.pSideData);
  avpkt->side_data_elems = packet.iSideDataElems;

  const int ret = avcodec_send_packet(m_pCodecContext, avpkt);

  // 借 ffmpeg 的 side_data 指针，只能解引用不能释放
  av_buffer_unref(&avpkt->buf);
  av_free(avpkt);

  if (ret == AVERROR(EAGAIN))
    return false;

  return true;
}

// 对应 DVDAudioCodecFFmpeg.cpp:195-239
void CDVDAudioCodecFFmpeg::GetData(DVDAudioFrame& frame)
{
  frame.nb_frames = 0;

  uint8_t* data[16]{};
  const int bytes = GetData(data);
  if (!bytes)
    return;

  frame.passthrough = false;
  frame.format.m_dataFormat = m_format.m_dataFormat;
  frame.format.m_channelLayout = m_format.m_channelLayout;
  frame.framesize =
      (DataFormatToBits(frame.format.m_dataFormat) >> 3) * frame.format.m_channelLayout.Count();
  if (frame.framesize == 0)
    return;

  frame.nb_frames = bytes / frame.framesize;
  frame.framesOut = 0;
  // 补丁 3：输出恒为交织 PCM，所以 planes 恒为 1（data[0] 起是整块数据）
  frame.planes = 1;

  for (unsigned int i = 0; i < frame.planes; i++)
    frame.data[i] = data[i];

  frame.bits_per_sample = static_cast<int>(DataFormatToBits(frame.format.m_dataFormat));
  frame.format.m_sampleRate = m_format.m_sampleRate;
  frame.audio_service_type = static_cast<int>(m_pCodecContext->audio_service_type);
  frame.profile = m_pCodecContext->profile;
  frame.matrix_encoding = 0; // AV_MATRIX_ENCODING_NONE

  if (frame.format.m_sampleRate)
    frame.duration = (static_cast<double>(frame.nb_frames) * DVD_TIME_BASE) /
                     frame.format.m_sampleRate;
  else
    frame.duration = 0.0;

  const int64_t bpts = m_pFrame->best_effort_timestamp;
  if (bpts != AV_NOPTS_VALUE)
    frame.pts = static_cast<double>(bpts) * DVD_TIME_BASE / AV_TIME_BASE;
  else
    frame.pts = DVD_NOPTS_VALUE;

  frame.hasDownmix = m_hasDownmix;
  frame.centerMixLevel = m_hasDownmix ? m_downmixInfo.center_mix_level : 0.0;
}

// 对应 DVDAudioCodecFFmpeg.cpp:241-287（补丁 3：多一条 planar→interleaved 路径）
int CDVDAudioCodecFFmpeg::GetData(uint8_t** dst)
{
  const int ret = avcodec_receive_frame(m_pCodecContext, m_pFrame);
  if (ret)
    return 0;

  // 帧级 side data（矩阵编码 / downmix 参数）
  for (int i = 0; i < m_pFrame->nb_side_data; i++)
  {
    AVFrameSideData* sd = m_pFrame->side_data[i];
    if (!sd->data)
      continue;
    if (sd->type == AV_FRAME_DATA_DOWNMIX_INFO)
    {
      m_downmixInfo = *reinterpret_cast<AVDownmixInfo*>(sd->data);
      m_hasDownmix = true;
    }
  }

  // 【顺序很重要】先把重采样器配好、确定实际产出格式，再算 m_format 与 m_frameSize。
  // 反过来先读解码器原生格式的话，planar 解码器会得到 AE_FMT_INVALID、
  // m_frameSize=0，GetData() 第 229 行直接 return，一帧都不出（t5）。
  if (!EnsureResampler())
    return 0;

  m_iSampleFormat = m_pCodecContext->sample_fmt;

  m_format.m_dataFormat = GetDataFormat();
  m_format.m_channelLayout = GetChannelMap();
  m_format.m_sampleRate = GetSampleRate();

  const int channels = m_pFrame->ch_layout.nb_channels;
  // 位深一律按输出格式算（planar FLTP → 交织 FLT，都是 4 字节；S16P → S16 也是 2）
  const int bytesPerSample = av_get_bytes_per_sample(m_outputSampleFormat);

  m_format.m_frameSize = static_cast<unsigned int>(
      (m_format.m_channelLayout.Count() * DataFormatToBits(m_format.m_dataFormat)) >> 3);

  // 补丁 3：planar → interleaved。契约的 AEDataFormat 没有 planar 变体，
  // 而 AAC/AC3/EAC3/DTS 都是 FLTP/DBLP，所以这里统一重采样成交织。
  if (av_sample_fmt_is_planar(m_pCodecContext->sample_fmt))
  {
    const int maxOutSamples = static_cast<int>(
        av_rescale_rnd(swr_get_delay(m_swr, m_format.m_sampleRate) + m_pFrame->nb_samples,
                       m_format.m_sampleRate, m_format.m_sampleRate, AV_ROUND_UP));
    const int needed = maxOutSamples * channels * bytesPerSample;
    if (needed > m_interleavedSize)
    {
      av_freep(&m_interleaved);
      m_interleaved = static_cast<uint8_t*>(av_malloc(static_cast<size_t>(needed)));
      if (!m_interleaved)
      {
        m_interleavedSize = 0;
        return 0;
      }
      m_interleavedSize = needed;
    }

    uint8_t* out[1] = {m_interleaved};
    const int samples = swr_convert(m_swr, out, maxOutSamples,
                                    const_cast<const uint8_t**>(m_pFrame->extended_data),
                                    m_pFrame->nb_samples);
    if (samples <= 0)
      return 0;

    const int bytes = samples * channels * bytesPerSample;
    dst[0] = m_interleaved;
    m_totalBytes += bytes;
    return bytes;
  }

  // 已经是交织格式：直接给 ffmpeg 的缓冲（零拷贝）
  dst[0] = m_pFrame->extended_data[0];

  const int bytes = m_pFrame->nb_samples * channels * bytesPerSample;
  m_totalBytes += bytes;
  return bytes;
}

// 补丁 3 的辅助：把 swr 配成「同采样率、同声道、planar → interleaved」
//
// 【绝不能改写 m_pCodecContext->sample_fmt】把 FLTP 改成 FLT 本意是让
// GetDataFormat() 读到交织格式，代价是解码器下一帧按交织布局写缓冲
// （只填 extended_data[0]），而 swr 仍按 planar 读 extended_data[0..N-1]：
// 多声道时后面几个平面是 NULL，swr_convert 访问空指针（实测 EAC3 6ch 在 PC 上
// 0xC0000005 崩溃）。AAC 单声道只有 1 个平面，侥幸没崩，掩盖了这个问题。
// 原生格式记在 m_iSampleFormat，输出格式记在 m_outputSampleFormat，上下文保持原样。
bool CDVDAudioCodecFFmpeg::EnsureResampler()
{
  if (!m_pCodecContext)
    return false;

  const AVSampleFormat inFormat = m_pCodecContext->sample_fmt;

  // 已经是交织格式：不需要重采样，输出格式就是原生格式
  if (!av_sample_fmt_is_planar(inFormat))
  {
    m_outputSampleFormat = inFormat;
    return true;
  }

  // 输出格式：与输入位深匹配的交织格式
  AVSampleFormat outFormat = AV_SAMPLE_FMT_FLT;
  switch (inFormat)
  {
    case AV_SAMPLE_FMT_U8P:
      outFormat = AV_SAMPLE_FMT_U8;
      break;
    case AV_SAMPLE_FMT_S16P:
      outFormat = AV_SAMPLE_FMT_S16;
      break;
    case AV_SAMPLE_FMT_S32P:
      outFormat = AV_SAMPLE_FMT_S32;
      break;
    case AV_SAMPLE_FMT_DBLP:
      outFormat = AV_SAMPLE_FMT_DBL;
      break;
    default:
      // FLTP 及其它 planar 变体统一转 FLOAT（AudioEngine 的默认期望）
      outFormat = AV_SAMPLE_FMT_FLT;
      break;
  }

  // 格式没变就复用现有 swr
  if (m_swr && m_outputSampleFormat == outFormat)
    return true;

  if (m_swr)
  {
    swr_free(&m_swr);
    m_outputSampleFormat = AV_SAMPLE_FMT_NONE;
  }

  AVChannelLayout outLayout = {};
  av_channel_layout_copy(&outLayout, &m_pCodecContext->ch_layout);

  const int ret = swr_alloc_set_opts2(&m_swr, &outLayout, outFormat, m_pCodecContext->sample_rate,
                                      &m_pCodecContext->ch_layout, inFormat,
                                      m_pCodecContext->sample_rate, 0, nullptr);
  av_channel_layout_uninit(&outLayout);

  if (ret < 0 || !m_swr || swr_init(m_swr) < 0)
  {
    CLog::LogF(LOGERROR, "CDVDAudioCodecFFmpeg: failed to init resampler (planar -> interleaved)");
    if (m_swr)
      swr_free(&m_swr);
    m_outputSampleFormat = AV_SAMPLE_FMT_NONE;
    return false;
  }

  m_outputSampleFormat = outFormat;
  CLog::LogF(LOGDEBUG, "CDVDAudioCodecFFmpeg: planar->interleaved resampler ready ({} -> {})",
             static_cast<int>(inFormat), static_cast<int>(outFormat));
  return true;
}

void CDVDAudioCodecFFmpeg::Reset()
{
  if (m_pCodecContext)
    avcodec_flush_buffers(m_pCodecContext);
  if (m_swr)
    swr_close(m_swr);
  // seek 之后解码器可能给出不同的原生格式；让 EnsureResampler 下次重新协商，
  // 否则会沿用旧的 m_outputSampleFormat 报出与实际不符的格式（t20）
  m_outputSampleFormat = AV_SAMPLE_FMT_NONE;
  m_eof = false;
}

int CDVDAudioCodecFFmpeg::GetChannels()
{
  return m_pCodecContext ? m_pCodecContext->ch_layout.nb_channels : 0;
}

int CDVDAudioCodecFFmpeg::GetSampleRate()
{
  return m_pCodecContext ? m_pCodecContext->sample_rate : 0;
}

int CDVDAudioCodecFFmpeg::GetBitsPerSample()
{
  return static_cast<int>(DataFormatToBits(GetDataFormat()));
}

// 对应 DVDAudioCodecFFmpeg.cpp:298-317，但判据与 Kodi 不同：
//
// Kodi 按 `m_pCodecContext->sample_fmt`（解码器原生格式）映射，因为它的
// AudioEngine 原生支持 planar（AE_FMT_FLOATP 等），上报原生格式就是实际格式。
//
// 我们契约的 AEDataFormat 没有 planar 变体（只有 AE_FMT_S16NE / S32NE / FLOAT /
// DOUBLE 这些交织格式），所以 GetData() 要先用 swr 把 planar 转成交织。
// 既然做了转换，这里就必须上报转换后的格式：报原生格式的话，它与 GetData
// 产出的字节布局对不上，m_frameSize 会算成 0、GetData() 提前 return、
// 上层拿到 AE_FMT_INVALID。判据因此改成读 m_outputSampleFormat（由 EnsureResampler 决定）。
AEDataFormat CDVDAudioCodecFFmpeg::GetDataFormat()
{
  // 还没解出过帧时（例如 Open 后立刻调 GetFormat()），按解码器原生格式预估一个
  // 可用的输出格式：planar 一律映射成交织的对应位深。
  AVSampleFormat format = m_outputSampleFormat;
  if (format == AV_SAMPLE_FMT_NONE && m_pCodecContext)
  {
    switch (m_pCodecContext->sample_fmt)
    {
      case AV_SAMPLE_FMT_U8P:
        format = AV_SAMPLE_FMT_U8;
        break;
      case AV_SAMPLE_FMT_S16P:
        format = AV_SAMPLE_FMT_S16;
        break;
      case AV_SAMPLE_FMT_S32P:
        format = AV_SAMPLE_FMT_S32;
        break;
      case AV_SAMPLE_FMT_DBLP:
        format = AV_SAMPLE_FMT_DBL;
        break;
      case AV_SAMPLE_FMT_FLTP:
        format = AV_SAMPLE_FMT_FLT;
        break;
      default:
        format = m_pCodecContext->sample_fmt;
        break;
    }
  }

  switch (format)
  {
    case AV_SAMPLE_FMT_U8:
      return AE_FMT_U8;
    case AV_SAMPLE_FMT_S16:
      return AE_FMT_S16NE;
    case AV_SAMPLE_FMT_S32:
      return AE_FMT_S32NE;
    case AV_SAMPLE_FMT_FLT:
      return AE_FMT_FLOAT;
    case AV_SAMPLE_FMT_DBL:
      return AE_FMT_DOUBLE;
    case AV_SAMPLE_FMT_NONE:
    default:
      // 真到了这里说明解码器还没打开或格式未知，调用方应视为「暂无音频」
      CLog::Log(LOGERROR, "CDVDAudioCodecFFmpeg::GetDataFormat - invalid data format");
      return AE_FMT_INVALID;
  }
}

int CDVDAudioCodecFFmpeg::GetBitRate()
{
  return m_pCodecContext ? static_cast<int>(m_pCodecContext->bit_rate) : 0;
}

// 对应 DVDAudioCodecFFmpeg.cpp:346-400
void CDVDAudioCodecFFmpeg::BuildChannelMap()
{
  const int codecChannels = m_pCodecContext->ch_layout.nb_channels;
  const uint64_t codecChannelLayout = m_pCodecContext->ch_layout.u.mask;
  if (m_channels == codecChannels && m_layout == codecChannelLayout)
    return; // 没变化

  m_channels = codecChannels;
  m_layout = codecChannelLayout;

  int64_t layout = 0;

  const int bits = static_cast<int>(count_bits(static_cast<int64_t>(codecChannelLayout)));
  if (bits == codecChannels)
  {
    layout = static_cast<int64_t>(codecChannelLayout);
  }
  else
  {
    // ffmpeg 报的声道数与布局位数不一致：先试 hints，再退默认布局
    CLog::LogF(LOGINFO,
               "CDVDAudioCodecFFmpeg::GetChannelMap - FFmpeg reported {} channels, but the layout "
               "contains {} - trying hints",
               codecChannels, bits);
    if (static_cast<int>(count_bits(static_cast<int64_t>(m_hint_layout))) == codecChannels)
    {
      layout = static_cast<int64_t>(m_hint_layout);
    }
    else
    {
      AVChannelLayout def_layout = {};
      av_channel_layout_default(&def_layout, codecChannels);
      layout = static_cast<int64_t>(def_layout.u.mask);
      av_channel_layout_uninit(&def_layout);
      CLog::Log(LOGINFO, "Using default layout...");
    }
  }

  m_channelLayout.Reset();

  // 对应上游的 AV_CH_* → AE_CH_* 映射。
  // 契约的 CAEChannelInfo 没有 operator+=（只有 Count/Reset/operator[]/==），
  // 也没有 AE_CH_BC；这里直接填 m_channels/m_channelCount 成员（t9 加的公开成员），
  // 中置后环绕（BC）折叠到 BL/BR，与 Kodi 对 7.1 以内子集的折叠方式一致。
  auto addChannel = [this](AEChannel channel) {
    if (m_channelLayout.m_channelCount < static_cast<unsigned>(AE_CH_MAX))
      m_channelLayout.m_channels[m_channelLayout.m_channelCount++] = channel;
  };

  if (layout & AV_CH_FRONT_LEFT)
    addChannel(AE_CH_FL);
  if (layout & AV_CH_FRONT_RIGHT)
    addChannel(AE_CH_FR);
  if (layout & AV_CH_FRONT_CENTER)
    addChannel(AE_CH_FC);
  if (layout & AV_CH_LOW_FREQUENCY)
    addChannel(AE_CH_LFE);
  if (layout & AV_CH_BACK_LEFT)
    addChannel(AE_CH_BL);
  if (layout & AV_CH_BACK_RIGHT)
    addChannel(AE_CH_BR);
  if (layout & AV_CH_BACK_CENTER)
  {
    addChannel(AE_CH_BL);
    addChannel(AE_CH_BR);
  }
  if (layout & AV_CH_SIDE_LEFT)
    addChannel(AE_CH_SL);
  if (layout & AV_CH_SIDE_RIGHT)
    addChannel(AE_CH_SR);
  if (layout & AV_CH_TOP_BACK_LEFT)
    addChannel(AE_CH_BL);
  if (layout & AV_CH_TOP_BACK_CENTER)
  {
    addChannel(AE_CH_BL);
    addChannel(AE_CH_BR);
  }
  if (layout & AV_CH_TOP_BACK_RIGHT)
    addChannel(AE_CH_BR);
}

CAEChannelInfo CDVDAudioCodecFFmpeg::GetChannelMap()
{
  BuildChannelMap();
  return m_channelLayout;
}
