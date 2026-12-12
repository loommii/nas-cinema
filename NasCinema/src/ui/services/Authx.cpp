// SPDX-License-Identifier: AGPL-3.0-or-later
// Authx 签名实现。算法与 C# FnAuthx.Gen 逐字节一致（自测用固定向量对照）。

#include "ui/services/Authx.h"

#include "ui/services/TextUtil.h"

#include <algorithm>
#include <chrono>
#include <random>
#include <vector>

namespace ui::services
{
namespace
{

struct QueryPair
{
  std::string key;
  std::string value;
  bool hasValue = false;
};

std::vector<QueryPair> SplitDecodedQuery(std::string_view query)
{
  std::vector<QueryPair> pairs;
  size_t start = 0;
  while (start <= query.size())
  {
    const size_t amp = query.find('&', start);
    const std::string_view item = query.substr(
        start, amp == std::string_view::npos ? std::string_view::npos : amp - start);
    if (!item.empty())
    {
      const size_t eq = item.find('=');
      QueryPair pair;
      if (eq == std::string_view::npos)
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
    if (amp == std::string_view::npos)
      break;
    start = amp + 1;
  }
  return pairs;
}

std::mt19937& Rng()
{
  // 每个线程一份，避免签名热路径上加锁；random_device 只在首次用时取一次种子。
  thread_local std::mt19937 engine{std::random_device{}()};
  return engine;
}

std::string BuildSign(std::string_view apiKey, std::string_view path, std::string_view nonce,
                      std::string_view timestamp, std::string_view dataMd5,
                      std::string_view apiSecret)
{
  std::string signStr;
  signStr.reserve(apiKey.size() + path.size() + nonce.size() + timestamp.size() +
                  dataMd5.size() + apiSecret.size() + 5);
  signStr += apiKey;
  signStr += '_';
  signStr += path;
  signStr += '_';
  signStr += nonce;
  signStr += '_';
  signStr += timestamp;
  signStr += '_';
  signStr += dataMd5;
  signStr += '_';
  signStr += apiSecret;
  return Md5Hex(signStr);
}

std::string GenHeader(AuthxCredentials const& credentials, std::string_view pathAndQuery,
                      std::string_view body, std::string_view nonce, std::string_view timestamp)
{
  std::string path{pathAndQuery};
  std::string payload;
  const size_t question = path.find('?');
  if (question != std::string::npos)
  {
    payload = SortedQueryPayload(path.substr(question + 1));
    path.resize(question);
  }
  else
  {
    payload.assign(body.data(), body.size());
  }

  const std::string dataMd5 = Md5Hex(payload);
  const std::string sign =
      BuildSign(credentials.apiKey, path, nonce, timestamp, dataMd5, credentials.apiSecret);

  std::string header;
  header.reserve(nonce.size() + timestamp.size() + sign.size() + 32);
  header += "nonce=";
  header += nonce;
  header += "&timestamp=";
  header += timestamp;
  header += "&sign=";
  header += sign;
  return header;
}

} // namespace

std::string SortedQueryPayload(std::string_view query)
{
  auto pairs = SplitDecodedQuery(query);
  // 先解码，再按 key 的码位序（C# string.CompareOrdinal / 字节序）升序；同名参数保持原序。
  std::stable_sort(pairs.begin(), pairs.end(),
                   [](QueryPair const& a, QueryPair const& b) { return a.key < b.key; });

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

std::string NewNonce()
{
  std::uniform_int_distribution<int> dist(100000, 999999);
  return std::to_string(dist(Rng()));
}

std::string NowTimestampMs()
{
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
  return std::to_string(ms);
}

std::string Authx::Header(std::string_view pathAndQuery, std::string_view body) const
{
  if (!Valid())
    return std::string();
  return GenHeader(m_credentials, pathAndQuery, body, NewNonce(), NowTimestampMs());
}

std::string Authx::HeaderWith(std::string_view pathAndQuery, std::string_view body,
                              std::string_view nonce, std::string_view timestamp) const
{
  if (!Valid())
    return std::string();
  return GenHeader(m_credentials, pathAndQuery, body, nonce, timestamp);
}

} // namespace ui::services
