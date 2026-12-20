// SPDX-License-Identifier: AGPL-3.0-or-later
// IInputSource 实现：App 的 CoreWindow 回调 Push，UI 线程 Poll；宿主负责生成按住重复。
//
// 重复生成放在这里的原因：契约（IInputSource.h）写明「重复键由宿主产生（500 ms 后每 100 ms）」，
// 而 CoreWindow 的 KeyDown 在 PC 上会被系统重复推送、在主机手柄上又不会 —— 统一在这里
// 「第一次 KeyDown 记下按住状态 + 定时补 Repeat」，两种平台行为才一致。
#pragma once

#include "ui/contracts/IInputSource.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace ui
{

class InputSource final : public IInputSource
{
public:
  static constexpr uint32_t kRepeatDelayMs = 500;
  static constexpr uint32_t kRepeatIntervalMs = 100;
  // 非重复键（A/B/Enter…）若 KeyUp 丢失：1.5 s 后在 Poll 里向队列补发一条该键的
  // 合成 KeyUp（InputEvent::synthetic），让消费者屏的按下状态机确定性复位（issue #68）。
  // 可重复键（方向/Tab/Backspace）的按住状态不自动过期，由 KeyUp/Flush 清。
  static constexpr uint32_t kLostKeyUpAfterMs = 1500;
  static constexpr size_t kCapacity = 256;

  // 默认为生产值；自检可传更短的超时，避免真 sleep 1.5 s。
  explicit InputSource(uint32_t repeatDelayMs = kRepeatDelayMs,
                       uint32_t repeatIntervalMs = kRepeatIntervalMs,
                       uint32_t lostKeyUpMs = kLostKeyUpAfterMs);

  void Push(InputEvent const& ev) override;
  bool Poll(InputEvent& out) override;
  void Flush() override;

  size_t Pending() const;
  uint64_t Dropped() const;

private:
  struct HeldKey
  {
    std::chrono::steady_clock::time_point nextRepeat;
    // 非重复键（A/B/Enter…）若 KeyUp 丢失，到点后在 Poll 里补发合成 KeyUp 并解除。
    std::chrono::steady_clock::time_point expireAt;
    bool repeatable = false;
  };

  static bool IsRepeatable(Key key);

  uint32_t m_repeatDelayMs = kRepeatDelayMs;
  uint32_t m_repeatIntervalMs = kRepeatIntervalMs;
  uint32_t m_lostKeyUpMs = kLostKeyUpAfterMs;
  mutable std::mutex m_mutex;
  std::deque<InputEvent> m_queue;
  std::unordered_map<int, HeldKey> m_held;
  size_t m_dropped = 0;
};

std::unique_ptr<IInputSource> CreateInputSource();

} // namespace ui
