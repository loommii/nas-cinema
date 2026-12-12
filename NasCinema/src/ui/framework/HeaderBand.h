// SPDX-License-Identifier: AGPL-3.0-or-later
// 页头带：列表页的标题栏不是固定层，而是随列表滚动位移的内容层。
//
// 官方 `MoviesListView` 的 `IN.d()`：标题栏 translationY = −min(offset, 标题栏高 + 50)，
// 滚过 184 完全移出屏幕；`offset<=0` 时回到 0。这样放大溢出的卡片永远不会压在标题文字上，
// 也就不需要对列表内容额外裁一刀（官方全程 `clipChildren=false`）。
#pragma once

#include "ui/contracts/UiTypes.h"

#include <algorithm>

namespace ui
{

struct HeaderBand
{
  float height = 134.0f;  // 官方 `cl_title`
  float extra = 50.0f;    // 官方多给 50，保证标题栏底边与分隔线彻底离开屏幕
  // 页头在内容坐标系里的起点。收藏页顶部有悬浮 tab 条，官方用 `title_top=80` 把标题带整体下移，
  // 位移上限也相应多 80，否则标题带会停在屏幕里不再上移。
  float top = 0.0f;

  float Offset(float scrollOffset) const
  {
    if (scrollOffset <= 0.0f) return 0.0f;
    return -std::min(scrollOffset, top + height + extra);
  }

  // 焦点的命中矩形要跟着页头一起位移（否则滚下去之后还会在屏幕外接到按键）。
  Rect At(Rect const& rect, float scrollOffset) const
  {
    return Rect{rect.x, rect.y + Offset(scrollOffset), rect.w, rect.h};
  }

  bool Hidden(float scrollOffset) const { return -Offset(scrollOffset) >= top + height; }
};

} // namespace ui
