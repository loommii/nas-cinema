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
    if (m_values.empty()) return;
    m_values.clear();
    ++m_revision;
  }

  std::uint64_t Revision() const override { return m_revision; }

private:
  std::map<std::string, bool, std::less<>> m_values;
  std::uint64_t m_revision = 0;
};

} // namespace ui
