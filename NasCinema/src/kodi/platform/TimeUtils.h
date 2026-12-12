// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 对应 Kodi xbmc/threads/SystemClock.h:33-91（EndTime）+ xbmc/utils/TimeUtils.h（CurrentHostCounter），
// 归类 b。
//
// 类定义在契约里（kodi/contracts/Platform.h 的 XbmcThreads::EndTime），这里给定义。
// 实现固定用 steady_clock：播放层所有调用点都用默认模板参数（TimeType 形参保留只为对齐 Kodi）。
//
// 语义与 Kodi 一致（SystemClock.h:40-80）：
//   · EndTime()        —— 等待 0，构造出来即到期（IsTimePast() == true）
//   · EndTime(d)       —— 等价 Set(d)
//   · Set(d)           —— 以当前时刻重新计时
//   · SetExpired()     —— 立刻到期
// 未实现（Kodi 有、本层目前没人用）：SetInfinite()/GetInitialTimeoutValue()/GetStartTime()/Max()。

#include "kodi/contracts/Platform.h"

#include <chrono>
#include <thread>

namespace KODI
{
namespace TIME
{
template<typename Rep, typename Period>
void Sleep(std::chrono::duration<Rep, Period> duration)
{
  std::this_thread::sleep_for(duration);
}
} // namespace TIME
} // namespace KODI

namespace XbmcThreads
{
template<typename TimeType>
EndTime<TimeType>::EndTime(std::chrono::milliseconds duration)
  : m_expiry(std::chrono::steady_clock::now() + duration)
{
}

template<typename TimeType>
bool EndTime<TimeType>::IsTimePast() const
{
  return std::chrono::steady_clock::now() >= m_expiry;
}

template<typename TimeType>
std::chrono::milliseconds EndTime<TimeType>::GetTimeLeft() const
{
  const auto now = std::chrono::steady_clock::now();
  if (now >= m_expiry)
    return std::chrono::milliseconds(0);
  return std::chrono::duration_cast<std::chrono::milliseconds>(m_expiry - now);
}

template<typename TimeType>
void EndTime<TimeType>::Set(std::chrono::milliseconds duration)
{
  m_expiry = std::chrono::steady_clock::now() + duration;
}

template<typename TimeType>
void EndTime<TimeType>::SetExpired()
{
  m_expiry = std::chrono::steady_clock::time_point{};
}
} // namespace XbmcThreads
