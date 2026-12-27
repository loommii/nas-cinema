// SPDX-License-Identifier: AGPL-3.0-or-later
// 详情页文案表：等价官方 `res/values/strings.xml` 里本页用到的那几条。
//
// 官方 2054 条字符串全部资源化，屏代码里只有 `R.string.x`；把「第 N 集」「共 N 集」「收藏失败」
// 直接拼在 C++ 里，改文案就要全仓搜中文。约定：屏层不再出现裸中文（日志除外），
// 一律走这里的常量或格式化函数。
#pragma once

#include <string>

namespace ui::screens::detail
{

// ---- 固定文案（官方 strings.xml 同名条目）----
inline constexpr wchar_t kPlay[] = L"播放";                    // strings.play
inline constexpr wchar_t kResumePlay[] = L"继续播放";            // strings.resume_play
inline constexpr wchar_t kRetry[] = L"重试";                   // MultipleStatusView 的重试
inline constexpr wchar_t kToastMarkWatched[] = L"标记成已观看";   // strings.mark_watched
inline constexpr wchar_t kToastMarkUnwatched[] = L"标记成未观看"; // strings.mark_unwatched
inline constexpr wchar_t kToastCollectOk[] = L"收藏成功";        // strings.collection_success
inline constexpr wchar_t kToastUncollectOk[] = L"取消收藏成功";  // strings.cancel_collection_success
inline constexpr wchar_t kToastCollectFail[] = L"收藏失败";      // strings.collection_fail
inline constexpr wchar_t kToastWatchedFail[] = L"标记失败";      // 官方对 watched 失败是静默；这里补一条提示
inline constexpr wchar_t kSpecialChapter[] = L"特别篇";          // strings.special_chapters
inline constexpr wchar_t kUnknownSeason[] = L"未知季";           // strings.unknown_season
inline constexpr wchar_t kUnknown[] = L"未知";                   // strings.unknown
inline constexpr wchar_t kCastMembers[] = L"演职人员";           // strings.cast_members
inline constexpr wchar_t kAllEpisodes[] = L"全部";               // strings.all
inline constexpr wchar_t kSelectEpisodes[] = L"选集";           // strings.select_episodes

// ---- 错误态（对应 T9 的 MultipleStatusView 文案）----
inline constexpr wchar_t kErrorOffline[] = L"连不上服务器";
inline constexpr wchar_t kErrorDetailPrefix[] = L"读取详情失败（code=";
inline constexpr wchar_t kErrorEpisodeList[] = L"剧集列表读取失败";

// ---- 带参数的文案（官方 `%s` 模板）----
inline std::wstring TxtSeasonCount(int count)  // strings.season「共 %s 季」
{
  return L"共 " + std::to_wstring(count) + L" 季";
}

inline std::wstring TxtSeasonNumber(int season)  // strings.which_season「第 %s 季」
{
  return L"第 " + std::to_wstring(season) + L" 季";
}

inline std::wstring TxtEpisode(int episode)  // strings.which_episode「第 %s 集」
{
  return L"第 " + std::to_wstring(episode) + L" 集";
}

// 官方 `EpisodeCardViewCore.A` 的 which_episode 分支：标题为空时用集号标签（可为「未知集」）拼。
inline std::wstring TxtWhichEpisode(std::wstring const& label)
{
  return L"第 " + label + L" 集";
}

// 官方 `EpisodeItemModel.time(hour, minute, second)`：季页大卡时长文本。
// <1h 给「M 分钟[ S 秒]」，>=1h 给「H 小时[ M 分钟]」（>=1h 不显示秒），0 给空串。
inline std::wstring TxtEpisodeTime(int seconds)
{
  if (seconds <= 0) return {};
  const int h = seconds / 3600;
  const int m = (seconds % 3600) / 60;
  const int s = seconds % 60;
  std::wstring out;
  if (h > 0)
  {
    out += std::to_wstring(h) + L" 小时";
    if (m > 0) out += L" " + std::to_wstring(m) + L" 分钟";
  }
  else if (m > 0)
  {
    out += std::to_wstring(m) + L" 分钟";
    if (s > 0) out += L" " + std::to_wstring(s) + L" 秒";
  }
  else if (s > 0)
  {
    out += std::to_wstring(s) + L" 秒";
  }
  return out;
}

inline std::wstring TxtSeasonEpisode(int season, int episode)  // C2638wb0.e() 多季分支
{
  return TxtSeasonNumber(season) + L" " + TxtEpisode(episode);
}

// ---- 官方 `C2638wb0.d()`：季/集组合的 6 个分支（strings 同名）----
inline std::wstring TxtSpecialEpisode(int episode)  // special_and_episode「特别篇 第 %s 集」
{
  return std::wstring(kSpecialChapter) + L" " + TxtEpisode(episode);
}

inline constexpr wchar_t kSpecialUnknownEpisode[] = L"特别篇 未知集";  // special_and_unknown_episode

inline std::wstring TxtSeasonUnknownEpisode(int season)  // season_and_unknown_episode
{
  return TxtSeasonNumber(season) + L" 未知集";
}

inline std::wstring TxtUnknownSeasonEpisode(int episode)  // unknown_season_and_episode
{
  return std::wstring(kUnknownSeason) + L" " + TxtEpisode(episode);
}

inline constexpr wchar_t kUnknownSeasonUnknownEpisode[] = L"未知季 未知集";
inline constexpr wchar_t kUnknownEpisode[] = L"未知集";  // strings.unknown_episode

inline std::wstring TxtEpisodeCount(int count)  // strings.collect_together「共 %s 集」
{
  return L"共 " + std::to_wstring(count) + L" 集";
}

inline std::wstring TxtPlayRemaining(std::wstring const& duration)  // strings.play_remaining_s
{
  return L"剩余 " + duration;
}

inline std::wstring TxtDetailError(int code)
{
  return std::wstring(kErrorDetailPrefix) + std::to_wstring(code) + L"）";
}

} // namespace ui::screens::detail
