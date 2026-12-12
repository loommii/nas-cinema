// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// 日志/字符串格式化，供 CLog::Log / CLog::LogF / StringUtils::Format 共用。归类 c（重写）。
//
// 两套风格都要支持：既有 Kodi 原文（`{}`，utils/log.h:89-96 里 CLog::Log 本身就是 fmt 模板），
// 也有 printf 风格的既有调用（`%d/%s/%.3f`）：
//   · FormatInto(out, fmt, args...)  —— `{}` / `{:spec}` 顺序占位（std::format 语义子集）
//   · PrintfInto(out, fmt, args...)  —— `%d/%s/%u/%zu/%x/%X/%.3f/%08X/%p/%%`（printf 语义子集）
//   · FormatAnyInto(out, fmt, args...) —— 自动判定：出现 `{`+`}`/`:` 走 fmt，否则看有没有 `%` 转换
//
// 支持范围（够用即可，遇到不支持的按默认格式输出该值，不崩、不断行）：
//   fmt：  [[fill]align][sign][#][0][width][.precision][type]，
//          type ∈ d/x/X/o/f/F/e/E/g/G/s/p，无 type 时按参数类型取默认（整数→d，浮点→g，字符串→s）
//   printf： flags `-+ 0#`、width、`.precision`、长度修饰（l/ll/h/hh/z/j/t/L 忽略并统一按最宽类型传）、
//          转换 ∈ d i u o x X c s f F e E g G a A p %
// 已知不支持：fmt 的 `{0}` 位置参数（按顺序替换）、宽度 > 200（会被钳到 200）、
//            `{:,}` 千分位、`{:b}` 二进制、printf 的 `*` 动态宽度。

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>

namespace KodiCompat
{
// 单字段最大宽度 / 单次转换的临时缓冲上限：防手滑写出 `{:10000}` 这种把日志撑爆的格式串。
constexpr int kMaxFieldWidth = 200;
constexpr size_t kConvScratch = 512;

// ---------------------------------------------------------------- fmt 说明符（{}）

struct FmtSpec
{
  bool hasAlign{false};
  char align{'>'}; // '<' '>' '^'
  char fill{' '};
  char sign{'\0'}; // '+' '-' ' '
  bool alt{false}; // '#'
  bool zero{false};
  int width{-1};
  int precision{-1};
  char type{'\0'};
};

inline FmtSpec ParseFmtSpec(const std::string& raw)
{
  FmtSpec s;
  size_t i = 0;

  // [[fill]align]
  if (raw.size() >= 2 && (raw[1] == '<' || raw[1] == '>' || raw[1] == '^'))
  {
    s.fill = raw[0];
    s.align = raw[1];
    s.hasAlign = true;
    i = 2;
  }
  else if (!raw.empty() && (raw[0] == '<' || raw[0] == '>' || raw[0] == '^'))
  {
    s.align = raw[0];
    s.hasAlign = true;
    i = 1;
  }

  if (i < raw.size() && (raw[i] == '+' || raw[i] == '-' || raw[i] == ' '))
  {
    s.sign = raw[i];
    ++i;
  }
  if (i < raw.size() && raw[i] == '#')
  {
    s.alt = true;
    ++i;
  }
  if (i < raw.size() && raw[i] == '0')
  {
    s.zero = true;
    ++i;
  }

  while (i < raw.size() && raw[i] >= '0' && raw[i] <= '9')
  {
    if (s.width < 0)
      s.width = 0;
    s.width = s.width * 10 + (raw[i] - '0');
    ++i;
  }
  if (i < raw.size() && raw[i] == '.')
  {
    ++i;
    s.precision = 0;
    while (i < raw.size() && raw[i] >= '0' && raw[i] <= '9')
    {
      s.precision = s.precision * 10 + (raw[i] - '0');
      ++i;
    }
  }
  if (i < raw.size())
    s.type = raw[i];

  if (s.width > kMaxFieldWidth)
    s.width = kMaxFieldWidth;
  return s;
}

// 按 width/align/fill 补位（零填充交给 snprintf，不走这里）
inline void AppendPadded(std::string& out, const std::string& text, const FmtSpec& spec)
{
  if (spec.width < 0 || static_cast<int>(text.size()) >= spec.width)
  {
    out += text;
    return;
  }

  const size_t pad = static_cast<size_t>(spec.width - static_cast<int>(text.size()));
  const char fill = spec.hasAlign ? spec.fill : ' ';
  const char align = spec.hasAlign ? spec.align : '>';

  if (align == '>')
  {
    out.append(pad, fill);
    out += text;
  }
  else if (align == '^')
  {
    const size_t left = pad / 2;
    out.append(left, fill);
    out += text;
    out.append(pad - left, fill);
  }
  else
  {
    out += text;
    out.append(pad, fill);
  }
}

// 拼 snprintf 用的单转换格式串。conv 形如 "lld"/"llu"/"llx"/"f"/"s"/"p"。
inline std::string BuildConvSpec(const FmtSpec& s, const char* conv)
{
  std::string f = "%";
  if (s.sign)
    f += s.sign;
  if (s.alt)
    f += '#';
  if (s.zero && !s.hasAlign)
    f += '0';
  if (!s.hasAlign && s.width > 0)
    f += std::to_string(s.width);
  if (s.precision >= 0)
  {
    f += '.';
    f += std::to_string(s.precision);
  }
  f += conv;
  return f;
}

template<typename T>
inline void ConvAppend(std::string& out, const std::string& convSpec, T value)
{
  char buf[kConvScratch];
  const int n = std::snprintf(buf, sizeof(buf), convSpec.c_str(), value);
  if (n <= 0)
    return;
  if (static_cast<size_t>(n) < sizeof(buf))
    out.append(buf, static_cast<size_t>(n));
  else
    out.append(buf); // 被截断：snprintf 已按 sizeof(buf) 截过
}

// 按 FmtSpec 的 align/fill 补位：有显式对齐时宽度交给 AppendPadded，
// 其余情况（含零填充）交给 snprintf（见 BuildConvSpec）。
template<typename T>
inline void ConvAppendSpec(std::string& out, const FmtSpec& s, const std::string& convSpec, T value)
{
  if (s.hasAlign && s.width > 0)
  {
    std::string tmp;
    ConvAppend(tmp, convSpec, value);
    AppendPadded(out, tmp, s);
  }
  else
  {
    ConvAppend(out, convSpec, value);
  }
}

// ---------------------------------------------------------------- 值 → 文本（fmt）

inline void AppendInteger(std::string& out, const FmtSpec& s, long long v)
{
  switch (s.type)
  {
    case 'x':
      ConvAppendSpec(out, s, BuildConvSpec(s, "llx"), static_cast<unsigned long long>(v));
      return;
    case 'X':
      ConvAppendSpec(out, s, BuildConvSpec(s, "llX"), static_cast<unsigned long long>(v));
      return;
    case 'o':
      ConvAppendSpec(out, s, BuildConvSpec(s, "llo"), static_cast<unsigned long long>(v));
      return;
    case 'f':
    case 'F':
    case 'e':
    case 'E':
    case 'g':
    case 'G':
    {
      const char conv[2] = {s.type, '\0'};
      ConvAppendSpec(out, s, BuildConvSpec(s, conv), static_cast<double>(v));
      return;
    }
    default:
      ConvAppendSpec(out, s, BuildConvSpec(s, "lld"), v);
      return;
  }
}

inline void AppendUnsigned(std::string& out, const FmtSpec& s, unsigned long long v)
{
  switch (s.type)
  {
    case 'X':
      ConvAppendSpec(out, s, BuildConvSpec(s, "llX"), v);
      return;
    case 'o':
      ConvAppendSpec(out, s, BuildConvSpec(s, "llo"), v);
      return;
    case 'x':
      ConvAppendSpec(out, s, BuildConvSpec(s, "llx"), v);
      return;
    case 'f':
    case 'F':
    case 'e':
    case 'E':
    case 'g':
    case 'G':
    {
      const char conv[2] = {s.type, '\0'};
      ConvAppendSpec(out, s, BuildConvSpec(s, conv), static_cast<double>(v));
      return;
    }
    default:
      ConvAppendSpec(out, s, BuildConvSpec(s, "llu"), v);
      return;
  }
}

inline void AppendFloat(std::string& out, const FmtSpec& s, double v)
{
  switch (s.type)
  {
    case 'f':
    case 'F':
    case 'e':
    case 'E':
    case 'g':
    case 'G':
    {
      const char conv[2] = {s.type, '\0'};
      ConvAppendSpec(out, s, BuildConvSpec(s, conv), v);
      return;
    }
    case 'd':
    case 'x':
    case 'X':
    case 'o':
      // 类型不匹配：退回整数语义（fmt 会编译失败，这里只求不崩）
      AppendInteger(out, s, static_cast<long long>(v));
      return;
    default:
      // 无 type：std::format 的 `{}` 对浮点是「最短往返」，%g 最接近（6 位有效数字）
      ConvAppendSpec(out, s, BuildConvSpec(s, "g"), v);
      return;
  }
}

inline void AppendText(std::string& out, const FmtSpec& s, const char* text)
{
  if (!text)
    text = "(null)";
  ConvAppendSpec(out, s, BuildConvSpec(s, "s"), text);
}

// 宽字符串 → UTF-8（不依赖 windows.h，平台层之外也能用）。覆盖 BMP + 代理对。
inline void AppendWideAsUtf8(std::string& out, const std::wstring& v)
{
  auto put = [&out](uint32_t cp) {
    if (cp < 0x80)
      out += static_cast<char>(cp);
    else if (cp < 0x800)
    {
      out += static_cast<char>(0xC0 | (cp >> 6));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    else if (cp < 0x10000)
    {
      out += static_cast<char>(0xE0 | (cp >> 12));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    else
    {
      out += static_cast<char>(0xF0 | (cp >> 18));
      out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
  };

  for (size_t i = 0; i < v.size(); ++i)
  {
    uint32_t cp = static_cast<uint32_t>(v[i]);
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < v.size())
    {
      const uint32_t lo = static_cast<uint32_t>(v[i + 1]);
      if (lo >= 0xDC00 && lo <= 0xDFFF)
      {
        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
        ++i;
      }
      else
        cp = 0xFFFD;
    }
    else if (cp >= 0xDC00 && cp <= 0xDFFF)
      cp = 0xFFFD;

    put(cp);
  }
}

inline void AppendText(std::string& out, const FmtSpec& s, const std::string& text)
{
  AppendText(out, s, text.c_str());
}

inline void AppendText(std::string& out, const FmtSpec& s, const std::wstring& text)
{
  std::string utf8;
  utf8.reserve(text.size());
  AppendWideAsUtf8(utf8, text);
  AppendText(out, s, utf8.c_str());
}

inline void AppendPointer(std::string& out, const FmtSpec& s, const void* v)
{
  ConvAppendSpec(out, s, BuildConvSpec(s, "p"), v);
}

// 保持旧名字：其它模块可能直接调用 FormatValue(out, spec, value)
inline void FormatValue(std::string& out, const std::string& spec, long long v)
{
  AppendInteger(out, ParseFmtSpec(spec), v);
}
inline void FormatValue(std::string& out, const std::string& spec, const char* v)
{
  AppendText(out, ParseFmtSpec(spec), v);
}
inline void FormatValue(std::string& out, const std::string& spec, const std::string& v)
{
  AppendText(out, ParseFmtSpec(spec), v);
}
inline void FormatValue(std::string& out, const std::string& spec, double v)
{
  AppendFloat(out, ParseFmtSpec(spec), v);
}
inline void FormatValue(std::string& out, const std::string& spec, bool v)
{
  FmtSpec s = ParseFmtSpec(spec);
  if (s.type == '\0' || s.type == 's')
    AppendText(out, s, v ? "true" : "false");
  else
    AppendInteger(out, s, v ? 1 : 0);
}
inline void FormatValue(std::string& out, const std::string& spec, const void* v)
{
  AppendPointer(out, ParseFmtSpec(spec), v);
}
inline void FormatValue(std::string& out, const std::string& spec, const std::wstring& v)
{
  AppendText(out, ParseFmtSpec(spec), v);
}

template<typename T>
void FormatValueAuto(std::string& out, const std::string& rawSpec, T&& value)
{
  using U = std::decay_t<T>;
  const FmtSpec spec = ParseFmtSpec(rawSpec);

  if constexpr (std::is_same_v<U, bool>)
    FormatValue(out, rawSpec, static_cast<bool>(value));
  else if constexpr (std::is_enum_v<U>)
    AppendInteger(out, spec, static_cast<long long>(static_cast<std::underlying_type_t<U>>(value)));
  else if constexpr (std::is_integral_v<U>)
  {
    if constexpr (std::is_signed_v<U>)
      AppendInteger(out, spec, static_cast<long long>(value));
    else
      AppendUnsigned(out, spec, static_cast<unsigned long long>(value));
  }
  else if constexpr (std::is_floating_point_v<U>)
    AppendFloat(out, spec, static_cast<double>(value));
  else if constexpr (std::is_same_v<U, std::string>)
    AppendText(out, spec, value);
  else if constexpr (std::is_same_v<U, std::wstring>)
    AppendText(out, spec, value);
  else if constexpr (std::is_convertible_v<U, const char*>)
    AppendText(out, spec, static_cast<const char*>(value));
  else if constexpr (std::is_pointer_v<U>)
    AppendPointer(out, spec, static_cast<const void*>(value));
  else
    AppendInteger(out, spec, static_cast<long long>(value)); // 兜底
}

// ---------------------------------------------------------------- `{}` 占位替换

inline void FormatInto(std::string& out, const char* fmt)
{
  if (!fmt)
    return;
  for (const char* p = fmt; *p; ++p)
  {
    if (p[0] == '{' && p[1] == '{')
    {
      out += '{';
      ++p;
    }
    else if (p[0] == '}' && p[1] == '}')
    {
      out += '}';
      ++p;
    }
    else
      out += *p;
  }
}

template<typename T, typename... Rest>
void FormatInto(std::string& out, const char* fmt, T&& value, Rest&&... rest)
{
  if (!fmt)
    return;

  for (const char* p = fmt; *p; ++p)
  {
    if (p[0] == '{' && p[1] == '{')
    {
      out += '{';
      ++p;
      continue;
    }
    if (p[0] == '}' && p[1] == '}')
    {
      out += '}';
      ++p;
      continue;
    }
    if (p[0] == '{')
    {
      const char* close = std::strchr(p + 1, '}');
      if (!close)
      {
        out += p; // 格式串残缺：原样输出余下部分
        return;
      }
      std::string spec;
      if (close > p + 1 && *(p + 1) == ':')
        spec.assign(p + 2, close);
      else if (close > p + 1)
        spec.assign(p + 1, close); // 极少见的 `{0}` 写法，按无说明处理

      FormatValueAuto(out, spec, std::forward<T>(value));
      FormatInto(out, close + 1, std::forward<Rest>(rest)...);
      return;
    }
    out += *p;
  }
  // 还剩参数但没有占位符：丢弃（与 fmt 不同，但不会崩；日志只少几个值）
}

// ---------------------------------------------------------------- printf 风格（%）

namespace detail
{
inline bool IsPrintfConv(char c)
{
  switch (c)
  {
    case 'd':
    case 'i':
    case 'u':
    case 'o':
    case 'x':
    case 'X':
    case 'c':
    case 's':
    case 'f':
    case 'F':
    case 'e':
    case 'E':
    case 'g':
    case 'G':
    case 'a':
    case 'A':
    case 'p':
      return true;
    default:
      return false;
  }
}

// 从 '%' 之后解析 flags/width/precision/长度修饰，返回转换字符所在位置（没找到返回 nullptr）
inline const char* FindConv(const char* p)
{
  while (*p && (std::strchr("-+ 0#", *p) != nullptr))
    ++p;
  while (*p >= '0' && *p <= '9')
    ++p;
  if (*p == '.')
  {
    ++p;
    while (*p >= '0' && *p <= '9')
      ++p;
  }
  // 长度修饰一律忽略（统一按最宽类型传参）
  while (*p && std::strchr("lhqjztL", *p) != nullptr)
    ++p;
  return (*p && IsPrintfConv(*p)) ? p : nullptr;
}

struct PrintfSpec
{
  std::string flags; // "-+ 0#" 原样保存
  int width{-1};
  int precision{-1};
  char conv{'\0'};
};

inline PrintfSpec ParsePrintfSpec(const char* p, const char* convPos)
{
  PrintfSpec s;
  s.conv = *convPos;
  for (const char* q = p; q < convPos; ++q)
  {
    if (std::strchr("-+ 0#", *q) != nullptr)
      s.flags += *q;
    else if (*q >= '1' && *q <= '9')
    {
      if (s.width < 0)
        s.width = 0;
      s.width = s.width * 10 + (*q - '0');
    }
    else if (*q == '.')
    {
      s.precision = 0;
      for (const char* r = q + 1; r < convPos && *r >= '0' && *r <= '9'; ++r)
        s.precision = s.precision * 10 + (*r - '0');
    }
  }
  if (s.width > kMaxFieldWidth)
    s.width = kMaxFieldWidth;
  return s;
}

inline std::string BuildPrintfSpec(const PrintfSpec& s, const char* conv)
{
  std::string f = "%";
  f += s.flags;
  if (s.width > 0) // 宽度必须输出，否则 %08X / %6.3f 会丢掉补位
    f += std::to_string(s.width);
  if (s.precision >= 0)
  {
    f += '.';
    f += std::to_string(s.precision);
  }
  f += conv;
  return f;
}

template<typename T>
inline bool PrintfInteger(std::string& out, const PrintfSpec& s, T v)
{
  switch (s.conv)
  {
    case 'd':
    case 'i':
      ConvAppend(out, BuildPrintfSpec(s, "lld"), static_cast<long long>(v));
      return true;
    case 'u':
      ConvAppend(out, BuildPrintfSpec(s, "llu"), static_cast<unsigned long long>(v));
      return true;
    case 'o':
      ConvAppend(out, BuildPrintfSpec(s, "llo"), static_cast<unsigned long long>(v));
      return true;
    case 'x':
      ConvAppend(out, BuildPrintfSpec(s, "llx"), static_cast<unsigned long long>(v));
      return true;
    case 'X':
      ConvAppend(out, BuildPrintfSpec(s, "llX"), static_cast<unsigned long long>(v));
      return true;
    case 'c':
      ConvAppend(out, BuildPrintfSpec(s, "c"), static_cast<int>(v));
      return true;
    case 'f':
    case 'F':
    case 'e':
    case 'E':
    case 'g':
    case 'G':
    case 'a':
    case 'A':
    {
      const char c2[2] = {s.conv, '\0'};
      ConvAppend(out, BuildPrintfSpec(s, c2), static_cast<double>(v));
      return true;
    }
    default:
      return false;
  }
}

template<typename T>
inline void PrintfOne(std::string& out, const PrintfSpec& s, T&& value)
{
  using U = std::decay_t<T>;

  if constexpr (std::is_same_v<U, bool>)
  {
    if (!PrintfInteger(out, s, static_cast<int>(value ? 1 : 0)))
      AppendText(out, FmtSpec{}, value ? "true" : "false");
  }
  else if constexpr (std::is_enum_v<U>)
    PrintfInteger(out, s, static_cast<long long>(static_cast<std::underlying_type_t<U>>(value)));
  else if constexpr (std::is_integral_v<U>)
  {
    if constexpr (std::is_signed_v<U>)
      PrintfInteger(out, s, static_cast<long long>(value));
    else
      PrintfInteger(out, s, static_cast<unsigned long long>(value));
  }
  else if constexpr (std::is_floating_point_v<U>)
  {
    char conv[2] = {s.conv, '\0'};
    if (std::strchr("fFeEgGaA", s.conv) != nullptr)
      ConvAppend(out, BuildPrintfSpec(s, conv), static_cast<double>(value));
    else
    {
      FmtSpec fs; // %d 给了浮点：退回默认浮点格式，不崩
      AppendFloat(out, fs, static_cast<double>(value));
    }
  }
  else if constexpr (std::is_same_v<U, std::string>)
    AppendText(out, FmtSpec{}, value);
  else if constexpr (std::is_same_v<U, std::wstring>)
    AppendText(out, FmtSpec{}, value);
  else if constexpr (std::is_convertible_v<U, const char*>)
    AppendText(out, FmtSpec{}, static_cast<const char*>(value));
  else if constexpr (std::is_pointer_v<U>)
    ConvAppend(out, BuildPrintfSpec(s, "p"), static_cast<const void*>(value));
  else
    PrintfInteger(out, s, static_cast<long long>(value));
}

inline void PrintfInto(std::string& out, const char* fmt)
{
  if (!fmt)
    return;
  for (const char* p = fmt; *p; ++p)
  {
    if (p[0] == '%' && p[1] == '%')
    {
      out += '%';
      ++p;
    }
    else
      out += *p;
  }
}

// 说明符与参数类型不匹配（如 %s 给了整数）时：不吞掉，退化成「说明符原文 + 参数默认文本」
template<typename T, typename... Rest>
void PrintfInto(std::string& out, const char* fmt, T&& value, Rest&&... rest)
{
  if (!fmt)
    return;

  for (const char* p = fmt; *p; ++p)
  {
    if (p[0] == '%' && p[1] == '%')
    {
      out += '%';
      ++p;
      continue;
    }
    if (p[0] == '%')
    {
      const char* convPos = detail::FindConv(p + 1);
      if (!convPos)
      {
        out += '%'; // 孤立的 %：原样输出，参数留给后面的转换
        continue;
      }

      const detail::PrintfSpec spec = detail::ParsePrintfSpec(p + 1, convPos);
      const size_t before = out.size();
      detail::PrintfOne(out, spec, std::forward<T>(value));
      if (out.size() == before)
      {
        // 该转换不支持当前参数类型：保留说明符原文，再补参数默认文本
        out.append(p, static_cast<size_t>(convPos - p) + 1);
        out += ' ';
        FormatValueAuto(out, std::string(), std::forward<T>(value));
      }

      PrintfInto(out, convPos + 1, std::forward<Rest>(rest)...);
      return;
    }
    out += *p;
  }
  // 还有参数但没有转换符：丢弃
}
} // namespace detail

// ---------------------------------------------------------------- 自动判定

inline bool HasBracePlaceholder(const char* fmt)
{
  if (!fmt)
    return false;
  for (const char* p = fmt; *p; ++p)
  {
    if (p[0] == '{' && p[1] == '{')
    {
      ++p;
      continue;
    }
    if (p[0] == '{' && (p[1] == '}' || p[1] == ':'))
      return true;
  }
  return false;
}

inline bool HasPrintfConversion(const char* fmt)
{
  if (!fmt)
    return false;
  for (const char* p = fmt; *p; ++p)
  {
    if (p[0] == '%' && p[1] == '%')
    {
      ++p;
      continue;
    }
    if (p[0] == '%' && detail::FindConv(p + 1) != nullptr)
      return true;
  }
  return false;
}

inline void FormatAnyInto(std::string& out, const char* fmt)
{
  if (!fmt)
    return;
  out += fmt;
}

template<typename T, typename... Rest>
void FormatAnyInto(std::string& out, const char* fmt, T&& value, Rest&&... rest)
{
  if (!fmt)
    return;

  if (HasBracePlaceholder(fmt))
    FormatInto(out, fmt, std::forward<T>(value), std::forward<Rest>(rest)...);
  else if (HasPrintfConversion(fmt))
    detail::PrintfInto(out, fmt, std::forward<T>(value), std::forward<Rest>(rest)...);
  else
  {
    out += fmt; // 没有占位符：整串原样输出（参数丢弃）
    return;
  }
}

// ---------------------------------------------------------------- 便捷入口

template<typename... Args>
std::string Format(const char* fmt, Args&&... args)
{
  std::string out;
  out.reserve(256);
  FormatInto(out, fmt, std::forward<Args>(args)...);
  return out;
}
} // namespace KodiCompat
