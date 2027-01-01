// SPDX-License-Identifier: AGPL-3.0-or-later
// 屏自测探针：离屏自检通过它读取屏的内部状态（输入框文本/编辑态/二维码状态），
// 自检不必包含具体屏的头文件。屏以 public 继承实现它。
#pragma once

#include "ui/framework/MessageQueue.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/Screen.h"

#include <functional>
#include <memory>
#include <string>

namespace ui::screens
{

// 屏层统一的 host 规范化：去掉 http(s):// 前缀与尾部斜杠，得到「host[:port]」。
// ServerAdd 写出的 PendingServer.host 可能带用户选择的 scheme，账号视图/比较需要裸 host。
inline std::string NormalizeScreenHost(std::string host)
{
  return ui::NormalizeHostText(host);
}

// 跨屏的「已选服务器」交接：ServerList/ServerAdd 写、Login 读并清空。
// 不放进 ScreenContext（那是服务引用），也不跨线程（只在 UI 线程读写）。
struct PendingServer
{
  std::string host;
  std::string name;
  bool valid = false;
};
inline PendingServer& Pending()
{
  static PendingServer pending;
  return pending;
}
inline void SetPendingServer(std::string host, std::string name)
{
  Pending().host = std::move(host);
  Pending().name = std::move(name);
  Pending().valid = true;
}
inline PendingServer TakePendingServer()
{
  PendingServer out = Pending();
  Pending() = PendingServer{};
  return out;
}

// 选服务器后的统一「旧 token 复用」入口（issue #61，对齐官方 ConnectDeviceActivity）：
// 该 host 在 AccountBook 里有第一条带 token 的账号（最近登录，不优先当前会话、不弹选择框）
// 时，推 startup 屏做 status/check 校验并返回 true；没有可复用凭据时返回 false，
// 调用方继续走原来的「带 host 进登录页 / 直接 SetHost」流程。
inline bool BeginServerCredentialCheck(ScreenHost& host, PendingServer const& pending)
{
  // ServerAdd 写出的 host 可能带 scheme；凭据匹配与下游屏统一用裸 host（服务层会自行补 scheme）。
  const std::string bareHost = NormalizeScreenHost(pending.host);
  IAccountBook::Credential credential = host.Context().accounts.FirstCredential(bareHost);
  if (credential.token.empty()) return false;

  ScreenParams params;
  params.extra.emplace_back("mode", "server");
  params.extra.emplace_back("host", bareHost);
  params.extra.emplace_back("name", pending.name);
  params.extra.emplace_back("user", credential.user);
  params.extra.emplace_back("token", credential.token);
  host.Nav().Push("startup", std::move(params));
  return true;
}

// 异步续体存活令牌：屏 OnLeave 置 alive=false；排队中的闭包先看令牌再碰 this。
struct AsyncToken
{
  bool alive = true;
  unsigned epoch = 0;
};

template <typename F>
void PostAlive(MessageQueue& queue, std::shared_ptr<AsyncToken> token, F&& fn)
{
  queue.Post(0, [token, fn = std::forward<F>(fn)]() mutable {
    if (token->alive) fn();
  });
}

class ScreenProbe
{
public:
  virtual ~ScreenProbe() = default;
  virtual std::wstring InputText() const { return {}; }
  virtual bool Editing() const { return false; }
  virtual std::string DebugState() const { return {}; }
  // 自测专用：注入键盘遮挡区顶边（设计画布单位），验证屏的让位坐标计算。
  virtual void DebugInjectOccluded(float topY) { (void)topY; }
  // 自测专用：模拟 #60 E1 从列表直接请求移除确认（转发屏的正式公开入口 RequestRemoveServer）。
  virtual bool DebugRequestRemoveServer(size_t index)
  {
    (void)index;
    return false;
  }
};

} // namespace ui::screens
