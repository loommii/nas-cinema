// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 对应 Kodi xbmc/cores/VideoPlayer/DVDResource.h:14-37，归类 a（原样复制）。
//
// 说明：任务书写的是「CRefCounted/CRef」，但 Kodi 21.1 里已经没有这两个类了
// （grep 全树无 CRefCounted），硬解/解码器的引用计数用下面这个 IDVDResourceCounted<T>。
// 为了兼容旧写法，额外给一个 CRefCounted 别名；CRef 无对应物，用 std::shared_ptr。

#include <atomic>
#include <cassert>

template<typename T>
struct IDVDResourceCounted
{
  IDVDResourceCounted() : m_refs(1) {}
  virtual ~IDVDResourceCounted() = default;

  IDVDResourceCounted(const IDVDResourceCounted&) = delete;
  IDVDResourceCounted& operator=(const IDVDResourceCounted&) = delete;

  virtual T* Acquire()
  {
    ++m_refs;
    return static_cast<T*>(this);
  }

  virtual long Release()
  {
    long count = --m_refs;
    assert(count >= 0);
    if (count == 0)
      delete static_cast<T*>(this);
    return count;
  }

  std::atomic<long> m_refs;
};

// 旧名别名（Kodi 15 及更早的写法）。
template<typename T>
using CRefCounted = IDVDResourceCounted<T>;
