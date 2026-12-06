// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/framework/Containers.h"

#include "ui/framework/RenderFrame.h"

#include <algorithm>
#include <cmath>

namespace ui
{
namespace
{
float ClampNonNegative(float v)
{
  return v > 0.0f ? v : 0.0f;
}
} // namespace

Size Panel::MeasureOverride(Size available, TextMetrics& tm)
{
  const float innerW = ClampNonNegative(available.w - padding.left - padding.right);
  const float innerH = ClampNonNegative(available.h - padding.top - padding.bottom);
  float maxW = 0.0f, maxH = 0.0f;
  for (auto& child : Children())
  {
    if (!child || !child->visible) continue;
    const Size d = child->Measure(Size{innerW, innerH}, tm);
    maxW = std::max(maxW, d.w);
    maxH = std::max(maxH, d.h);
  }
  return Size{maxW + padding.left + padding.right, maxH + padding.top + padding.bottom};
}

void Panel::ArrangeOverride(Rect bounds)
{
  const Rect inner = bounds.Inset(padding.left, padding.top, padding.right, padding.bottom);
  for (auto& child : Children())
  {
    if (child) child->Arrange(inner);
  }
}

Size StackPanel::MeasureOverride(Size available, TextMetrics& tm)
{
  const float innerW = ClampNonNegative(available.w - padding.left - padding.right);
  const float innerH = ClampNonNegative(available.h - padding.top - padding.bottom);
  const bool vertical = (orientation == Orientation::Vertical);

  // 主轴无界（WPF StackPanel 同语义）：否则子元素会被父高度提前压扁。
  constexpr float kUnbounded = 1.0e6f;
  float main = 0.0f, cross = 0.0f;
  size_t count = 0;
  for (auto& child : Children())
  {
    if (!child || !child->visible) continue;
    const Size d = child->Measure(vertical ? Size{innerW, kUnbounded} : Size{kUnbounded, innerH}, tm);
    main += vertical ? d.h : d.w;
    cross = std::max(cross, vertical ? d.w : d.h);
    ++count;
  }
  if (count > 1) main += spacing * static_cast<float>(count - 1);

  return vertical ? Size{cross + padding.left + padding.right, main + padding.top + padding.bottom}
                  : Size{main + padding.left + padding.right, cross + padding.top + padding.bottom};
}

void StackPanel::ArrangeOverride(Rect bounds)
{
  const Rect inner = bounds.Inset(padding.left, padding.top, padding.right, padding.bottom);
  const bool vertical = (orientation == Orientation::Vertical);
  float pos = vertical ? inner.y : inner.x;
  for (auto& child : Children())
  {
    if (!child) continue;
    const Size d = child->DesiredSize();
    if (vertical)
    {
      child->Arrange(Rect{inner.x, pos, inner.w, d.h});
      pos += d.h + spacing;
    }
    else
    {
      child->Arrange(Rect{pos, inner.y, d.w, inner.h});
      pos += d.w + spacing;
    }
  }
}

Element& Grid::AddChildAt(std::unique_ptr<Element> child, int row, int col, int rowSpan,
                          int colSpan)
{
  Element& ref = AddChild(std::move(child));
  m_placements.push_back(Placement{row, col, std::max(1, rowSpan), std::max(1, colSpan)});
  return ref;
}

Size Grid::MeasureOverride(Size available, TextMetrics& tm)
{
  const float innerW = ClampNonNegative(available.w - padding.left - padding.right);
  const float innerH = ClampNonNegative(available.h - padding.top - padding.bottom);

  // 没定义行列时按单星号处理，避免除零与「所有子元素堆在 0,0」。
  if (m_columns.empty()) m_columns.push_back(GridLength::Star());
  if (m_rows.empty()) m_rows.push_back(GridLength::Star());

  const size_t colCount = m_columns.size();
  const size_t rowCount = m_rows.size();
  m_colWidths.assign(colCount, 0.0f);
  m_rowHeights.assign(rowCount, 0.0f);

  // 1) 子元素先按整块内容区量一遍：Auto 行列取自然尺寸。
  struct ChildInfo
  {
    Size desired;
    Placement place;
  };
  std::vector<ChildInfo> infos;
  infos.reserve(Children().size());
  for (size_t i = 0; i < Children().size(); ++i)
  {
    Element* child = Children()[i].get();
    if (!child || !child->visible) continue;
    Placement place = (i < m_placements.size()) ? m_placements[i] : Placement{};
    place.row = std::clamp(place.row, 0, static_cast<int>(rowCount) - 1);
    place.col = std::clamp(place.col, 0, static_cast<int>(colCount) - 1);
    place.rowSpan = std::clamp(place.rowSpan, 1, static_cast<int>(rowCount) - place.row);
    place.colSpan = std::clamp(place.colSpan, 1, static_cast<int>(colCount) - place.col);
    const Size desired = child->Measure(Size{innerW, innerH}, tm);
    infos.push_back(ChildInfo{desired, place});
  }

  // 2) 固定列直接取定义值；Auto 列按单跨子元素的期望宽度取最大。
  float fixedAndAutoW = 0.0f;
  float starWeightW = 0.0f;
  for (size_t c = 0; c < colCount; ++c)
  {
    if (m_columns[c].type == GridLength::Type::Fixed) m_colWidths[c] = ClampNonNegative(m_columns[c].value);
    else if (m_columns[c].type == GridLength::Type::Star) starWeightW += std::max(0.0f, m_columns[c].value);
  }
  for (auto& info : infos)
  {
    if (info.place.colSpan == 1 && m_columns[info.place.col].type == GridLength::Type::Auto)
    {
      m_colWidths[info.place.col] = std::max(m_colWidths[info.place.col], info.desired.w);
    }
  }
  // 跨 Auto 列的子元素：期望宽度超过跨列和时，均摊差值。
  for (auto& info : infos)
  {
    if (info.place.colSpan <= 1) continue;
    float sum = 0.0f;
    int autoCount = 0;
    for (int c = info.place.col; c < info.place.col + info.place.colSpan; ++c)
    {
      sum += m_colWidths[c];
      if (m_columns[c].type == GridLength::Type::Auto) ++autoCount;
    }
    if (autoCount > 0 && info.desired.w > sum)
    {
      const float share = (info.desired.w - sum) / static_cast<float>(autoCount);
      for (int c = info.place.col; c < info.place.col + info.place.colSpan; ++c)
      {
        if (m_columns[c].type == GridLength::Type::Auto) m_colWidths[c] += share;
      }
    }
  }
  for (size_t c = 0; c < colCount; ++c) fixedAndAutoW += m_colWidths[c];

  // 星号列分剩余宽度；父给的是无界（StackPanel 主轴）时不分配，避免撑爆。
  if (starWeightW > 0.0f && innerW < 1.0e5f)
  {
    const float remaining = ClampNonNegative(innerW - fixedAndAutoW);
    for (size_t c = 0; c < colCount; ++c)
    {
      if (m_columns[c].type == GridLength::Type::Star)
      {
        m_colWidths[c] = remaining * (std::max(0.0f, m_columns[c].value) / starWeightW);
        fixedAndAutoW += m_colWidths[c];
      }
    }
  }

  // 3) 按列宽重新量一遍（Wrap 文本的高度依赖最终宽度），再算行高。
  size_t infoIndex = 0;
  for (size_t i = 0; i < Children().size(); ++i)
  {
    Element* child = Children()[i].get();
    if (!child || !child->visible) continue;
    ChildInfo& info = infos[infoIndex++];
    float cellW = 0.0f;
    for (int c = info.place.col; c < info.place.col + info.place.colSpan; ++c) cellW += m_colWidths[c];
    info.desired = child->Measure(Size{cellW, innerH}, tm);
  }

  float fixedAndAutoH = 0.0f;
  float starWeightH = 0.0f;
  for (size_t r = 0; r < rowCount; ++r)
  {
    if (m_rows[r].type == GridLength::Type::Fixed) m_rowHeights[r] = ClampNonNegative(m_rows[r].value);
    else if (m_rows[r].type == GridLength::Type::Star) starWeightH += std::max(0.0f, m_rows[r].value);
  }
  for (auto& info : infos)
  {
    if (info.place.rowSpan == 1 && m_rows[info.place.row].type == GridLength::Type::Auto)
    {
      m_rowHeights[info.place.row] = std::max(m_rowHeights[info.place.row], info.desired.h);
    }
  }
  for (auto& info : infos)
  {
    if (info.place.rowSpan <= 1) continue;
    float sum = 0.0f;
    int autoCount = 0;
    for (int r = info.place.row; r < info.place.row + info.place.rowSpan; ++r)
    {
      sum += m_rowHeights[r];
      if (m_rows[r].type == GridLength::Type::Auto) ++autoCount;
    }
    if (autoCount > 0 && info.desired.h > sum)
    {
      const float share = (info.desired.h - sum) / static_cast<float>(autoCount);
      for (int r = info.place.row; r < info.place.row + info.place.rowSpan; ++r)
      {
        if (m_rows[r].type == GridLength::Type::Auto) m_rowHeights[r] += share;
      }
    }
  }
  for (size_t r = 0; r < rowCount; ++r) fixedAndAutoH += m_rowHeights[r];
  if (starWeightH > 0.0f && innerH < 1.0e5f)
  {
    const float remaining = ClampNonNegative(innerH - fixedAndAutoH);
    for (size_t r = 0; r < rowCount; ++r)
    {
      if (m_rows[r].type == GridLength::Type::Star)
      {
        m_rowHeights[r] = remaining * (std::max(0.0f, m_rows[r].value) / starWeightH);
      }
    }
  }

  float totalW = 0.0f, totalH = 0.0f;
  for (float w : m_colWidths) totalW += w;
  for (float h : m_rowHeights) totalH += h;
  return Size{totalW + padding.left + padding.right, totalH + padding.top + padding.bottom};
}

void Grid::ArrangeOverride(Rect bounds)
{
  const Rect inner = bounds.Inset(padding.left, padding.top, padding.right, padding.bottom);
  const size_t colCount = m_columns.size();
  const size_t rowCount = m_rows.size();

  std::vector<float> colOffset(colCount, 0.0f), rowOffset(rowCount, 0.0f);
  float x = inner.x, y = inner.y;
  for (size_t c = 0; c < colCount; ++c)
  {
    colOffset[c] = x;
    x += m_colWidths[c];
  }
  for (size_t r = 0; r < rowCount; ++r)
  {
    rowOffset[r] = y;
    y += m_rowHeights[r];
  }

  size_t i = 0;
  for (auto& childPtr : Children())
  {
    Element* child = childPtr.get();
    if (!child) continue;
    Placement place = (i < m_placements.size()) ? m_placements[i] : Placement{};
    ++i;
    place.row = std::clamp(place.row, 0, static_cast<int>(rowCount) - 1);
    place.col = std::clamp(place.col, 0, static_cast<int>(colCount) - 1);
    place.rowSpan = std::clamp(place.rowSpan, 1, static_cast<int>(rowCount) - place.row);
    place.colSpan = std::clamp(place.colSpan, 1, static_cast<int>(colCount) - place.col);

    float cellW = 0.0f, cellH = 0.0f;
    for (int c = place.col; c < place.col + place.colSpan; ++c) cellW += m_colWidths[c];
    for (int r = place.row; r < place.row + place.rowSpan; ++r) cellH += m_rowHeights[r];
    child->Arrange(Rect{colOffset[place.col], rowOffset[place.row], cellW, cellH});
  }
}

} // namespace ui
