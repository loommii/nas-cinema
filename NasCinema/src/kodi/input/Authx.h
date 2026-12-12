// SPDX-License-Identifier: AGPL-3.0-or-later
// 飞牛影视的 Authx 请求签名（每请求一份 nonce+timestamp+sign），归类 c（重写）。
//
// 算法：
//   payload = GET 带 query ? 按键名升序、值已解码的查询串
//                      : 请求体原始字节（无 body 则为空串）
//   sign    = md5(apiKey + "_" + path + "_" + nonce + "_" + timestamp + "_" + md5(payload) + "_" + apiSecret)
//   header  = "nonce=<6位>&timestamp=<毫秒>&sign=<小写 hex>"
//
// 口令由调用方传入（assets/authx.json，不入库；规则 8c/8d）。本类不读文件、不缓存：
// Authx 只在 demux 的 IO 回调里被调用，热路径上不该有锁和 IO。
//
// 签名必须做在输入层：ffmpeg 会为探测、seek、重连各发一次 Range 请求，
// 一次性塞进 header 的签名一定过期，结果是 401。
#pragma once

#include <cstdint>
#include <string>

namespace KodiInput
{
struct AuthxCredentials
{
  std::string apiKey;    // 30 字符常量，签名串开头
  std::string apiSecret; // 36 字符 UUID，签名串结尾

  bool IsValid() const { return !apiKey.empty() && !apiSecret.empty(); }
};

class CAuthx
{
public:
  CAuthx() = default;
  explicit CAuthx(AuthxCredentials credentials) : m_credentials(std::move(credentials)) {}

  void SetCredentials(AuthxCredentials credentials) { m_credentials = std::move(credentials); }
  const AuthxCredentials& GetCredentials() const { return m_credentials; }
  bool IsValid() const { return m_credentials.IsValid(); }

  // pathAndQuery：带 /v 前缀的完整路径，可带 query（如 /v/api/v1/media/range/<guid>?a=1）
  // body：GET 时忽略；POST 时必须是实际发送的字节
  std::string Header(const std::string& pathAndQuery, const std::string& body = std::string()) const;

  // 单独暴露，便于自测与日志
  std::string BuildSign(const std::string& path, const std::string& nonce,
                        const std::string& timestamp, const std::string& dataMd5) const;

private:
  AuthxCredentials m_credentials;
};

// 100000..999999 的十进制字符串（与 FnAuthx.NewNonce 一致）
std::string NewNonce();

// 当前 UTC 毫秒时间戳的十进制字符串
std::string NowTimestampMs();
} // namespace KodiInput
