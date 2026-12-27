// SPDX-License-Identifier: AGPL-3.0-or-later
// 领域模型：服务层解析 JSON 后交给屏幕层的只读结构（字段名对齐官方 APK
// 实际读取的 JSON 字段表）。
//
// 自成一套 struct 而不把 IJsonValue 传进屏幕层：屏幕层只关心「有哪些字段」，
// 不该知道服务端字段名的大小写/0-1/布尔混用（如 watched vs is_watched）。
#pragma once

#include <string>
#include <vector>

namespace ui::services
{

struct LibraryInfo
{
  std::string guid;
  std::string title;
  std::vector<std::string> posters; // 库封面（mediadb/list 的 posters[]）
  std::string poster;               // 自定义封面（poster_type==1 时官方只画这张）
  int posterType = 0;               // 0 = 自动拼贴，1 = 自定义封面（MediaAlbumModel.isCustomPoster）
  std::string category;             // 服务端 MediaAlbumModel.category（Movie/TV/Mix/Others/IPTV）
  // issue #62：mediadb/list 的 `view_type`（1 = 平铺库，官方 `MediaAlbumModel.isTiled()`；库根的
  // 排序字段强制规则要用）。
  int viewType = 0;
};

// 详情/列表条目。列表接口与详情接口字段名不同（watched vs is_watched、
// poster vs posters），映射时两套都读（见 DetailPage.xaml.cs:881-884 的注释）。
struct MediaItem
{
  std::string guid;
  std::string title;
  std::string type; // Movie / TV / Episode / Directory / Video / Person ...
  std::string poster;
  std::string posters;
  std::string backdrop;
  std::string backdrops;
  std::string parentBackdrops; // 季条目上父剧集的背景（官方 `parentBackdrops`）
  std::string tvTitle;         // `tv_title`：季/集条目上的剧名
  std::string logo;
  std::string overview;
  std::string releaseDate;
  std::string airDate;
  std::string contentRating; // content_ratings（详情信息行，DetailPage.xaml.cs:820-821）
  std::string originalTitle;
  std::vector<std::string> productionCountries;
  std::string parentGuid;
  std::string playItemGuid;
  std::string videoGuid;
  std::string audioGuid;
  std::string subtitleGuid;
  std::string ancestorName;
  std::vector<std::string> posterList;  // type=Directory 的拼贴（最多 4 张）
  std::vector<std::string> genreIds;    // 详情 genres[].id
  std::vector<std::string> genreNames;  // 详情 genres[].name（有就用，没有回退 id）
  std::vector<std::string> resolutions; // media_stream.resolutions[]
  int duration = 0;                     // 秒（服务端字段 duration）
  int watchedTs = 0;                    // 已看进度（秒，服务端 watched_ts）：详情页「继续播放」判据
  int episodeNumber = -1;
  int seasonNumber = -1;
  int numberOfSeasons = 0;
  int localNumberOfSeasons = 0;
  int localNumberOfEpisodes = 0;
  bool canPlay = false;
  std::string playError;
  // 季集总数（`local_number_of_episodes` 优先，官方续播卡「共 N 集」用它，t101）
  int numberOfEpisodes = 0;
  double runtimeMinutes = 0.0; // 详情 runtime
  double voteAverage = 0.0;
  bool favorite = false; // is_favorite
  bool watched = false;  // 列表 watched / 详情 is_watched

  bool IsDirectory() const { return type == "Directory"; }
  std::string BestPoster() const
  {
    if (!poster.empty())
      return poster;
    if (!posters.empty())
      return posters;
    return backdrop;
  }
};

struct SeasonInfo
{
  std::string guid;
  std::string title;
  std::string poster;
  std::string airDate;   // `air_date`：季卡副标题里的年份来源（`C2638wb0.h` → `Wk0.E`）
  int seasonNumber = -1;
  // 本地集数。官方季卡副标题只认 `local_number_of_episodes`（`C2638wb0.h` 的 iIntValue2），
  // 为 0 时退回季名，所以这里不拿 `number_of_episodes` 兜底。
  int episodeCount = 0;
  double rating = 0.0;
  bool watched = false;
};

struct EpisodeInfo
{
  std::string guid;
  std::string title;
  std::string overview;
  std::string poster;
  std::string playItemGuid;
  int episodeNumber = -1;
  int seasonNumber = -1;
  int duration = 0;
  int watchedTs = 0;                    // watched_ts（秒）：季页大卡续播进度条
  std::vector<std::string> resolutions; // media_stream.resolutions[]：卡面清晰度角标
  bool watched = false;
};

struct PlayRecord
{
  std::string guid;
  std::string title;
  std::string poster;
  std::string backdrop;
  int ts = 0;       // 续播秒数（有就带）
  int duration = 0; // 总时长（秒）：算续播进度条用
  bool watched = false;
  bool favorite = false;
  // t101：官方续播卡副标题要按类型分支（电影/第 N 季 · 第 N 集/共 N 集/直播），
  // 标题对 Episode 用 tv_title（`GA.onBindViewHolder`）。
  std::string type;
  std::string tvTitle;
  std::string parentGuid; // issue #85：`parent_guid`（Episode → 季 guid；Video → 目录 guid）
  std::string mediaGuid;  // issue #85：`media_guid`
  std::vector<std::string> resolutions;
  int seasonNumber = 0;
  int episodeNumber = 0;
  int numberOfEpisodes = 0;
};

struct HomeModel
{
  std::vector<LibraryInfo> libraries;
  std::vector<MediaItem> continueWatching;
  int favoriteCount = 0;
};

// 首页里「某个媒体库一行」：库信息 + 第一页条目。
struct LibrarySection
{
  LibraryInfo library;
  std::vector<MediaItem> items;
  int total = 0;
};

// 目录页（type=Directory）与媒体库页共用的分页结果。
struct ItemPage
{
  std::vector<MediaItem> items;
  int total = 0;
  std::string title;    // data.mdb_name / ancestor_name
  std::string category; // data.mdb_category
};

struct SearchResult
{
  std::vector<MediaItem> items;
};

struct UserInfo
{
  std::string username;
  bool admin = false;
};

struct PlayInfo
{
  std::string mediaGuid;
  std::string videoGuid;
  std::string audioGuid;
  std::string subtitleGuid;
  double ts = 0.0; // 续播秒数
};

// 清晰度档位只有 `ui::PlayQuality`（IVodApi.h）一份。这里曾有同形的 `QualityInfo` +
// `MapQualities`，因无生产调用点已删除（代码评审 P1-6）。

} // namespace ui::services
