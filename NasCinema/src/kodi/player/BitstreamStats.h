// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega utils/BitstreamStats.{h,cpp}（GPL-2.0-or-later）。
#pragma once

// 码率估算。CVideoPlayerVideo 的 GetVideoBitrate() 用它（Kodi 用它填 "Mb/s" 那段播放信息）。
// 归在 player/ 而不是 platform/：platform 层只放播放控制真正依赖的原语，这个是纯统计。

#include "kodi/clock/HostClock.h"

#include <cstdint>

class BitstreamStats final
{
public:
  // 为了不每次采样都取时钟：累计到 m_nEstimatedBitrate 位才重算一次码率。
  explicit BitstreamStats(unsigned int nEstimatedBitrate = (10240 * 8) /*10Kbit*/)
    : m_dBitrate(0.0), m_dMaxBitrate(0.0), m_dMinBitrate(0.0), m_nBitCount(0),
      m_nEstimatedBitrate(nEstimatedBitrate), m_tmStart(0)
  {
  }

  void AddSampleBytes(unsigned int nBytes) { AddSampleBits(nBytes * 8); }

  void AddSampleBits(unsigned int nBits)
  {
    m_nBitCount += nBits;
    if (m_nBitCount >= m_nEstimatedBitrate)
      CalculateBitrate();
  }

  inline double GetBitrate() const { return m_dBitrate; }
  inline double GetMaxBitrate() const { return m_dMaxBitrate; }
  inline double GetMinBitrate() const { return m_dMinBitrate; }

  void Start()
  {
    m_dBitrate = 0.0;
    m_dMaxBitrate = 0.0;
    m_dMinBitrate = 0.0;
    m_nBitCount = 0;
    m_tmStart = CurrentHostCounter();
  }

  void CalculateBitrate()
  {
    if (m_tmStart == 0)
    {
      m_tmStart = CurrentHostCounter();
      return;
    }

    const int64_t tmNow = CurrentHostCounter();
    const double freq = static_cast<double>(CurrentHostFrequency());
    const double elapsed = static_cast<double>(tmNow - m_tmStart) / freq;

    // 与 Kodi BitstreamStats.cpp:44-64 一致：每 2 秒才更新一次码率。
    // 原来是「攒够 10 Kbit 就重算」，demux 突发时两次调用只隔几十微秒 → 分母趋 0，
    // 码率被算成几百 Mbit/s（日志里的 220284 Kb/s 就是这么来的）。
    if (elapsed >= 2.0)
    {
      m_dBitrate = static_cast<double>(m_nBitCount) / elapsed;
      if (m_dBitrate > m_dMaxBitrate)
        m_dMaxBitrate = m_dBitrate;
      if (m_dBitrate < m_dMinBitrate || m_dMinBitrate == 0.0)
        m_dMinBitrate = m_dBitrate;

      m_nBitCount = 0;
      m_tmStart = tmNow;
    }
  }

private:
  double m_dBitrate;
  double m_dMaxBitrate;
  double m_dMinBitrate;
  unsigned int m_nBitCount;
  unsigned int m_nEstimatedBitrate; // 累计到这么多位就重算一次
  int64_t m_tmStart;
};
