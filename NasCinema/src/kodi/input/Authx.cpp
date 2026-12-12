// SPDX-License-Identifier: AGPL-3.0-or-later
// Authx 签名实现。见 Authx.h。

#include "kodi/input/Authx.h"

#include "kodi/input/Md5.h"
#include "kodi/input/Url.h"

#include <chrono>
#include <random>

namespace KodiInput
{
namespace
{
std::mt19937& Rng()
{
  // 每个线程一份：签名在 demux 的 IO 线程上调用，避免为随机数再加一把锁。
  thread_local std::mt19937 engine{std::random_device{}()};
  return engine;
}
} // namespace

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

std::string CAuthx::BuildSign(const std::string& path, const std::string& nonce,
                              const std::string& timestamp, const std::string& dataMd5) const
{
  std::string signStr;
  signStr.reserve(m_credentials.apiKey.size() + path.size() + nonce.size() +
                  timestamp.size() + dataMd5.size() + m_credentials.apiSecret.size() + 5);
  signStr += m_credentials.apiKey;
  signStr += '_';
  signStr += path;
  signStr += '_';
  signStr += nonce;
  signStr += '_';
  signStr += timestamp;
  signStr += '_';
  signStr += dataMd5;
  signStr += '_';
  signStr += m_credentials.apiSecret;
  return Md5Hex(signStr);
}

std::string CAuthx::Header(const std::string& pathAndQuery, const std::string& body) const
{
  if (!IsValid())
    return std::string();

  const size_t question = pathAndQuery.find('?');
  std::string path = pathAndQuery;
  std::string payload;
  if (question != std::string::npos)
  {
    path = pathAndQuery.substr(0, question);
    payload = SortedQueryPayload(pathAndQuery.substr(question + 1));
  }
  else
  {
    payload = body;
  }

  const std::string nonce = NewNonce();
  const std::string timestamp = NowTimestampMs();
  const std::string sign = BuildSign(path, nonce, timestamp, Md5Hex(payload));

  std::string header;
  header.reserve(64);
  header += "nonce=";
  header += nonce;
  header += "&timestamp=";
  header += timestamp;
  header += "&sign=";
  header += sign;
  return header;
}
} // namespace KodiInput
