// SPDX-License-Identifier: AGPL-3.0-or-later
// 帧驱动动画：统一吃 dtSeconds，禁止在 UI 线程 sleep（禁止清单）。
//
// 用途：转场、焦点缩放、HUD 淡出等。Step 返回 true 表示结束；结束时自动移除。
// 约定：Step 内不要做 I/O、不要等锁；只改 UI 状态。
#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace ui
{

class Animator
{
public:
  using Step = std::function<bool(double dtSeconds)>;

  uint64_t Add(Step step);
  void Remove(uint64_t id);
  void Update(double dtSeconds);
  void Clear();
  bool Empty() const { return m_items.empty(); }
  size_t Count() const { return m_items.size(); }

  static float EaseOutCubic(float t);
  static float EaseInOutQuad(float t);
  // AOSP `DecelerateInterpolator(factor)`：1−(1−t)^(2·factor)。
  // factor=1 → 平方（首页卡片放大用），factor=2 → 四次（官方竖向列表平滑滚用）。
  static float EaseOutQuad(float t);
  static float EaseOutQuart(float t);
  // AOSP `RecyclerView.T0`（默认平滑滚插值器）：1−(1−t)^5，官方行内横向滚动用它。
  static float EaseOutQuint(float t);
  // 0.5−0.5cos(πt)：AOSP `AccelerateDecelerateInterpolator` 的等价式，
  // 官方 FocusButtonView 的宽度动画用它（ValueAnimator 默认插值器），焦点缩放也用它。
  static float EaseInOutSine(float t);
  static float Clamp01(float t);

private:
  struct Item
  {
    uint64_t id = 0;
    Step step;
  };

  std::vector<Item> m_items;
  uint64_t m_nextId = 1;
};

} // namespace ui
