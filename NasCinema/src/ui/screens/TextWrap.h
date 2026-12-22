// SPDX-License-Identifier: AGPL-3.0-or-later
// 正文按宽度折行：中文按字断行、连续 ASCII 可见字符（fnOS、SHA-256、https://）不拆开、
// 行首不留标点、行尾不留左括号/左引号；`\n` 分段（空行保留）。
//
// 为什么不用 DWrite 的 Wrap：`TextMetrics` 只提供不换行的单行测量（MeasureText/Ellipsize），
// 拿不到「按宽度折行后的高度」；离线自测的 TextMetrics 也只有这两个函数。这里用单行测量做
// 逐单元贪心，隐私政策页与简介弹窗（dialog_profile）共用这一份，避免两处规则漂移。
#pragma once

#include "ui/framework/RenderFrame.h"

#include <algorithm>
#include <cwchar>
#include <string>
#include <vector>

namespace ui::screens
{

inline std::vector<std::wstring> WrapTextLines(TextMetrics& tm, std::wstring const& text,
                                               TextStyle const& style, float width)
{
  std::vector<std::wstring> lines;
  if (text.empty() || width <= 0.0f) return lines;
  static wchar_t const* kNoLineStart = L"，。、；：！？）》」』】”’…";
  static wchar_t const* kNoLineEnd = L"（《「『【“‘";

  size_t paraStart = 0;
  while (paraStart <= text.size())
  {
    size_t paraEnd = text.find(L'\n', paraStart);
    if (paraEnd == std::wstring::npos) paraEnd = text.size();
    std::wstring para = text.substr(paraStart, paraEnd - paraStart);
    if (!para.empty() && para.back() == L'\r') para.pop_back();
    if (para.empty())
    {
      lines.emplace_back();
    }
    else
    {
      // 切成「不可拆单元」：ASCII 可见字符连续段为一个单元，其余每个字符一个单元（空格并入前一个）。
      struct Unit
      {
        std::wstring text;
        bool space = false;
      };
      std::vector<Unit> units;
      for (size_t i = 0; i < para.size();)
      {
        const wchar_t ch = para[i];
        if (ch == L' ')
        {
          if (!units.empty()) units.back().space = true;
          ++i;
          continue;
        }
        if (ch >= 0x21 && ch <= 0x7E)
        {
          std::wstring word;
          while (i < para.size() && para[i] >= 0x21 && para[i] <= 0x7E) word.push_back(para[i++]);
          units.push_back(Unit{std::move(word), false});
          continue;
        }
        units.push_back(Unit{std::wstring(1, ch), false});
        ++i;
      }
      std::wstring line;
      auto flush = [&]() {
        while (!line.empty() && line.back() == L' ') line.pop_back();
        lines.push_back(line);
        line.clear();
      };
      for (Unit const& unit : units)
      {
        std::wstring candidate = line;
        candidate += unit.text;
        bool fits = line.empty() || tm.MeasureText(candidate, style).w <= width;
        if (!fits && unit.text.size() == 1 && std::wcschr(kNoLineStart, unit.text[0]) != nullptr)
          fits = true;  // 避头：标点硬留在本行行尾
        if (!fits && !line.empty() && std::wcschr(kNoLineEnd, line.back()) != nullptr)
        {
          // 避尾：行尾是左括号/左引号 → 带到下一行（连同它前面的内容一起判断太复杂，只带这一个字符）。
          wchar_t carry = line.back();
          line.pop_back();
          flush();
          line.push_back(carry);
          candidate = line + unit.text;
          fits = tm.MeasureText(candidate, style).w <= width;
        }
        if (fits)
        {
          line = std::move(candidate);
        }
        else
        {
          flush();
          line = unit.text;
        }
        if (unit.space && !line.empty()) line.push_back(L' ');
      }
      if (!line.empty()) flush();
    }
    if (paraEnd == text.size()) break;
    paraStart = paraEnd + 1;
  }
  return lines;
}

} // namespace ui::screens
