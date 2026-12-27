// SPDX-License-Identifier: AGPL-3.0-or-later
// 详情页共用文案：官方 `IntroduceFlowView` / `MediaButtonView` / `C2638wb0.e`
// 的 C++ 收口。电影页和 TV 页都从这里取元信息、类型徽标和播放按钮文案，
// 免去两套页面各写一份顺序（官方 TV 不显示评分，电影显示）。
#pragma once

#include "ui/contracts/IVodApi.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/detail/DetailText.h"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

namespace ui::screens
{

// 官方 `strings.xml` 的成功提示资源（注意不是菜单里的「标记为已观看」）：
//   mark_watched   = 标记成已观看
//   mark_unwatched = 标记成未观看
inline constexpr wchar_t kToastMarkWatched[] = L"标记成已观看";
inline constexpr wchar_t kToastMarkUnwatched[] = L"标记成未观看";

// 服务端 production_countries 是 ISO 3166-1 alpha-2；官方用 tag/iso3166 表
// 本地化。这里先覆盖常见值，未知码原样显示，不把国家藏掉。
inline std::wstring CountryDisplayName(std::string const& code)
{
  if (code == "JP") return L"日本";
  if (code == "CN") return L"中国";
  if (code == "US") return L"美国";
  if (code == "KR") return L"韩国";
  if (code == "GB") return L"英国";
  if (code == "FR") return L"法国";
  if (code == "DE") return L"德国";
  if (code == "IT") return L"意大利";
  if (code == "ES") return L"西班牙";
  if (code == "CA") return L"加拿大";
  if (code == "AU") return L"澳大利亚";
  if (code == "IN") return L"印度";
  if (code == "TH") return L"泰国";
  if (code == "TW") return L"中国台湾";
  if (code == "HK") return L"中国香港";
  return Wide(code);
}

// 官方 `IntroduceFlowView.e()`：评分只对非 TV 显示；顺序是
// 评分 / 分级 / 年份 / 时长 / 国家 / 类型。段间用 " / "，同段多项用 " · "。
//
// 这里是段列表而不是一整串：官方用 FlexboxLayout 摆一段段 TextView（段间隔 16、
// 段下边距 20、最多 2 行，超了丢段补「…」）。一整串只能整体硬裁，长元信息会直接消失。
struct DetailMetaRun
{
  std::wstring text;
  bool separator = false;  // true = 段间分隔符，画更暗的色（官方 divider_divider_1）
};

inline std::vector<DetailMetaRun> BuildDetailMetaRuns(MediaDetail const& detail,
                                                      bool includeRating)
{
  // cls 相同 = 同一类（国家/类型可能多个），官方同类之间用「·」，跨类用「/」。
  struct Segment
  {
    std::wstring text;
    int cls = 0;
  };
  std::vector<Segment> segments;
  if (includeRating && detail.rating > 0.0)
    segments.push_back({FmtScore(detail.rating) + L"分", 0});
  if (!detail.contentRating.empty()) segments.push_back({Wide(detail.contentRating), 1});
  if (detail.year > 0) segments.push_back({std::to_wstring(detail.year), 2});
  if (detail.runtimeMinutes > 0)
  {
    const int hours = detail.runtimeMinutes / 60;
    const int minutes = detail.runtimeMinutes % 60;
    std::wstring span;
    if (hours > 0) span += std::to_wstring(hours) + L"小时";
    if (minutes > 0) span += std::to_wstring(minutes) + L"分钟";
    if (span.empty()) span = L"0分钟";
    segments.push_back({std::move(span), 3});
  }
  for (auto const& code : detail.countries) segments.push_back({CountryDisplayName(code), 4});
  for (auto const& genre : detail.genres) segments.push_back({Wide(genre), 5});

  std::vector<DetailMetaRun> runs;
  for (size_t i = 0; i < segments.size(); ++i)
  {
    if (i > 0)
    {
      const bool sameClass = segments[i - 1].cls == segments[i].cls;
      runs.push_back({sameClass ? L" · " : L"   /   ", true});
    }
    runs.push_back({segments[i].text, false});
  }
  return runs;
}

// 官方 `MediaDetailInfoView` 的类型徽标：优先 `ancestor_name`（「动漫」「纪录片」），
// 没有才按内容类型退回电影/电视节目。
inline std::wstring BuildDetailTypeLabel(MediaDetail const& detail)
{
  if (!detail.ancestorName.empty()) return Wide(detail.ancestorName);
  if (detail.type == "TV") return L"电视节目";
  if (detail.type == "Movie" || detail.type == "Video" || detail.type == "Episode") return L"电影";
  return {};
}

// 季名（官方 `C2638wb0.e` / `C2536vN.g` 同一套文案）：>0「第 N 季」、0「特别篇」、其余「未知季」。
inline std::wstring BuildSeasonLabel(int seasonNumber)
{
  if (seasonNumber > 0) return detail::TxtSeasonNumber(seasonNumber);
  if (seasonNumber == 0) return detail::kSpecialChapter;
  return detail::kUnknownSeason;
}

// 官方 `C2638wb0.d()`：季/集组合文案，六个分支一个不能少
// （季 -1/0/>0 × 集 -1/=N）。单季剧走 `which_episode`「第 N 集」，不进这里。
inline std::wstring BuildSeasonEpisodeLabel(int seasonNumber, int episodeNumber)
{
  if (seasonNumber == -1)
  {
    if (episodeNumber != -1) return detail::TxtUnknownSeasonEpisode(episodeNumber);
    return detail::kUnknownSeasonUnknownEpisode;
  }
  if (seasonNumber == 0)
  {
    if (episodeNumber != -1) return detail::TxtSpecialEpisode(episodeNumber);
    return detail::kSpecialUnknownEpisode;
  }
  if (episodeNumber != -1) return detail::TxtSeasonEpisode(seasonNumber, episodeNumber);
  return detail::TxtSeasonUnknownEpisode(seasonNumber);
}

// 官方 `C2638wb0.e()` 的 TV 分支：多季 → `d()`；单季 → 只写集号；集号未知（-1）→「未知集」。
// `seasonNumber/episodeNumber` 必须是当前那一集的真实值，不能拿剧集级条目的 0/0。
inline std::wstring BuildPlayLabelFor(int seasonNumber, int episodeNumber, bool multiSeason)
{
  if (multiSeason) return BuildSeasonEpisodeLabel(seasonNumber, episodeNumber);
  if (episodeNumber != -1) return detail::TxtEpisode(episodeNumber);
  return detail::kUnknownEpisode;
}

// 官方 1.5.2 `C0835be0.e()` 的 TV 分支（1.5.1 `C2638wb0.e()` 同逻辑）：输入是 `play/info`
// 按续播解析出的那一集（官方 `C2154qM` 把 `playInfo?.item?.episodeNumber/seasonNumber`
// 合并进详情 model），不是第一季第一集（issue #113）：
//   · 集号为空（null：没有 item / 字段缺失 / play/info 失败）→「播放」；
//   · 多季（`local_number_of_seasons` 缺省或 != 1）且季号非空 → `d()` 季/集六分支；
//   · 否则 集号 != -1 →「第 N 集」，集号 == -1 →「未知集」。
// 季号同样可空：多季但服务端没给季号时，官方条件 `seasonNumber != null` 不成立，
// 退化成只写集号。
inline std::wstring BuildTvPlayLabel(std::optional<int> seasonNumber,
                                     std::optional<int> episodeNumber,
                                     int localNumberOfSeasons)
{
  if (!episodeNumber.has_value()) return detail::kPlay;
  if (localNumberOfSeasons != 1 && seasonNumber.has_value())
    return BuildSeasonEpisodeLabel(*seasonNumber, *episodeNumber);
  if (*episodeNumber != -1) return detail::TxtEpisode(*episodeNumber);
  return detail::kUnknownEpisode;
}

// 电影详情续播进度条（官方 `Rg0.p0(ItemDetailModel)` 的计算部分）：只算「显不显示、
// 百分比（截断取整）、剩余秒数」，不碰绘制 —— 官方那边是持三个 View 句柄的命令式 delegate，
// 这里每帧由 Layout 重新算，不存视图状态。
struct ResumeProgress
{
  bool visible = false;
  int percent = 0;       // (int)(watched / duration * 100)，官方 setProgress((int) d)
  int remainingSec = 0;  // duration - watched
};

// 显示条件与官方 `Rg0.p0()` 一致：duration 非 0 且 watched < duration，百分比严格落在
// 1 与 99 之间。首播 / 续播判据 `C2638wb0.e()` 的 `z` 用同一个谓词，按钮文案与进度条
// 由同一个函数派生，不会一边改了另一边漏改。
inline ResumeProgress ComputeResumeProgress(int watchedSec, int durationSec)
{
  ResumeProgress out;
  if (watchedSec <= 0 || durationSec <= 0) return out;
  const double percent = static_cast<double>(watchedSec) / durationSec * 100.0;
  if (percent > 1.0 && percent < 99.0 && watchedSec < durationSec)
  {
    out.visible = true;
    out.percent = static_cast<int>(percent);
    out.remainingSec = durationSec - watchedSec;
  }
  return out;
}

// 首播 / 续播判据（官方 `C2638wb0.e()` 开头的 `z`）：watched_ts 与 duration 都有、
// duration 非 0、且进度百分比**严格落在 1 与 99 之间**。=1% 或 >=99% 都不算续播
// （刚开头几个镜头、或者已经看完）。注意不是 `watched_ts > 0`：
// `ItemDetailModel.isResumePlay()` 那个更宽松的判定官方没有用在按钮文案上。
inline bool IsResumePlayable(int watchedSec, int durationSec)
{
  return ComputeResumeProgress(watchedSec, durationSec).visible;
}

// 兜底入口（电影/季页/数据未齐时）：没有真实集号就给「播放」，不要自造「第 1 集」。
inline std::wstring BuildPlayLabel(MediaDetail const& detail)
{
  // 非剧集（Movie / Video / Episode / Directory）：有进度就是「继续播放」。
  // 官方把这一支放在 TV 之前判，TV 永远走集号文案、不看进度。
  if (detail.type != "TV")
  {
    // 已看优先于旧进度：会话覆盖层与服务端回包可能短暂不同步，确认已看后
    // 即使还留着 watched_ts 也不能再显示「继续播放」。
    if (detail.watched) return detail::kPlay;
    return IsResumePlayable(detail.watchedSec, detail.durationSec) ? detail::kResumePlay
                                                                  : detail::kPlay;
  }
  // TV：官方集号可空；`MediaDetail` 没有空值语义，`-1`（详情接口缺字段）按 null 处理 →「播放」。
  // TV 详情页实际用的是 `TvDetailScreen::LoadPlayInfo()` 合并进来的 `play/info.item` 集号。
  if (detail.episodeNumber == -1) return detail::kPlay;
  return BuildTvPlayLabel(detail.seasonNumber != -1 ? std::optional<int>(detail.seasonNumber)
                                                    : std::nullopt,
                          detail.episodeNumber, detail.localNumberOfSeasons);
}

} // namespace ui::screens
