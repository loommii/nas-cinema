// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/AudioEngine/Engines/ActiveAE/ActiveAEResampleFFMPEG.cpp
// （GPL-2.0-or-later）。

#include "kodi/audio/AEResampler.h"

#include "kodi/platform/KodiLog.h"

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace
{
AVSampleFormat ToAVSampleFormat(AEDataFormat format)
{
  switch (format)
  {
    case AE_FMT_U8:
      return AV_SAMPLE_FMT_U8;
    case AE_FMT_S16LE:
    case AE_FMT_S16BE:
    case AE_FMT_S16NE:
      return AV_SAMPLE_FMT_S16;
    case AE_FMT_S32LE:
    case AE_FMT_S32BE:
    case AE_FMT_S32NE:
      return AV_SAMPLE_FMT_S32;
    case AE_FMT_FLOAT:
      return AV_SAMPLE_FMT_FLT;
    case AE_FMT_DOUBLE:
      return AV_SAMPLE_FMT_DBL;
    default:
      return AV_SAMPLE_FMT_NONE;
  }
}

int BytesPerSample(AEDataFormat format)
{
  switch (format)
  {
    case AE_FMT_U8:
      return 1;
    case AE_FMT_S16LE:
    case AE_FMT_S16BE:
    case AE_FMT_S16NE:
      return 2;
    case AE_FMT_S32LE:
    case AE_FMT_S32BE:
    case AE_FMT_S32NE:
    case AE_FMT_FLOAT:
      return 4;
    case AE_FMT_DOUBLE:
      return 8;
    default:
      return 0;
  }
}
} // namespace

CAEResampler::~CAEResampler()
{
  UnInit();
}

void CAEResampler::UnInit()
{
  if (m_pContext)
  {
    swr_free(&m_pContext);
    m_pContext = nullptr;
  }
}

bool CAEResampler::Init(const AEAudioFormat& inputFormat, const AEAudioFormat& outputFormat)
{
  UnInit();

  const AVSampleFormat inFmt = ToAVSampleFormat(inputFormat.m_dataFormat);
  const AVSampleFormat outFmt = ToAVSampleFormat(outputFormat.m_dataFormat);
  if (inFmt == AV_SAMPLE_FMT_NONE || outFmt == AV_SAMPLE_FMT_NONE)
  {
    CLog::LogF(LOGERROR, "CAEResampler::Init - unsupported data format in:{} out:{}",
               static_cast<int>(inputFormat.m_dataFormat),
               static_cast<int>(outputFormat.m_dataFormat));
    return false;
  }

  const int inChannels = static_cast<int>(inputFormat.m_channelLayout.Count());
  const int outChannels = static_cast<int>(outputFormat.m_channelLayout.Count());
  if (inChannels <= 0 || outChannels <= 0)
  {
    CLog::LogF(LOGERROR, "CAEResampler::Init - invalid channel count in:{} out:{}", inChannels,
               outChannels);
    return false;
  }

  // 不做自定义声道重映射（Kodi 用 swr_set_matrix 做 downmix 矩阵，我们没有混音路径，
  // 只在声道数相同时直通，声道数不同时按标准布局默认排布）。
  AVChannelLayout inLayout;
  AVChannelLayout outLayout;
  av_channel_layout_default(&inLayout, inChannels);
  av_channel_layout_default(&outLayout, outChannels);

  const int ret = swr_alloc_set_opts2(&m_pContext, &outLayout, outFmt,
                                      static_cast<int>(outputFormat.m_sampleRate), &inLayout, inFmt,
                                      static_cast<int>(inputFormat.m_sampleRate), 0, nullptr);
  av_channel_layout_uninit(&inLayout);
  av_channel_layout_uninit(&outLayout);

  if (ret < 0 || !m_pContext)
  {
    CLog::LogF(LOGERROR, "CAEResampler::Init - create context failed");
    return false;
  }

  // float 输出要钳位，否则送进 XAudio2 的样本可能越界（Kodi ActiveAEResampleFFMPEG.cpp:103）
  av_opt_set_double(m_pContext, "rematrix_maxval", 1.0, 0);

  if (swr_init(m_pContext) < 0)
  {
    CLog::LogF(LOGERROR, "CAEResampler::Init - init resampler failed");
    UnInit();
    return false;
  }

  m_inFormat = inputFormat;
  m_outFormat = outputFormat;
  m_doesResample = inputFormat.m_sampleRate != outputFormat.m_sampleRate ||
                   inChannels != outChannels || inFmt != outFmt;
  m_rr = 1.0;
  return true;
}

int CAEResampler::Resample(uint8_t* out, int outMaxFrames, const uint8_t* in, int inFrames)
{
  if (!m_pContext)
    return -1;

  int delta = 0;
  int distance = 0;
  if (m_rr != 1.0 && inFrames > 0)
  {
    // Kodi 的补偿公式（ActiveAEResampleFFMPEG.cpp:195-200）
    delta = static_cast<int>((inFrames * m_rr - inFrames) * m_outFormat.m_sampleRate /
                             m_inFormat.m_sampleRate);
    distance = inFrames * m_outFormat.m_sampleRate / m_inFormat.m_sampleRate;
    m_doesResample = true;
  }

  if (m_doesResample)
  {
    if (swr_set_compensation(m_pContext, delta, distance) < 0)
    {
      CLog::LogF(LOGERROR, "CAEResampler::Resample - set compensation failed");
      return -1;
    }
  }

  const uint8_t* inPtr[1] = {in};
  const int ret = swr_convert(m_pContext, &out, outMaxFrames, inPtr, inFrames);
  if (ret < 0)
  {
    CLog::LogF(LOGERROR, "CAEResampler::Resample - resample failed");
    return -1;
  }

  return ret;
}

int CAEResampler::GetMaxOutputFrames(int inFrames)
{
  if (!m_pContext || inFrames <= 0)
    return -1;

  const int ret = swr_get_out_samples(m_pContext, inFrames);
  if (ret < 0)
  {
    CLog::LogF(LOGERROR, "CAEResampler::GetMaxOutputFrames - swr_get_out_samples failed");
    return -1;
  }
  return ret;
}

int CAEResampler::GetBufferedSamples() const
{
  if (!m_pContext)
    return 0;
  return static_cast<int>(swr_get_delay(m_pContext, static_cast<int64_t>(m_inFormat.m_sampleRate)));
}
