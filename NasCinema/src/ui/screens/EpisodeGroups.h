// SPDX-License-Identifier: AGPL-3.0-or-later
// 剧集区间分组（官方 `AbstractC0402Pe.a` / `C0387Op.b`）：季详情页与「全部剧集」页共用。
#pragma once

#include "ui/contracts/IVodApi.h"
#include "ui/screens/detail/DetailText.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace ui::screens
{

struct EpisodeGroup
{
  std::wstring title;
  std::vector<size_t> order;  // 输入剧集数组的下标
};

// 正集号按 30 集一段切区间；无集号（<0）归「未知集」；正集号 + 未知集总数 <= 30 时
// 只产出一个 `all` 组（官方 `AbstractC0402Pe.a`，标题就是字面量 `all`）。
inline std::vector<EpisodeGroup> BuildEpisodeGroups(std::vector<EpisodeItem> const& episodes)
{
  std::vector<EpisodeGroup> groups;
  std::vector<size_t> positive;
  std::vector<size_t> unknown;
  for (size_t i = 0; i < episodes.size(); ++i)
  {
    if (episodes[i].index > 0)
      positive.push_back(i);
    else if (episodes[i].index < 0)
      unknown.push_back(i);
  }
  std::stable_sort(positive.begin(), positive.end(), [&episodes](size_t a, size_t b) {
    return episodes[a].index < episodes[b].index;
  });
  if (positive.size() + unknown.size() <= 30)
  {
    if (episodes.empty()) return groups;
    EpisodeGroup all;
    all.title = L"all";
    for (size_t i = 0; i < episodes.size(); ++i) all.order.push_back(i);
    groups.push_back(std::move(all));
    return groups;
  }
  const int maxPos = positive.empty() ? 0 : episodes[positive.back()].index;
  for (size_t idx : positive)
  {
    const int number = episodes[idx].index;
    const int base = ((number - 1) / 30) * 30;
    const int start = base + 1;
    const int end = base + 30;
    std::wstring label;
    if (end <= maxPos)
      label = std::to_wstring(start) + L" - " + std::to_wstring(end);
    else if (start == maxPos)
      label = std::to_wstring(start);
    else
      label = std::to_wstring(start) + L" - " + std::to_wstring(maxPos);
    if (groups.empty() || groups.back().title != label)
    {
      EpisodeGroup group;
      group.title = label;
      groups.push_back(std::move(group));
    }
    groups.back().order.push_back(idx);
  }
  if (!unknown.empty())
  {
    EpisodeGroup group;
    group.title = detail::kUnknownEpisode;
    group.order = std::move(unknown);
    groups.push_back(std::move(group));
  }
  return groups;
}

// 官方 `C0387Op.b(guid)`：返回 {所属组下标, 在完整剧集数组里的下标}；找不到回退 {0, 0}。
struct EpisodePosition
{
  size_t group = 0;
  size_t episode = 0;
};

inline EpisodePosition FindEpisodePosition(std::vector<EpisodeGroup> const& groups,
                                           std::vector<EpisodeItem> const& episodes,
                                           std::string const& guid)
{
  if (guid.empty()) return {};
  size_t full = episodes.size();
  for (size_t i = 0; i < episodes.size(); ++i)
  {
    if (episodes[i].guid == guid)
    {
      full = i;
      break;
    }
  }
  if (full == episodes.size()) return {};
  for (size_t g = 0; g < groups.size(); ++g)
  {
    for (size_t idx : groups[g].order)
      if (idx == full) return EpisodePosition{g, full};
  }
  return EpisodePosition{0, full};
}

// 某集（完整数组下标）属于哪一组；不在任何组内时回退 fallback。
inline size_t GroupOfEpisode(std::vector<EpisodeGroup> const& groups, size_t episode, size_t fallback)
{
  for (size_t g = 0; g < groups.size(); ++g)
  {
    for (size_t idx : groups[g].order)
      if (idx == episode) return g;
  }
  return fallback;
}

} // namespace ui::screens
