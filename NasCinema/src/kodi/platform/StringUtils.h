// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 对应 Kodi xbmc/utils/StringUtils.h，归类 b（复制 + 最小补丁：只保留播放层用到的成员）。
//
// Format 的语义与 CLog::LogF 相同（{} 占位符，Kodi 用 fmt）；printf 风格的走 FormatV。

#include "kodi/platform/Format.h"

#include <cstdarg>
#include <string>
#include <vector>

namespace StringUtils
{
template<typename... Args>
std::string Format(const char* format, Args&&... args)
{
  std::string out;
  KodiCompat::FormatInto(out, format, std::forward<Args>(args)...);
  return out;
}

// printf 风格（Kodi 里有对应的 FormatV，少数底层代码用它）
std::string FormatV(const char* format, va_list args);

// 就地转小写（Kodi 的签名是 void ToLower(std::string&)）
void ToLower(std::string& str);

bool StartsWith(const std::string& str, const std::string& prefix);

// Kodi 的 EqualsNoCase 在 demux 里判 Content-Type 用得上
bool EqualsNoCase(const std::string& str1, const std::string& str2);

// 对应 Kodi StringUtils::Trim（去两端空白）与 Replace（就地替换）。
// 字幕解析（DVDSubtitleParserSubrip / DVDOverlayCodecText）要用，语义与上游一致。
std::string& Trim(std::string& str);
int Replace(std::string& str, const std::string& oldStr, const std::string& newStr);

// 按分隔符集合切分（Kodi ::Tokenize 的同一语义：跳过连续分隔符与首尾分隔符）。
// CDVDOverlayCodecSSA 用它把 ASS 包按行切开。返回值写入 tokens，函数无返回。
void Tokenize(const std::string& input, std::vector<std::string>& tokens,
              const std::string& delimiters);

// Kodi StringUtils::Split：按「整串分隔符」切分，连续分隔符产出空串（与 Tokenize 不同）；
// 空输入返回空 vector（Kodi SplitTo 同语义）。
// WebVTT 处理器切 CSS 选择器 / class 列表要用。
std::vector<std::string> Split(const std::string& input, const std::string& delimiter);

// Kodi StringUtils::CompareNoCase：<0 / 0 / >0（WebVTT 颜色名匹配用）。
int CompareNoCase(const std::string& str1, const std::string& str2);
} // namespace StringUtils
