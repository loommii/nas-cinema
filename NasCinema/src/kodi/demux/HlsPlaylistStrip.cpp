// SPDX-License-Identifier: AGPL-3.0-or-later
// HLS 主清单字幕 rendition 剥离/解析。见 HlsPlaylistStrip.h。

#include "kodi/demux/HlsPlaylistStrip.h"

#include <cctype>
#include <utility>

namespace
{
std::string Trim(const std::string& s)
{
  size_t b = 0;
  size_t e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b])))
    ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
    --e;
  return s.substr(b, e - b);
}

std::string Upper(std::string s)
{
  for (char& c : s)
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

// 把 "KEY=VALUE,KEY=\"quoted,value\",..." 拆成键值对，尊重引号里的逗号。
// 键名保持原样、值去引号；不追求完整 RFC 8216 语法（只服务本项目遇到的几个标签）。
std::vector<std::pair<std::string, std::string>> ParseAttributeList(const std::string& list)
{
  std::vector<std::pair<std::string, std::string>> out;
  size_t i = 0;
  const size_t n = list.size();
  while (i < n)
  {
    while (i < n && (list[i] == ',' || std::isspace(static_cast<unsigned char>(list[i]))))
      ++i;
    if (i >= n)
      break;
    const size_t eq = list.find('=', i);
    if (eq == std::string::npos)
      break;
    std::string key = Trim(list.substr(i, eq - i));
    i = eq + 1;
    std::string value;
    if (i < n && list[i] == '"')
    {
      ++i;
      const size_t endQuote = list.find('"', i);
      if (endQuote == std::string::npos)
      {
        value = list.substr(i);
        i = n;
      }
      else
      {
        value = list.substr(i, endQuote - i);
        i = endQuote + 1;
      }
    }
    else
    {
      const size_t comma = list.find(',', i);
      value = comma == std::string::npos ? list.substr(i) : list.substr(i, comma - i);
      value = Trim(value);
      i = comma == std::string::npos ? n : comma + 1;
    }
    out.emplace_back(std::move(key), std::move(value));
  }
  return out;
}

bool GetAttr(const std::vector<std::pair<std::string, std::string>>& attrs, const char* key,
             std::string& out)
{
  for (const auto& kv : attrs)
  {
    if (Upper(kv.first) == key)
    {
      out = kv.second;
      return true;
    }
  }
  return false;
}

// line 形如 "#EXT-X-STREAM-INF:BANDWIDTH=100000,SUBTITLES=\"subs\""。没有 SUBTITLES 属性
// 时原样返回；删掉属性后重建属性串（引号值里的逗号不拆）。
std::string StripSubtitlesAttribute(const std::string& line)
{
  const size_t colon = line.find(':');
  if (colon == std::string::npos)
    return line;
  const std::string prefix = line.substr(0, colon + 1);
  const std::string rest = line.substr(colon + 1);

  std::string out = prefix;
  bool first = true;
  bool changed = false;
  size_t i = 0;
  const size_t n = rest.size();
  while (i < n)
  {
    while (i < n && (rest[i] == ',' || std::isspace(static_cast<unsigned char>(rest[i]))))
      ++i;
    if (i >= n)
      break;
    const size_t itemStart = i;
    const size_t eq = rest.find('=', i);
    if (eq == std::string::npos)
    {
      const std::string tail = Trim(rest.substr(itemStart));
      if (!tail.empty())
      {
        if (!first)
          out += ',';
        out += tail;
      }
      break;
    }
    const std::string key = Upper(Trim(rest.substr(i, eq - i)));
    i = eq + 1;
    if (i < n && rest[i] == '"')
    {
      ++i;
      const size_t endQuote = rest.find('"', i);
      i = endQuote == std::string::npos ? n : endQuote + 1;
      while (i < n && rest[i] != ',')
        ++i;
    }
    else
    {
      const size_t comma = rest.find(',', i);
      i = comma == std::string::npos ? n : comma;
    }
    const std::string item = Trim(rest.substr(itemStart, i - itemStart));
    if (key == "SUBTITLES")
    {
      changed = true;
      continue;
    }
    if (!first)
      out += ',';
    out += item;
    first = false;
  }
  if (!changed)
    return line;
  return out;
}

// 文本以 #EXTM3U 开头（允许 UTF-8 BOM 与行首空白）。
bool StartsWithExtM3u(const std::string& text)
{
  size_t i = 0;
  if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
      static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
    i = 3;
  while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i])))
    ++i;
  return text.compare(i, 7, "#EXTM3U") == 0;
}
} // namespace

bool IsHlsPlaylist(const std::string& text)
{
  return StartsWithExtM3u(text);
}

bool IsHlsMasterPlaylist(const std::string& text)
{
  if (!StartsWithExtM3u(text))
    return false;
  return text.find("#EXT-X-STREAM-INF") != std::string::npos ||
         text.find("#EXT-X-MEDIA:") != std::string::npos;
}

std::string StripSubtitleRenditions(const std::string& text)
{
  std::string out;
  out.reserve(text.size());

  size_t start = 0;
  while (start < text.size())
  {
    const size_t nl = text.find('\n', start);
    const size_t lineEnd = nl == std::string::npos ? text.size() : nl;
    size_t next = nl == std::string::npos ? text.size() : nl + 1;

    // 行内容（去掉行尾的 \r）与原始行尾分开，未改动的行逐字节照抄
    size_t contentEnd = lineEnd;
    if (contentEnd > start && text[contentEnd - 1] == '\r')
      --contentEnd;
    const std::string content = text.substr(start, contentEnd - start);
    const std::string terminator = text.substr(contentEnd, next - contentEnd);

    const std::string trimmed = Trim(content);
    if (trimmed.rfind("#EXT-X-MEDIA:", 0) == 0)
    {
      const auto attrs = ParseAttributeList(trimmed.substr(std::string("#EXT-X-MEDIA:").size()));
      std::string type;
      GetAttr(attrs, "TYPE", type);
      if (Upper(type) == "SUBTITLES")
      {
        start = next;
        continue; // 整行丢掉
      }
    }
    else if (trimmed.rfind("#EXT-X-STREAM-INF:", 0) == 0)
    {
      out += StripSubtitlesAttribute(content);
      out += terminator;
      start = next;
      continue;
    }
    out += content;
    out += terminator;
    start = next;
  }
  return out;
}

bool ParseSubtitleRenditions(const std::string& original, const std::string& baseUrl,
                             std::vector<HlsSubtitleRendition>& out)
{
  bool found = false;
  size_t start = 0;
  while (start < original.size())
  {
    const size_t nl = original.find('\n', start);
    const std::string line =
        nl == std::string::npos ? original.substr(start) : original.substr(start, nl - start);
    start = nl == std::string::npos ? original.size() : nl + 1;
    const std::string trimmed = Trim(line);
    if (trimmed.rfind("#EXT-X-MEDIA:", 0) != 0)
      continue;
    const auto attrs = ParseAttributeList(trimmed.substr(std::string("#EXT-X-MEDIA:").size()));
    std::string type;
    GetAttr(attrs, "TYPE", type);
    if (Upper(type) != "SUBTITLES")
      continue;

    HlsSubtitleRendition rendition;
    GetAttr(attrs, "NAME", rendition.name);
    GetAttr(attrs, "LANGUAGE", rendition.language);
    std::string uri;
    std::string flag;
    if (!GetAttr(attrs, "URI", uri) || uri.empty())
      continue;
    if (GetAttr(attrs, "DEFAULT", flag))
      rendition.isDefault = Upper(flag) == "YES";
    if (GetAttr(attrs, "FORCED", flag))
      rendition.isForced = Upper(flag) == "YES";
    if (GetAttr(attrs, "AUTOSELECT", flag))
      rendition.autoSelect = Upper(flag) == "YES";
    rendition.uri = ResolveHlsUri(baseUrl, uri);
    out.push_back(std::move(rendition));
    found = true;
  }
  return found;
}

std::string ResolveHlsUri(const std::string& baseUrl, const std::string& relative)
{
  if (relative.empty())
    return relative;
  // 已带 scheme（http://、https://、file:// 等）
  const size_t schemeSep = relative.find("://");
  if (schemeSep != std::string::npos && schemeSep > 0)
    return relative;

  std::string baseClean = baseUrl;
  const size_t queryPos = baseClean.find('?');
  if (queryPos != std::string::npos)
    baseClean.resize(queryPos);
  const size_t hashPos = baseClean.find('#');
  if (hashPos != std::string::npos)
    baseClean.resize(hashPos);
  const size_t baseScheme = baseClean.find("://");

  // 网络路径引用 `//host/path`：只换 authority，沿用 base 的 scheme。
  if (relative.size() >= 2 && relative[0] == '/' && relative[1] == '/')
  {
    if (baseScheme != std::string::npos)
      return baseClean.substr(0, baseScheme + 1) + relative;
    return relative;
  }

  // 只有 query/fragment：替换 base 的 query，路径沿用 base。
  if (relative[0] == '?' || relative[0] == '#')
    return baseClean + relative;

  if (relative[0] == '/')
  {
    // 绝对路径：http(s) 取 scheme://host[:port]，本地路径取根
    if (baseScheme != std::string::npos)
    {
      const size_t pathStart = baseClean.find('/', baseScheme + 3);
      const std::string origin =
          pathStart == std::string::npos ? baseClean : baseClean.substr(0, pathStart);
      return origin + relative;
    }
    if (baseClean.size() >= 2 && baseClean[1] == ':')
      return baseClean.substr(0, 2) + relative;
    return relative;
  }

  // 相对目录：去掉 base 最后一段（含反斜杠与正斜杠两种分隔符）。
  if (baseScheme != std::string::npos)
  {
    const size_t pathStart = baseClean.find('/', baseScheme + 3);
    if (pathStart == std::string::npos)
      return baseClean + "/" + relative; // base 没有路径段：目录就是根
    const size_t slash = baseClean.find_last_of('/');
    return baseClean.substr(0, slash + 1) + relative;
  }
  const size_t slash = baseClean.find_last_of("/\\");
  if (slash == std::string::npos)
    return relative;
  return baseClean.substr(0, slash + 1) + relative;
}
