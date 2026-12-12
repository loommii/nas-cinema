// SPDX-License-Identifier: GPL-2.0-or-later
// 对应 Kodi xbmc/threads/Event.h:35-239 + xbmc/threads/Event.cpp，归类 b（复制 + 最小补丁）。
//
// 补丁：状态收进各类自己的 Impl（pimpl），与 Kodi 的成员布局一一对应；等待用
// std::condition_variable。语义逐条对齐：
//   · CEvent 自动复位：Wait 成功后若 numWaits==0 就清标志（Kodi Event.h:53-59 prepReturn）
//   · CEvent::Set 除了唤醒等待者，还要通知所有注册了它的 CEventGroup（Kodi Event.cpp:44-64）
//   · CEventGroup::wait 返回「被 Set 的那个事件」，最后一个等待者负责复位它（Event.h:196-231）
//
// 锁顺序（与 Kodi 相同，勿调换）：event.mutex → groupListMutex → group.mutex。

#include "kodi/platform/Event.h"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <vector>

// ---------------------------------------------------------------- Impl

struct CEvent::Impl
{
  std::mutex mutex; // 保护 signaled / numWaits
  std::condition_variable cv;
  bool signaled{false};
  int numWaits{0};

  std::mutex groupListMutex; // 保护 groups
  std::vector<CEventGroup*> groups;
};

struct CEventGroup::Impl
{
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<CEvent*> events;
  CEvent* signaled{nullptr};
  int numWaits{0};
};

// ---------------------------------------------------------------- CEvent

CEvent::CEvent() : m_impl(std::make_unique<Impl>()) {}

CEvent::~CEvent() = default; // 与 Kodi 一致：事件组不得比它的事件活得更久（组析构会注销自己）

void CEvent::Set()
{
  {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->signaled = true;
  }
  m_impl->cv.notify_all();

  // 通知所有等待这个事件的组（event.mutex 已释放 → groupListMutex → group.mutex）
  std::vector<CEventGroup*> groups;
  {
    std::lock_guard<std::mutex> lock(m_impl->groupListMutex);
    groups = m_impl->groups;
  }
  for (auto* group : groups)
    group->Set(this);
}

void CEvent::Reset()
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  m_impl->signaled = false;
}

bool CEvent::Wait()
{
  return WaitImpl(std::chrono::milliseconds(-1));
}

bool CEvent::WaitImpl(std::chrono::milliseconds timeout)
{
  std::unique_lock<std::mutex> lock(m_impl->mutex);

  m_impl->numWaits++;
  if (timeout.count() < 0)
    m_impl->cv.wait(lock, [this] { return m_impl->signaled; });
  else
    m_impl->cv.wait_for(lock, timeout, [this] { return m_impl->signaled; });
  m_impl->numWaits--;

  // prepReturn：自动复位语义
  const bool ret = m_impl->signaled;
  if (m_impl->numWaits == 0)
    m_impl->signaled = false;
  return ret;
}

bool CEvent::IsSignaled() const
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  return m_impl->signaled;
}

// ---------------------------------------------------------------- CEventGroup

CEventGroup::CEventGroup(std::initializer_list<CEvent*> events) : m_impl(std::make_unique<Impl>())
{
  m_impl->events.assign(events.begin(), events.end());

  for (auto* ev : m_impl->events)
  {
    std::lock_guard<std::mutex> lock(ev->m_impl->groupListMutex); // 友元：直接访问
    ev->m_impl->groups.push_back(this);
  }
}

CEventGroup::~CEventGroup()
{
  for (auto* ev : m_impl->events)
  {
    std::lock_guard<std::mutex> lock(ev->m_impl->groupListMutex);
    auto& groups = ev->m_impl->groups;
    groups.erase(std::remove(groups.begin(), groups.end(), this), groups.end());
  }
}

CEvent* CEventGroup::wait()
{
  return WaitImpl(std::chrono::milliseconds(-1));
}

CEvent* CEventGroup::WaitImpl(std::chrono::milliseconds timeout)
{
  std::unique_lock<std::mutex> lock(m_impl->mutex);

  m_impl->numWaits++;

  // 先扫一遍：进等待前已经有事件被 Set 的情况（Kodi Event.h:196-231 的同一段逻辑）
  m_impl->signaled = nullptr;
  for (auto* ev : m_impl->events)
  {
    if (ev->IsSignaled())
      m_impl->signaled = ev;
  }

  if (!m_impl->signaled)
  {
    if (timeout.count() < 0)
      m_impl->cv.wait(lock, [this] { return m_impl->signaled != nullptr; });
    else
      m_impl->cv.wait_for(lock, timeout, [this] { return m_impl->signaled != nullptr; });
  }

  m_impl->numWaits--;

  CEvent* ret = m_impl->signaled;
  if (m_impl->numWaits == 0)
  {
    if (m_impl->signaled)
      m_impl->signaled->Wait(std::chrono::milliseconds(0)); // 消耗自动复位标志
    m_impl->signaled = nullptr;
  }
  return ret;
}

void CEventGroup::Set(CEvent* child)
{
  {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->signaled = child;
  }
  m_impl->cv.notify_all();
}
