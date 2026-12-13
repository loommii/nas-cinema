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
} // namespace StringUtils
