// SPDX-License-Identifier: AGPL-3.0-or-later
// 左右键快进/快退的累计与步长（官方 `TrimPlayerView.x(int keyCode, boolean up)`）。
//
// 独立成文件：这是交互规格（官方 APK 的行为），不是 HUD 绘制的一部分。
// 规则（smali 常量：0x2710/0x9c40/0xea60/0x13880/0x1d4c0，判定阈 0xbb8/0xfa0/0x1388/0x1770）：
//   · 首次按下：目标 = 播放位置 ±10 s（`setForwardAndRetreat` 的 `newPosition = 当前 + time`）；
//   · 按住期间的每个重复事件：目标在上一次累计值上再加当前档位 ——
//     按住越久档位越大：≤3 s 10 s、>3 s 40 s、>4 s 60 s、>5 s 80 s、>6 s 120 s；
//   · 松键才真正 seek：按住期间只改目标值与气泡，`updateProgress()` 在松键时才提交。
//     连续 seek 会反复 flush 解码器、画面卡死（Kodi 的 `SeekHandler` 也是先累计、
//     延迟窗口到期后只提交一次）。
//
// 与官方的一处刻意差异：官方按「距按下时刻」的时长取档（`W` 字段在松键时清零），
// 我们的宿主对方向键补发 `Repeat` 的间隔固定 100 ms，按同一套「距按下时长」取档，
// 观感与官方一致，且不依赖平台重复频率。
#pragma once

#include <algorithm>
#include <cstdint>

namespace ui::screens
{

class SeekAccumulator
{
public:
  // 官方 `x()` 的档位表：基准 10 s，按住超过 3/4/5/6 s 依次升到 40/60/80/120 s。
  static int StepSecondsForHeld(double heldSeconds)
  {
    if (heldSeconds > 6.0) return 120;
    if (heldSeconds > 5.0) return 80;
    if (heldSeconds > 4.0) return 60;
    if (heldSeconds > 3.0) return 40;
    return 10;
  }

  bool Active() const { return m_active; }
  int Direction() const { return m_direction; }
  int64_t TargetMs() const { return m_targetMs; }

  // 首次按下：以「按下那一刻的播放位置」为基准，立即 +10 s（官方 newPosition = 当前 + time）。
  void Begin(int direction, int64_t basePositionMs, int64_t durationMs)
  {
    m_active = true;
    m_direction = direction >= 0 ? 1 : -1;
    m_heldSeconds = 0.0;
    m_targetMs = basePositionMs;
    AddStep(durationMs);
  }

  // 每个重复事件：在累计值上追加一次当前档位（官方逐事件累加；档位由 Tick 推进的
  // 按住时长决定）。按住期间不 seek，所以宿主补发多少条都不会 flush 解码器。
  void Repeat(int64_t durationMs)
  {
    if (!m_active) return;
    AddStep(durationMs);
  }

  // 帧驱动：只推进按住时长（档位随之上调），不累加目标——累加只发生在按键事件上。
  void Tick(double dtSeconds)
  {
    if (!m_active) return;
    m_heldSeconds += dtSeconds;
  }

  int StepSeconds() const { return StepSecondsForHeld(m_heldSeconds); }

  // 松键：返回要 seek 到的位置并复位。未处于累计态返回 false（调用方不要 seek）。
  bool Release(int64_t& outTargetMs)
  {
    if (!m_active) return false;
    outTargetMs = m_targetMs;
    m_active = false;
    m_heldSeconds = 0.0;
    return true;
  }

  // 兜底：手柄断连/窗口失焦时 KeyUp 可能丢失（InputSource 对方向键只清 held、不补发 KeyUp）。
  // 按住超过这个时长且没有新事件，就当松键处理 —— 否则 UI 永远停在「已累计但没 seek」。
  static constexpr double kStuckSeconds = 8.0;
  bool Stuck() const { return m_active && m_heldSeconds >= kStuckSeconds; }

private:
  void AddStep(int64_t durationMs)
  {
    int64_t target = m_targetMs + static_cast<int64_t>(m_direction) * StepSeconds() * 1000;
    target = std::max<int64_t>(0, target);
    if (durationMs > 0) target = std::min(target, durationMs);
    m_targetMs = target;
  }

  bool m_active = false;
  int m_direction = 1;
  int64_t m_targetMs = 0;
  double m_heldSeconds = 0.0;
};

} // namespace ui::screens
