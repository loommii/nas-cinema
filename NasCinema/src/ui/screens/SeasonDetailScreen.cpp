// SPDX-License-Identifier: AGPL-3.0-or-later
// Season 详情（官方 `FragmentSeason` + `fragment_season.xml`）：
// 316×474 海报在左、信息在右、按钮行，下面是季内剧集网格。
// 官方 TV 详情的季卡点击后进入这里；详情页本身不预取剧集。
#include "ui/framework/Focus.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollablePage.h"
#include "ui/framework/ScrollModel.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AccountPrefs.h"
#include "ui/screens/CardPaint.h"
#include "ui/screens/DetailCommon.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/Skeleton.h"
#include "ui/screens/ViewTypeSwitcher.h"
#include "ui/screens/detail/DetailParts.h"
#include "ui/screens/detail/DetailStyle.h"
#include "ui/screens/detail/DetailText.h"

#include "Log.h"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ui::screens
{
namespace
{

class SeasonDetailScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "detail-season"; }
  char const* DebugName() const override { return "季详情"; }
  std::string_view InitialFocusId() const override { return "detail-play"; }

  void OnEnter(ScreenContext& ctx, ScreenParams const& params) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_guid = params.guid;
    m_detail = MediaDetail{};
    m_episodes.clear();
    m_error.clear();
    m_loading = true;
    m_page = ScrollablePage{};
    m_backdrop.reset();
    m_poster.reset();
    m_lastFocus.clear();
    m_overviewSource.clear();
    m_overviewLines.clear();
    m_metaRects.clear();
    m_episodePosters.clear();
    m_episodeRequests.clear();
    // 官方 `C1903o00` case 0：账号 `playlist:setting` 的 view_type != "button" 即卡片模式。
    m_cardMode = true;
    m_prefSeq = 0;
    m_episodeButtonRects.clear();
    m_viewTypeLayout = {};
    LoadPlaylistPreference(ctx);
    Load(ctx);
    FnTv::Log("UI Season 详情：进入 %s", m_guid.c_str());
  }

  void OnLeave(ScreenContext&) override
  {
    if (m_token) m_token->alive = false;
    ++m_epoch;
    ++m_prefSeq;
  }

  // 从播放页/选集页返回：已看覆盖层落到当前详情与剧集（官方 `refresh_movie_detail`）。
  void OnResume(ScreenContext& ctx) override
  {
    if (m_detail.guid.empty()) return;
    m_detail.watched = ctx.watched.Resolve(m_detail.guid, m_detail.watched);
    for (auto& episode : m_episodes)
      episode.watched = ctx.watched.Resolve(episode.guid, episode.watched);
  }

  void Frame(ScreenContext&, double dtSeconds) override
  {
    m_clock += dtSeconds;
    m_page.Begin(dtSeconds, Metrics());

    const std::string& focused = Host().Focus().FocusedId();
    if (focused.empty() || focused == m_lastFocus) return;
    m_lastFocus = focused;
    for (auto const& item : m_focusRects)
    {
      if (item.id != focused) continue;
      m_page.EnsureVisible(item.content.y, item.content.Bottom());
      break;
    }
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    m_focusRects.clear();
    if (m_loading && m_detail.guid.empty() && m_error.empty())
    {
      Host().Focus().Add("detail-loading", Rect{0, 0, 1, 1}, true, []() {}, {}, -1.0f);
      return;
    }

    constexpr float pad = 80.0f;
    constexpr float posterW = 316.0f;
    constexpr float posterH = 474.0f;
    constexpr float infoX = pad + posterW + 60.0f;
    constexpr float infoW = 1920.0f - infoX - pad;
    float y = m_page.ContentTop();

    // 错误态：官方详情页同样走 MultipleStatusView + 重试。
    if (!m_error.empty())
    {
      m_retryRect = detail::LayoutRetryButton(kDesignWidth * 0.5f, 640.0f);
      AddFocus("detail-retry", m_retryRect, [this]() { Reload(); }, -1.0f);
      m_page.Mark(m_retryRect.Bottom());
      m_page.End();
      return;
    }

    m_posterRect = Rect{pad, y, posterW, posterH};
    m_titleRect = Rect{infoX, y, infoW, 76.0f};
    float infoY = y + 76.0f + 8.0f;

    // 元信息流（官方 IntroduceFlowView）：季详情显示评分，段宽按右侧信息列算。
    {
      const TextStyle metaStyle = Text(28.0f, style::textTitle);
      const float lineH = std::max(detail::LineHeight(tm, metaStyle), 1.0f);
      m_metaRects = detail::LayoutMetaRuns(tm, BuildDetailMetaRuns(m_detail, true), infoX, infoY,
                                          infoW, detail::tokens::metaMaxLines, lineH);
      float bottom = infoY;
      for (auto const& run : m_metaRects) bottom = std::max(bottom, run.rect.Bottom());
      infoY = bottom + detail::tokens::metaBottom;
    }

    // 简介：非 TV 官方 4 行（T9.java:200）。
    {
      TextStyle overviewStyle = Text(28.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Top,
                                     Overflow::Clip);
      overviewStyle.lineSpacing = detail::tokens::overviewLineSpacing;
      m_overviewLineH = std::max(detail::LineHeight(tm, overviewStyle), 1.0f);
      const std::wstring source = Wide(m_detail.overview);
      if (source != m_overviewSource || infoW != m_overviewWidth)
      {
        m_overviewSource = source;
        m_overviewWidth = infoW;
        m_overviewLines = detail::SplitLines(tm, source, overviewStyle, infoW,
                                             detail::tokens::overviewLinesOther);
      }
      const float h = m_overviewLineH * static_cast<float>(m_overviewLines.size());
      m_overviewRect = Rect{infoX, infoY, infoW, h};
      infoY += h + 28.0f;
    }

    const std::wstring playLabel = PlayLabel();
    m_buttons = detail::LayoutActionButtons(tm, infoX, infoY, playLabel);
    m_playRect = m_buttons.play;
    m_favRect = m_buttons.fav;
    m_watchedRect = m_buttons.watched;
    AddFocus("detail-play", m_playRect, [this]() { Play(); }, -1.0f,
             detail::tokens::focusZoom);
    AddFocus("detail-fav", m_favRect, [this]() { ToggleFavorite(); }, -1.0f,
             detail::tokens::focusZoom);
    AddFocus("detail-watched", m_watchedRect, [this]() { ToggleWatched(); }, -1.0f,
             detail::tokens::focusZoom);

    y = std::max(y + posterH, infoY + detail::tokens::buttonHeight) + 52.0f;
    m_episodeRects.clear();
    m_episodeButtonRects.clear();
    m_viewTypeLayout = {};
    if (!m_episodes.empty())
    {
      // 官方 `fragment_season.xml`：剧集区上方一行 `LinearLayout(gravity=end|center, paddingTop 26)`，
      // 最右是 `view_type_switcher`（marginStart 28、marginEnd 80）。我们的根已按 80 左右内边距排，
      // 所以这里把切换器贴右放在 1920 − 80 − 106 = 1734；选集行高 56（切换器容器）。
      const float switcherY = y + 26.0f;
      const Point origin{kDesignWidth - pad - viewtype::kContainerW, switcherY};
      m_viewTypeLayout = viewtype::ComputeLayout(origin);
      viewtype::RegisterFocus(Host().Focus(), m_viewTypeLayout, "detail-vt-",
                              [this](bool cardMode) { SelectViewMode(cardMode); });
      y = switcherY + viewtype::kContainerH;
      if (m_cardMode)
      {
        // 官方 `rl_episode`：marginTop 34、左右 80、横向三列 544×308 大卡（间距 40）。
        y += 34.0f;
        constexpr float cardW = 544.0f;
        constexpr float cardH = 308.0f;
        constexpr float gapX = 40.0f;
        constexpr float gapY = 40.0f;
        for (size_t i = 0; i < m_episodes.size(); ++i)
        {
          const int col = static_cast<int>(i % 3);
          const int row = static_cast<int>(i / 3);
          const Rect rect{pad + static_cast<float>(col) * (cardW + gapX),
                          y + static_cast<float>(row) * (cardH + 96.0f + gapY), cardW,
                          cardH + 96.0f};
          m_episodeRects.push_back(rect);
          const size_t index = i;
          AddFocus("detail-ep-" + m_episodes[i].guid, rect,
                   [this, index]() { PlayEpisode(static_cast<int>(index)); }, -1.0f);
        }
        const int rows = (static_cast<int>(m_episodes.size()) + 2) / 3;
        y += static_cast<float>(rows) * (cardH + 96.0f + gapY);
      }
      else
      {
        // 官方 `rl_episode_button`：marginTop 34、左右 80、15 列编号网格（间距 18、格子 64 高，
        // 行高 = 64 + 18）。每一格 64 高、圆角 10。
        y += 34.0f;
        constexpr int cols = 15;
        constexpr float cellH = 64.0f;
        constexpr float gap = 18.0f;
        const float cellW =
            (kDesignWidth - pad * 2.0f - static_cast<float>(cols - 1) * gap) / static_cast<float>(cols);
        for (size_t i = 0; i < m_episodes.size(); ++i)
        {
          const int col = static_cast<int>(i % cols);
          const int row = static_cast<int>(i / cols);
          const Rect rect{pad + static_cast<float>(col) * (cellW + gap),
                          y + static_cast<float>(row) * (cellH + gap), cellW, cellH};
          m_episodeButtonRects.push_back(rect);
          const size_t index = i;
          AddFocus("detail-epb-" + m_episodes[i].guid, rect,
                   [this, index]() { PlayEpisode(static_cast<int>(index)); }, -1.0f);
        }
        const int rows = (static_cast<int>(m_episodes.size()) + cols - 1) / cols;
        y += static_cast<float>(rows) * (cellH + gap);
      }
    }

    m_page.Mark(y);
    m_page.End();
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent1);

    if (m_loading && m_detail.guid.empty() && m_error.empty())
    {
      SkeletonStyle skeleton;
      DrawSkeletonDetail(dc, skeleton, SkeletonPhase(m_clock, skeleton.periodSec));
      return;
    }

    if (m_backdrop)
      DrawCover(dc, m_backdrop, Rect{0, 0, kDesignWidth, kDesignHeight}, 0.0f, style::bgContent0);
    dc.FillGradientRect(Rect{0, 0, 1500.0f, kDesignHeight},
                        Color::FromBytes(0x10, 0x11, 0x14, 0xF2),
                        Color::FromBytes(0x10, 0x11, 0x14, 0x00), Gradient::Horizontal);
    dc.FillGradientRect(Rect{0, 560.0f, kDesignWidth, 520.0f},
                        Color::FromBytes(0x10, 0x11, 0x14, 0x00),
                        Color::FromBytes(0x10, 0x11, 0x14, 0xFF), Gradient::Vertical);

    if (!m_error.empty())
    {
      DrawStateMessage(dc, Rect{104, 420, 1712, 180}, Wide(m_error), L"", true);
      detail::DrawRetryButton(dc, m_retryRect, Host().Focus().IsFocused("detail-retry"));
      return;
    }

    // 页面内容裁剪到滚动视口（官方 `TrBoxScrollView` 的等价物）。
    m_page.PushClip(rf);

    DrawCover(dc, m_poster, m_posterRect, 16.0f, style::bgPlaceholder);

    TextStyle title = Text(56.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Middle);
    dc.DrawText(Wide(m_detail.title), m_titleRect, title);
    detail::DrawMetaRuns(dc, m_metaRects);
    TextStyle overview = Text(28.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Top,
                              Overflow::Clip);
    overview.lineSpacing = detail::tokens::overviewLineSpacing;
    detail::DrawLines(dc, m_overviewLines, m_overviewRect, overview, m_overviewLineH);
    detail::DrawActionButtons(dc, Host().Focus(), {"detail-play", "detail-fav", "detail-watched"},
                              m_buttons, PlayLabel(), m_detail.favorite,
                              m_detail.watched);

    for (size_t i = 0; i < m_episodeRects.size() && i < m_episodes.size(); ++i)
      DrawEpisode(dc, m_episodes[i], m_episodeRects[i]);

    if (!m_episodes.empty())
    {
      if (!m_viewTypeLayout.card.IsEmpty())
      {
        const Point origin{m_viewTypeLayout.card.x - viewtype::kContainerPad,
                           m_viewTypeLayout.card.y - viewtype::kContainerPad};
        viewtype::DrawContainer(dc, origin);
        viewtype::Draw(dc, m_viewTypeLayout, m_cardMode,
                       Host().Focus().IsFocused(viewtype::CardId("detail-vt-")),
                       Host().Focus().IsFocused(viewtype::ButtonId("detail-vt-")));
      }
      // 编号格子画在切换器之后（二者不重叠，顺序不影响观感），但卡片模式下不画。
      if (!m_cardMode)
      {
        for (size_t i = 0; i < m_episodeButtonRects.size() && i < m_episodes.size(); ++i)
          DrawEpisodeButton(dc, m_episodes[i], m_episodeButtonRects[i]);
      }
    }

    m_page.PopClip(rf);
  }

  std::string DebugState() const override
  {
    return "guid=" + m_guid + " type=Season episodes=" + std::to_string(m_episodes.size()) +
           " loading=" + (m_loading ? "1" : "0") +
           " error=" + (m_error.empty() ? "0" : "1") +
           " view=" + (m_cardMode ? std::string("card") : std::string("button")) +
           " cards=" + std::to_string(m_episodeRects.size()) +
           " buttons=" + std::to_string(m_episodeButtonRects.size());
  }

  bool OnBack(ScreenContext&) override { return false; }

  // 方向键：官方季页根同样是 `TrBoxScrollView`，焦点到边缘后页面继续滚。
  bool OnInput(ScreenContext&, InputEvent const& ev) override
  {
    return m_page.OnDirection(ev, Host().Focus());
  }

private:
  struct FocusRect
  {
    std::string id;
    Rect content;
  };

  void AddFocus(std::string const& id, Rect const& rect, std::function<void()> activate,
                float radius, float zoom = 1.0f)
  {
    m_focusRects.push_back(FocusRect{id, Rect{rect.x, rect.y + m_page.scroll.offset, rect.w, rect.h}});
    Host().Focus().Add(id, rect, true, std::move(activate), {}, radius, {}, false, zoom);
  }

  // 本页的滚动参数：官方 `fragment_season.xml:4-5`（根 paddingTop/Bottom 96 + ScrollView paddingBottom 100；
  // ScrollView 是 clipToPadding=false，那 100 是内容留白，视口仍是整屏）。
  static PageScrollMetrics Metrics()
  {
    PageScrollMetrics metrics;
    metrics.padTop = detail::tokens::pagePadSeason;
    metrics.padBottom = detail::tokens::bottomInsetSeason;
    metrics.viewportInset = 0.0f;
    metrics.focusFraction = detail::tokens::focusFraction;
    return metrics;
  }

  // 季详情页的播放按钮：进入季内第一集（官方季页同样给「第 1 集」，没有剧集时退回「播放」）。
  std::wstring PlayLabel() const
  {
    return m_episodes.empty() ? std::wstring(detail::kPlay) : detail::TxtEpisode(1);
  }

  void Load(ScreenContext& ctx)
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    ctx.vod.GetItemDetailAsync(guid, [this, queue, token, epoch, guid](ApiResult result,
                                                                      MediaDetail detail) {
      queue->Post(0, [this, token, epoch, guid, result, detail = std::move(detail)]() {
        if (!token->alive || epoch != m_epoch || guid != m_guid) return;
        m_loading = false;
        if (!result.transportOk)
        {
          m_error = Narrow(detail::kErrorOffline);
          return;
        }
        if (result.code != 0)
        {
          m_error = Narrow(detail::TxtDetailError(result.code));
          return;
        }
        m_detail = std::move(detail);
        // 背景按画布同宽取图（官方详情页 Oh0.g(1920, url)），1280 会被放大 1.5×。
    RequestImage(m_detail.backdropUrl, 1920, 1080, true);
        RequestImage(m_detail.posterUrl, 600, 900, false);
        LoadEpisodes();
      });
    });
  }

  void LoadEpisodes()
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    Host().Context().vod.GetEpisodesAsync(
        guid, [this, queue, token, epoch, guid](ApiResult result,
                                                std::vector<EpisodeItem> episodes) {
          queue->Post(0, [this, token, epoch, guid, result, episodes = std::move(episodes)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (!result.transportOk || result.code != 0)
            {
              m_error = Narrow(detail::kErrorEpisodeList);
              return;
            }
            m_episodes = std::move(episodes);
            for (auto const& episode : m_episodes) RequestEpisodePoster(episode.posterUrl);
            FnTv::Log("UI Season 详情：剧集 %zu", m_episodes.size());
          });
        });
  }

  // 官方详情页的错误态「重试」：清空本轮数据后重新拉 item + episode。
  void Reload()
  {
    if (m_token) m_token->alive = false;
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_detail = MediaDetail{};
    m_episodes.clear();
    m_episodePosters.clear();
    m_episodeRequests.clear();
    m_backdrop.reset();
    m_poster.reset();
    m_error.clear();
    m_overviewSource.clear();
    m_overviewLines.clear();
    m_metaRects.clear();
    m_loading = true;
    m_page = ScrollablePage{};
    Load(Host().Context());
    FnTv::Log("UI Season 详情：重试 %s", m_guid.c_str());
  }

  void RequestImage(std::string const& url, int width, int height, bool backdrop)
  {
    if (url.empty()) return;
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    Host().Context().services.Posters().Request(
        url, width, height, [this, queue, token, backdrop](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, token, backdrop, bitmap = std::move(bitmap)]() {
            if (!token->alive) return;
            if (backdrop) m_backdrop = bitmap;
            else m_poster = bitmap;
          });
        });
  }

  void RequestEpisodePoster(std::string const& url)
  {
    if (url.empty() || m_episodeRequests.count(url) != 0) return;
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    m_episodeRequests.insert(url);
    m_episodePosters[url] = nullptr;
    Host().Context().services.Posters().Request(
        url, 600, 340, [this, queue, token, url](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, token, url, bitmap = std::move(bitmap)]() {
            if (!token->alive) return;
            m_episodePosters[url] = bitmap;
          });
        });
  }

  void DrawEpisode(IDrawContext& dc, EpisodeItem const& episode, Rect const& rect)
  {
    const bool focused = Host().Focus().IsFocused("detail-ep-" + episode.guid);
    const Rect poster{rect.x, rect.y, 544.0f, 308.0f};
    dc.FillRoundedRect(poster, 16.0f, style::bgPlaceholder);
    auto found = m_episodePosters.find(episode.posterUrl);
    DrawCover(dc, found == m_episodePosters.end() ? nullptr : found->second, poster, 16.0f,
              style::bgPlaceholder);
    if (focused) dc.StrokeRoundedRect(poster, 16.0f, 4.0f, style::borderBorder4);
    else dc.StrokeRoundedRect(poster, 16.0f, 1.0f, style::borderBorder0);

    TextStyle title = Text(32.0f, style::textTitle, style::weightBold);
    const std::wstring number = episode.index > 0 ? std::to_wstring(episode.index) + L"." : L"";
    dc.DrawText(number + Wide(episode.title),
                Rect{rect.x, poster.Bottom() + 16.0f, rect.w, 44.0f}, title);
    if (episode.durationSec > 0)
    {
      TextStyle duration = Text(24.0f, style::textDesc);
      dc.DrawText(FmtTime(static_cast<int64_t>(episode.durationSec) * 1000),
                  Rect{rect.x, poster.Bottom() + 62.0f, rect.w, 34.0f}, duration);
    }
  }

  void Play()
  {
    if (!m_episodes.empty())
    {
      PlayEpisode(0);
      return;
    }
    if (m_detail.guid.empty()) return;
    ScreenParams params;
    params.guid = m_detail.guid;
    params.title = m_detail.title;
    params.type = "Season";
    Host().Nav().Push("player", std::move(params));
  }

  void PlayEpisode(int index)
  {
    if (index < 0 || index >= static_cast<int>(m_episodes.size())) return;
    ScreenParams params;
    params.guid = m_episodes[static_cast<size_t>(index)].guid;
    params.title = m_detail.title + " · " + m_episodes[static_cast<size_t>(index)].title;
    params.index = index;
    // 不传季 guid：播放页的「选集」判据只认 play/info 的 parent_guid（见 PlayerScreen::HasEpisodeTab）。
    params.extra.push_back({"series", m_detail.title});
    Host().Nav().Push("player", std::move(params));
  }

  void ToggleFavorite()
  {
    if (m_detail.guid.empty()) return;
    const bool want = !m_detail.favorite;
    m_detail.favorite = want;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ScreenHost* host = &Host();
    const std::string guid = m_detail.guid;
    Host().Context().vod.SetFavoriteAsync(
        guid, want, [this, queue, token, epoch, host, guid, want](ApiResult result) {
          queue->Post(0, [this, token, epoch, host, guid, want, result]() {
            if (!token->alive || epoch != m_epoch) return;
            if (!result.transportOk || result.code != 0)
            {
              m_detail.favorite = !want;
              host->ShowToast(detail::kToastCollectFail);
            }
            else
            {
              host->ShowToast(want ? detail::kToastCollectOk : detail::kToastUncollectOk);
            }
          });
        });
  }

  void ToggleWatched()
  {
    if (m_detail.guid.empty()) return;
    const bool want = !m_detail.watched;
    m_detail.watched = want;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ScreenHost* host = &Host();
    IWatchedState* watched = &Host().Context().watched;
    const std::string guid = m_detail.guid;
    const int progressBefore = watched->Progress(guid);
    Host().Context().vod.SetWatchedAsync(
        guid, want,
        [this, queue, token, epoch, host, watched, guid, want, progressBefore](ApiResult result) {
          queue->Post(0, [this, token, epoch, host, watched, guid, want, progressBefore,
                          result]() {
            if (!result.transportOk || result.code != 0 || !result.dataTrue)
            {
              if (token->alive && epoch == m_epoch) m_detail.watched = !want;
              FnTv::Log("UI Season 详情：已看写入未确认（transport=%d code=%d data=%d）",
                        result.transportOk ? 1 : 0, result.code, result.dataTrue ? 1 : 0);
              return;
            }
            watched->Set(guid, want);
            if (want && watched->Progress(guid) == progressBefore)
              watched->SetProgress(guid, 0);
            host->ShowToast(want ? kToastMarkWatched : kToastMarkUnwatched);
          });
        });
  }

  // 读取/应用 `playlist:setting` 的 view_type（官方 `C1903o00` case 0 / `C1989p00.k0`）。
  // 账号没有时退回本地兜底；默认卡片模式（view_type != "button"）。
  void LoadPlaylistPreference(ScreenContext& ctx)
  {
    const uint64_t seq = ++m_prefSeq;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    accountpref::LoadListPreference(
        ctx, queue, accountpref::PlaylistKey(),
        [this, queue, token, epoch, seq](services::accountsettings::ListPreference pref,
                                         bool hasValue) {
          queue->Post(0, [this, token, epoch, seq, pref, hasValue]() {
            if (!token->alive || epoch != m_epoch || seq != m_prefSeq || !hasValue) return;
            const bool card = services::accountsettings::Normalized(pref.viewType) != "button";
            if (card != m_cardMode)
            {
              m_cardMode = card;
              FnTv::Log("UI Season 详情：playlist:setting 回显 view_type=%s", pref.viewType.c_str());
            }
          });
        });
  }

  // 点击切换器（官方 `C1989p00.k0` → `C1198fl.m`）：切本地模式，并把 "card"/"button"
  // 合并写回 `playlist:setting`；写失败静默（官方 `Yf` case 24 是空操作）。
  void SelectViewMode(bool cardMode)
  {
    if (m_cardMode == cardMode) return;
    ++m_prefSeq;  // 作废在飞的 LoadPlaylistPreference，迟到的账号回显不能盖掉手动切换
    m_cardMode = cardMode;
    const std::string value = cardMode ? "card" : "button";
    FnTv::Log("UI Season 详情：视图切换 -> %s", value.c_str());
    accountpref::UpdateListPreference(
        Host().Context(), &Host().Messages(), accountpref::PlaylistKey(), "view_type", value,
        [value](bool ok) {
          if (!ok) FnTv::Log("UI Season 详情：playlist:setting 保存失败（%s）", value.c_str());
        });
  }

  // 编号格子（官方 `item_episode_button.xml`）：圆角 10、底 fill_fill_2、常态 1dp border_border_0、
  // 聚焦 2dp 白边；编号 26sp 居中；当前集 brand_default；已看右下角小勾（bg_check_watched）。
  void DrawEpisodeButton(IDrawContext& dc, EpisodeItem const& episode, Rect const& rect)
  {
    const bool focused = Host().Focus().IsFocused("detail-epb-" + episode.guid);
    const bool current = episode.guid == m_detail.playItemGuid;
    dc.FillRoundedRect(rect, 10.0f, style::fillFill2);
    dc.StrokeRoundedRect(rect, 10.0f, focused ? 2.0f : 1.0f,
                         focused ? style::borderBorder4 : style::borderBorder0);
    std::wstring number;
    if (episode.index < 0) number = L"?";
    else if (episode.index == 0) number = L"0";
    else number = std::to_wstring(episode.index);
    TextStyle labelStyle = Text(26.0f, focused ? style::textTitleFix
                                               : (current ? style::textBrand : style::textTitle),
                                400.0f, HAlign::Center, VAlign::Middle);
    dc.DrawText(number, rect, labelStyle);
    if (episode.watched)
    {
      const Rect badge{rect.Right() - 26.0f, rect.Bottom() - 20.0f, 24.0f, 20.0f};
      dc.FillRoundedRect(badge, 6.0f, Color::FromBytes(0xFF, 0xFF, 0xFF, focused ? 0x33 : 0x1A));
      IconStyle is{14.0f, focused ? style::textTitleFix : style::textTitle};
      dc.DrawIcon(kIconCheck, Rect{badge.x + 4.0f, badge.y + 3.0f, 14.0f, 14.0f}, is);
    }
  }

  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  std::string m_guid;
  MediaDetail m_detail;
  std::vector<EpisodeItem> m_episodes;
  // playlist:setting 的 view_type：true=卡片（默认），false=编号网格（官方 `x0`）。
  bool m_cardMode = true;
  uint64_t m_prefSeq = 0;
  viewtype::Layout m_viewTypeLayout{};
  std::vector<Rect> m_episodeButtonRects;
  std::vector<FocusRect> m_focusRects;
  ScrollablePage m_page;
  std::shared_ptr<IBitmap> m_backdrop;
  std::shared_ptr<IBitmap> m_poster;
  std::map<std::string, std::shared_ptr<IBitmap>> m_episodePosters;
  std::set<std::string> m_episodeRequests;
  std::string m_lastFocus;
  std::string m_error;
  std::vector<std::wstring> m_overviewLines;
  std::wstring m_overviewSource;
  float m_overviewWidth = 0.0f;
  float m_overviewLineH = 0.0f;
  double m_clock = 0.0;
  bool m_loading = false;

  Rect m_posterRect{};
  Rect m_titleRect{};
  Rect m_overviewRect{};
  Rect m_playRect{};
  Rect m_favRect{};
  Rect m_watchedRect{};
  Rect m_retryRect{};
  detail::ActionButtonLayout m_buttons;
  std::vector<detail::MetaRunRect> m_metaRects;
  std::vector<Rect> m_episodeRects;
};

UI_REGISTER_SCREEN("detail-season", SeasonDetailScreen, false);

} // namespace
} // namespace ui::screens
