// SPDX-License-Identifier: AGPL-3.0-or-later
// 通用 LRU 缓存（条数 + 字节数双上限，先到先限）。服务层内部用。
//
// PosterLoader 用它缓存纹理句柄（≤96 张 / ≤100 MiB、LRU 淘汰）。
// 线程安全（内部互斥）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace ui::services
{

template <class T>
class LruCache
{
public:
  using SizeFn = std::function<size_t(T const&)>;

  LruCache(size_t maxEntries, size_t maxBytes, SizeFn sizeOf)
      : m_maxEntries(maxEntries), m_maxBytes(maxBytes), m_sizeOf(std::move(sizeOf))
  {
  }

  // 命中时把条目提到最前（most recently used）。
  T Get(std::string_view key)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_entries.find(std::string(key));
    if (it == m_entries.end())
      return T{};
    m_order.splice(m_order.begin(), m_order, it->second.order);
    it->second.order = m_order.begin();
    return it->second.value;
  }

  void Put(std::string key, T value)
  {
    if (!m_sizeOf)
      return;
    const size_t bytes = m_sizeOf(value);
    // 单张就超上限 / 上限为 0：不缓存（避免「刚放进去就被自己挤掉」的抖动）。
    if (bytes > m_maxBytes || m_maxEntries == 0)
      return;

    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_entries.find(key);
    if (it != m_entries.end())
    {
      m_bytes -= it->second.bytes;
      it->second.value = std::move(value);
      it->second.bytes = bytes;
      m_bytes += bytes;
      m_order.splice(m_order.begin(), m_order, it->second.order);
      it->second.order = m_order.begin();
    }
    else
    {
      m_order.push_front(key);
      Entry entry;
      entry.value = std::move(value);
      entry.bytes = bytes;
      entry.order = m_order.begin();
      m_entries.emplace(std::move(key), std::move(entry));
      m_bytes += bytes;
    }
    EvictIfNeeded();
  }

  void Clear()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_order.clear();
    m_entries.clear();
    m_bytes = 0;
  }

  size_t Count() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_entries.size();
  }

  size_t Bytes() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_bytes;
  }

  uint64_t Evictions() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_evictions;
  }

private:
  struct Entry
  {
    T value;
    size_t bytes = 0;
    typename std::list<std::string>::iterator order;
  };

  void EvictIfNeeded()
  {
    while (m_entries.size() > m_maxEntries || m_bytes > m_maxBytes)
    {
      if (m_order.empty())
        break;
      const std::string victim = m_order.back();
      m_order.pop_back();
      auto victimIt = m_entries.find(victim);
      if (victimIt == m_entries.end())
        continue;
      m_bytes -= victimIt->second.bytes;
      m_entries.erase(victimIt);
      ++m_evictions;
    }
  }

  const size_t m_maxEntries;
  const size_t m_maxBytes;
  SizeFn m_sizeOf;
  mutable std::mutex m_mutex;
  std::list<std::string> m_order; // front = most recently used
  std::unordered_map<std::string, Entry> m_entries;
  size_t m_bytes = 0;
  uint64_t m_evictions = 0;
};

} // namespace ui::services
