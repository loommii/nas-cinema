// SPDX-License-Identifier: AGPL-3.0-or-later
// 卡片点击的统一下落点：官方 `AbstractC0860bz.T(Context, MediaItemList)`。
//
// 收藏「全部」和搜索结果都是混合类型列表（实测收藏 3 条 = Person + TV + Movie）。
// 一律进详情页时，人物 guid 会被打到 `/v/api/v1/item/{guid}`，服务端返回 `code=-6 Not Found`；
// 人物必须走 `/v/api/v1/person/{guid}` 的独立屏。
#pragma once

#include "ui/contracts/IVodApi.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/Screen.h"

#include <string_view>
#include <utility>

namespace ui::screens
{

// 官方 `Yh0.y()` + `MediaDetailActivity` 的页族：
//   TV → FragmentTeleplay，Season → FragmentSeason，其余 → FragmentMovie。
// 这里只做 id 映射，具体页面由各自的 Screen 承担。
inline std::string_view DetailScreenForType(std::string_view type)
{
  if (type == "TV") return "detail-tv";
  if (type == "Season") return "detail-season";
  return "detail";
}

inline void OpenMediaCard(ScreenHost& host, MediaCard const& card)
{
  if (card.guid.empty()) return;
  ScreenParams params;
  params.guid = card.guid;
  params.title = card.title;
  params.type = card.type;
  // 官方 `NN` 枚举的路由：Person → PersonDetailActivity；Directory 由调用方的 isFolder
  // 分支处理；其余（Movie/TV/Episode/Season/Video）→ 各自的详情页。LiveChannel 官方直进
  // 播放页，这里仍走详情页（等直播收藏真正出现再补起播路径，避免引入未验证的播放流程）。
  if (card.type == "Person")
    host.Nav().Push("person", std::move(params));
  else if (card.isFolder || card.type == "Directory")
  {
    // 目录条目不是媒体详情：官方走 DirectoryListActivity。调用方通常已经先分支；
    // 这里兜底，避免搜索结果把目录 guid 打到 item/{guid}（服务端返回空壳）。
    params.extra.push_back({"folder", "1"});
    params.extra.push_back({"parentTitle", card.title});
    host.Nav().Push("library", std::move(params));
  }
  else
    host.Nav().Push(DetailScreenForType(card.type), std::move(params));
}

} // namespace ui::screens
