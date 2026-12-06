// SPDX-License-Identifier: GPL-2.0-or-later
// 对应 Kodi xbmc/threads/CriticalSection.h:16-23，归类 b（复制 + 最小补丁）。
//
// 补丁：Kodi 的 CCriticalSection 继承 CountingLockable<std::recursive_mutex>（多一个仅供调试的
// lock 计数）；这里直接用 std::recursive_mutex，语义一致（递归、可被 unique_lock 使用）。

#include "kodi/platform/CriticalSection.h"

void CCriticalSection::lock()
{
  m_mutex.lock();
}

void CCriticalSection::unlock()
{
  m_mutex.unlock();
}

bool CCriticalSection::try_lock()
{
  return m_mutex.try_lock();
}

CSingleLock::CSingleLock(CCriticalSection& cs) : m_cs(cs)
{
  m_cs.lock();
}

CSingleLock::~CSingleLock()
{
  m_cs.unlock();
}

// 构造时解锁、析构时重新加锁。用途见 RenderManager::Render 的 CSingleExit 手法。
CSingleExit::CSingleExit(CCriticalSection& cs) : m_cs(cs)
{
  m_cs.unlock();
}

CSingleExit::~CSingleExit()
{
  m_cs.lock();
}
