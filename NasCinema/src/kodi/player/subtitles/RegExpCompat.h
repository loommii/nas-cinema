// SPDX-License-Identifier: GPL-2.0-or-later
//
// 外挂字幕解析器用的最小正则替身（对应 Kodi utils/RegExp 的 CRegExp 子集）。
//
// 为什么不用 Kodi 的 CRegExp：它是 pcre 的封装（651 行 .cpp），我们为四条固定模式
// 引一个 pcre 不划算；std::regex 的 ECMAScript 语法对这些模式语义相同。
// 为什么单独成文件：MicroDVD / MPL2 / VPlayer / SAMI 四个解析器共用同一套
// RegComp / RegFind / GetMatch，逐文件复制会把「模式串写法」的坑（POSIX `\[nh]`
// vs ECMAScript `\[nh\]`，见 DVDSubtitleTagSami.cpp 的说明）散到四处。
//
// 语义与 CRegExp 对齐的部分：
//   · RegComp 返回是否编译成功（std::regex 编译失败不抛，返回 false）；
//   · RegFind 返回首个匹配的起点字节偏移（没匹配返回 -1），匹配结果留到 GetMatch；
//   · GetMatch(n) 返回第 n 个捕获组（n=0 是整段匹配），失败返回空串。
//   · GetFindLen / GetSubCount：WebVTT 处理器要用（取 cue 设置串、判断捕获组个数）。
// 不实现的部分（四个外挂解析器 + WebVTT 都没用到）：caseless/utf8 模式、反向引用。
#pragma once

#include <regex>
#include <string>

class CRegExpCompat
{
public:
  explicit CRegExpCompat(bool caseless = false) : m_caseless(caseless) {}

  bool RegComp(const std::string& pattern)
  {
    try
    {
      m_regex = std::regex(pattern, m_caseless ? std::regex::ECMAScript | std::regex::icase
                                               : std::regex::ECMAScript);
    }
    catch (const std::regex_error&)
    {
      return false;
    }
    m_compiled = true;
    return true;
  }

  int RegFind(const std::string& text)
  {
    m_match = std::smatch();
    if (!m_compiled)
      return -1;
    std::smatch m;
    if (!std::regex_search(text, m, m_regex))
      return -1;
    m_match = m;
    return static_cast<int>(m.position(0));
  }

  // 首匹配的字节长度（WebVTT 用 `cueText.substr(GetFindLen(), ...)` 取 cue 设置串）。
  int GetFindLen() const { return m_match.empty() ? 0 : static_cast<int>(m_match.length(0)); }

  // 最高被命中的捕获组号（不含 0 号整段匹配，没命中返回 0）。
  // 对齐 Kodi CRegExp::GetSubCount（PCRE 的 rc - 1 = 最高被置位的组号，不是模式声明的组数）：
  // 可选组没参与匹配时不能把它算进去 —— WebVTT 的 `::cue(.red)` 取最后一个捕获组就是靠这个。
  int GetSubCount() const
  {
    int highest = 0;
    for (size_t i = 1; i < m_match.size(); ++i)
      if (m_match[i].matched)
        highest = static_cast<int>(i);
    return highest;
  }

  std::string GetMatch(size_t group) const
  {
    if (group >= m_match.size())
      return std::string();
    return m_match[group].str();
  }

private:
  bool m_caseless{false};
  bool m_compiled{false};
  std::regex m_regex;
  std::smatch m_match;
};
