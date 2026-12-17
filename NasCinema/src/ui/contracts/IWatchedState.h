// SPDX-License-Identifier: AGPL-3.0-or-later
// 本次会话内的「已观看」覆盖层。服务端列表/详情返回的是权威初值；用户刚点过的值
// 要能被同进程里的其他屏立刻看到（导航栈会保活旧屏），所以单独留一份带 revision
// 的单一事实源，免得每个列表各存一份过期的 card.watched。
#pragma once

#include <cstdint>
#include <string>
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

  // ---- 会话内进度覆盖（additive、带默认实现）----
  // 播放页把进度（秒）记到这里：返回详情页的 `item/{guid}` 刷新可能先于最后的
  // `play/record` 落库返回，没有覆盖时会用旧 `watched_ts` 算出错误的按钮文案。
  // `Progress`：-1 = 无覆盖，0 = 明确没有可续播进度，>0 = 进度秒数。
  // 已看确认后必须写 0 作墓碑，不能删除：迟到的详情回包见到 -1 会把服务端旧进度填回来。
  // 覆盖只在本次会话有效，`Clear()` 时一并清掉；默认实现 no-op/返回 -1，桩照旧工作。
  virtual void SetProgress(std::string_view /*guid*/, int /*watchedSec*/) {}
  virtual int Progress(std::string_view /*guid*/) const { return -1; }

  // ---- 会话内字幕选择覆盖（additive、带默认实现）----
  // 字幕选择的唯一权威来源（含关闭哨兵 `_no_display_`）：播放页退出时写本会话实际
  // 生效的选择，详情页手选时立即写（覆盖层为空时也承接 `play/info` 的服务端记忆）。
  // 详情页只读它推导标签/勾选/起播参数，不另存内存副本，避免旧值盖回新选择
  // （issue #56）。不推进 `Revision()`（那是「已看」过滤条件用的）。
  // 返回空串 = 无覆盖，调用方回落到 `play/info` 记忆；默认实现 no-op，桩照旧工作。
  virtual void SetSubtitleChoice(std::string_view /*guid*/, std::string_view /*subtitleGuid*/) {}
  virtual std::string SubtitleChoice(std::string_view /*guid*/) const { return {}; }
};

} // namespace ui
