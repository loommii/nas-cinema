// SPDX-License-Identifier: AGPL-3.0-or-later
// 本次会话内的「已观看」覆盖层。服务端列表/详情返回的是权威初值；用户刚点过的值
// 要能被同进程里的其他屏立刻看到（导航栈会保活旧屏），所以单独留一份带 revision
// 的单一事实源，免得每个列表各存一份过期的 card.watched。
#pragma once

#include <cstdint>
#include <string_view>

namespace ui
{

class IWatchedState
{
public:
  virtual ~IWatchedState() = default;

  // 没有本次会话的覆盖时返回 fallback（服务端值）。
  virtual bool Resolve(std::string_view guid, bool fallback) const = 0;

  // 记录一次用户动作。值没变时不推进 revision。
  virtual void Set(std::string_view guid, bool watched) = 0;

  // 退出登录 / 切换服务器时清空。
  virtual void Clear() = 0;

  // 供列表页判断「是否需要按 watched 过滤条件重新查询」。
  virtual std::uint64_t Revision() const = 0;
};

} // namespace ui
