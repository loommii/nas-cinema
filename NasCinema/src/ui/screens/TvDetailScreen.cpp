// SPDX-License-Identifier: AGPL-3.0-or-later
// TV 详情（官方 `FragmentTeleplay` + `fragment_teleplay.xml`）：
// 公共层（官方 `T9` / `T9.X`：信息块、按钮、背景、简介弹窗、加载 / 错误 / 收藏 / 已看）在
// DetailShared.h；本文件只写电视节目差异段：104 内边距、共 N 季、6 列季卡网格、播放按钮文案
// 取 `play/info` 解析出的那一集（官方 `C2154qM` 合并 `playInfo?.item?.episodeNumber/seasonNumber`
// → `C0835be0.e()`，issue #113）。
// 与电影详情的边界：这里不请求 `person/list`、`stream/list`、`episode/list`；
// 播放交给 `/play/info` 用 TV guid 解析续播那一集（官方 `C2419tL.v` 同路径）。
#include "ui/framework/Focus.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/ScrollablePage.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/detail/DetailParts.h"
#include "ui/screens/detail/DetailShared.h"
#include "ui/screens/detail/DetailStyle.h"
#include "ui/screens/detail/DetailText.h"

#include "Log.h"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace ui::screens
{
namespace
{

class TvDetailScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "detail-tv"; }
  char const* DebugName() const override { return "电视节目详情"; }
  std::string_view InitialFocusId() const override { return "detail-play"; }

  void OnEnter(ScreenContext& ctx, ScreenParams const& params) override
  {
    m_shared.OnEnter(Host(), params, [this](ScreenContext& c) { OnDetailLoaded(c); });
    m_seasons.clear();
    m_playLabel.clear();
    m_seasonPosters.clear();
    m_seasonRequests.clear();
    m_seasonRects.clear();
    m_seasonCountRect = Rect{};
    m_playInfoSeq = 0;
    FnTv::Log("UI TV 详情：进入 %s", m_shared.guid.c_str());
  }

  void OnLeave(ScreenContext&) override { m_shared.OnLeave(); }

  // 从播放页/季页返回：本次会话的已看覆盖层落到当前详情与季卡（官方 `refresh_movie_detail`）。
  void OnResume(ScreenContext& ctx) override
  {
    m_shared.OnResume(ctx);
    for (auto& season : m_seasons)
      season.watched = ctx.watched.Resolve(season.guid, season.watched);
    // 官方 `U9.Y()` 每次 onResume 都重跑 `MediaViewModel.i()`（play/info + item 详情）：
    // 看完第 4 集回来，play/info 已推进到下一集，按钮文案跟着更新（issue #113）。
    if (!m_shared.detail.guid.empty()) LoadPlayInfo();
  }

  void Frame(ScreenContext&, double dtSeconds) override { m_shared.Frame(dtSeconds, Metrics()); }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    m_shared.BeginLayout();
    if (m_shared.LayoutLoading()) return;
    if (m_shared.LayoutError([this]() { Reload(); })) return;

    constexpr float pad = detail::tokens::pagePadTv;

    float y = m_shared.LayoutHead(tm, pad, PlayLabel(), [this]() { Play(); }) +
              detail::tokens::seasonCountTop;

    const int seasonCount = SeasonCount();
    m_seasonCountRect = Rect{pad, y, 500.0f, detail::tokens::seasonCountH};
    if (seasonCount > 0) y += detail::tokens::seasonCountH + detail::tokens::gridTop;

    m_seasonRects.clear();
    if (!m_seasons.empty())
    {
      const int cols = detail::tokens::gridColumns;
      const float pitch = detail::tokens::gridRowPitch;
      for (size_t i = 0; i < m_seasons.size(); ++i)
      {
        const int col = static_cast<int>(i % static_cast<size_t>(cols));
        const int row = static_cast<int>(i / static_cast<size_t>(cols));
        const Rect rect{pad + static_cast<float>(col) *
                                  (detail::tokens::cardWidth + detail::tokens::gridColGap),
                        y + static_cast<float>(row) * pitch, detail::tokens::cardWidth,
                        detail::tokens::cardPosterH};
        m_seasonRects.push_back(rect);
        const size_t index = i;
        m_shared.AddFocus("detail-season-" + m_seasons[i].guid, rect,
                          [this, index]() { OpenSeason(static_cast<int>(index)); }, -1.0f,
                          detail::tokens::focusZoom,
                          detail::tokens::cardPosterH + detail::tokens::cardTitleTop +
                              detail::tokens::cardTitleH + detail::tokens::cardSubH);
      }
      const int rows = (static_cast<int>(m_seasons.size()) + cols - 1) / cols;
      y += static_cast<float>(rows) * pitch;
    }

    m_shared.page.Mark(y);
    m_shared.LayoutProfileModal(tm);
    m_shared.page.End();
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    if (m_shared.DrawStates(dc)) return;

    // 页面内容裁剪到滚动视口（官方 `TrBoxScrollView` 等价物）：卡片放大到 1.1 时不许溢出屏幕边缘。
    m_shared.page.PushClip(rf);

    m_shared.DrawHead(dc, [this](IDrawContext& d, Rect const& row) {
      const std::wstring type = BuildDetailTypeLabel(m_shared.detail);
      if (type.empty()) return;
      IconStyle icon;
      icon.size = 28.0f;
      icon.color = color::textProse;
      d.DrawIcon(kIconTv, Rect{row.x, row.y + 8.0f, 28.0f, 28.0f}, icon);
      TextStyle typeStyle = Text(28.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Middle);
      d.DrawText(type, Rect{row.x + 40.0f, row.y, 700.0f, 44.0f}, typeStyle);
    });

    const int seasonCount = SeasonCount();
    if (seasonCount > 0)
    {
      TextStyle countStyle = Text(32.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(detail::TxtSeasonCount(seasonCount), m_seasonCountRect, countStyle);
    }

    for (size_t i = 0; i < m_seasonRects.size() && i < m_seasons.size(); ++i)
    {
      auto found = m_seasonPosters.find(m_seasons[i].posterUrl);
      detail::DrawSeasonCard(dc, Host().Context(), Host().Focus(),
                             "detail-season-" + m_seasons[i].guid, m_seasons[i], m_seasonRects[i],
                             found == m_seasonPosters.end() ? nullptr : found->second);
    }

    m_shared.page.PopClip(rf);

    // 弹窗画在整页之上（官方是独立 Dialog 窗口，盖住底页与底页焦点态）。
    m_shared.DrawProfileModal(dc, rf);
  }

  std::string DebugState() const override
  {
    return m_shared.StateText() + " seasons=" + std::to_string(m_seasons.size()) +
           " localSeasons=" + std::to_string(m_shared.detail.localNumberOfSeasons) +
           " episodes=0 playLabel=" + Narrow(PlayLabel()) +
           " error=" + (m_shared.error.empty() ? "0" : "1");
  }

  bool OnBack(ScreenContext&) override { return m_shared.HandleBack(); }

  // 方向键：弹窗打开时全部转给弹窗（官方 `dialog_profile` 的 NestedScrollView：上下滚弹窗、
  // 左右/到边不动底页），不移动底页焦点。
  bool OnInput(ScreenContext&, InputEvent const& ev) override
  {
    if (m_shared.profile.IsOpen()) return m_shared.profile.OnDirection(ev);
    return m_shared.page.OnDirection(ev, Host().Focus());
  }

private:
  // 本页的滚动参数：官方 `fragment_teleplay.xml:5` 根布局四边 104、滚动容器无额外 padding。
  static PageScrollMetrics Metrics()
  {
    PageScrollMetrics metrics;
    metrics.padTop = detail::tokens::pagePadTv;
    metrics.padBottom = detail::tokens::bottomInsetTv;
    metrics.viewportInset = 0.0f;
    metrics.focusFraction = detail::tokens::focusFraction;
    return metrics;
  }

  int SeasonCount() const
  {
    return m_shared.detail.localNumberOfSeasons > 0 ? m_shared.detail.localNumberOfSeasons
                                                    : m_shared.detail.numberOfSeasons;
  }

  // 详情回调（公共层拿到 `item/{guid}` 后调用）：电视节目只接季列表与 `play/info`
  // （官方 `FragmentTeleplay` 不请求 `person/list`、`stream/list`、`episode/list`）。
  void OnDetailLoaded(ScreenContext&)
  {
    LoadSeasons();
    LoadPlayInfo();
  }

  void LoadSeasons()
  {
    auto token = m_shared.token;
    const unsigned epoch = m_shared.epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_shared.guid;
    Host().Context().vod.GetSeasonsAsync(
        guid, [this, queue, token, epoch, guid](ApiResult result, std::vector<MediaCard> seasons) {
          queue->Post(0, [this, token, epoch, guid, result, seasons = std::move(seasons)]() {
            if (!token->alive || epoch != m_shared.epoch || guid != m_shared.guid) return;
            if (!result.transportOk || result.code != 0)
            {
              m_shared.error = Narrow(detail::kErrorEpisodeList);
              return;
            }
            m_seasons = std::move(seasons);
            for (auto const& season : m_seasons) RequestSeasonPoster(season.posterUrl);
            FnTv::Log("UI TV 详情：季 %zu", m_seasons.size());
          });
        });
  }

  // 官方 `C2154qM`（`MediaViewModel.i()`）：`play/info` 与 `item/{guid}` 并发，TV 分支把
  // `playInfo?.item?.episodeNumber/seasonNumber` 写进详情 model，再交给 `C0835be0.e()` 拼
  // 播放按钮文案 —— 文案就是服务端按续播解析出的「点一下就播的那一集」。
  // 旧实现改请求 `episode/list` 固定取第一季第一集，有续播时按钮永远显示「第 1 集」（issue #113）。
  void LoadPlayInfo()
  {
    auto token = m_shared.token;
    const unsigned epoch = m_shared.epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_shared.guid;
    const unsigned seq = ++m_playInfoSeq;
    ui::PlayInfoRequest request;
    request.itemGuid = guid;  // 其余 4 个 guid 留空：官方 `C2419tL.v` 同口径，让服务端按续播解析
    Host().Context().vod.GetPlayUrlAsync(
        request, [this, queue, token, epoch, guid, seq](ApiResult result, PlayUrl play) {
          queue->Post(0, [this, token, epoch, guid, seq, result, play = std::move(play)]() {
            if (!token->alive || epoch != m_shared.epoch || guid != m_shared.guid) return;
            if (seq != m_playInfoSeq) return;  // 更旧的回包（OnResume 连发）
            // 官方 TV 分支：集号/季号取 `playInfo?.item?.*`（可空）。play/info 失败或没有
            // item → 两者 null → `C0835be0.e()` 末尾兜底「播放」。
            const bool ok = result.transportOk && result.code == 0;
            std::optional<int> episode;
            std::optional<int> season;
            if (ok && play.hasEpisodeNumber) episode = play.episodeNumber;
            if (ok && play.hasSeasonNumber) season = play.seasonNumber;
            m_playLabel = BuildTvPlayLabel(season, episode, m_shared.detail.localNumberOfSeasons);
            FnTv::Log("UI TV 详情：play/info 解析 季=%s 集=%s → 播放按钮「%s」",
                      season ? std::to_string(*season).c_str() : "null",
                      episode ? std::to_string(*episode).c_str() : "null",
                      Narrow(m_playLabel).c_str());
          });
        });
  }

  std::wstring PlayLabel() const
  {
    return m_playLabel.empty() ? std::wstring(detail::kPlay) : m_playLabel;
  }

  void RequestSeasonPoster(std::string const& url)
  {
    if (url.empty() || m_seasonRequests.count(url) != 0) return;
    auto token = m_shared.token;
    MessageQueue* queue = &Host().Messages();
    m_seasonRequests.insert(url);
    m_seasonPosters[url] = nullptr;
    Host().Context().services.Posters().Request(
        url, 400, 600, [this, queue, token, url](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, token, url, bitmap = std::move(bitmap)]() {
            if (!token->alive) return;
            m_seasonPosters[url] = bitmap;
          });
        });
  }

  // 官方 `P9` case 1：错误态重试重新请求详情（页面不重建，滚动位置回到顶部）。
  void Reload()
  {
    m_seasons.clear();
    m_playLabel.clear();
    m_seasonPosters.clear();
    m_seasonRequests.clear();
    m_shared.Reload([this](ScreenContext& c) { OnDetailLoaded(c); });
    FnTv::Log("UI TV 详情：重试 %s", m_shared.guid.c_str());
  }

  void Play()
  {
    if (m_shared.detail.guid.empty()) return;
    ScreenParams params;
    params.guid = m_shared.detail.guid;
    params.title = m_shared.detail.title;
    params.type = "TV";
    Host().Nav().Push("player", std::move(params));
  }

  void OpenSeason(int index)
  {
    if (index < 0 || index >= static_cast<int>(m_seasons.size())) return;
    ScreenParams params;
    params.guid = m_seasons[static_cast<size_t>(index)].guid;
    params.title = m_seasons[static_cast<size_t>(index)].title;
    params.type = "Season";
    Host().Nav().Push("detail-season", std::move(params));
  }

  detail::DetailShared m_shared;
  std::vector<MediaCard> m_seasons;
  std::wstring m_playLabel;   // 官方 `C0835be0.e()`：`play/info` 解析出的季/集 → 按钮文案
  std::map<std::string, std::shared_ptr<IBitmap>> m_seasonPosters;
  std::set<std::string> m_seasonRequests;
  std::vector<Rect> m_seasonRects;
  Rect m_seasonCountRect{};
  unsigned m_playInfoSeq = 0;  // `play/info` 请求序号：丢弃 OnResume 连发时的旧回包
};

UI_REGISTER_SCREEN("detail-tv", TvDetailScreen, false);

} // namespace
} // namespace ui::screens
