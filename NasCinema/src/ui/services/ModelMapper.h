// SPDX-License-Identifier: AGPL-3.0-or-later
// JSON → 领域模型映射。
#pragma once

#include "ui/contracts/IUiServices.h"
#include "ui/services/Models.h"

#include <string>
#include <string_view>
#include <vector>

namespace ui::services
{

// 小工具：只读、容错（字段缺失/类型不符返回默认值，与 C# 页面里的 GetString/GetInt 一致）。
namespace json
{
std::string Str(ui::IJsonValue const* object, std::string_view key);
int Int(ui::IJsonValue const* object, std::string_view key, int fallback = 0);
double Num(ui::IJsonValue const* object, std::string_view key, double fallback = 0.0);
// 数字或数字字符串：官方 `vote_average` 在列表/详情都是字符串，
// `AsNumber()` 只认 JSON number，不能直接读；这里在服务层做一次转换。
double NumText(ui::IJsonValue const* object, std::string_view key, double fallback = 0.0);
// 0/1 数字、布尔、字符串 "1" 都算 true（C# GetBool 的三种形态）
bool Flag(ui::IJsonValue const* object, std::string_view key);
std::vector<std::string> StrArray(ui::IJsonValue const* value);
} // namespace json

LibraryInfo MapLibrary(ui::IJsonValue const& object);
MediaItem MapMediaItem(ui::IJsonValue const& object);
SeasonInfo MapSeason(ui::IJsonValue const& object);
EpisodeInfo MapEpisode(ui::IJsonValue const& object);
PlayRecord MapPlayRecord(ui::IJsonValue const& object);
UserInfo MapUserInfo(ui::IJsonValue const* object);
PlayInfo MapPlayInfo(ui::IJsonValue const* object);

// array 或 {list: []} 两种形态都吃（play/list 实测两种都出现过，见 HomePage.xaml.cs:397-402）。
std::vector<MediaItem> MapMediaItems(ui::IJsonValue const* arrayOrListObject);
std::vector<LibraryInfo> MapLibraries(ui::IJsonValue const* array);
std::vector<SeasonInfo> MapSeasons(ui::IJsonValue const* array);
std::vector<EpisodeInfo> MapEpisodes(ui::IJsonValue const* array);
std::vector<PlayRecord> MapPlayRecords(ui::IJsonValue const* arrayOrListObject);

// data 对象 → 分页结果（媒体库列表 / 目录 parent_guid 列表共用）。
ItemPage MapItemPage(ui::IJsonValue const* dataObject);
SearchResult MapSearchResult(ui::IJsonValue const* data);
HomeModel MapHome(ui::IJsonValue const* libraries, ui::IJsonValue const* playList,
                  ui::IJsonValue const* favoriteSum);

} // namespace ui::services
