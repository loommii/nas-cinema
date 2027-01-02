// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/VideoReferenceClock.cpp（GPL-2.0-or-later）。

#include "kodi/clock/VideoReferenceClock.h"

#include "kodi/clock/HostClock.h"
#include "kodi/platform/KodiLog.h"

#include <cmath>
#include <mutex>

CVideoReferenceClock::CVideoReferenceClock(bool alwaysRun /* = false */) : m_alwaysRun(alwaysRun)
{
  m_systemFrequency = CurrentHostFrequency();
  m_lastCounter = CurrentHostCounter();
  m_currTime = m_lastCounter;
}

int64_t CVideoReferenceClock::GetTime(bool interpolated)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  const int64_t now = CurrentHostCounter();

  if (!m_useDisplayAsClock)
  {
    // 未启用显示时钟：等价于 Kodi 的「没有 vblank，直接回系统 tick」分支（:200-203）。
    m_lastCounter = now;
    m_currTime = now;
    m_currTimeFract = 0.0;
    return now;
  }

  // 用 m_ClockSpeed 缩放流逝的 tick。Kodi 的 vblank 路径按 vblank 周期累加（:142-153），
  // 这里按系统 tick 累加，同样累积小数部分，否则每帧截断会让时钟长期偏慢。
  const double delta = static_cast<double>(now - m_lastCounter) * m_clockSpeed;
  m_lastCounter = now;

  const double integer = std::floor(delta);
  m_currTime += static_cast<int64_t>(integer);
  m_currTimeFract += delta - integer;

  const double carry = std::floor(m_currTimeFract);
  m_currTime += static_cast<int64_t>(carry);
  m_currTimeFract -= carry;

  // 系统时钟没有「量化到 vblank」这回事，插值与非插值同一个值。
  (void)interpolated;
  return m_currTime;
}

void CVideoReferenceClock::SetSpeed(double speed)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  // 与 Kodi 一致：只有显示时钟在跑时才接受变速（:206-218）。
  if (!m_useDisplayAsClock)
    return;

  if (speed != m_clockSpeed)
  {
    m_clockSpeed = speed;
    CLog::LogF(LOGDEBUG, "CVideoReferenceClock: Clock speed {:.2f} %", m_clockSpeed * 100.0);
  }
}

double CVideoReferenceClock::GetSpeed()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  // Kodi 在无 vblank 时回 1.0（:220-229）；CDVDClock::GetClockSpeed 依赖这个语义。
  if (m_useDisplayAsClock)
    return m_clockSpeed;
  return 1.0;
}

double CVideoReferenceClock::GetRefreshRate(double* interval)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  if (m_useDisplayAsClock && m_refreshRate > 0.0)
  {
    if (interval)
      *interval = m_clockSpeed / m_refreshRate;

    return m_refreshRate;
  }
  return -1.0;
}

bool CVideoReferenceClock::GetClockInfo(int& missedVblanks, double& clockSpeed, double& refreshRate)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  if (m_useDisplayAsClock && m_refreshRate > 0.0)
  {
    // 没有 vblank 计数，"missed" 恒 0（Kodi 用它做调试信息显示，:266-277）。
    missedVblanks = 0;
    clockSpeed = m_clockSpeed;
    refreshRate = m_refreshRate;
    return true;
  }
  return false;
}

void CVideoReferenceClock::SetRefreshRate(double refreshRate, bool useDisplayAsClock)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  m_refreshRate = refreshRate;
  m_useDisplayAsClock = useDisplayAsClock && refreshRate > 0.0;

  if (!m_useDisplayAsClock)
    m_clockSpeed = 1.0;
  else
    m_lastCounter = CurrentHostCounter();
}
