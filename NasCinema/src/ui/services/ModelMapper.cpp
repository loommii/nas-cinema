// SPDX-License-Identifier: AGPL-3.0-or-later
// JSON → 领域模型映射实现。

#include "ui/services/ModelMapper.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>

namespace ui::services
{
namespace
{

ui::IJsonValue const* FindOrNull(ui::IJsonValue const* object, std::string_view key)
{
  if (!object || !object->IsObject())
    return nullptr;
  return object->Find(key);
}

std::string FirstString(ui::IJsonValue const* object, std::initializer_list<std::string_view> keys)
{
  for (auto key : keys)
  {
    std::string value = json::Str(object, key);
    if (!value.empty())
      return value;
  }
  return std::string();
}

bool FirstFlag(ui::IJsonValue const* object, std::initializer_list<std::string_view> keys)
{
  for (auto key : keys)
  {
    if (json::Flag(object, key))
      return true;
  }
  return false;
}

} // namespace

namespace json
{

std::string Str(ui::IJsonValue const* object, std::string_view key)
{
  auto const* value = FindOrNull(object, key);
  return value ? value->AsString() : std::string();
}

int Int(ui::IJsonValue const* object, std::string_view key, int fallback)
{
  auto const* value = FindOrNull(object, key);
  if (!value || value->IsNull())
    return fallback;
  return static_cast<int>(value->AsNumber());
}

double Num(ui::IJsonValue const* object, std::string_view key, double fallback)
{
  auto const* value = FindOrNull(object, key);
  if (!value || value->IsNull())
    return fallback;
  return value->AsNumber();
}

double NumText(ui::IJsonValue const* object, std::string_view key, double fallback)
{
  auto const* value = FindOrNull(object, key);
  if (!value || value->IsNull())
    return fallback;

  const double number = value->AsNumber();
  if (number != 0.0)
    return number;

  std::string_view text = value->AsString();
  const auto isSpace = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
  while (!text.empty() && isSpace(text.front()))
    text.remove_prefix(1);
  while (!text.empty() && isSpace(text.back()))
    text.remove_suffix(1);
  if (text.empty())
    return 0.0;
  if (text.front() == '+')
    text.remove_prefix(1);

  double parsed = 0.0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (result.ec != std::errc() || result.ptr != text.data() + text.size() ||
      !std::isfinite(parsed))
    return 0.0;
  return parsed;
}

bool Flag(ui::IJsonValue const* object, std::string_view key)
{
  auto const* value = FindOrNull(object, key);
  if (!value || value->IsNull())
    return false;
  if (value->AsBool())
    return true;
  if (value->AsNumber() != 0.0)
    return true;
  const std::string& text = value->AsString();
  return text == "1" || text == "true";
}

std::vector<std::string> StrArray(ui::IJsonValue const* value)
{
  std::vector<std::string> out;
  if (!value || !value->IsArray())
    return out;
  out.reserve(value->Size());
  for (size_t i = 0; i < value->Size(); ++i)
  {
    auto const& item = value->At(i);
    if (item.IsNull())
      continue;
    if (item.IsObject())
    {
      // genres / tags 这类对象数组：优先 name，其次 id
      std::string text = json::Str(&item, "name");
      if (text.empty())
        text = json::Str(&item, "id");
      if (!text.empty())
        out.push_back(std::move(text));
    }
    else
    {
      auto text = item.AsString();
      if (!text.empty())
        out.push_back(std::move(text));
    }
  }
  return out;
}

} // namespace json

LibraryInfo MapLibrary(ui::IJsonValue const& object)
{
  LibraryInfo info;
  info.guid = json::Str(&object, "guid");
  info.title = FirstString(&object, {"title", "name"});
  info.posters = json::StrArray(FindOrNull(&object, "posters"));
  info.poster = json::Str(&object, "poster");
  info.posterType = json::Int(&object, "poster_type", 0);
  info.category = json::Str(&object, "category");
  info.viewType = json::Int(&object, "view_type", 0);
  return info;
}

MediaItem MapMediaItem(ui::IJsonValue const& object)
{
  MediaItem item;
  item.guid = json::Str(&object, "guid");
  item.title = FirstString(&object, {"title", "name"});
  item.type = json::Str(&object, "type");
  item.poster = json::Str(&object, "poster");
  item.posters = json::Str(&object, "posters");
  item.backdrop = json::Str(&object, "backdrop");
  item.backdrops = json::Str(&object, "backdrops");
  item.parentBackdrops = json::Str(&object, "parentBackdrops");
  item.tvTitle = json::Str(&object, "tv_title");
  item.logo = FirstString(&object, {"logo", "logos"});
  item.overview = json::Str(&object, "overview");
  item.releaseDate = json::Str(&object, "release_date");
  item.airDate = json::Str(&object, "air_date");
  item.contentRating = json::Str(&object, "content_ratings");
  item.originalTitle = json::Str(&object, "original_title");
  item.productionCountries = json::StrArray(FindOrNull(&object, "production_countries"));
  item.parentGuid = json::Str(&object, "parent_guid");
  item.playItemGuid = json::Str(&object, "play_item_guid");
  item.videoGuid = json::Str(&object, "video_guid");
  item.audioGuid = json::Str(&object, "audio_guid");
  item.subtitleGuid = json::Str(&object, "subtitle_guid");
  item.ancestorName = json::Str(&object, "ancestor_name");
  item.posterList = json::StrArray(FindOrNull(&object, "poster_list"));

  // 详情 genres 是 [{id,name}]，列表卡不关心。存 id（C# 详情页用 id 查 tag/genres 表）。
  auto const* genres = FindOrNull(&object, "genres");
  if (genres && genres->IsArray())
  {
    for (size_t i = 0; i < genres->Size(); ++i)
    {
      auto const& entry = genres->At(i);
      if (entry.IsObject())
      {
        std::string id = json::Str(&entry, "id");
        if (!id.empty())
          item.genreIds.push_back(std::move(id));
        std::string name = json::Str(&entry, "name");
        if (!name.empty())
          item.genreNames.push_back(std::move(name));
      }
      else if (!entry.AsString().empty())
      {
        item.genreIds.push_back(entry.AsString());
      }
      else if (entry.AsNumber() != 0.0)
      {
        // 详情接口的 genres 元素实测可能是数字 id（C# 用 v.Stringify() 取它）。
        item.genreIds.push_back(std::to_string(static_cast<long long>(entry.AsNumber())));
      }
    }
  }

  auto const* stream = FindOrNull(&object, "media_stream");
  if (stream && stream->IsObject())
    item.resolutions = json::StrArray(FindOrNull(stream, "resolutions"));

  item.duration = json::Int(&object, "duration");
  item.watchedTs = json::Int(&object, "watched_ts");
  item.episodeNumber = json::Int(&object, "episode_number", -1);
  item.seasonNumber = json::Int(&object, "season_number", -1);
  item.numberOfSeasons = json::Int(&object, "number_of_seasons");
  item.localNumberOfSeasons = json::Int(&object, "local_number_of_seasons");
  item.localNumberOfEpisodes = json::Int(&object, "local_number_of_episodes");
  item.numberOfEpisodes = item.localNumberOfEpisodes;
  if (item.numberOfEpisodes <= 0) item.numberOfEpisodes = json::Int(&object, "number_of_episodes");
  item.canPlay = json::Int(&object, "can_play") != 0;
  item.playError = json::Str(&object, "play_error");
  item.runtimeMinutes = json::Num(&object, "runtime");
  // 官方模型把 vote_average 声明为 String，显示时才 Double.parseDouble；
  // 我们的 JSON DOM 的 AsNumber() 只认 number，得走 NumText 才读得到。
  item.voteAverage = json::NumText(&object, "vote_average");
  item.favorite = FirstFlag(&object, {"is_favorite", "favorite"});
  item.watched = FirstFlag(&object, {"is_watched", "watched"});
  return item;
}

SeasonInfo MapSeason(ui::IJsonValue const& object)
{
  SeasonInfo season;
  season.guid = json::Str(&object, "guid");
  season.title = FirstString(&object, {"title", "name"});
  season.poster = FirstString(&object, {"poster", "posters"});
  season.seasonNumber = json::Int(&object, "season_number", -1);
  season.airDate = json::Str(&object, "air_date");
  season.episodeCount = json::Int(&object, "local_number_of_episodes");
  season.rating = json::NumText(&object, "vote_average");
  season.watched = FirstFlag(&object, {"is_watched", "watched"});
  return season;
}

EpisodeInfo MapEpisode(ui::IJsonValue const& object)
{
  EpisodeInfo episode;
  episode.guid = json::Str(&object, "guid");
  episode.title = json::Str(&object, "title");
  episode.overview = json::Str(&object, "overview");
  episode.poster = FirstString(&object, {"poster", "posters"});
  episode.playItemGuid = json::Str(&object, "play_item_guid");
  episode.episodeNumber = json::Int(&object, "episode_number", -1);
  episode.seasonNumber = json::Int(&object, "season_number", -1);
  episode.duration = json::Int(&object, "duration");
  episode.watchedTs = json::Int(&object, "watched_ts");
  if (auto const* stream = FindOrNull(&object, "media_stream"))
    if (stream->IsObject()) episode.resolutions = json::StrArray(FindOrNull(stream, "resolutions"));
  episode.watched = FirstFlag(&object, {"is_watched", "watched"});
  return episode;
}

PlayRecord MapPlayRecord(ui::IJsonValue const& object)
{
  PlayRecord record;
  record.guid = json::Str(&object, "guid");
  record.title = json::Str(&object, "title");
  record.poster = FirstString(&object, {"poster", "backdrop"});
  record.backdrop = json::Str(&object, "backdrop");
  record.ts = json::Int(&object, "ts");
  record.duration = json::Int(&object, "duration");
  record.watched = FirstFlag(&object, {"watched", "is_watched"});
  record.favorite = FirstFlag(&object, {"is_favorite", "favorite"});
  record.type = json::Str(&object, "type");
  record.tvTitle = json::Str(&object, "tv_title");
  record.parentGuid = json::Str(&object, "parent_guid");
  record.mediaGuid = json::Str(&object, "media_guid");
  record.seasonNumber = json::Int(&object, "season_number");
  record.episodeNumber = json::Int(&object, "episode_number");
  record.numberOfEpisodes = json::Int(&object, "local_number_of_episodes");
  if (record.numberOfEpisodes <= 0)
    record.numberOfEpisodes = json::Int(&object, "number_of_episodes");
  if (auto const* stream = FindOrNull(&object, "media_stream"))
    if (stream->IsObject()) record.resolutions = json::StrArray(FindOrNull(stream, "resolutions"));
  return record;
}

UserInfo MapUserInfo(ui::IJsonValue const* object)
{
  UserInfo user;
  if (!object)
    return user;
  user.username = json::Str(object, "username");
  user.admin = json::Num(object, "is_admin") != 0.0;
  return user;
}

PlayInfo MapPlayInfo(ui::IJsonValue const* object)
{
  PlayInfo info;
  if (!object)
    return info;
  info.mediaGuid = json::Str(object, "media_guid");
  info.videoGuid = json::Str(object, "video_guid");
  info.audioGuid = json::Str(object, "audio_guid");
  info.subtitleGuid = json::Str(object, "subtitle_guid");
  info.ts = json::Num(object, "ts");
  return info;
}

namespace
{

std::vector<ui::IJsonValue const*> EnumerateArrayOrList(ui::IJsonValue const* value)
{
  std::vector<ui::IJsonValue const*> out;
  if (!value)
    return out;
  if (value->IsArray())
  {
    out.reserve(value->Size());
    for (size_t i = 0; i < value->Size(); ++i)
      out.push_back(&value->At(i));
    return out;
  }
  if (value->IsObject())
  {
    auto const* list = value->Find("list");
    if (list && list->IsArray())
      return EnumerateArrayOrList(list);
  }
  return out;
}

} // namespace

std::vector<MediaItem> MapMediaItems(ui::IJsonValue const* arrayOrListObject)
{
  std::vector<MediaItem> items;
  for (auto const* entry : EnumerateArrayOrList(arrayOrListObject))
  {
    if (entry->IsObject())
      items.push_back(MapMediaItem(*entry));
  }
  return items;
}

std::vector<LibraryInfo> MapLibraries(ui::IJsonValue const* array)
{
  std::vector<LibraryInfo> libraries;
  for (auto const* entry : EnumerateArrayOrList(array))
  {
    if (entry->IsObject())
      libraries.push_back(MapLibrary(*entry));
  }
  return libraries;
}

std::vector<SeasonInfo> MapSeasons(ui::IJsonValue const* array)
{
  std::vector<SeasonInfo> seasons;
  for (auto const* entry : EnumerateArrayOrList(array))
  {
    if (entry->IsObject())
      seasons.push_back(MapSeason(*entry));
  }
  return seasons;
}

std::vector<EpisodeInfo> MapEpisodes(ui::IJsonValue const* array)
{
  std::vector<EpisodeInfo> episodes;
  for (auto const* entry : EnumerateArrayOrList(array))
  {
    if (entry->IsObject())
      episodes.push_back(MapEpisode(*entry));
  }
  return episodes;
}

std::vector<PlayRecord> MapPlayRecords(ui::IJsonValue const* arrayOrListObject)
{
  std::vector<PlayRecord> records;
  for (auto const* entry : EnumerateArrayOrList(arrayOrListObject))
  {
    if (entry->IsObject())
      records.push_back(MapPlayRecord(*entry));
  }
  return records;
}

ItemPage MapItemPage(ui::IJsonValue const* dataObject)
{
  ItemPage page;
  if (!dataObject)
    return page;
  if (dataObject->IsArray())
  {
    page.items = MapMediaItems(dataObject);
    page.total = static_cast<int>(page.items.size());
    return page;
  }
  page.items = MapMediaItems(FindOrNull(dataObject, "list"));
  page.total = json::Int(dataObject, "total", static_cast<int>(page.items.size()));
  page.title = FirstString(dataObject, {"mdb_name", "ancestor_name", "title"});
  page.category = json::Str(dataObject, "mdb_category");
  return page;
}

SearchResult MapSearchResult(ui::IJsonValue const* data)
{
  SearchResult result;
  result.items = MapMediaItems(data);
  return result;
}

HomeModel MapHome(ui::IJsonValue const* libraries, ui::IJsonValue const* playList,
                  ui::IJsonValue const* favoriteSum)
{
  HomeModel home;
  home.libraries = MapLibraries(libraries);
  home.continueWatching = MapMediaItems(playList);
  if (favoriteSum && favoriteSum->IsObject())
  {
    if (auto const* total = favoriteSum->Find("totalCount"))
    {
      home.favoriteCount = static_cast<int>(total->AsNumber());
    }
    else
    {
      home.favoriteCount = json::Int(favoriteSum, "movieCount") + json::Int(favoriteSum, "tvCount") +
                           json::Int(favoriteSum, "epiCount") + json::Int(favoriteSum, "personCount");
    }
  }
  return home;
}

} // namespace ui::services
