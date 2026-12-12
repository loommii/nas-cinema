// SPDX-License-Identifier: AGPL-3.0-or-later
// 容器：Panel（叠放/绝对定位的简化版）、StackPanel、Grid（行列 + 跨行跨列）。
//
// 简化点：
//   · Grid 的星号行列在 Measure 时按 available 分配；若被放进纵向 StackPanel（主轴无界），
//     星号行会按父给的无限高度算 —— 屏应给 Grid 显式高度，或在 StackPanel 里只用 Auto/Fixed。
//   · Panel 不做重叠检测，子元素按声明顺序叠放（后声明的在上）。
#pragma once

#include "ui/framework/Element.h"

#include <vector>

namespace ui
{

// 叠放容器：每个子元素按自己的对齐/边距摆在自己的「整块内容区」里，可当作绝对定位的底座。
class Panel : public Element
{
public:
  using Element::Element;

protected:
  Size MeasureOverride(Size available, TextMetrics& tm) override;
  void ArrangeOverride(Rect bounds) override;
};

class StackPanel : public Element
{
public:
  enum class Orientation
  {
    Vertical,
    Horizontal,
  };

  using Element::Element;

  Orientation orientation = Orientation::Vertical;
  float spacing = 0.0f;

protected:
  Size MeasureOverride(Size available, TextMetrics& tm) override;
  void ArrangeOverride(Rect bounds) override;
};

struct GridLength
{
  enum class Type
  {
    Auto,
    Fixed,
    Star,
  };

  Type type = Type::Auto;
  float value = 0.0f;

  static GridLength Auto() { return GridLength{Type::Auto, 0.0f}; }
  static GridLength Fixed(float v) { return GridLength{Type::Fixed, v}; }
  static GridLength Star(float weight = 1.0f) { return GridLength{Type::Star, weight}; }
};

class Grid : public Element
{
public:
  using Element::Element;

  // 行列定义按添加顺序；跨行列的落点由 AddChildAt 给。
  void AddColumn(GridLength length) { m_columns.push_back(length); }
  void AddRow(GridLength length) { m_rows.push_back(length); }

  // 注意：placement 记录按「本 Grid 自己的子元素顺序」保存；不传跨行列时默认 (0,0)。
  Element& AddChildAt(std::unique_ptr<Element> child, int row, int col, int rowSpan = 1,
                      int colSpan = 1);

  std::vector<GridLength> const& Columns() const { return m_columns; }
  std::vector<GridLength> const& Rows() const { return m_rows; }

protected:
  Size MeasureOverride(Size available, TextMetrics& tm) override;
  void ArrangeOverride(Rect bounds) override;

private:
  struct Placement
  {
    int row = 0;
    int col = 0;
    int rowSpan = 1;
    int colSpan = 1;
  };

  std::vector<GridLength> m_columns;
  std::vector<GridLength> m_rows;
  std::vector<Placement> m_placements;
  std::vector<float> m_colWidths;
  std::vector<float> m_rowHeights;
};

} // namespace ui
