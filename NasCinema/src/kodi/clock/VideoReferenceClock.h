// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/VideoReferenceClock.{h,cpp}（GPL-2.0-or-later）。
#pragma once

// 参考时钟的时基。对应 Kodi VideoReferenceClock.h:19-58，归类 b（复制 + 补丁）。
//
// 补丁：删掉 vblank 分支。Kodi 在 Windows 上开一个
// CVideoSync 线程数 vblank 来推时钟；UWP 没有可用的 vblank 事件源（CoreWindow 不带
// Present 回调计数），所以这里只走系统时钟（CurrentHostCounter）。
// 代价与收益：
//   · 刷新率不再由 vblank 测得，改由 IWindowSystem 的显示模式接口注入（SetRefreshRate）；
//   · 「速度」语义保留（m_ClockSpeed 缩放系统 tick），CDVDClock::UpdateFramerate 仍能把
//     参考时钟对齐到刷新率的整数倍（DVDClock.cpp:231-262）—— 24p/30p 在 60Hz 上
//     判定要不要微调的那条链；
//   · 与 Kodi 一致：只有「显示时钟在跑」时才允许变速，判据从「vblank 线程在跑」
//     换成设置项 videoplayer.usedisplayasclock（Kodi 默认 false）。
//
// 时钟的语义：它是由系统时钟插值的参考时钟，不是音频时钟。

#include "kodi/contracts/Clock.h"
#include "kodi/platform/CriticalSection.h"

#include <atomic>
#include <cstdint>

class CVideoReferenceClock : public IVideoReferenceClock
{
public:
  // 22.0：构造增 bool alwaysRun（Kodi 用于 RetroPlayer 的 pacing，要求即使未同步到显示
  // 也按 vblank 推时钟）。本工程已删 vblank 线程（见头注释），系统时钟恒在跑，
  // 该参数只为接口对齐而保留，不改变行为。
  explicit CVideoReferenceClock(bool alwaysRun = false);
  ~CVideoReferenceClock() override = default;

  // 系统 tick 轴上的「现在」。速度 1.0 时与原值等价；变速时按 m_ClockSpeed 缩放并
  // 用小数累积避免每帧截断漂移。
  int64_t GetTime(bool interpolated = true) override;

  void SetSpeed(double speed) override;
  double GetSpeed() override;

  // 返回显示刷新率；未启用显示时钟时返回 -1（Kodi 在无 vblank 时同样返回 -1）。
  double GetRefreshRate(double* interval = nullptr) override;
  // 没有 vblank 统计，与 Kodi 无 vblank 时的返回值一致。
  bool GetClockInfo(int& missedVblanks, double& clockSpeed, double& refreshRate) override;

  // 偏离 Kodi（新增）：刷新率与「显示时钟在跑」由外部注入 —— 刷新率来自
  // IWindowSystem::GetGfxContext().GetFPS()/显示模式，开关来自
  // videoplayer.usedisplayasclock。Kodi 里这两件事由 vblank 线程与 CSettings 提供。
  void SetRefreshRate(double refreshRate, bool useDisplayAsClock);

private:
  int64_t m_systemFrequency{0};
  int64_t m_currTime{0};     // 变速累计后的时钟值（系统 tick 单位）
  int64_t m_lastCounter{0};  // 上次取的原始系统 tick
  double m_currTimeFract{0.0};
  double m_clockSpeed{1.0};
  double m_refreshRate{0.0};
  bool m_useDisplayAsClock{false};
  const bool m_alwaysRun{false}; // 22.0；无 vblank 线程，仅接口对齐（见构造函数注释）

  mutable CCriticalSection m_critSection;
};
