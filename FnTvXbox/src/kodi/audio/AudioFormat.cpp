// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/AudioEngine/Utils/{AEChannelInfo,AEAudioFormat}.cpp（GPL-2.0-or-later）。
//
// 契约（kodi/contracts/Audio.h）里这四类只有声明，实现放这里（contracts/README「实现归属」）。
// CAEChannelInfo 的成员是 t9 加进契约的：它按值存在于 AEAudioFormat/DVDAudioFrame 里并被反复拷贝，
// 没有成员就无法实现（见 contracts/CHANGELOG.md）。

#include "kodi/contracts/Audio.h"

#include <algorithm>
#include <cmath>
#include <cstring>

// ---------------------------------------------------------------- CAEChannelInfo

CAEChannelInfo::CAEChannelInfo() = default;

CAEChannelInfo::CAEChannelInfo(AEChannel channel)
{
  Reset();
  if (channel != AE_CH_NULL)
  {
    m_channelCount = 1;
    m_channels[0] = channel;
  }
}

unsigned int CAEChannelInfo::Count() const
{
  return m_channelCount;
}

void CAEChannelInfo::Reset()
{
  m_channelCount = 0;
  for (auto& ch : m_channels)
    ch = AE_CH_NULL;
}

AEChannel CAEChannelInfo::operator[](unsigned int index) const
{
  // 与 Kodi 一致：越界返回 AE_CH_NULL，不抛
  return index < m_channelCount ? m_channels[index] : AE_CH_NULL;
}

bool CAEChannelInfo::operator==(const CAEChannelInfo& rhs) const
{
  if (m_channelCount != rhs.m_channelCount)
    return false;

  for (unsigned int i = 0; i < m_channelCount; i++)
  {
    if (m_channels[i] != rhs.m_channels[i])
      return false;
  }
  return true;
}

bool CAEChannelInfo::operator!=(const CAEChannelInfo& rhs) const
{
  return !(*this == rhs);
}

// ---------------------------------------------------------------- CAEStreamInfo

double CAEStreamInfo::GetDuration() const
{
  // Kodi 在 RAW 直通时用「一个编码帧占多久」做同步；不做直通（B 方案）。
  return 0.0;
}

// ---------------------------------------------------------------- AEAudioFormat

bool AEAudioFormat::operator==(const AEAudioFormat& fmt) const
{
  return m_dataFormat == fmt.m_dataFormat && m_sampleRate == fmt.m_sampleRate &&
         m_channelLayout == fmt.m_channelLayout && m_frames == fmt.m_frames &&
         m_frameSize == fmt.m_frameSize;
}

// ---------------------------------------------------------------- AEDelayStatus

void AEDelayStatus::SetDelay(double delay)
{
  m_delay = delay;
}

double AEDelayStatus::GetDelay() const
{
  return m_delay;
}
