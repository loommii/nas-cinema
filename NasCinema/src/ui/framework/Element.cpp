// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/framework/Element.h"

#include "ui/framework/Focus.h"
#include "ui/framework/RenderFrame.h"

#include <algorithm>

namespace ui
{

Element::Element(std::string id) : m_id(std::move(id)) {}

Element::~Element()
{
  // 子元素先于父元素析构；这里只清 parent 指针，避免父元素析构途中子元素回头访问悬空父指针。
  for (auto& child : m_children)
  {
    if (child) child->m_parent = nullptr;
  }
}

Element& Element::AddChild(std::unique_ptr<Element> child)
{
  if (!child) return *this;
  child->m_parent = this;
  m_children.push_back(std::move(child));
  return *m_children.back();
}

std::unique_ptr<Element> Element::DetachChild(Element& child)
{
  for (auto it = m_children.begin(); it != m_children.end(); ++it)
  {
    if (it->get() == &child)
    {
      std::unique_ptr<Element> out = std::move(*it);
      m_children.erase(it);
      out->m_parent = nullptr;
      return out;
    }
  }
  return nullptr;
}

Element* Element::FindById(std::string_view id)
{
  if (std::string_view(m_id) == id) return this;
  for (auto& child : m_children)
  {
    if (!child) continue;
    if (Element* found = child->FindById(id)) return found;
  }
  return nullptr;
}

Size Element::Measure(Size available, TextMetrics& tm)
{
  const float marginH = margin.left + margin.right;
  const float marginV = margin.top + margin.bottom;
  Size contentAvail{std::max(0.0f, available.w - marginH), std::max(0.0f, available.h - marginV)};
  if (width >= 0.0f) contentAvail.w = width;
  if (height >= 0.0f) contentAvail.h = height;

  const Size content = MeasureOverride(contentAvail, tm);
  float w = (width >= 0.0f) ? width : content.w;
  float h = (height >= 0.0f) ? height : content.h;
  w = std::clamp(w, minWidth, maxWidth);
  h = std::clamp(h, minHeight, maxHeight);
  m_desired = Size{w + marginH, h + marginV};
  return m_desired;
}

void Element::Arrange(Rect cell)
{
  const float marginH = margin.left + margin.right;
  const float marginV = margin.top + margin.bottom;
  const float slotW = std::max(0.0f, cell.w - marginH);
  const float slotH = std::max(0.0f, cell.h - marginV);

  float w = (width >= 0.0f) ? width
                            : (hAlign == HAlign::Stretch ? slotW
                                                         : std::max(0.0f, m_desired.w - marginH));
  float h = (height >= 0.0f) ? height
                             : (vAlign == VAlign::Stretch ? slotH
                                                          : std::max(0.0f, m_desired.h - marginV));
  w = std::clamp(w, minWidth, maxWidth);
  h = std::clamp(h, minHeight, maxHeight);

  float x = cell.x + margin.left;
  if (hAlign == HAlign::Center) x += (slotW - w) * 0.5f;
  else if (hAlign == HAlign::Right) x += slotW - w;

  float y = cell.y + margin.top;
  if (vAlign == VAlign::Middle) y += (slotH - h) * 0.5f;
  else if (vAlign == VAlign::Bottom) y += slotH - h;

  m_bounds = Rect{x, y, w, h};
  ArrangeOverride(m_bounds);
}

bool Element::IsVisible() const
{
  if (!visible) return false;
  // 父链也参与可见性：隐藏一个容器等于隐藏整棵子树。
  return m_parent == nullptr || m_parent->IsVisible();
}

void Element::RegisterFocus(FocusManager& focus)
{
  for (auto& child : m_children)
  {
    if (child) child->RegisterFocus(focus);
  }
}

void Element::Render(RenderFrame& rf)
{
  if (!IsVisible()) return;

  const bool clip = clipToBounds && !m_bounds.IsEmpty();
  if (clip) rf.Draw().PushClip(m_bounds);

  if (hasBackground)
  {
    if (backgroundRadius > 0.0f)
      rf.Draw().FillRoundedRect(m_bounds, backgroundRadius, background);
    else
      rf.Draw().FillRect(m_bounds, background);
  }

  RenderSelf(rf);
  RenderChildren(rf);

  if (clip) rf.Draw().PopClip();
}

void Element::RenderChildren(RenderFrame& rf)
{
  for (auto& child : m_children)
  {
    if (child) child->Render(rf);
  }
}

Rect Element::InnerRect() const
{
  return m_bounds.Inset(padding.left, padding.top, padding.right, padding.bottom);
}

void Control::RegisterFocus(FocusManager& focus)
{
  if (focusable && enabled && IsVisible()) focus.AddControl(*this);
  Element::RegisterFocus(focus);
}

} // namespace ui
