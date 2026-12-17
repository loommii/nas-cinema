// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "ui/contracts/IWatchedState.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace ui
{

class WatchedState final : public IWatchedState
{
public:
  bool Resolve(std::string_view guid, bool fallback) const override
  {
    if (guid.empty()) return fallback;
    auto found = m_values.find(guid);
    return found == m_values.end() ? fallback : found->second;
  }

  void Set(std::string_view guid, bool watched) override
  {
    if (guid.empty()) return;
    std::string key(guid);
    auto found = m_values.find(key);
    if (found != m_values.end() && found->second == watched) return;
    m_values[std::move(key)] = watched;
    ++m_revision;
  }

  void Clear() override
  {
    if (m_values.empty() && m_progress.empty()) return;
    m_values.clear();
    m_progress.clear();
    ++m_revision;
  }

  std::uint64_t Revision() const override { return m_revision; }

  void SetProgress(std::string_view guid, int watchedSec) override
  {
    if (guid.empty() || watchedSec < 0) return;
    // 0 也是有效覆盖（已看后的墓碑），不能当成没写；详情页按 `>= 0` 优先采用。
    m_progress[std::string(guid)] = watchedSec;
  }

  int Progress(std::string_view guid) const override
  {
    if (guid.empty()) return -1;
    auto found = m_progress.find(std::string(guid));
    return found == m_progress.end() ? -1 : found->second;
  }

private:
  std::map<std::string, bool, std::less<>> m_values;
  std::map<std::string, int, std::less<>> m_progress;
  std::uint64_t m_revision = 0;
};

} // namespace ui
