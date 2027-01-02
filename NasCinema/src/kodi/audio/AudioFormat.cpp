// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers cores/AudioEngine/Utils/{AEChannelInfo,AEAudioFormat,AEStreamInfo}.cpp
// 与 AEUtil.cpp 的 AVChannel 映射（GPL-2.0-or-later）。
//
// 契约（kodi/contracts/Audio.h）里这四类只有声明，实现放这里（contracts/README「实现归属」）。
// CAEChannelInfo 的成员是 t9 加进契约的：它按值存在于 AEAudioFormat/DVDAudioFrame 里并被反复拷贝，
// 没有成员就无法实现（见 contracts/CHANGELOG.md）。

#include "kodi/contracts/Audio.h"

#include "kodi/platform/KodiLog.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

// ---------------------------------------------------------------- CAEChannelInfo

CAEChannelInfo::CAEChannelInfo() = default;

CAEChannelInfo::CAEChannelInfo(const AEChannel* rhs)
{
  Reset();
  if (rhs == nullptr)
    return;

  while (m_channelCount < AE_CH_MAX && rhs[m_channelCount] != AE_CH_NULL)
  {
    m_channels[m_channelCount] = rhs[m_channelCount];
    ++m_channelCount;
  }
}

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

CAEChannelInfo::operator std::string() const
{
  if (m_channelCount == 0)
    return "NULL";

  std::string s;
  for (unsigned int i = 0; i < m_channelCount - 1; ++i)
  {
    s.append(GetChName(m_channels[i]));
    s.append(", ");
  }
  s.append(GetChName(m_channels[m_channelCount - 1]));

  return s;
}

// 以下为 #142（音频直通）引入的上游方法：上游 cores/AudioEngine/Utils/AEChannelInfo.cpp 逐条移植
// （编码器 CAEEncoderFFmpeg 需要 IsLayoutValid / BestMatch，AESinkWASAPI/打包器需要 HasChannel 等）。

CAEChannelInfo& CAEChannelInfo::operator+=(const AEChannel& rhs)
{
  assert(m_channelCount < AE_CH_MAX);
  assert(rhs > AE_CH_NULL && rhs < AE_CH_MAX);

  m_channels[m_channelCount++] = rhs;
  return *this;
}

CAEChannelInfo& CAEChannelInfo::operator-=(const AEChannel& rhs)
{
  assert(rhs > AE_CH_NULL && rhs < AE_CH_MAX);

  unsigned int i = 0;
  while (i < m_channelCount && m_channels[i] != rhs)
    i++;
  if (i >= m_channelCount)
    return *this; // Channel not found

  for (; i < m_channelCount - 1; i++)
    m_channels[i] = m_channels[i + 1];

  m_channels[i] = AE_CH_NULL;
  m_channelCount--;
  return *this;
}

bool CAEChannelInfo::HasChannel(AEChannel ch) const
{
  for (unsigned int i = 0; i < m_channelCount; ++i)
    if (m_channels[i] == ch)
      return true;
  return false;
}

bool CAEChannelInfo::IsChannelValid(unsigned int pos) const
{
  assert(pos < m_channelCount);
  bool isValid = false;
  if (m_channels[pos] > AE_CH_NULL && m_channels[pos] < AE_CH_UNKNOWN1)
    isValid = true;

  return isValid;
}

bool CAEChannelInfo::IsLayoutValid() const
{
  if (m_channelCount == 0)
    return false;

  for (unsigned int i = 0; i < m_channelCount; ++i)
  {
    // we need at least one valid channel
    if (IsChannelValid(i))
      return true;
  }
  return false;
}

const char* CAEChannelInfo::GetChName(AEChannel ch)
{
  assert(ch >= 0 && ch < AE_CH_MAX);

  static const char* channels[AE_CH_MAX] = {
      "RAW",     "FL",       "FR",       "FC",       "LFE",      "BL",
      "BR",      "FLOC",     "FROC",     "BC",       "SL",       "SR",
      "TFL",     "TFR",      "TFC",      "TC",       "TBL",      "TBR",
      "TBC",     "BLOC",     "BROC",

      /* p16v devices */
      "UNKNOWN1",  "UNKNOWN2",  "UNKNOWN3",  "UNKNOWN4",  "UNKNOWN5",  "UNKNOWN6",
      "UNKNOWN7",  "UNKNOWN8",  "UNKNOWN9",  "UNKNOWN10", "UNKNOWN11", "UNKNOWN12",
      "UNKNOWN13", "UNKNOWN14", "UNKNOWN15", "UNKNOWN16", "UNKNOWN17", "UNKNOWN18",
      "UNKNOWN19", "UNKNOWN20", "UNKNOWN21", "UNKNOWN22", "UNKNOWN23", "UNKNOWN24",
      "UNKNOWN25", "UNKNOWN26", "UNKNOWN27", "UNKNOWN28", "UNKNOWN29", "UNKNOWN30",
      "UNKNOWN31", "UNKNOWN32", "UNKNOWN33", "UNKNOWN34", "UNKNOWN35", "UNKNOWN36",
      "UNKNOWN37", "UNKNOWN38", "UNKNOWN39", "UNKNOWN40", "UNKNOWN41", "UNKNOWN42",
      "UNKNOWN43", "UNKNOWN44", "UNKNOWN45", "UNKNOWN46", "UNKNOWN47", "UNKNOWN48",
      "UNKNOWN49", "UNKNOWN50", "UNKNOWN51", "UNKNOWN52", "UNKNOWN53", "UNKNOWN54",
      "UNKNOWN55", "UNKNOWN56", "UNKNOWN57", "UNKNOWN58", "UNKNOWN59", "UNKNOWN60",
      "UNKNOWN61", "UNKNOWN62", "UNKNOWN63", "UNKNOWN64"};

  return channels[ch];
}

void CAEChannelInfo::ResolveChannels(const CAEChannelInfo& rhs)
{
  /* mono gets upmixed to dual mono */
  if (m_channelCount == 1 && m_channels[0] == AE_CH_FC)
  {
    Reset();
    *this += AE_CH_FL;
    *this += AE_CH_FR;
    return;
  }

  bool srcHasSL = false;
  bool srcHasSR = false;
  bool srcHasRL = false;
  bool srcHasRR = false;
  bool srcHasBC = false;

  bool dstHasSL = false;
  bool dstHasSR = false;
  bool dstHasRL = false;
  bool dstHasRR = false;
  bool dstHasBC = false;

  for (unsigned int c = 0; c < rhs.m_channelCount; ++c)
    switch (rhs.m_channels[c])
    {
      case AE_CH_SL: dstHasSL = true; break;
      case AE_CH_SR: dstHasSR = true; break;
      case AE_CH_BL: dstHasRL = true; break;
      case AE_CH_BR: dstHasRR = true; break;
      case AE_CH_BC: dstHasBC = true; break;
      default:
        break;
    }

  CAEChannelInfo newInfo;
  for (unsigned int i = 0; i < m_channelCount; ++i)
  {
    switch (m_channels[i])
    {
      case AE_CH_SL: srcHasSL = true; break;
      case AE_CH_SR: srcHasSR = true; break;
      case AE_CH_BL: srcHasRL = true; break;
      case AE_CH_BR: srcHasRR = true; break;
      case AE_CH_BC: srcHasBC = true; break;
      default:
        break;
    }

    bool found = false;
    for (unsigned int c = 0; c < rhs.m_channelCount; ++c)
      if (m_channels[i] == rhs.m_channels[c])
      {
        found = true;
        break;
      }

    if (found)
      newInfo += m_channels[i];
  }

  /* we need to ensure we end up with rear or side channels for downmix to work */
  if (srcHasSL && !dstHasSL && dstHasRL && !newInfo.HasChannel(AE_CH_BL))
    newInfo += AE_CH_BL;
  if (srcHasSR && !dstHasSR && dstHasRR && !newInfo.HasChannel(AE_CH_BR))
    newInfo += AE_CH_BR;
  if (srcHasRL && !dstHasRL && dstHasSL && !newInfo.HasChannel(AE_CH_SL))
    newInfo += AE_CH_SL;
  if (srcHasRR && !dstHasRR && dstHasSR && !newInfo.HasChannel(AE_CH_SR))
    newInfo += AE_CH_SR;

  // mix back center if not available in destination layout
  // prefer mixing into backs if available
  if (srcHasBC && !dstHasBC)
  {
    if (dstHasRL && !newInfo.HasChannel(AE_CH_BL))
      newInfo += AE_CH_BL;
    else if (dstHasSL && !newInfo.HasChannel(AE_CH_SL))
      newInfo += AE_CH_SL;

    if (dstHasRR && !newInfo.HasChannel(AE_CH_BR))
      newInfo += AE_CH_BR;
    else if (dstHasSR && !newInfo.HasChannel(AE_CH_SR))
      newInfo += AE_CH_SR;
  }

  *this = newInfo;
}

void CAEChannelInfo::AddMissingChannels(const CAEChannelInfo& rhs)
{
  for (unsigned int i = 0; i < rhs.Count(); i++)
    if (!HasChannel(rhs[i]))
      *this += rhs[i];
}

int CAEChannelInfo::BestMatch(const std::vector<CAEChannelInfo>& dsts, int* score) const
{
  CAEChannelInfo availableDstChannels;
  for (unsigned int i = 0; i < dsts.size(); i++)
    availableDstChannels.AddMissingChannels(dsts[i]);

  /* if we have channels not existing in any destination layout but that
   * are remappable (e.g. RC => RL+RR), do those remaps */
  CAEChannelInfo src(*this);
  src.ResolveChannels(availableDstChannels);

  bool remapped = (src != *this);
  /* good enough approximation (does not account for added channels) */
  int dropped = std::max((int)src.Count() - (int)Count(), 0);

  int bestScore = std::numeric_limits<int>::min();
  int bestMatch = -1;

  for (unsigned int i = 0; i < dsts.size(); i++)
  {
    const CAEChannelInfo& dst = dsts[i];
    int okChannels = 0;

    for (unsigned int j = 0; j < src.Count(); j++)
      okChannels += dst.HasChannel(src[j]);

    int missingChannels = src.Count() - okChannels;
    int extraChannels = dst.Count() - okChannels;

    int curScore = 0 - (missingChannels + dropped) * 1000 - extraChannels * 10 - (remapped ? 1 : 0);

    if (curScore > bestScore)
    {
      bestScore = curScore;
      bestMatch = i;
      if (curScore == 0)
        break;
    }
  }

  if (score)
    *score = bestScore;

  return bestMatch;
}

// ---------------------------------------------------------------- CAEStreamInfo

// 上游 Utils/AEStreamInfo.cpp:47-91（逐行）。#142：直通需要「一个编码帧占多久」做同步。
double CAEStreamInfo::GetDuration() const
{
  double duration = 0;
  switch (m_type)
  {
    case STREAM_TYPE_AC3:
      duration = 1536.0 / m_sampleRate;
      break;
    case STREAM_TYPE_EAC3:
      duration = 6144.0 / m_sampleRate / 4;
      break;
    case STREAM_TYPE_TRUEHD:
    {
      int rate;
      if (m_sampleRate == 48000 || m_sampleRate == 96000 || m_sampleRate == 192000)
        rate = 192000;
      else
        rate = 176400;
      duration = 3840.0 / rate;
      break;
    }
    case STREAM_TYPE_DTS_512:
    case STREAM_TYPE_DTSHD_CORE:
    case STREAM_TYPE_DTSHD:
    case STREAM_TYPE_DTSHD_MA:
      duration = 512.0 / m_sampleRate;
      break;
    case STREAM_TYPE_DTS_1024:
      duration = 1024.0 / m_sampleRate;
      break;
    case STREAM_TYPE_DTS_2048:
      duration = 2048.0 / m_sampleRate;
      break;
    default:
      CLog::Log(LOGERROR, "CAEStreamInfo::GetDuration - invalid stream type");
      break;
  }
  return duration * 1000;
}

// 上游 Utils/AEStreamInfo.cpp:93-103
bool CAEStreamInfo::operator==(const CAEStreamInfo& info) const
{
  if (m_type != info.m_type)
    return false;
  if (m_dataIsLE != info.m_dataIsLE)
    return false;
  if (m_repeat != info.m_repeat)
    return false;
  return true;
}

// ---------------------------------------------------------------- AEAudioFormat

bool AEAudioFormat::operator==(const AEAudioFormat& fmt) const
{
  return m_dataFormat == fmt.m_dataFormat && m_sampleRate == fmt.m_sampleRate &&
         m_channelLayout == fmt.m_channelLayout && m_frames == fmt.m_frames &&
         m_frameSize == fmt.m_frameSize && m_streamInfo == fmt.m_streamInfo;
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
