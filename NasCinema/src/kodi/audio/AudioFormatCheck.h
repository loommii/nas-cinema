// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 音频格式合法性检查。Kodi 里没有这个函数：它靠 codec 永远上报合法格式 + `CDVDAudio::Create`
// 失败后「无音频继续播」兜底。我们的解码层可能上报 AE_FMT_INVALID（见 t20），
// 而 AE_FMT_INVALID 一旦进入 ActiveAE/AESinkXAudio 就会被当成每样本 2 字节去推 frameSize，
// 进而把非法值带进 swr/XAudio2（实测崩溃）。所以把「能不能用」判定集中成一个函数，
// audio/ 与 player/ 两侧都调它，避免各写一套。

#include "kodi/contracts/Audio.h"

namespace KodiAudio
{
// 每个样本的字节数；未知/非法格式返回 0（调用方据此拒绝，不要猜一个默认值）
inline int BytesPerSample(AEDataFormat format)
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
    case AE_FMT_S24BE4:
    case AE_FMT_S24LE4:
    case AE_FMT_S24NE4:
    case AE_FMT_S24NE4MSB:
    case AE_FMT_FLOAT:
      return 4;
    case AE_FMT_S24BE3:
    case AE_FMT_S24LE3:
    case AE_FMT_S24NE3:
      return 3;
    case AE_FMT_DOUBLE:
      return 8;
    case AE_FMT_RAW:
      // 直通帧按「字节」计（DVDAudioCodecPassthrough 里 m_frameSize = 1、nb_frames = 字节数）；
      // 不是 PCM 样本宽度，但同样需要一个非零值让 IsValidAudioFormat 放行。
      return 1;
    default:
      return 0;
  }
}

// 一个 DVDAudioFrame 的格式是否可用。判据都是 Kodi 侧必然成立的前提：
// 数据格式已知、采样率非 0、声道数在 1..AE_CH_MAX 之间（AE_CH_MAX 是 m_channels 数组的容量，
// 超过它读写声道数组就越界）。
inline bool IsValidAudioFormat(const AEAudioFormat& format)
{
  const unsigned int channels = format.m_channelLayout.Count();
  return format.m_dataFormat != AE_FMT_INVALID && BytesPerSample(format.m_dataFormat) > 0 &&
         format.m_sampleRate > 0 && channels > 0 && channels <= AE_CH_MAX;
}
} // namespace KodiAudio
