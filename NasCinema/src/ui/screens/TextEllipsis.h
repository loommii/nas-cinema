// SPDX-License-Identifier: AGPL-3.0-or-later
// 中间省略：对应官方布局里 `android:ellipsize="middle"`（保留头尾，省略号居中）。
//
// DWrite 的 trimming 只有尾部省略；中间省略在布局/绘制前用 TextMetrics 算好成品字符串，
// 绘制时用 `Overflow::Clip`（同 TextWrap.h 的折行）。切法照 Android `StaticLayout` 的
// `TruncateAt.MIDDLE`：尾段最多占「可用宽 − 省略号」的一半，头段吃剩余宽度。
#pragma once

#include "ui/framework/RenderFrame.h"

#include <string>
#include <string_view>
#include <vector>

namespace ui::screens
{

inline void EllipsizeMiddle(TextMetrics& tm, std::wstring_view text, TextStyle const& style,
                            float width, std::wstring& out)
{
  out.clear();
  if (width <= 0.0f || text.empty()) return;
  if (tm.MeasureText(text, style).w <= width)
  {
    out.assign(text);
    return;
  }

  constexpr wchar_t kEllipsis = L'\u2026';
  const std::wstring_view ellipsis(&kEllipsis, 1);
  const float ellipsisW = tm.MeasureText(ellipsis, style).w;
  if (width <= ellipsisW)
  {
    out.assign(ellipsis);
    return;
  }

  // 按码点切：UTF-16 代理对不能拆开，否则会画出孤立的半个代理。
  std::vector<size_t> cuts;
  cuts.reserve(text.size() + 1);
  for (size_t i = 0; i < text.size(); ++i)
  {
    cuts.push_back(i);
    if (text[i] >= 0xD800 && text[i] <= 0xDBFF && i + 1 < text.size() && text[i + 1] >= 0xDC00 &&
        text[i + 1] <= 0xDFFF)
      ++i;
  }
  cuts.push_back(text.size());
  const size_t cp = cuts.size() - 1;

  auto withEllipsis = [&](std::wstring_view tail) {
    std::wstring probe(ellipsis);
    probe += tail;
    return tm.MeasureText(probe, style).w;
  };

  // 尾段：先按「可用宽 − 省略号」的一半取最长后缀，再确认「… + 尾段」本身不超整宽。
  const float tailBudget = (width - ellipsisW) * 0.5f;
  auto suffixWidth = [&](size_t len) {
    return tm.MeasureText(text.substr(cuts[cp - len]), style).w;
  };
  size_t lo = 0;
  size_t hi = cp;
  while (lo < hi)
  {
    const size_t mid = (lo + hi + 1) / 2;
    if (suffixWidth(mid) <= tailBudget)
      lo = mid;
    else
      hi = mid - 1;
  }
  size_t tailCp = lo;
  while (tailCp > 0 && withEllipsis(text.substr(cuts[cp - tailCp])) > width) --tailCp;
  const std::wstring_view tail = text.substr(cuts[cp - tailCp]);

  // 头段：吃掉剩余宽度；连同省略号与尾段一起量，保证成品总宽不超过 width。
  lo = 0;
  hi = cp - tailCp;
  while (lo < hi)
  {
    const size_t mid = (lo + hi + 1) / 2;
    std::wstring probe(text.substr(0, cuts[mid]));
    probe += kEllipsis;
    probe += tail;
    if (tm.MeasureText(probe, style).w <= width)
      lo = mid;
    else
      hi = mid - 1;
  }
  out.assign(text.substr(0, cuts[lo]));
  out += kEllipsis;
  out += tail;
}

} // namespace ui::screens
