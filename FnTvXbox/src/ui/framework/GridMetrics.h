// SPDX-License-Identifier: AGPL-3.0-or-later
// 网格几何与滚动目标（官方 `TrBoxVerticalGridView` = Leanback `VerticalGridView` 的语义）。
//
// 两条与「自己摆矩形」不同的硬约束：
//   1) 列宽 = (视口宽 − 左右内边距) / 列数，卡片在列内左对齐 —— 水平间隙是列宽的余数，
//      不是固定 gap（官方 6 列：步距 301.33、卡 260 → 间隙 41.3）；
//   2) 视口是全屏（`clipChildren=false`、`clipToPadding=false`），内容从 0 画到 1080，
//      标题栏画在内容之上并随滚动位移，所以这里没有「列表区上沿」这个概念。
#pragma once

#include "ui/contracts/UiTypes.h"

#include <algorithm>
#include <cstddef>

namespace ui
{

struct GridMetrics
{
  int spans = 6;
  float itemW = 260.0f;
  // 卡片内容高（海报 + 标题行 + 副标题行）：官方 item_movies 实测 390+12+40.6+36.2。
  float itemH = 478.8f;
  float posterH = 390.0f;
  // 行距里的固定部分：官方海报装饰底 48（列表版式是 12）。
  float gapY = 48.0f;
  float padTop = 180.0f;  // 标题栏 134 + 46
  float padBottom = 96.0f;
  float padLeft = 80.0f;
  float padRight = 32.0f;
  float viewportW = 1920.0f;
  float viewportH = 1080.0f;

  float StrideX() const
  {
    if (spans <= 0) return 0.0f;
    return std::max(0.0f, (viewportW - padLeft - padRight) / static_cast<float>(spans));
  }

  float RowStride() const { return itemH + gapY; }

  size_t Rows(size_t count) const
  {
    if (spans <= 0 || count == 0) return 0;
    return (count + static_cast<size_t>(spans) - 1) / static_cast<size_t>(spans);
  }

  // 最后一行也带装饰底（官方 ItemDecoration 对所有项生效）。
  float ContentHeight(size_t count) const
  {
    return padTop + static_cast<float>(Rows(count)) * RowStride() + padBottom;
  }

  float MaxOffset(size_t count) const { return std::max(0.0f, ContentHeight(count) - viewportH); }

  float RowTop(size_t row) const { return padTop + static_cast<float>(row) * RowStride(); }

  float ItemTop(size_t index) const
  {
    if (spans <= 0) return padTop;
    return RowTop(index / static_cast<size_t>(spans));
  }

  float ItemCenterY(size_t index) const { return ItemTop(index) + itemH * 0.5f; }

  Rect ItemRect(size_t index, float offset) const
  {
    const int col = spans > 0 ? static_cast<int>(index % static_cast<size_t>(spans)) : 0;
    return Rect{padLeft + static_cast<float>(col) * StrideX(), ItemTop(index) - offset, itemW, itemH};
  }

  // 官方 `BaseGridView` 默认对齐（WINDOW_ALIGN_BOTH_EDGE）：中段把焦点项中心对到视口 1/2，
  // 两端由 clamp 自动退化成贴边（首行 offset=0、末行 maxOffset）。
  float TargetOffset(size_t index, size_t count) const
  {
    const float centered = ItemCenterY(index) - viewportH * 0.5f;
    return std::clamp(centered, 0.0f, MaxOffset(count));
  }

  // 绘制裁剪：与视口相交的项（虚拟化的最小版本，长列表不必全量画）。
  bool Visible(size_t index, float offset) const
  {
    const float top = ItemTop(index) - offset;
    return top + itemH > 0.0f && top < viewportH;
  }

  // 翻页判据（官方 `CW` mode 2：最后一项可见即请求下一页）。
  bool LastRowVisible(size_t count, float offset) const
  {
    if (count == 0) return true;
    const float bottom = RowTop(Rows(count) - 1) + itemH;
    return bottom <= offset + viewportH;
  }
};

} // namespace ui
