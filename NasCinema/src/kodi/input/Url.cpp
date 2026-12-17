// SPDX-License-Identifier: AGPL-3.0-or-later
// 极简 URL 解析 + 百分号编解码。见 Url.h。

#include "kodi/input/Url.h"

#include <algorithm>
#include <cctype>

namespace KodiInput
{
namespace
{
int HexValue(char c)
{
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}
} // namespace

std::string PercentDecode(const std::string& text)
{
  // 边界是 `i + 2 < size`：'%' 在第 i 位，两个 hex 在 i+1、i+2，要求 i+2 <= size-1。
  // 以 `%41` 结尾的串正好满足（i = size-3 → i+2 = size-1 < size），不会少解；
  // 写成 `<=` 反而会越界读。与 ui/services/TextUtil.cpp 的版本同语义。
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i)
  {
    if (text[i] == '%' && i + 2 < text.size())
    {
      const int hi = HexValue(text[i + 1]);
      const int lo = HexValue(text[i + 2]);
      if (hi >= 0 && lo >= 0)
      {
        out += static_cast<char>((hi << 4) | lo);
        i += 2;
        continue;
      }
    }
    out += text[i];
  }
  return out;
}

std::vector<std::pair<std::string, std::string>> SplitQuery(const std::string& query)
{
  std::vector<std::pair<std::string, std::string>> pairs;
  size_t start = 0;
  while (start <= query.size())
  {
    const size_t amp = query.find('&', start);
    const std::string item =
        query.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
    if (!item.empty())
    {
      const size_t eq = item.find('=');
      if (eq == std::string::npos)
        pairs.emplace_back(item, std::string());
      else
        pairs.emplace_back(item.substr(0, eq), item.substr(eq + 1));
    }
    if (amp == std::string::npos)
      break;
    start = amp + 1;
  }
  return pairs;
}

std::string SortedQueryPayload(const std::string& query)
{
  // 语义与 `ui/services/Authx.cpp::SortedQueryPayload` 逐字节一致（代码评审 P1-3）：
  //   ① key 与 value 都先百分号解码，再按解码后的 key 排序（官方 OkHttp
  //      `queryParameterNames()` / `queryParameter()` 返回的已经是解码值）；
  //   ② 无值项（`?flag`）保持原样、不补 `=`；
  //   ③ 同名参数 stable_sort 保持原序。
  // 两份实现不能合并（契约规定 ui 与 kodi 互不 include，桥是唯一接触面），
  // 所以两边各有一组同一批固定向量的自测（DemuxSelfCheck / ServicesSelfCheck）。
  // 修改其中一份时必须同步另一份，并同时更新两边的向量。
  struct Pair
  {
    std::string key;
    std::string value;
    bool hasValue = false;
  };

  std::vector<Pair> pairs;
  {
    size_t start = 0;
    while (start <= query.size())
    {
      const size_t amp = query.find('&', start);
      const std::string item =
          query.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
      if (!item.empty())
      {
        const size_t eq = item.find('=');
        Pair pair;
        if (eq == std::string::npos)
        {
          pair.key = PercentDecode(item);
          pair.hasValue = false;
        }
        else
        {
          pair.key = PercentDecode(item.substr(0, eq));
          pair.value = PercentDecode(item.substr(eq + 1));
          pair.hasValue = true;
        }
        pairs.push_back(std::move(pair));
      }
      if (amp == std::string::npos)
        break;
      start = amp + 1;
    }
  }

  // stable_sort：同名参数保持 URL 里的相对顺序，避免签名在「同名多次」时抖动
  std::stable_sort(pairs.begin(), pairs.end(),
                   [](const Pair& a, const Pair& b) { return a.key < b.key; });

  std::string payload;
  for (size_t i = 0; i < pairs.size(); ++i)
  {
    if (i > 0)
      payload += '&';
    payload += pairs[i].key;
    if (pairs[i].hasValue)
    {
      payload += '=';
      payload += pairs[i].value;
    }
  }
  return payload;
}

std::string RedactUrl(const std::string& url)
{
  if (url.find("://") == std::string::npos)
  {
    const size_t q = url.find('?');
    return q == std::string::npos ? url : url.substr(0, q);
  }
  const ParsedUrl parsed = ParseUrl(url);
  if (!parsed.valid)
    return "<bad-url>";
  return parsed.scheme + "://" + parsed.HostHeader() + parsed.path;
}

std::string ParsedUrl::HostHeader() const
{
  const bool defaultPort = (scheme == "http" && port == 80) || (scheme == "https" && port == 443);
  if (defaultPort)
    return host;
  return host + ":" + std::to_string(port);
}

ParsedUrl ParseUrl(const std::string& url)
{
  ParsedUrl out;

  const size_t schemeEnd = url.find("://");
  if (schemeEnd == std::string::npos)
    return out;

  out.scheme = url.substr(0, schemeEnd);
  std::transform(out.scheme.begin(), out.scheme.end(), out.scheme.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

  size_t cursor = schemeEnd + 3;
  const size_t authorityEnd = url.find_first_of("/?#", cursor);
  std::string authority =
      url.substr(cursor, authorityEnd == std::string::npos ? std::string::npos : authorityEnd - cursor);

  // userinfo 不参与签名也不发给服务端，直接丢掉
  const size_t at = authority.rfind('@');
  if (at != std::string::npos)
    authority = authority.substr(at + 1);

  if (!authority.empty() && authority.front() == '[')
  {
    const size_t close = authority.find(']');
    if (close == std::string::npos)
      return out;
    out.host = authority.substr(1, close - 1);
    if (close + 1 < authority.size() && authority[close + 1] == ':')
      out.port = static_cast<uint16_t>(std::atoi(authority.c_str() + close + 2));
  }
  else
  {
    const size_t colon = authority.rfind(':');
    if (colon == std::string::npos)
    {
      out.host = authority;
    }
    else
    {
      out.host = authority.substr(0, colon);
      out.port = static_cast<uint16_t>(std::atoi(authority.c_str() + colon + 1));
    }
  }

  if (out.port == 0)
    out.port = out.scheme == "https" ? 443 : 80;

  std::string rest = authorityEnd == std::string::npos ? std::string() : url.substr(authorityEnd);
  const size_t hash = rest.find('#');
  if (hash != std::string::npos)
    rest.resize(hash);

  const size_t question = rest.find('?');
  if (question == std::string::npos)
  {
    out.path = rest;
  }
  else
  {
    out.path = rest.substr(0, question);
    out.query = rest.substr(question + 1);
  }

  if (out.path.empty())
    out.path = "/";

  out.valid = !out.host.empty() && !out.scheme.empty();
  return out;
}
} // namespace KodiInput
