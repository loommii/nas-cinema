// SPDX-License-Identifier: AGPL-3.0-or-later
// API 请求构建与响应分类（不涉及异步/winrt，可在桌面自测里跑）。
//
// 语义对齐官方 APK 的 FnApiClient：
//  · 传输层失败（网络/超时）→ transportOk=false；
//  · HTTP 非 2xx → transportOk=true + error="HTTP <code>"（业务码保持 -1）；
//  · 2xx 但 JSON 不合法 → transportOk=true + error 说明；
//  · 业务码 code!=0 → Ok()==false；code==-2 是 token 失效（AuthFailed）。
#pragma once

#include "ui/contracts/IUiServices.h"
#include "ui/services/Authx.h"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ui::services
{

struct ApiResult
{
  bool transportOk = false;
  int status = 0;
  std::string error; // transportOk=false 的原因 / HTTP 状态 / JSON 解析错误
  int code = -1;
  std::string msg;
  std::string raw;
  std::shared_ptr<ui::IJsonValue> root; // 整个响应对象（解析成功时）

  bool Ok() const { return transportOk && status >= 200 && status < 300 && code == 0; }
  bool IsAuthFailure() const { return transportOk && code == -2; }

  // data 可能是对象、数组或 bool（写操作确认值）；没有 data 字段时为 nullptr。
  ui::IJsonValue const* Data() const { return m_data; }
  void SetRoot(std::shared_ptr<ui::IJsonValue> value, ui::IJsonValue const* data)
  {
    root = std::move(value);
    m_data = data;
  }

  std::string ToString() const;

private:
  ui::IJsonValue const* m_data = nullptr;
};

// 把一次已完成（或已失败）的 HTTP 响应转成 ApiResult。
ApiResult ParseApiResponse(bool transportOk, int status, std::string body,
                           std::string transportError);

// 用户输入 → host：补协议、去尾斜杠、截断 /v 之后（C# FnApiClient.NormalizeHost）。
std::string NormalizeHost(std::string_view input);

// 点分版本号逐段比较（C# FnApiClient.CompareVersion）：<0 / 0 / >0。
int CompareVersion(std::string_view a, std::string_view b);

// 拼接后的请求（不含 winrt 类型，UWP 传输层只负责发出去）。
struct HttpRequestSpec
{
  std::string method;
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  int timeoutMs = 15000;
};

struct ApiSession
{
  std::string host;  // 规范化后的 http://ip:port
  std::string token; // 未登录为空
  Authx authx;       // 每请求签名（不允许缓存 header）
};

struct BuiltRequest
{
  bool ok = false;
  std::string error;
  HttpRequestSpec spec;
};

// POST/PUT/DELETE + JSON body；path 带 /v 前缀，可带 query。
// GET 带 query 时签名用「解码后按 key 升序」的查询串（见 Authx.h）。
BuiltRequest BuildApiRequest(ApiSession const& session, std::string_view method,
                             std::string_view pathAndQuery, std::string_view jsonBody);

// 海报地址：{host}/v/api/v1/sys/img{posterPath}?w={width}（C# ImageLoader.BuildUrl）。
std::string BuildImageUrl(std::string_view host, std::string_view posterPath, int width);
BuiltRequest BuildImageRequest(ApiSession const& session, std::string_view posterPath, int width);

// token 失效语义（C# FnApiClient.SendAsync:146-151 + App.OnAuthFailed）：
// 只有「code==-2 且请求用的 token 正是当前会话 token 且没开抑制」才算会话失效；
// 每个登录周期只处理一次（SessionStore.Save 后由宿主调用 Reset）。
class AuthFailureGate
{
public:
  void SetHandler(std::function<void()> handler) { m_handler = std::move(handler); }
  void Reset() { m_handled = false; }

  // 返回 true 表示本次确实触发了回调。
  bool Handle(ApiResult const& result, std::string_view requestToken,
              std::string_view currentSessionToken, bool suppressAuthFailed);

  bool Handled() const { return m_handled; }

private:
  std::function<void()> m_handler;
  bool m_handled = false;
  std::mutex m_mutex; // 回调可能来自工作线程
};

} // namespace ui::services
