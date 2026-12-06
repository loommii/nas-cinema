// SPDX-License-Identifier: AGPL-3.0-or-later
// UI 线程消息队列：工作线程 Post、UI 线程 Frame 开头 Drain（上限 64 条/帧）。
//
// 用闭包而不是「类型 + any」：屏的异步回调通常要捕获请求序号/屏指针，闭包最直接；
// 序号纪律仍由屏自己维护（AGENTS.md 规则 11d），框架只保证「在 UI 线程、按投递顺序执行」。
// 丢弃策略：事件类（coalesce=true）队列满时合并同类；状态类丢最旧。
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>

namespace ui
{

class MessageQueue
{
public:
  static constexpr size_t kDefaultDrainBudget = 64;
  static constexpr size_t kCapacity = 1024;

  // coalesce=true：同类消息只保留最新一条（如播放进度）；false：队列满时丢最旧（状态类）。
  void Post(uint32_t type, std::function<void()> fn, bool coalesce = false);

  // UI 线程调用：执行至多 maxMessages 条，返回实际执行数。回调异常被捕获（不让一条坏消息打死循环）。
  size_t Drain(size_t maxMessages = kDefaultDrainBudget);

  void Clear();
  size_t Size() const;
  uint64_t Dropped() const;

private:
  struct Message
  {
    uint32_t type = 0;
    std::function<void()> fn;
    bool coalesce = false;
  };

  mutable std::mutex m_mutex;
  std::deque<Message> m_queue;
  uint64_t m_dropped = 0;
};

} // namespace ui
