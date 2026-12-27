// SPDX-License-Identifier: AGPL-3.0-or-later
// 有界线性横排相机（季页剧集横排 / 演职人员横排共用）。
//
// 与账号页的循环轨道（AccountScreen）不同：序号永远落在 [0, count)，滚到头即停，不循环。
// 焦点卡按官方 `ListViewLM.L0` 摆到视口中心，首尾不足一屏时 clamp 回 [0, maxOffset]。
// 交互沿用账号轨的取舍：焦点切换走 ScrollAnim 平滑滚动；按住连发或上一段动画未结束时
// 直接 JumpTo —— 否则 30 张卡连按时反复重开动画，聚焦卡会滞留在裁剪区外。
#pragma once

#include "ui/framework/ScrollAnim.h"

#include <algorithm>

namespace ui::screens
{

struct LinearRowScroll
{
  ScrollAnim scroll;
  int count = 0;
  float cardW = 0.0f;
  float pitch = 0.0f;  // 卡宽 + 间距
  float padLeft = 0.0f;
  float padRight = 0.0f;
  float viewport = 0.0f;

  float Gap() const { return std::max(0.0f, pitch - cardW); }

  float ContentWidth() const
  {
    if (count <= 0) return 0.0f;
    return padLeft + static_cast<float>(count) * cardW +
           static_cast<float>(count - 1) * Gap() + padRight;
  }

  float MaxOffset() const { return std::max(0.0f, ContentWidth() - viewport); }

  // 聚焦第 index 项的目标偏移：卡片中心对齐视口中心（官方 ListViewLM.L0），首尾 clamp。
  float TargetFor(int index) const
  {
    if (count <= 0) return 0.0f;
    index = std::clamp(index, 0, count - 1);
    const float center = padLeft + static_cast<float>(index) * pitch + cardW * 0.5f;
    return std::clamp(center - viewport * 0.5f, 0.0f, MaxOffset());
  }

  void Configure(int itemCount, float cardWidth, float gap, float leftPad, float rightPad,
                 float viewportWidth)
  {
    count = itemCount;
    cardW = cardWidth;
    pitch = cardWidth + gap;
    padLeft = leftPad;
    padRight = rightPad;
    viewport = viewportWidth;
    scroll.Clamp(ContentWidth(), viewport);
  }

  void Reset()
  {
    scroll.Reset();
  }

  void JumpToOffset(float offset) { scroll.JumpTo(std::clamp(offset, 0.0f, MaxOffset())); }

  void Follow(int index, double now, bool immediate)
  {
    if (count <= 0) return;
    const float target = TargetFor(index);
    if (immediate || scroll.Running(now))
      scroll.JumpTo(target);
    else
      scroll.Aim(target, now, ScrollCurve::Quint);
  }

  void Step(double now) { scroll.Step(now); }

  float X(int index) const { return padLeft + static_cast<float>(index) * pitch - scroll.value; }
};

} // namespace ui::screens
