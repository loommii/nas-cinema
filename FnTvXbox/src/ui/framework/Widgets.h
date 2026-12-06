// SPDX-License-Identifier: AGPL-3.0-or-later
// 基础控件：TextBlock / ImageElement / Button / VirtualizingList。
//
// 这些控件只负责「布局 + 自己那块视觉」；焦点框由 FocusManager 统一画（DrawFocusRing），
// 控件只实现聚焦时的内容态（例如胶囊按钮反白），避免每个控件各画一套边框。
#pragma once

#include "ui/contracts/IDrawContext.h"
#include "ui/framework/Element.h"
#include "ui/framework/Style.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ui
{

class TextBlock : public Element
{
public:
  TextBlock();
  explicit TextBlock(std::wstring value);

  std::wstring text;
  TextStyle textStyle;

  void SetText(std::wstring value) { text = std::move(value); }

protected:
  Size MeasureOverride(Size available, TextMetrics& tm) override;
  void RenderSelf(RenderFrame& rf) override;

private:
  void WrapLines(TextMetrics& tm, float maxWidth);
  std::vector<std::wstring> m_lines;
};

class ImageElement : public Element
{
public:
  ImageElement();

  std::shared_ptr<IBitmap> bitmap;
  float radius = style::radiusCard;
  Color placeholder = style::bgPlaceholder;
  // true = 保持比例装入 bounds（letterbox）；false = 拉伸铺满。
  bool keepAspect = true;

protected:
  Size MeasureOverride(Size available, TextMetrics& tm) override;
  void RenderSelf(RenderFrame& rf) override;
};

class Button : public Control
{
public:
  Button();
  explicit Button(std::wstring caption);

  std::wstring caption;
  TextStyle textStyle;
  std::function<void()> onClick;

  Color normalBackground = style::bgTabDefault;
  Color focusedBackground = style::bgTabFocus;
  Color normalTextColor = style::textDesc;
  Color focusedTextColor = style::textTitleFix;
  float radius = style::radiusPill;

  float FocusRingRadius() const override { return radius; }

protected:
  Size MeasureOverride(Size available, TextMetrics& tm) override;
  void RenderSelf(RenderFrame& rf) override;
  void OnActivate() override;
};

// 虚拟化列表：只计算/绘制可见区 ±1 行（或横向 ±1 屏）内的项；项本身不是 Element，
// 由 drawItem 回调当场画（或走默认的占位卡）。焦点在列表内部移动由 OnDirection 处理，
// 到边缘返回 false，交给 FocusManager 做几何寻路（可以离开列表去别的控件）。
class VirtualizingList : public Control
{
public:
  enum class Axis
  {
    Vertical,
    Horizontal,
  };

  VirtualizingList();

  Axis axis = Axis::Vertical;
  float itemWidth = style::cardWidth;
  float itemHeight = style::cardHeight;
  float gapX = style::cardGap;
  float gapY = style::cardGap;
  int columns = 6; // 纵向列表每行几个；横向列表忽略
  int itemCount = 0;
  int focusIndex = 0;

  Color itemBackground = style::bgContent2;
  float itemRadius = style::radiusCard;
  std::function<std::wstring(int)> titleAt;
  std::function<void(RenderFrame&, int, Rect const&)> drawItem;
  std::function<void(int)> activateItem;

  float ScrollOffset() const { return m_scroll; }
  void SetScrollOffset(float offset);
  void ScrollToItem(int index);
  Rect ItemRect(int index) const;
  int VisibleCapacity() const;

  // 验收用统计：上一帧真正绘制了多少项 / 首末下标。
  int VisibleCount() const { return m_visibleCount; }
  int FirstVisible() const { return m_firstVisible; }
  int LastVisible() const { return m_lastVisible; }

  float FocusRingRadius() const override { return itemRadius; }
  Rect FocusRingRect() const override { return ItemRect(focusIndex); }
  void OnActivate() override;
  bool OnDirection(Key key) override;

protected:
  Size MeasureOverride(Size available, TextMetrics& tm) override;
  void ArrangeOverride(Rect bounds) override;
  void RenderSelf(RenderFrame& rf) override;

private:
  void ClampScroll();
  void RecomputeExtent(Rect bounds);
  int Rows() const;

  float m_scroll = 0.0f;
  float m_contentExtent = 0.0f;
  float m_viewportExtent = 0.0f;
  int m_visibleCount = 0;
  int m_firstVisible = 0;
  int m_lastVisible = -1;
};

} // namespace ui
