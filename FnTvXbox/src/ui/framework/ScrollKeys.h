// SPDX-License-Identifier: AGPL-3.0-or-later
// 方向键 → 页面滚动。
//
// 官方详情页的根是 `TrBoxScrollView`（`android.widget.ScrollView` 的子类，
// `fragment_teleplay.xml:4`）：焦点项不消费方向键时，`ScrollView.dispatchKeyEvent` 会落到
// `executeKeyEvent` 的 arrowScroll，页面自己滚一屏。立即模式没有这层容器，屏得在 `OnInput`
// 里补：不补的话焦点停在最后一个可聚焦项后，页面就再也滚不动（`FocusManager::Move` 找不到
// 候选返回 false，宿主忽略返回值，事件被丢掉）。
#pragma once

#include "ui/contracts/IInputSource.h"
#include "ui/framework/Focus.h"
#include "ui/framework/ScrollModel.h"

namespace ui
{

// 先交给焦点管理器；焦点已在边缘时按视口 1/3 滚一屏（ScrollView.arrowScroll 的量级）。
// KeyDown 与 Repeat 都要接：按住方向键时 InputSource 补的是 `InputKind::Repeat`（100 ms 一条），
// 只认 KeyDown 的话按住不放只会挪焦点、到边缘就停住。
// 返回 true 表示这个按键已被消费，宿主不要再处理。
inline bool ScrollOnDirection(ScrollModel& scroll, FocusManager& focus, InputEvent const& ev)
{
  if (ev.kind != InputKind::KeyDown && ev.kind != InputKind::Repeat) return false;
  if (ev.key != Key::Up && ev.key != Key::Down) return false;
  if (focus.Move(ev.key)) return true;
  if (scroll.MaxOffset() <= 0.5f) return false;
  const float step = scroll.viewportExtent / 3.0f;
  scroll.ScrollBy(ev.key == Key::Down ? step : -step);
  return true;
}

} // namespace ui
