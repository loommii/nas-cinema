// SPDX-License-Identifier: AGPL-3.0-or-later
// 账号级列表偏好的屏幕侧入口（issue #62）：把「读不到就退回默认」「改一个字段前先读旧值
// 合并」收在一处，列表页 / 设置页 / 选集页共用同一套解码，避免各写一份。
//
// 与官方 `C1198fl` 的对应：
//   · LoadListPreference：账号优先 → 本地 LocalSettings 兜底（`pref_list_<key>|<guid>@<scope>`，
//     scope = 当前会话 host|user，按账号隔离）→ 默认；
//   · UpdateListPreference：先 getData 拿旧串 → 本地合并本次字段 → setData（官方 `l()`）；
//   · 写成功同时回写本地兜底，离线时下次进页仍有值（issue 建议第 3 条：保留离线可用）。
// 线程：所有回调都在工作线程触发（IVodApi 约定），调用方必须自己投回 UI 线程并按
// token/epoch 校验（AGENTS 规则 11d）。本地兜底的回写（SetString）不在这里的工作线程里做，
// 而是经调用方传入的 MessageQueue 投回 UI 线程（IStorage 契约没声明线程安全）。
#pragma once

#include "ui/contracts/IVodApi.h"
#include "ui/contracts/UiHost.h"
#include "ui/framework/MessageQueue.h"
#include "ui/services/AccountSettingsModel.h"

#include <string>

namespace ui::screens
{

namespace accountpref
{

// 本地兜底的账号作用域：官方本地 SortEntity 按 (guid, userGuid) 隔离（`V30` 的
// `SELECT * FROM sort WHERE guid = ? AND userGuid = ?`），否则换账号会读到上一个账号
// 留在地本 LocalSettings 的旧值（实机验收踩过）。这里用当前会话的 host + user 作
// 作用域；列表偏好与卡片样式共用同一套键后缀。
inline std::string LocalScope(ScreenContext const& ctx)
{
  std::string scope = ctx.session.Host();
  scope += '|';
  scope += ctx.session.User();
  if (scope == "|") scope = "-";
  return scope;
}

// 给一个本机键（`pref_card_score` 等）加上账号作用域。
inline std::string ScopedPrefKey(ScreenContext const& ctx, std::string_view key)
{
  std::string out(key);
  out += '@';
  out += LocalScope(ctx);
  return out;
}

// 本地兜底键：列表偏好按 key + mdb_guid 分开，卡片样式与选集共用一个，再带账号作用域。
inline std::string LocalKey(ScreenContext const& ctx, std::string_view key,
                            std::string_view mdbGuid)
{
  std::string out("pref_list_");
  out += key;
  if (!mdbGuid.empty())
  {
    out += '|';
    out += mdbGuid;
  }
  out += '@';
  out += LocalScope(ctx);
  return out;
}

// 账号作用域的 0/1 开关读取；没有作用域键时用 fallback。不退回设备级旧键
// （旧键没有账号维度，读它就会把上一个账号的本机设置泄漏给新账号）。
inline bool ReadScopedBoolPref(ScreenContext const& ctx, char const* key, bool fallback = true)
{
  std::string value;
  if (!ctx.services.Storage().GetString(ScopedPrefKey(ctx, key), value)) return fallback;
  return value != "0";
}

// 库根 / 目录 / 其他视频目录 / 收藏 tab / 选集 / 卡片样式的 key 与 mdb_guid。
// 目录与「其他视频」目录的 key 见 `DirectoryListKey`（依库类别选 `folder` / `other:folder`）。
struct ListKey
{
  std::string key;
  std::string mdbGuid;
};

inline ListKey LibraryListKey(std::string const& libraryGuid)
{
  return ListKey{services::accountsettings::kKeyLibrary, libraryGuid};
}

// 目录页：`mdb:list:setting:folder` + 当前目录 guid（官方 `DirectoryListViewModel.s`；
// 读侧 `C1114em` 同样读这个 key，`mdb:list:setting:item:<guid>` 只写不读是官方遗留）。
// 「其他视频」库根另有 `mdb:list:setting:other:folder` + 库根 guid（`MediaLibraryListViewModel`）。
inline ListKey DirectoryListKey(std::string const& guid, bool othersLibrary)
{
  return othersLibrary ? ListKey{services::accountsettings::kKeyOtherFolder, guid}
                       : ListKey{services::accountsettings::kKeyFolder, guid};
}

inline ListKey FavoriteListKey(std::string const& favoriteType)
{
  return ListKey{services::accountsettings::FavoriteKey(favoriteType), {}};
}

inline ListKey PlaylistKey()
{
  return ListKey{services::accountsettings::kKeyPlaylist, {}};
}

inline ListKey CardStyleKey()
{
  return ListKey{services::accountsettings::kKeyCardStyle, {}};
}

using WriteCallback = std::function<void(bool success)>;

// 读列表偏好：账号值（code=0 且有 value 且能解出对象）优先并回写本地缓存；
// 账号没有（code=-6 / 传输失败 / 解析失败）退回本地兜底；都没有给默认值（hasValue=false）。
template <typename Done>
void LoadListPreference(ScreenContext& ctx, MessageQueue* queue, ListKey const& key,
                        bool directory, Done onDone)
{
  using namespace services::accountsettings;
  IStorage* storage = &ctx.services.Storage();
  const std::string localKey = LocalKey(ctx, key.key, key.mdbGuid);
  std::string localStored;
  ListPreference local;
  if (storage->GetString(localKey, localStored))
    local = ParseListPreference(localStored, directory);
  ctx.vod.GetAccountSettingAsync(
      key.key, key.mdbGuid,
      [storage, queue, key, directory, local, localKey, onDone](
          ApiResult result, AccountSetting setting) mutable {
        if (result.transportOk && result.code == 0 && setting.hasValue)
        {
          auto remote = ParseListPreference(setting.value, directory);
          if (remote.hasValue)
          {
            // 账号值落回本地兜底（下次离线时还能读到最近一次成功的值）；投回 UI 线程写。
            const std::string serialized = SerializeListPreference(remote);
            if (queue) queue->Post(0, [storage, localKey, serialized]() {
              if (storage) storage->SetString(localKey, serialized);
            });
            onDone(remote, true);
            return;
          }
        }
        if (local.hasValue)
        {
          onDone(local, true);
          return;
        }
        // 账号与本地都没有：默认值随页面类别（库根 DESC/create_time，目录 ASC/sort_title）。
        ListPreference fallback;
        if (directory)
        {
          fallback.sortType = kSortTypeAsc;
          fallback.sortField = kSortFieldTitle;
        }
        onDone(fallback, false);
      });
}

// 兼容重载（不需要目录默认值的场景）。
template <typename Done>
void LoadListPreference(ScreenContext& ctx, MessageQueue* queue, ListKey const& key, Done onDone)
{
  LoadListPreference(ctx, queue, key, false, std::move(onDone));
}

// 读卡片样式（外观三开关）：账号优先，退回本地兜底，都没有时返回默认（全开，hasValue=false）。
template <typename Done>
void LoadCardStyle(ScreenContext& ctx, MessageQueue* queue, Done onDone)
{
  IStorage* storage = &ctx.services.Storage();
  const std::string localKey =
      LocalKey(ctx, services::accountsettings::kKeyCardStyle, {});
  std::string localStored;
  services::accountsettings::CardStylePreference local;
  if (storage->GetString(localKey, localStored))
    local = services::accountsettings::ParseCardStyle(localStored);
  ctx.vod.GetAccountSettingAsync(
      services::accountsettings::kKeyCardStyle, {},
      [storage, queue, local, localKey, onDone](ApiResult result, AccountSetting setting) mutable {
        if (result.transportOk && result.code == 0 && setting.hasValue)
        {
          auto remote = services::accountsettings::ParseCardStyle(setting.value);
          if (remote.hasValue)
          {
            const std::string serialized = services::accountsettings::SerializeCardStyle(remote);
            if (queue) queue->Post(0, [storage, localKey, serialized]() {
              if (storage) storage->SetString(localKey, serialized);
            });
            onDone(remote, true);
            return;
          }
        }
        if (local.hasValue)
        {
          onDone(local, true);
          return;
        }
        onDone(services::accountsettings::CardStylePreference{}, false);
      });
}

// 写列表偏好的一个字段：getData 旧串 → 合并 → setData。
// 账号还没有这条记录（code=-6，或 code=0 但没 value）时以本地兜底为底合并 —— 首次登录
// 无账号值沿用本地值，并在这次修改时把整条写回账号。getData 传输失败或其它业务错误时
// 不发 setData、回 false：拿不到旧串不能拿默认值把账号里的旧值盖掉。成功才写本地兜底。
inline void UpdateListPreference(ScreenContext& ctx, MessageQueue* queue, ListKey const& key,
                                 std::string const& field, std::string const& value,
                                 WriteCallback onDone, bool directory = false)
{
  IVodApi* vod = &ctx.vod;
  IStorage* storage = &ctx.services.Storage();
  const std::string localKey = LocalKey(ctx, key.key, key.mdbGuid);
  std::string localOld;
  if (storage) storage->GetString(localKey, localOld);
  vod->GetAccountSettingAsync(
      key.key, key.mdbGuid,
      [vod, storage, queue, key, field, value, directory, onDone, localOld, localKey](
          ApiResult result, AccountSetting setting) mutable {
        if (!result.transportOk)
        {
          if (onDone) onDone(false);
          return;
        }
        if (result.code != 0 && result.code != -6)
        {
          if (onDone) onDone(false);
          return;
        }
        const std::string& base =
            (result.code == 0 && setting.hasValue) ? setting.value : localOld;
        auto merged = services::accountsettings::MergeListField(base, field, value, directory);
        std::string serialized = services::accountsettings::SerializeListPreference(merged);
        AccountSetting write;
        write.key = key.key;
        write.mdbGuid = key.mdbGuid;
        write.value = serialized;
        vod->SetAccountSettingAsync(write, [storage, queue, serialized, onDone, localKey](
                                                 ApiResult resp) mutable {
          bool ok = resp.transportOk && resp.code == 0;
          if (ok && queue)
          {
            queue->Post(0, [storage, localKey, serialized]() {
              if (storage) storage->SetString(localKey, serialized);
            });
          }
          if (onDone) onDone(ok);
        });
      });
}

// 写卡片样式的一个开关：getData 旧串 → 合并 → setData。失败语义照官方（`C2257s6` case 0）：
// 调用方弹「操作失败」且开关不回退；这里只回 false。成功写本地兜底。
inline void UpdateCardStyle(ScreenContext& ctx, MessageQueue* queue, std::string const& field,
                            bool value, WriteCallback onDone)
{
  IVodApi* vod = &ctx.vod;
  IStorage* storage = &ctx.services.Storage();
  const std::string localKey =
      LocalKey(ctx, services::accountsettings::kKeyCardStyle, {});
  std::string localOld;
  if (storage) storage->GetString(localKey, localOld);
  vod->GetAccountSettingAsync(
      services::accountsettings::kKeyCardStyle, {},
      [vod, storage, queue, field, value, onDone, localOld, localKey](
          ApiResult result, AccountSetting setting) mutable {
        if (!result.transportOk)
        {
          if (onDone) onDone(false);
          return;
        }
        if (result.code != 0 && result.code != -6)
        {
          if (onDone) onDone(false);
          return;
        }
        const std::string& base =
            (result.code == 0 && setting.hasValue) ? setting.value : localOld;
        auto merged = services::accountsettings::MergeCardField(base, field, value);
        std::string serialized = services::accountsettings::SerializeCardStyle(merged);
        AccountSetting write;
        write.key = services::accountsettings::kKeyCardStyle;
        write.value = serialized;
        vod->SetAccountSettingAsync(write, [storage, queue, serialized, onDone, localKey](
                                                 ApiResult resp) mutable {
          bool ok = resp.transportOk && resp.code == 0;
          if (ok && queue)
          {
            queue->Post(0, [storage, localKey, serialized]() {
              if (storage) storage->SetString(localKey, serialized);
            });
          }
          if (onDone) onDone(ok);
        });
      });
}

// 列表偏好 ↔ 页面枚举（取值与 `User2SettingData.Sort*` / `ViewType` 同值）。
inline LibrarySort SortFromPreference(std::string const& field)
{
  using namespace services::accountsettings;
  if (field == kSortFieldTitle) return LibrarySort::Name;
  if (field == kSortFieldReleaseDate) return LibrarySort::Year;
  if (field == kSortFieldRating) return LibrarySort::Rating;
  return LibrarySort::DateAdded;
}

inline char const* SortFieldName(LibrarySort sort)
{
  using namespace services::accountsettings;
  switch (sort)
  {
  case LibrarySort::Name: return kSortFieldTitle;
  case LibrarySort::Year: return kSortFieldReleaseDate;
  case LibrarySort::Rating: return kSortFieldRating;
  default: return kSortFieldCreateTime;
  }
}

inline bool AscendingFromPreference(std::string const& sortType)
{
  return services::accountsettings::Normalized(sortType) == "asc";
}

inline char const* SortTypeName(bool ascending)
{
  return ascending ? services::accountsettings::kSortTypeAsc
                   : services::accountsettings::kSortTypeDesc;
}

// 默认值随页面类别：库根/收藏 DESC + create_time（官方 `C2726xc0.f`），目录 ASC + sort_title
// （`C1198fl.k(guid, true)` → `C2726xc0.e`）；库根再按 `C0963d2` 的强制规则在后改字段
// （IPTV / 非平铺库 → sort_title），强制逻辑在 LibraryScreen 里做，这里只给默认值。

// 偏好 → 视图枚举（库/目录/收藏共用的三种版式）。
enum class ListViewKind
{
  Vertical = 0,
  Horizontal,
  List,
};

inline ListViewKind ViewKindFromPreference(std::string const& viewType)
{
  using namespace services::accountsettings;
  if (viewType == kHorizontalPoster) return ListViewKind::Horizontal;
  if (viewType == kViewList) return ListViewKind::List;
  return ListViewKind::Vertical;
}

inline char const* ViewTypeName(ListViewKind kind)
{
  using namespace services::accountsettings;
  switch (kind)
  {
  case ListViewKind::Horizontal: return kHorizontalPoster;
  case ListViewKind::List: return kViewList;
  default: return kVerticalPoster;
  }
}

} // namespace accountpref

} // namespace ui::screens
