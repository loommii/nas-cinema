// SPDX-License-Identifier: AGPL-3.0-or-later
// 框架级长按手势识别器（issue #68）：A/Enter 的短按/长按互斥，统一账号页与播放页字幕删除。
//
// 语义（对齐 Android `View.OnLongClickListener` / `GestureDetector`，并覆盖本项目的输入事实）：
//   · 按下沿（KeyDown）开始计时，并锁定目标（Target()，按住期间焦点变化不改写）；
//   · 由帧 dt 推进：到阈值（默认 800ms）立即触发长按，不等 KeyUp；
//   · 长按已触发后本次手势的 KeyUp 只复位、不再产生短按（Tap），短按/长按严格互斥；
//   · 按住期间的重复 DOWN（系统 repeating、或 InputSource 过期重放）一律吞掉，不重启计时；
//   · InputSource 在非重复键 KeyUp 丢失 1500ms 后补发合成 KeyUp（InputEvent::synthetic）：
//     只复位状态机、绝不产生 Tap —— 真实抬手已丢失，无法判断是短按，宁可不动作（fail-closed）；
//   · 屏离开时调 Reset()。
//
// 与宿主的契约（见 UiHostImpl::Dispatch）：A/Enter 先给屏 OnInput，未消费的 KeyDown 会在
// 当帧 ActivateFocus。所以想用长按的屏必须在 KeyDown 返回 true（消费），并在 Action::Tap 时
// 自己完成短按动作（调用自己的 Activate 或 Focus().Activate()）。
#pragma once

#include "ui/contracts/IInputSource.h"

#include <string>
#include <utility>

namespace ui
{

class LongPressGesture
{
public:
  static constexpr double kDefaultHoldSeconds = 0.8;

  enum class Action
  {
    None = 0,      // 不归本手势：调用方不消费，走宿主默认分发
    Swallowed = 1, // 已接管：调用方必须消费该事件（按下沿/按住中重复 DOWN/复位用的 KeyUp）
    Tap = 2,       // KeyUp 且未触发长按：调用方执行短按（目标仍在 Target() 里）
  };

  explicit LongPressGesture(double holdSeconds = kDefaultHoldSeconds)
      : m_holdSeconds(holdSeconds)
  {
  }

  // 喂一个按键事件（调用方只喂手势关心的键，如 A/Enter）：
  //   KeyDown 且当前空闲：canStart 为真则开始计时并锁定 target，返回 Swallowed；否则 None。
  //   按住期间（Active）：重复 DOWN 一律 Swallowed（不重启计时）；与按下键匹配的 KeyUp
  //     复位状态机，若已长按过或该 KeyUp 是 InputSource 补发的合成事件则返回 Swallowed
  //     （不短按），否则返回 Tap（Target() 仍保留本次锁定目标）；其它键的 KeyUp 返回 None。
  //   其余（空闲时的 KeyUp/Repeat）：None。
  Action OnInput(InputEvent const& ev, bool canStart, std::string target = {})
  {
    if (m_active)
    {
      if (ev.kind == InputKind::KeyUp)
      {
        if (ev.key != m_key) return Action::None;
        const bool noTap = m_longFired || ev.synthetic;
        m_active = false;
        m_longFired = false;
        m_held = 0.0;
        m_key = Key::None;
        return noTap ? Action::Swallowed : Action::Tap;
      }
      if (ev.kind == InputKind::KeyDown || ev.kind == InputKind::Repeat)
        return Action::Swallowed;
      return Action::None;
    }

    if (ev.kind != InputKind::KeyDown || !canStart) return Action::None;
    m_active = true;
    m_longFired = false;
    m_held = 0.0;
    m_key = ev.key;
    m_target = std::move(target);
    return Action::Swallowed;
  }

  // 帧推进：本次恰好到达阈值返回 true（长按动作在此执行，只触发一次）。
  bool Frame(double dtSeconds)
  {
    if (!m_active || m_longFired) return false;
    if (dtSeconds > 0.0) m_held += dtSeconds;
    if (m_held < m_holdSeconds) return false;
    m_longFired = true;
    return true;
  }

  void Reset()
  {
    m_active = false;
    m_longFired = false;
    m_held = 0.0;
    m_key = Key::None;
    m_target.clear();
  }

  bool Active() const { return m_active; }
  bool LongFired() const { return m_longFired; }
  Key PressedKey() const { return m_key; }
  double HeldSeconds() const { return m_held; }
  double HoldSeconds() const { return m_holdSeconds; }
  // 按下时锁定的目标；Tap 之后仍保留（供调用方读），下次按下或 Reset 时改写。
  std::string const& Target() const { return m_target; }

private:
  double m_holdSeconds = kDefaultHoldSeconds;
  double m_held = 0.0;
  bool m_active = false;
  bool m_longFired = false;
  Key m_key = Key::None;
  std::string m_target;
};

} // namespace ui
