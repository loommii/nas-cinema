// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/framework/Widgets.h"

#include "ui/framework/RenderFrame.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace ui
{
namespace
{
constexpr float kUnbounded = 1.0e5f;

TextStyle MakeBodyStyle(float size, Color color)
{
  TextStyle style;
  style.size = size;
  style.color = color;
  return style;
}
} // namespace

// ---------------- TextBlock ----------------

TextBlock::TextBlock()
{
  textStyle = MakeBodyStyle(style::fontBody32, style::textTitle);
}

TextBlock::TextBlock(std::wstring value) : text(std::move(value))
{
  textStyle = MakeBodyStyle(style::fontBody32, style::textTitle);
}

Size TextBlock::MeasureOverride(Size available, TextMetrics& tm)
{
  if (text.empty()) return Size{};
  if (textStyle.overflow == Overflow::Wrap)
  {
    const float maxWidth = available.w < kUnbounded ? available.w : 0.0f;
    WrapLines(tm, maxWidth);
    float width = 0.0f;
    float lineHeight = textStyle.size * textStyle.lineSpacing;
    for (auto const& line : m_lines)
    {
      const Size measured = tm.MeasureText(line, textStyle);
      width = std::max(width, measured.w);
      lineHeight = std::max(lineHeight, measured.h);
    }
    if (maxWidth > 0.0f) width = std::min(width, maxWidth);
    return Size{width, lineHeight * static_cast<float>(m_lines.size())};
  }

  const Size measured = tm.MeasureText(text, textStyle);
  float width = measured.w;
  if (available.w < kUnbounded) width = std::min(width, std::max(0.0f, available.w));
  const float height = measured.h > 0.0f ? measured.h : textStyle.size * textStyle.lineSpacing;
  return Size{width, height};
}

void TextBlock::WrapLines(TextMetrics& tm, float maxWidth)
{
  m_lines.clear();

  auto wrapParagraph = [&](std::wstring const& paragraph, bool wrap) {
    if (paragraph.empty())
    {
      m_lines.emplace_back();
      return;
    }
    if (!wrap || maxWidth <= 1.0f || maxWidth >= kUnbounded)
    {
      m_lines.push_back(paragraph);
      return;
    }
    std::wstring line;
    for (wchar_t ch : paragraph)
    {
      std::wstring candidate = line;
      candidate.push_back(ch);
      const Size measured = tm.MeasureText(candidate, textStyle);
      if (measured.w <= maxWidth || line.empty())
      {
        line = std::move(candidate);
        continue;
      }
      // 英文优先在空格断；找不到空格就按字符断（中文本来就能逐字断）。
      const size_t space = line.find_last_of(L' ');
      if (space != std::wstring::npos && space > 0)
      {
        m_lines.push_back(line.substr(0, space));
        line = line.substr(space + 1);
        line.push_back(ch);
      }
      else
      {
        m_lines.push_back(line);
        line.assign(1, ch);
      }
    }
    if (!line.empty()) m_lines.push_back(std::move(line));
  };

  std::wstring paragraph;
  for (wchar_t ch : text)
  {
    if (ch == L'\n')
    {
      wrapParagraph(paragraph, true);
      paragraph.clear();
    }
    else
    {
      paragraph.push_back(ch);
    }
  }
  wrapParagraph(paragraph, true);
}

void TextBlock::RenderSelf(RenderFrame& rf)
{
  if (text.empty()) return;
  if (textStyle.overflow == Overflow::Wrap && !m_lines.empty())
  {
    TextStyle lineStyle = textStyle;
    lineStyle.overflow = Overflow::Clip;
    lineStyle.vAlign = VAlign::Middle;
    const float lineHeight = Bounds().h / static_cast<float>(m_lines.size());
    float y = Bounds().y;
    for (auto const& line : m_lines)
    {
      rf.Draw().DrawText(line, Rect{Bounds().x, y, Bounds().w, lineHeight}, lineStyle);
      y += lineHeight;
    }
    return;
  }
  rf.Draw().DrawText(text, Bounds(), textStyle);
}

// ---------------- ImageElement ----------------

ImageElement::ImageElement()
{
  // 图片默认按卡片尺寸占位；屏一般会显式设宽高。
  width = style::cardWidth;
  height = style::cardHeight;
}

Size ImageElement::MeasureOverride(Size available, TextMetrics& tm)
{
  (void)available;
  (void)tm;
  if (!bitmap) return Size{};
  return Size{static_cast<float>(bitmap->Width()), static_cast<float>(bitmap->Height())};
}

void ImageElement::RenderSelf(RenderFrame& rf)
{
  const Rect box = Bounds();
  if (box.IsEmpty()) return;

  if (radius > 0.0f)
    rf.Draw().PushClipRounded(box, radius);
  else
    rf.Draw().PushClip(box);

  if (bitmap)
  {
    Rect dst = box;
    if (keepAspect && bitmap->Width() > 0 && bitmap->Height() > 0)
    {
      const float scale = std::min(box.w / static_cast<float>(bitmap->Width()),
                                   box.h / static_cast<float>(bitmap->Height()));
      const float w = static_cast<float>(bitmap->Width()) * scale;
      const float h = static_cast<float>(bitmap->Height()) * scale;
      dst = Rect{box.x + (box.w - w) * 0.5f, box.y + (box.h - h) * 0.5f, w, h};
    }
    rf.Draw().DrawBitmap(bitmap, dst, Rect{}, 1.0f);
  }
  else
  {
    rf.Draw().FillRoundedRect(box, radius, placeholder);
  }

  rf.Draw().PopClip();
}

// ---------------- Button ----------------

Button::Button()
{
  textStyle = MakeBodyStyle(style::fontBody32, style::textDesc);
  height = style::buttonHeight;
  focusable = true;
}

Button::Button(std::wstring text) : Button()
{
  caption = std::move(text);
}

Size Button::MeasureOverride(Size available, TextMetrics& tm)
{
  const Size textSize = caption.empty() ? Size{} : tm.MeasureText(caption, textStyle);
  const float w = textSize.w + style::buttonPaddingX * 2.0f;
  const float h = std::max(style::buttonHeight, textSize.h + 24.0f);
  (void)available;
  return Size{w, h};
}

void Button::RenderSelf(RenderFrame& rf)
{
  const bool focused = IsFocused();
  rf.Draw().FillRoundedRect(Bounds(), radius, focused ? focusedBackground : normalBackground);

  if (!caption.empty())
  {
    TextStyle text = textStyle;
    text.color = focused ? focusedTextColor : normalTextColor;
    text.hAlign = HAlign::Center;
    text.vAlign = VAlign::Middle;
    rf.Draw().DrawText(caption, Bounds().Inset(style::buttonPaddingX * 0.5f, 0.0f,
                                              style::buttonPaddingX * 0.5f, 0.0f),
                       text);
  }
}

void Button::OnActivate()
{
  if (onClick) onClick();
}

// ---------------- VirtualizingList ----------------

VirtualizingList::VirtualizingList()
{
  focusable = true;
  clipToBounds = true;
}

int VirtualizingList::Rows() const
{
  if (itemCount <= 0) return 0;
  return (axis == Axis::Vertical) ? ((itemCount + columns - 1) / columns) : 1;
}

void VirtualizingList::RecomputeExtent(Rect bounds)
{
  const Rect inner = bounds.Inset(padding.left, padding.top, padding.right, padding.bottom);
  if (axis == Axis::Vertical)
  {
    const int rows = Rows();
    m_contentExtent = rows > 0 ? rows * itemHeight + static_cast<float>(rows - 1) * gapY : 0.0f;
    m_viewportExtent = inner.h;
  }
  else
  {
    m_contentExtent = itemCount > 0 ? itemCount * itemWidth +
                                         static_cast<float>(itemCount - 1) * gapX
                                   : 0.0f;
    m_viewportExtent = inner.w;
  }
}

void VirtualizingList::ClampScroll()
{
  const float maxScroll = std::max(0.0f, m_contentExtent - m_viewportExtent);
  m_scroll = std::clamp(m_scroll, 0.0f, maxScroll);
}

void VirtualizingList::SetScrollOffset(float offset)
{
  m_scroll = offset;
  ClampScroll();
}

Size VirtualizingList::MeasureOverride(Size available, TextMetrics& tm)
{
  (void)tm;
  const int rows = Rows();
  float contentW = 0.0f, contentH = 0.0f;
  if (axis == Axis::Vertical)
  {
    contentW = static_cast<float>(columns) * itemWidth +
               static_cast<float>(std::max(0, columns - 1)) * gapX;
    contentH = rows > 0 ? rows * itemHeight + static_cast<float>(rows - 1) * gapY : 0.0f;
  }
  else
  {
    contentW = itemCount > 0 ? itemCount * itemWidth + static_cast<float>(itemCount - 1) * gapX
                             : 0.0f;
    contentH = itemHeight;
  }

  const float innerW = available.w < kUnbounded ? std::max(0.0f, available.w - padding.left - padding.right) : contentW;
  const float innerH = available.h < kUnbounded ? std::max(0.0f, available.h - padding.top - padding.bottom) : contentH;
  const float width = (axis == Axis::Vertical) ? contentW : ((available.w < kUnbounded) ? innerW : contentW);
  const float height = (axis == Axis::Vertical) ? ((available.h < kUnbounded) ? innerH : std::min(contentH, itemHeight * 4.0f)) : contentH;
  return Size{width + padding.left + padding.right, height + padding.top + padding.bottom};
}

void VirtualizingList::ArrangeOverride(Rect bounds)
{
  RecomputeExtent(bounds);
  if (itemCount > 0) focusIndex = std::clamp(focusIndex, 0, itemCount - 1);
  else focusIndex = 0;
  ClampScroll();
}

Rect VirtualizingList::ItemRect(int index) const
{
  if (index < 0 || index >= itemCount) return Rect{};
  const Rect inner = InnerRect();
  if (axis == Axis::Vertical)
  {
    const int row = index / std::max(1, columns);
    const int col = index % std::max(1, columns);
    return Rect{inner.x + static_cast<float>(col) * (itemWidth + gapX),
                inner.y + static_cast<float>(row) * (itemHeight + gapY) - m_scroll, itemWidth,
                itemHeight};
  }
  return Rect{inner.x + static_cast<float>(index) * (itemWidth + gapX) - m_scroll, inner.y,
              itemWidth, itemHeight};
}

int VirtualizingList::VisibleCapacity() const
{
  if (m_viewportExtent <= 0.0f || itemCount <= 0) return 0;
  if (axis == Axis::Vertical)
  {
    const int rows = std::max(1, static_cast<int>(std::ceil(m_viewportExtent / (itemHeight + gapY))) + 1);
    return std::min(itemCount, rows * std::max(1, columns));
  }
  return std::min(itemCount,
                  static_cast<int>(std::ceil(m_viewportExtent / (itemWidth + gapX))) + 1);
}

void VirtualizingList::ScrollToItem(int index)
{
  if (index < 0 || index >= itemCount) return;
  Rect item = ItemRect(index);
  const Rect inner = InnerRect();
  if (axis == Axis::Vertical)
  {
    if (item.y < inner.y) m_scroll -= (inner.y - item.y);
    else if (item.Bottom() > inner.Bottom()) m_scroll += (item.Bottom() - inner.Bottom());
  }
  else
  {
    if (item.x < inner.x) m_scroll -= (inner.x - item.x);
    else if (item.Right() > inner.Right()) m_scroll += (item.Right() - inner.Right());
  }
  ClampScroll();
}

void VirtualizingList::RenderSelf(RenderFrame& rf)
{
  m_visibleCount = 0;
  m_firstVisible = 0;
  m_lastVisible = -1;
  if (itemCount <= 0) return;

  const Rect inner = InnerRect();
  if (inner.IsEmpty()) return;

  auto drawOne = [&](int index) {
    const Rect rect = ItemRect(index);
    if (rect.Bottom() <= inner.y || rect.y >= inner.Bottom() || rect.Right() <= inner.x ||
        rect.x >= inner.Right())
      return;
    if (drawItem)
    {
      drawItem(rf, index, rect);
    }
    else
    {
      rf.Draw().FillRoundedRect(rect, itemRadius, itemBackground);
      if (titleAt)
      {
        TextStyle text;
        text.size = style::fontDesc24;
        text.color = style::textTitle;
        text.hAlign = HAlign::Center;
        text.vAlign = VAlign::Middle;
        rf.Draw().DrawText(titleAt(index), rect.Inset(12.0f, 12.0f, 12.0f, 12.0f), text);
      }
    }
    if (IsFocused() && index == focusIndex)
    {
      rf.Draw().StrokeRoundedRect(rect, itemRadius, 2.0f, style::focusRing);
    }
    ++m_visibleCount;
    if (m_lastVisible < 0) m_firstVisible = index;
    m_lastVisible = index;
  };

  if (axis == Axis::Vertical)
  {
    const float stride = itemHeight + gapY;
    const int firstRow = std::max(0, static_cast<int>(std::floor(m_scroll / stride)) - 1);
    const int lastRow =
        std::min(Rows() - 1,
                 static_cast<int>(std::ceil((m_scroll + inner.h) / stride)) + 1);
    const int first = firstRow * std::max(1, columns);
    const int last = std::min(itemCount - 1, (lastRow + 1) * std::max(1, columns) - 1);
    for (int i = first; i <= last; ++i) drawOne(i);
  }
  else
  {
    const float stride = itemWidth + gapX;
    const int first = std::max(0, static_cast<int>(std::floor(m_scroll / stride)) - 1);
    const int last = std::min(
        itemCount - 1, static_cast<int>(std::ceil((m_scroll + inner.w) / stride)) + 1);
    for (int i = first; i <= last; ++i) drawOne(i);
  }
}

void VirtualizingList::OnActivate()
{
  if (activateItem && focusIndex >= 0 && focusIndex < itemCount) activateItem(focusIndex);
}

bool VirtualizingList::OnDirection(Key key)
{
  if (itemCount <= 0) return false;
  int next = focusIndex;
  if (axis == Axis::Vertical)
  {
    const int columnsSafe = std::max(1, columns);
    const int col = focusIndex % columnsSafe;
    switch (key)
    {
    case Key::DPadUp:
    case Key::LeftThumbUp:
    case Key::Up:
      if (focusIndex - columnsSafe < 0) return false;
      next -= columnsSafe;
      break;
    case Key::DPadDown:
    case Key::LeftThumbDown:
    case Key::Down:
      if (focusIndex + columnsSafe >= itemCount) return false;
      next += columnsSafe;
      break;
    case Key::DPadLeft:
    case Key::LeftThumbLeft:
    case Key::Left:
      if (col == 0) return false;
      --next;
      break;
    case Key::DPadRight:
    case Key::LeftThumbRight:
    case Key::Right:
      if (col + 1 >= columnsSafe || focusIndex + 1 >= itemCount) return false;
      ++next;
      break;
    default:
      return false;
    }
  }
  else
  {
    switch (key)
    {
    case Key::DPadLeft:
    case Key::LeftThumbLeft:
    case Key::Left:
      if (focusIndex <= 0) return false;
      --next;
      break;
    case Key::DPadRight:
    case Key::LeftThumbRight:
    case Key::Right:
      if (focusIndex + 1 >= itemCount) return false;
      ++next;
      break;
    default:
      return false;
    }
  }

  if (next == focusIndex) return false;
  focusIndex = next;
  ScrollToItem(focusIndex);
  return true;
}

} // namespace ui
