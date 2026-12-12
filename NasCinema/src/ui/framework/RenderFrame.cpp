// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/framework/RenderFrame.h"

#include <utility>

namespace ui
{

void RenderFrame::ResetCache()
{
  m_measureCache.clear();
  m_ellipsizeCache.clear();
  m_measureCalls = 0;
  m_measureHits = 0;
  m_ellipsizeCalls = 0;
}

Size RenderFrame::MeasureText(std::wstring_view text, TextStyle const& style)
{
  ++m_measureCalls;
  MeasureKey key{std::wstring(text), style.size, style.weight};
  auto it = m_measureCache.find(key);
  if (it != m_measureCache.end())
  {
    ++m_measureHits;
    return it->second;
  }
  const Size size = m_dc.MeasureText(text, style);
  m_measureCache.emplace(std::move(key), size);
  return size;
}

void RenderFrame::Ellipsize(std::wstring_view text, TextStyle const& style, float width,
                            std::wstring& out)
{
  ++m_ellipsizeCalls;
  EllipsizeKey key{std::wstring(text), style.size, style.weight, width,
                   static_cast<int>(style.overflow)};
  auto it = m_ellipsizeCache.find(key);
  if (it != m_ellipsizeCache.end())
  {
    out = it->second;
    return;
  }
  m_dc.Ellipsize(text, style, width, out);
  m_ellipsizeCache.emplace(std::move(key), out);
}

} // namespace ui
