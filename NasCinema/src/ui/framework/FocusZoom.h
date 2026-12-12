// SPDX-License-Identifier: AGPL-3.0-or-later
// 聚焦放大的绘制作用域：把当前控件（图标/文字/描边/位图一起）按官方 Leanback 的方式
// 以控件矩形中心缩放，布局矩形与方向导航不变（官方也是 `setScaleX/Y`，不动 layout）。
//
// 用法（屏自己画聚焦态时，套在绘制外面）：
//     FocusZoomScope zoom(dc, Host().Focus(), id, rect);
//     ...画卡片...
//
// 注意：
//   · 只有 `FocusManager::Add(..., zoom)` 声明了档位的条目才会放大（其余恒为 1，零开销）；
//   · 放大中的控件会盖住相邻卡片的下沿 —— 官方同样不做 z 序提升，但卡片间距足够，
//     若要完全一致，屏的绘制顺序应让聚焦项最后画；
//   · 统一焦点框（ringRadius ≥ 0）画在未缩放的矩形上，所以「放大 + 统一焦点框」不要混用：
//     放大控件请用 ringRadius < 0 自己画描边（见 MoreScreen）。
#pragma once

#include "ui/contracts/IDrawContext.h"
#include "ui/framework/Focus.h"

#include <string_view>

namespace ui
{

class FocusZoomScope
{
public:
  FocusZoomScope(IDrawContext& dc, FocusManager& focus, std::string_view id, Rect const& rect)
    : m_dc(dc), m_scale(focus.ZoomOf(id))
  {
    if (m_scale > 1.0005f && !rect.IsEmpty())
    {
      m_dc.PushTransform(0.0f, 0.0f, m_scale,
                         Point{rect.x + rect.w * 0.5f, rect.y + rect.h * 0.5f});
      m_pushed = true;
    }
  }

  ~FocusZoomScope()
  {
    if (m_pushed) m_dc.PopTransform();
  }

  FocusZoomScope(FocusZoomScope const&) = delete;
  FocusZoomScope& operator=(FocusZoomScope const&) = delete;

  float Scale() const { return m_scale; }

private:
  IDrawContext& m_dc;
  float m_scale = 1.0f;
  bool m_pushed = false;
};

} // namespace ui
