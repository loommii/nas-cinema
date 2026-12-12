// SPDX-License-Identifier: AGPL-3.0-or-later
// 立即模式的「滚动页」门面，等价官方 `TrBoxScrollView` + 根布局 padding 这一层。
//
// 官方不用手算：content 是 View 树的 `wrap_content`，滚动范围由 measure 得出；页面级内边距
// 写在 layout 里（`fragment_teleplay.xml:5` padding 104dp、`fragment_season.xml:4-5`
// ScrollView paddingBottom 100dp + 根 96dp、`fragment_movie.xml:5` padding 80dp）。
// 我们没有 View 树，就把它收敛成「测量（Mark）+ 内边距（PageScrollMetrics）」，
// 免得每个页面各手写一遍 `contentHeight = y + offset + 96`——漏一段就静默截断（滚不到底）。
#pragma once

#include "ui/contracts/IInputSource.h"
#include "ui/framework/Focus.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollKeys.h"
#include "ui/framework/ScrollModel.h"

#include "Log.h"

#include <algorithm>
#include <cmath>

namespace ui
{

// 一页的滚动参数。三个数字都对应官方 layout 里的具名内边距，不要在这里写字面量。
struct PageScrollMetrics
{
  float padTop = 0.0f;         // 根布局 paddingTop
  float padBottom = 0.0f;      // 根布局 paddingBottom（+ 滚动容器 paddingBottom）
  float viewportInset = 0.0f;  // 滚动容器自身 paddingBottom：内容区比屏幕矮这么多
  // 焦点项落在视口的位置（0.3 = 距视口顶 30%）。官方 Compose 示例用
  // `BringIntoViewSpec.parentFraction = 0.3f`，见 Android TV「为电视创建可滚动布局」。
  float focusFraction = 0.30f;
};

struct ScrollablePage
{
  ScrollModel scroll;
  PageScrollMetrics metrics;
  float contentBottom = 0.0f;

  // Frame 里调一次：推进动画，并重置本帧的内容测量。
  // dt 必须给（动画按它推进）；漏调会停在旧偏移，这里给一条告警兜底。
  void Begin(double dtSeconds, PageScrollMetrics next)
  {
    metrics = next;
    contentBottom = metrics.padTop;
    scroll.Update(dtSeconds);
    const bool animating = std::abs(scroll.target - scroll.offset) > 1.0f;
    if (animating && std::abs(scroll.offset - m_lastOffset) < 0.01f)
    {
      if (++m_stalledFrames == 8) FnTv::Log("[WARN] 滚动未推进：Frame 里没调 ScrollablePage::Begin(dt)？");
    }
    else
    {
      m_stalledFrames = 0;
    }
    m_lastOffset = scroll.offset;
  }

  // Layout 里登记每一段的底边。传屏幕坐标（和 `ContentTop()` 起算的 y 一致），这里换算成内容
  // 坐标再取最大值。
  // 把屏幕值直接当内容值用，等于把内容高度少算一个 offset —— 越往下滚、可滚范围反而越小
  // （offset ≤ 真实max/2），页尾永远差一截，这就是「滚不到底 / 被遮住」的根因。
  void Mark(float screenBottom)
  {
    contentBottom = std::max(contentBottom, screenBottom + scroll.offset);
  }

  // 内容坐标起点：`y = page.ContentTop()` 之后正常累加，不用再减 offset。
  float ContentTop() const { return metrics.padTop - scroll.offset; }
  float Viewport() const { return kDesignHeight - metrics.viewportInset; }

  void End() { scroll.SetExtents(Viewport(), std::max(contentBottom + metrics.padBottom, Viewport())); }

  // 焦点露出：把焦点项放进视口，并让它的上沿留出 focusFraction 的余量
  // （贴边露出会让卡片紧贴屏幕底/顶，观感上就是"被挡住一半"）。
  void EnsureVisible(float top, float bottom)
  {
    const float viewport = Viewport();
    const float margin = viewport * metrics.focusFraction;
    if (top - margin < scroll.target) scroll.SetTarget(top - margin);
    else if (bottom + margin > scroll.target + viewport) scroll.SetTarget(bottom + margin - viewport);
  }

  // 方向键：先给焦点管理器；焦点已在边缘时页面自己滚一屏（官方 ScrollView.arrowScroll 的量级）。
  // 具体实现复用 `ScrollOnDirection`，保证和还没改用本门面的页面（人物页）同一套语义。
  bool OnDirection(InputEvent const& ev, FocusManager& focus)
  {
    return ScrollOnDirection(scroll, focus, ev);
  }

  // 只裁剪，不平移。三个详情页的 Layout 已经把 offset 减进坐标（`ContentTop()`），
  // 再叠一层 `PushScroll` 的 -offset 变换就是双重位移：画面被多推 offset，
  // 而焦点框是按屏幕坐标注册的，结果就是「选中框和卡片错开」。
  void PushClip(RenderFrame& rf) const
  {
    rf.Draw().PushClip(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight});
  }
  void PopClip(RenderFrame& rf) const { rf.Draw().PopClip(); }

private:
  float m_lastOffset = 0.0f;
  int m_stalledFrames = 0;
};

} // namespace ui
