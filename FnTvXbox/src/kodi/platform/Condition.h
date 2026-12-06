// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 对应 Kodi xbmc/threads/Condition.h（XbmcThreads::ConditionVariable），归类 b。
//
// 补丁：Kodi 的 ConditionVariable 要能配 CCriticalSection（递归锁），而 std::condition_variable
// 只接受 std::unique_lock<std::mutex>，所以改用 std::condition_variable_any（C++17 标准库）。
//
// 只实现移植代码用到的四个重载 + notifyAll()；Kodi 的 notifyAll(lock&) 变体没有使用者。

#include <chrono>
#include <condition_variable>

namespace XbmcThreads
{
class ConditionVariable
{
public:
  void notifyAll() { m_condition.notify_all(); }

  template<typename LockT>
  void wait(LockT& lock)
  {
    m_condition.wait(lock);
  }

  template<typename LockT, typename Rep, typename Period>
  void wait(LockT& lock, std::chrono::duration<Rep, Period> duration)
  {
    m_condition.wait_for(lock, duration);
  }

  template<typename LockT, typename Predicate>
  void wait(LockT& lock, Predicate predicate)
  {
    m_condition.wait(lock, predicate);
  }

  // 返回 true = 谓词满足，false = 超时
  template<typename LockT, typename Rep, typename Period, typename Predicate>
  bool wait(LockT& lock, std::chrono::duration<Rep, Period> duration, Predicate predicate)
  {
    return m_condition.wait_for(lock, duration, predicate);
  }

private:
  std::condition_variable_any m_condition;
};
} // namespace XbmcThreads
