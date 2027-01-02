// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。仅声明，无实现。
#pragma once

// 主时钟。对应 Kodi cores/VideoPlayer/DVDClock.h:18-85、
// VideoReferenceClock.h:19-49。
//
// 【语义不许改】CDVDClock 是「由系统 tick 插值的软件时钟」，不是音频时钟：
//   playing = m_startClock + (当前 tick − m_startClock) × 播放速度，再叠加 m_iDisc / m_vSyncAdjust。
// 音频侧通过 IAEClockCallback 读它并向它靠拢（ActiveAE.cpp:3346-3372、:1974-1982），
// 视频侧用 pts − GetClock() 决定等待/丢帧（VideoPlayerVideo.cpp:891-925）。

#include <atomic>
#include <cstdint>

class CCriticalSection;

// 对应 VideoReferenceClock.h:19-49。
// UWP 上只用系统时钟（Kodi 的 vblank 分支不进 UWP 路径），
// 刷新率由 IWindowSystem 提供，用于 UpdateFramerate 的速度匹配。
class IVideoReferenceClock
{
public:
  virtual ~IVideoReferenceClock() = default;

  virtual int64_t GetTime(bool interpolated = true) = 0;
  virtual void SetSpeed(double speed) = 0;
  virtual double GetSpeed() = 0;
  // 返回显示刷新率；interval 可为折叠/场周期
  virtual double GetRefreshRate(double* interval = nullptr) = 0;
  virtual bool GetClockInfo(int& missedVblanks, double& clockSpeed, double& refreshRate) = 0;
};

// 对应 DVDClock.h:18-85（方法名与参数一致，便于把 m_clock.xxx 直接对过来）
class IClock
{
public:
  virtual ~IClock() = default;

  virtual double GetClock(bool interpolated = true) = 0;
  virtual double GetClock(double& absolute, bool interpolated = true) = 0;

  // 音画纠偏：返回实际施加的修正量（DVDClock.cpp:171-209）
  virtual double ErrorAdjust(double error, const char* log) = 0;
  virtual void Discontinuity(double clock, double absolute) = 0;
  virtual void Discontinuity(double clock = 0LL) = 0;

  virtual void Reset() = 0;
  virtual void SetSpeed(int iSpeed) = 0;
  virtual void SetSpeedAdjust(double adjust) = 0;
  // 22.0：GetSpeedAdjust/GetClockSpeed 改为 const（Kodi 22.0 DVDClock.h:38,41）
  virtual double GetSpeedAdjust() const = 0;
  virtual double GetClockSpeed() const = 0;

  // 「视频帧率是多少」，用于让参考时钟按整数倍匹配刷新率（DVDClock.cpp:231-262）
  virtual int UpdateFramerate(double fps, double* interval = nullptr) = 0;
  virtual void SetMaxSpeedAdjust(double speed) = 0;

  virtual double GetAbsoluteClock(bool interpolated = true) = 0;
  virtual double GetFrequency() = 0;

  virtual bool GetClockInfo(int& missedVblanks, double& clockSpeed, double& refreshRate) = 0;
  virtual void SetVsyncAdjust(double adjustment) = 0;
  virtual double GetVsyncAdjust() = 0;

  virtual void Pause(bool pause) = 0;
  // 22.0 新增：时钟是否处于暂停（m_pauseClock != 0）。22.0 RenderManager 的
  // PrepareNextRender 用它判断「暂停时不要再加显示延迟/VSync 偏移」（见 RenderManager.cpp）。
  virtual bool IsPaused() const = 0;
  virtual void Advance(double time) = 0;
};
