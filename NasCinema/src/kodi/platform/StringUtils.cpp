// SPDX-License-Identifier: GPL-2.0-or-later
// 对应 Kodi xbmc/utils/StringUtils.cpp，归类 b（复制 + 最小补丁：只保留用到的函数）。

#include "kodi/platform/StringUtils.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

namespace StringUtils
{
std::string FormatV(const char* format, va_list args)
{
  if (!format)
    return std::string();

  va_list copy;
  va_copy(copy, args);
  const int needed = std::vsnprintf(nullptr, 0, format, copy);
  va_end(copy);

  if (needed <= 0)
    return std::string();

  std::vector<char> buffer(static_cast<size_t>(needed) + 1, '\0');
  std::vsnprintf(buffer.data(), buffer.size(), format, args);
  return std::string(buffer.data(), static_cast<size_t>(needed));
}

void ToLower(std::string& str)
{
  std::transform(str.begin(), str.end(), str.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
}

bool StartsWith(const std::string& str, const std::string& prefix)
{
  return str.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), str.begin());
}

bool EqualsNoCase(const std::string& str1, const std::string& str2)
{
  if (str1.size() != str2.size())
    return false;
  for (size_t i = 0; i < str1.size(); ++i)
  {
    if (std::tolower(static_cast<unsigned char>(str1[i])) !=
        std::tolower(static_cast<unsigned char>(str2[i])))
      return false;
  }
  return true;
}

std::string& Trim(std::string& str)
{
  // Kodi 的默认空白集（StringUtils::Trim 无参版本）：
  // " \t\r\n\f\v"（isspace 语义，ASCII 部分）
  const char* const whitespace = " \t\r\n\f\v";
  const size_t first = str.find_first_not_of(whitespace);
  if (first == std::string::npos)
  {
    str.clear();
    return str;
  }
  const size_t last = str.find_last_not_of(whitespace);
  str = str.substr(first, last - first + 1);
  return str;
}

int Replace(std::string& str, const std::string& oldStr, const std::string& newStr)
{
  if (oldStr.empty())
    return 0;

  int count = 0;
  size_t pos = 0;
  while ((pos = str.find(oldStr, pos)) != std::string::npos)
  {
    str.replace(pos, oldStr.size(), newStr);
    pos += newStr.size();
    ++count;
  }
  return count;
}

void Tokenize(const std::string& input, std::vector<std::string>& tokens,
              const std::string& delimiters)
{
  tokens.clear();
  std::string::size_type dataPos = input.find_first_not_of(delimiters);
  while (dataPos != std::string::npos)
  {
    const std::string::size_type nextDelimPos = input.find_first_of(delimiters, dataPos);
    tokens.push_back(input.substr(dataPos, nextDelimPos - dataPos));
    dataPos = input.find_first_not_of(delimiters, nextDelimPos);
  }
}

// Kodi StringUtils::Split：按「单个分隔符串」切分，与 Tokenize 的字符集合语义不同 ——
// 连续分隔符会产出空串（WebVTT 用 `Split(line, ',')` 切 CSS 选择器与 `Split(x, ".")` 切 class）。
std::vector<std::string> Split(const std::string& input, const std::string& delimiter)
{
  std::vector<std::string> tokens;
  if (input.empty())
    return tokens; // 与 Kodi SplitTo 一致：空输入返回空结果，不是 {""}
  if (delimiter.empty())
  {
    tokens.push_back(input);
    return tokens;
  }
  std::string::size_type start = 0;
  for (;;)
  {
    const std::string::size_type pos = input.find(delimiter, start);
    if (pos == std::string::npos)
    {
      tokens.push_back(input.substr(start));
      break;
    }
    tokens.push_back(input.substr(start, pos - start));
    start = pos + delimiter.size();
  }
  return tokens;
}

// Kodi StringUtils::CompareNoCase：返回 <0 / 0 / >0（这里按字节小写比较，足够 WebVTT 颜色名用）。
int CompareNoCase(const std::string& str1, const std::string& str2)
{
  const std::string::size_type len = std::min(str1.size(), str2.size());
  for (std::string::size_type i = 0; i < len; ++i)
  {
    const int c1 = std::tolower(static_cast<unsigned char>(str1[i]));
    const int c2 = std::tolower(static_cast<unsigned char>(str2[i]));
    if (c1 != c2)
      return c1 < c2 ? -1 : 1;
  }
  if (str1.size() == str2.size())
    return 0;
  return str1.size() < str2.size() ? -1 : 1;
}
} // namespace StringUtils
