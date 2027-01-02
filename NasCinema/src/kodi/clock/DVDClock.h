// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDClock.h（GPL-2.0-or-later）。
#pragma once

// 主时钟。对应 Kodi DVDClock.h:18-85，归类 a（原样复制：纯数学，无平台依赖）。
//
// 契约（kodi/contracts/Clock.h）里的 IClock 就是它；类名保留 CDVDClock，
// 移植代码里的 `m_clock.GetClock()` / `m_clock.Discontinuity(...)` 一行都不用改。
//
// 语义：它不是音频时钟。playing = 起点 + (系统 tick 差 × 速度) + 不连续点 + vsync 微调。
// 音频侧通过 IAEClockCallback 读它并向它靠拢，视频侧用 pts − GetClock() 决定等待/丢帧。

#include "kodi/contracts/Clock.h"
#include "kodi/clock/VideoReferenceClock.h"
#include "kodi/platform/CriticalSection.h"

#include <cstdint>
#include <memory>

class CDVDClock : public IClock
{
public:
  CDVDClock();
  ~CDVDClock() override;

  double GetClock(bool interpolated = true) override;
  double GetClock(double& absolute, bool interpolated = true) override;

  double ErrorAdjust(double error, const char* log) override;
  void Discontinuity(double clock, double absolute) override;
  void Discontinuity(double clock = 0LL) override { Discontinuity(clock, GetAbsoluteClock()); }

  void Reset() override { m_bReset = true; }
  void SetSpeed(int iSpeed) override;
  void SetSpeedAdjust(double adjust) override;
  double GetSpeedAdjust() const override;

  // 相对正常系统时间的当前倍速（音频引擎判断「要不要大改」的输入）
  double GetClockSpeed() const override;

  // 告诉时钟视频帧率是多少，让参考时钟按刷新率整数倍微调速度（:231-262）
  int UpdateFramerate(double fps, double* interval = nullptr) override;

  void SetMaxSpeedAdjust(double speed) override;

  double GetAbsoluteClock(bool interpolated = true) override;
  double GetFrequency() override { return static_cast<double>(m_systemFrequency); }

  bool GetClockInfo(int& missedVblanks, double& clockSpeed, double& refreshRate) override;
  void SetVsyncAdjust(double adjustment) override;
  double GetVsyncAdjust() override;

  void Pause(bool pause) override;
  bool IsPaused() const override;
  void Advance(double time) override;

  // 偏离 Kodi（新增）：UWP 没有 vblank 线程，显示刷新率与「显示时钟是否在跑」
  // 由窗口系统/设置注入（见 clock/VideoReferenceClock.h）。Kodi 由 vblank 线程自己测。
  void SetRefreshRate(double refreshRate, bool useDisplayAsClock);

protected:
  double SystemToAbsolute(int64_t system) const;
  int64_t AbsoluteToSystem(double absolute) const;
  double SystemToPlaying(int64_t system);

  // 22.0：mutable（GetSpeedAdjust/GetClockSpeed/IsPaused 均为 const，要在 const 里加锁）
  mutable CCriticalSection m_critSection;
  int64_t m_systemUsed;
  int64_t m_startClock;
  int64_t m_pauseClock;
  double m_iDisc;
  bool m_bReset;
  bool m_paused;
  int m_speedAfterPause;
  std::unique_ptr<CVideoReferenceClock> m_videoRefClock;

  int64_t m_systemFrequency;
  int64_t m_systemOffset;
  CCriticalSection m_systemsection;

  int64_t m_systemAdjust;
  int64_t m_lastSystemTime;
  double m_speedAdjust;
  double m_vSyncAdjust;
  double m_frameTime;

  double m_maxspeedadjust;
  CCriticalSection m_speedsection;
};
