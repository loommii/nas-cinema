// SPDX-License-Identifier: AGPL-3.0-or-later
// 飞牛影视 Authx 请求签名（服务层版本）。
//
// 与播放层 `src/kodi/input/Authx.*` 是同一算法、两份实现：按依赖方向，
// 服务层不认识 `src/kodi/**`，播放层也不认识 UI。两份实现都由自测固定向量锁住。
//
// 每请求单独签名，不允许缓存复用（`.claude/rules/architecture.md` 请求链路①）：nonce 与 timestamp 每次都新取。
#pragma once

#include <string>
#include <string_view>

namespace ui::services
{

struct AuthxCredentials
{
  std::string apiKey;    // 30 字符常量，签名串开头（Assets/authx.json）
  std::string apiSecret; // 36 字符 UUID，签名串结尾

  bool Valid() const { return !apiKey.empty() && !apiSecret.empty(); }
};

class Authx
{
public:
  Authx() = default;
  explicit Authx(AuthxCredentials credentials) : m_credentials(std::move(credentials)) {}

  void SetCredentials(AuthxCredentials credentials) { m_credentials = std::move(credentials); }
  AuthxCredentials const& Credentials() const { return m_credentials; }
  bool Valid() const { return m_credentials.Valid(); }

  // pathAndQuery：带 /v 前缀的完整路径，可带 query（query 会按 key 升序重排、值先解码）。
  // body：POST/PUT 时必须是实际发送的字节；GET 无 body 传空串。
  // 每次调用都取新的 nonce + 当前毫秒时间戳。
  std::string Header(std::string_view pathAndQuery, std::string_view body) const;

  // 自测用：注入固定的 nonce/timestamp，其余规则与 Header 相同（逐字节可复现）。
  std::string HeaderWith(std::string_view pathAndQuery, std::string_view body,
                         std::string_view nonce, std::string_view timestamp) const;

private:
  AuthxCredentials m_credentials;
};

// GET 带 query 时的签名输入：逐项 URL 解码（key 与 value 都解），按键名的码位序
// （与 C# string.CompareOrdinal 一致）升序，用 & 连接。没有 '=' 的项按解码后的原文保留
// （对齐 FnApiClient.DecodeQuery）。
// C# 的 FnApiClient 先解码但保留 URL 里的书写顺序，t67 要求按 key 升序，多参数时以本函数为准。
std::string SortedQueryPayload(std::string_view query);

// 100000..999999 的十进制字符串（与 FnAuthx.NewNonce 一致）。
// 来源：std::random_device 播种的 thread_local std::mt19937（每线程独立，不加锁）。
std::string NewNonce();

// 当前 UTC 毫秒时间戳（system_clock）。与 DateTimeOffset.UtcNow.ToUnixTimeMilliseconds 对齐。
std::string NowTimestampMs();

} // namespace ui::services
