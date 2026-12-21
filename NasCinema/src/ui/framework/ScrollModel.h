// SPDX-License-Identifier: AGPL-3.0-or-later
// 滚动模型：视口裁剪 + 内容位移（⑤ 的最小落地）。
//
// 立即模式屏用它的方式：
//   ScrollModel s; s.SetExtents(viewportH, contentH);
//   PushScroll(rf, viewportRect, s);   // PushClip + PushTransform
//   ...按内容坐标画卡片...
//   PopScroll(rf);
// 虚拟化由屏决定（只画可见项）；本结构只负责偏移与「把焦点项滚进视口」。
#pragma once

#include "ui/contracts/UiTypes.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollAnim.h"

#include <algorithm>

namespace ui
{

struct ScrollModel
{
  enum class Axis
  {
    Vertical = 0,
    Horizontal,
  };

  Axis axis = Axis::Vertical;
  float offset = 0.0f;  // 当前偏移（渲染用，来自 anim.value）
  float target = 0.0f;  // 目标偏移（来自 anim.target）
  float viewportExtent = 0.0f;
  float contentExtent = 0.0f;

  // 动画复用 `ScrollAnim`（时长公式 + 曲线），别在这里另写一条缓动：
  // 列表竖滚的曲线是 `DecelerateInterpolator(2.0)`，见 ScrollAnim.h 头注释。
  ScrollAnim anim;
  double clock = 0.0;

  float MaxOffset() const { return std::max(0.0f, contentExtent - viewportExtent); }

  void SetExtents(float viewport, float content)
  {
    viewportExtent = std::max(0.0f, viewport);
    contentExtent = std::max(0.0f, content);
    anim.Clamp(contentExtent, viewportExtent);
    Sync();
  }

  // 立即落位（首屏、换数据）；动画用 SetTarget/ScrollBy。
  void SetOffset(float value)
  {
    anim.JumpTo(std::clamp(value, 0.0f, MaxOffset()));
    Sync();
  }

  void SetTarget(float value)
  {
    anim.Aim(std::clamp(value, 0.0f, MaxOffset()), clock, ScrollCurve::Quad);
    Sync();
  }

  void ScrollBy(float delta) { SetTarget(target + delta); }

  // itemStart/itemSize 用内容坐标（0 起）；把项滚进视口。
  // 判定用 target 而不是 offset：动画途中两者不一致，用 offset 会来回抖。
  void EnsureItemVisible(float itemStart, float itemSize)
  {
    if (itemStart < target) SetTarget(itemStart);
    else if (itemStart + itemSize > target + viewportExtent)
      SetTarget(itemStart + itemSize - viewportExtent);
  }

  // 立即完成进行中的滚动动画：自测/截图前用（等价 FocusManager::FinishAnimations）。
  void Finish()
  {
    anim.Finish();
    Sync();
  }

  // 每帧推进。调用方必须在 Frame 里调；不调的话 offset 永远停在旧值，滚动等于没写。
  void Update(double dtSeconds)
  {
    clock += dtSeconds;
    anim.Step(clock);
    Sync();
  }

  void Sync()
  {
    offset = anim.value;
    target = anim.target;
  }
};

// 视口裁剪 + 内容位移（成对调用）。
inline void PushScroll(RenderFrame& rf, Rect const& viewport, ScrollModel const& scroll)
{
  rf.Draw().PushClip(viewport);
  if (scroll.axis == ScrollModel::Axis::Vertical)
    rf.Draw().PushTransform(0.0f, -scroll.offset, 1.0f, Point{0.0f, 0.0f});
  else
    rf.Draw().PushTransform(-scroll.offset, 0.0f, 1.0f, Point{0.0f, 0.0f});
}

inline void PopScroll(RenderFrame& rf)
{
  rf.Draw().PopTransform();
  rf.Draw().PopClip();
}

} // namespace ui
