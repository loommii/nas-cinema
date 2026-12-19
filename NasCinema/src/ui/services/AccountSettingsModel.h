// SPDX-License-Identifier: AGPL-3.0-or-later
// 账号级列表偏好（issue #62）：`user/getData` / `user/setData` 的键、取值、默认值。
//
// 官方把界面偏好序列化成 JSON 字符串存进账号（`UserSettingModel { key, mdb_guid, value }`），
// 每个页面按 key 读写整条 JSON，写前先读旧值合并一个字段再写回（`C1198fl.l`）。这里的结构与
// 取值完全照官方：
//   · 媒体库库根      `mdb:list:setting`                 mdb_guid = 库 guid
//   · 目录页          `mdb:list:setting:folder`          mdb_guid = 当前目录 guid
//   · 「其他视频」目录 `mdb:list:setting:other:folder`   mdb_guid = 库 guid
//   · 收藏页各 tab    `favorite:list:setting:<type小写>` mdb_guid = ""（空 = all）
//   · 季/全部剧集/播放页选集 `playlist:setting`          mdb_guid = ""，view_type = card / button
//   · 外观 → 卡片样式 `list:card:setting`                mdb_guid = ""，{score, watched, resolution}
#pragma once

#include "ui/services/Json.h"

#include <cctype>
#include <memory>
#include <string>
#include <string_view>

namespace ui::services
{

namespace accountsettings
{

inline constexpr char const* kKeyCardStyle = "list:card:setting";
inline constexpr char const* kKeyPlaylist = "playlist:setting";
inline constexpr char const* kKeyLibrary = "mdb:list:setting";
inline constexpr char const* kKeyFolder = "mdb:list:setting:folder";
inline constexpr char const* kKeyOtherFolder = "mdb:list:setting:other:folder";
inline constexpr char const* kKeyFavoritePrefix = "favorite:list:setting:";

// 与官方 `UserSettingData.ViewType` 同值。列表页三种版式；选集只有 card / button。
inline constexpr char const* kVerticalPoster = "vertical_poster";
inline constexpr char const* kHorizontalPoster = "horizontal_poster";
inline constexpr char const* kViewList = "list";
inline constexpr char const* kViewCard = "card";
inline constexpr char const* kViewButton = "button";

// 排序字段（`User2SettingData.SortField`）。
inline constexpr char const* kSortFieldCreateTime = "create_time";
inline constexpr char const* kSortFieldTitle = "sort_title";
inline constexpr char const* kSortFieldReleaseDate = "release_date";
inline constexpr char const* kSortFieldRating = "vote_average";

inline constexpr char const* kSortTypeAsc = "ASC";
inline constexpr char const* kSortTypeDesc = "DESC";

// 视图偏好。`hasValue` 为假 = 账号里没有这条记录（或解析失败），调用方退回默认。
struct ListPreference
{
  std::string sortType = kSortTypeDesc;
  std::string sortField = kSortFieldCreateTime;
  std::string viewType = kVerticalPoster;
  bool hasValue = false;
};

// 官方 `UserSettingData.DEFAULT_CARD`：DESC / create_time / vertical_poster，三开关全开。
struct CardStylePreference
{
  bool score = true;
  bool watched = true;
  bool resolution = true;
  bool hasValue = false;
};

// 收藏页 key：`favorite:list:setting:<小写 type 或 all>`（`FavoriteTypeViewModel.t()`）。
inline std::string FavoriteKey(std::string_view type)
{
  std::string lower(type);
  for (auto& ch : lower)
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  if (lower.empty()) lower = "all";
  return std::string(kKeyFavoritePrefix) + lower;
}

inline std::string Trimmed(std::string_view raw)
{
  size_t begin = 0;
  while (begin < raw.size() && std::isspace(static_cast<unsigned char>(raw[begin]))) ++begin;
  size_t end = raw.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(raw[end - 1]))) --end;
  return std::string(raw.substr(begin, end - begin));
}

inline std::string Normalized(std::string_view raw)
{
  std::string text = Trimmed(raw);
  for (auto& ch : text)
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return text;
}

inline bool IsKnownViewType(std::string_view value)
{
  return value == kVerticalPoster || value == kHorizontalPoster || value == kViewList;
}

// 官方 `UserSettingModel.parseValue()` + `C1198fl.f` / `Cc0.a`：
//   · value 不是 JSON 对象（空串/非法）→ 全用默认值；
//   · 字段缺失或为 null → 取默认；`sort_type` / `sort_field` / `view_type` 只认字符串；
//   · 默认值随页面类别：库根/收藏/分类 = DESC + create_time（`C2726xc0.f`），
//     目录 = ASC + sort_title（`C1198fl.k(guid, true)` 的 a=true → `C2726xc0.e`）。
inline ListPreference ParseListPreference(std::string const& value, bool directory = false)
{
  ListPreference pref;
  if (directory)
  {
    pref.sortType = kSortTypeAsc;
    pref.sortField = kSortFieldTitle;
  }
  auto parsed = ParseJson(value);
  if (!parsed || !parsed->IsObject())
    return pref;
  auto const* sortType = parsed->Find("sort_type");
  if (sortType && !sortType->IsNull() && !sortType->AsString().empty())
    pref.sortType = Normalized(sortType->AsString()) == "asc" ? kSortTypeAsc : kSortTypeDesc;
  auto const* sortField = parsed->Find("sort_field");
  if (sortField && !sortField->IsNull() && !sortField->AsString().empty())
    pref.sortField = sortField->AsString();
  auto const* viewType = parsed->Find("view_type");
  if (viewType && !viewType->IsNull() && !viewType->AsString().empty())
    pref.viewType = viewType->AsString();
  pref.hasValue = true;
  return pref;
}

// 官方 `Cc0.b`：布尔字段缺失/null 取 true（三开关默认全开）；字符串 "true"/"false" 也认。
inline bool ParseBoolField(ui::IJsonValue const& object, std::string_view key, bool fallback)
{
  auto const* field = object.Find(key);
  if (!field || field->IsNull()) return fallback;
  if (field->IsBool()) return field->AsBool();
  std::string const& text = field->AsString();
  if (text == "true") return true;
  if (text == "false") return false;
  return fallback;
}

inline CardStylePreference ParseCardStyle(std::string const& value)
{
  CardStylePreference pref;
  auto parsed = ParseJson(value);
  if (!parsed || !parsed->IsObject())
    return pref;
  pref.score = ParseBoolField(*parsed, "score", true);
  pref.watched = ParseBoolField(*parsed, "watched", true);
  pref.resolution = ParseBoolField(*parsed, "resolution", true);
  pref.hasValue = true;
  return pref;
}

inline std::string SerializeListPreference(ListPreference const& pref)
{
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("sort_type").String(pref.sortType.empty() ? kSortTypeDesc : pref.sortType);
  writer.Key("sort_field")
      .String(pref.sortField.empty() ? kSortFieldCreateTime : pref.sortField);
  writer.Key("view_type").String(pref.viewType.empty() ? kVerticalPoster : pref.viewType);
  writer.EndObject();
  return writer.Build();
}

inline std::string SerializeCardStyle(CardStylePreference const& pref)
{
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("score").Bool(pref.score);
  writer.Key("watched").Bool(pref.watched);
  writer.Key("resolution").Bool(pref.resolution);
  writer.EndObject();
  return writer.Build();
}

// 合并写：先按旧串解析出已知字段（未知键丢弃，与服务端只关心这三组键一致），
// 再改掉本次字段并序列化回紧凑 JSON 字符串 —— 即官方「getData 拿旧值 → 改一个字段 → setData」
// 的落点（`C1198fl.l` 与外观开关 `FH.java` 的同一步）。
// 注意视图名「list」与排序字段缺省值随调用方传入的旧串（合并场景）。
inline ListPreference MergeListField(std::string const& oldValue, std::string_view field,
                                     std::string_view value, bool directory = false)
{
  ListPreference pref = ParseListPreference(oldValue, directory);
  pref.hasValue = true;
  if (field == "sort_type") pref.sortType = std::string(value);
  else if (field == "sort_field") pref.sortField = std::string(value);
  else if (field == "view_type") pref.viewType = std::string(value);
  return pref;
}

inline CardStylePreference MergeCardField(std::string const& oldValue, std::string_view field,
                                          bool value)
{
  CardStylePreference pref = ParseCardStyle(oldValue);
  pref.hasValue = true;
  if (field == "score") pref.score = value;
  else if (field == "watched") pref.watched = value;
  else if (field == "resolution") pref.resolution = value;
  return pref;
}

} // namespace accountsettings

} // namespace ui::services
