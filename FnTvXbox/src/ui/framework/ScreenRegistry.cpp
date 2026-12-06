// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/framework/ScreenRegistry.h"

#include <algorithm>
#include <utility>

namespace ui
{

ScreenRegistry& ScreenRegistry::Instance()
{
  // 函数局部 static：静态初始化顺序无关（各屏 TU 的注册对象在 main 前调用到这里）。
  static ScreenRegistry registry;
  return registry;
}

void ScreenRegistry::Register(std::string id, ScreenFactory factory, bool isRoot)
{
  if (id.empty() || !factory) return;
  for (auto& entry : m_entries)
  {
    if (entry.id == id)
    {
      // 重复注册（同一屏被链进两处）以最后一次为准；不在这里打日志（可能发生在静态初始化期）。
      entry.factory = std::move(factory);
      entry.isRoot = isRoot;
      return;
    }
  }
  m_entries.push_back(Entry{std::move(id), std::move(factory), isRoot});
}

std::unique_ptr<Screen> ScreenRegistry::Create(std::string_view id) const
{
  for (auto const& entry : m_entries)
  {
    if (entry.id == id && entry.factory) return entry.factory();
  }
  return nullptr;
}

bool ScreenRegistry::Has(std::string_view id) const
{
  for (auto const& entry : m_entries)
  {
    if (entry.id == id) return true;
  }
  return false;
}

std::string ScreenRegistry::RootId() const
{
  for (auto const& entry : m_entries)
  {
    if (entry.isRoot) return entry.id;
  }
  return {};
}

std::vector<std::string> ScreenRegistry::Ids() const
{
  std::vector<std::string> ids;
  ids.reserve(m_entries.size());
  for (auto const& entry : m_entries) ids.push_back(entry.id);
  return ids;
}

} // namespace ui
