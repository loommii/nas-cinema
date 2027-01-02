// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers cores/AudioEngine/Utils/AEUtil.{h,cpp} 的子集（#142 音频直通）。
// 只保留直通/编码器链用到的工具：位深、流类型/格式名、AEChannel ↔ AVChannel 映射。
#pragma once

#include "kodi/contracts/Audio.h"

#include <cstdint>

extern "C" {
#include <libavutil/channel_layout.h>
}

class CAEUtil
{
public:
  static unsigned int DataFormatToBits(const enum AEDataFormat dataFormat);
  static const char* StreamTypeToStr(const enum CAEStreamInfo::DataType dataType);
  static const char* DataFormatToStr(const enum AEDataFormat dataFormat);

  static uint64_t GetAVChannelLayout(const CAEChannelInfo& info);
  static CAEChannelInfo GetAEChannelLayout(uint64_t layout);
  static uint64_t GetAVChannelMask(enum AEChannel aechannel);
  static enum AVChannel GetAVChannel(enum AEChannel aechannel);
  static int GetAVChannelIndex(enum AEChannel aechannel, uint64_t layout);

  // 上游 AEUtil.cpp:611-628：按格式生成静音（U8 为 0x80，其余为全 0）
  static void GenerateSilence(AEDataFormat format,
                              unsigned int frameSize,
                              void* buffer,
                              unsigned int frames);
};
