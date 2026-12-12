// SPDX-License-Identifier: AGPL-3.0-or-later
// 焦点驱动的滚动动画：一条曲线 + 官方时长公式，首页行内横滚与列表页竖滚共用。
//
// 时长照 `RecyclerView.ViewFlinger.computeScrollDuration`（速度为 0 的分支）：
//   seconds = min((|Δ| / 视口尺寸 + 1) × 300 ms, 2000 ms)
// 曲线按控件选，官方两处不同：网格竖滚是 `DecelerateInterpolator(2.0)`（VerticalGridViewLM.d0），
// 首页行内横滚是 Leanback 默认插值器 1−(1−t)^5。两者不能混用，否则同一段位移观感不一致。
#pragma once

#include "ui/framework/Animator.h"

#include <algorithm>
#include <cmath>

namespace ui
{

enum class ScrollCurve
{
  Quad = 0,  // DecelerateInterpolator(2.0) = 1−(1−t)^2：列表页竖滚
  Quart,     // DecelerateInterpolator(4.0) = 1−(1−t)^4：首页竖向
  Quint,     // Leanback 默认插值器 = 1−(1−t)^5：首页行内横滚
};

struct ScrollAnim
{
  float value = 0.0f;
  float from = 0.0f;
  float target = 0.0f;
  double start = -1.0e9;
  double seconds = 0.0;
  ScrollCurve curve = ScrollCurve::Quint;

  void Clamp(float content, float viewport)
  {
    const float maxOffset = std::max(0.0f, content - viewport);
    target = std::clamp(target, 0.0f, maxOffset);
    value = std::clamp(value, 0.0f, maxOffset);
  }

  void Aim(float next, float span, double now, ScrollCurve nextCurve)
  {
    if (std::abs(next - target) < 0.5f) return;
    from = value;
    target = next;
    start = now;
    seconds = std::min((std::abs(next - from) / std::max(1.0f, span) + 1.0) * 0.300, 2.0);
    curve = nextCurve;
  }

  // 直接落位：首屏数据到达、切换筛选条件时用，避免从旧位置滑到新位置产生"假滚动"。
  void JumpTo(float next) { value = target = from = next; seconds = 0.0; }

  void Step(double now)
  {
    if (seconds <= 0.0)
    {
      value = target;
      return;
    }
    const float t = Animator::Clamp01(static_cast<float>((now - start) / seconds));
    float eased = Animator::EaseOutQuint(t);
    if (curve == ScrollCurve::Quad) eased = Animator::EaseOutQuad(t);
    else if (curve == ScrollCurve::Quart) eased = Animator::EaseOutQuart(t);
    value = from + (target - from) * eased;
  }

  bool Running(double now) const { return seconds > 0.0 && (now - start) < seconds; }

  void Reset()
  {
    value = from = target = 0.0f;
    start = -1.0e9;
    seconds = 0.0;
  }
};

} // namespace ui
