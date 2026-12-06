// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/framework/MessageQueue.h"

#include <utility>
#include <vector>

namespace ui
{

void MessageQueue::Post(uint32_t type, std::function<void()> fn, bool coalesce)
{
  if (!fn) return;
  std::lock_guard<std::mutex> lock(m_mutex);

  if (coalesce)
  {
    for (auto& message : m_queue)
    {
      if (message.type == type && message.coalesce)
      {
        message.fn = std::move(fn);
        return;
      }
    }
  }

  if (m_queue.size() >= kCapacity)
  {
    // 状态类丢最旧；事件类（coalesce）上面已经合并过，这里只可能是新类型。
    m_queue.pop_front();
    ++m_dropped;
  }
  m_queue.push_back(Message{type, std::move(fn), coalesce});
}

size_t MessageQueue::Drain(size_t maxMessages)
{
  std::vector<Message> batch;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const size_t count = m_queue.size() < maxMessages ? m_queue.size() : maxMessages;
    batch.reserve(count);
    for (size_t i = 0; i < count; ++i)
    {
      batch.push_back(std::move(m_queue.front()));
      m_queue.pop_front();
    }
  }

  size_t executed = 0;
  for (auto& message : batch)
  {
    try
    {
      if (message.fn) message.fn();
    }
    catch (...)
    {
      // 单条消息异常不应中断整个 UI 循环；屏自己负责把错误转成界面状态。
    }
    ++executed;
  }
  return executed;
}

void MessageQueue::Clear()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_queue.clear();
}

size_t MessageQueue::Size() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_queue.size();
}

uint64_t MessageQueue::Dropped() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_dropped;
}

} // namespace ui
