// SPDX-License-Identifier: AGPL-3.0-or-later
// 屏自测探针：离屏自检通过它读取屏的内部状态（输入框文本/编辑态/二维码状态），
// 自检不必包含具体屏的头文件。屏以 public 继承实现它。
#pragma once

#include "ui/framework/MessageQueue.h"
#include "ui/framework/Screen.h"

#include <functional>
#include <memory>
#include <string>

namespace ui::screens
{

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
};

} // namespace ui::screens
