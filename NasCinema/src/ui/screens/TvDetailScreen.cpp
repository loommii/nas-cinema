// SPDX-License-Identifier: AGPL-3.0-or-later
// TV 详情（官方 `FragmentTeleplay` + `fragment_teleplay.xml`）：
// 104 内边距、标题 Logo、元信息、播放/收藏/已看、共 N 季、6 列季卡。
// 与电影详情的边界：这里不请求 `person/list`、`stream/list`、`episode/list`；
// 播放交给 `/play/info` 用 TV guid 解析第一集（官方 `Yh0.x` 同路径）。
#include "ui/framework/Focus.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollablePage.h"
#include "ui/framework/ScrollModel.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/CardPaint.h"
#include "ui/screens/DetailCommon.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/Skeleton.h"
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

class TvDetailScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "detail-tv"; }
  char const* DebugName() const override { return "电视节目详情"; }
  std::string_view InitialFocusId() const override { return "detail-play"; }

  void OnEnter(ScreenContext& ctx, ScreenParams const& params) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_guid = params.guid;
    m_detail = MediaDetail{};
    m_seasons.clear();
    m_playLabel.clear();
    m_error.clear();
    m_loading = true;
    m_page = ScrollablePage{};
    m_profileScroll = ScrollModel{};
    m_backdrop.reset();
    m_logo.reset();
    m_lastFocus.clear();
    m_metaRects.clear();
    m_overviewSource.clear();
    m_overviewLines.clear();
    m_profileOpen = false;
    m_backdropFade.opacity = 1.0f;
    m_seasonPosters.clear();
    m_seasonRequests.clear();
    Load(ctx);
    FnTv::Log("UI TV 详情：进入 %s", m_guid.c_str());
  }

  void OnLeave(ScreenContext&) override
  {
    if (m_token) m_token->alive = false;
    ++m_epoch;
    // 简介弹窗占着一个模态作用域，离屏必须弹掉，否则下一个屏的焦点会被它的条目挡住。
    if (m_profileOpen)
    {
      m_profileOpen = false;
      Host().Focus().PopModal();
    }
  }

  // 从播放页/季页返回：本次会话的已看覆盖层落到当前详情与季卡（官方 `refresh_movie_detail`）。
  void OnResume(ScreenContext& ctx) override
  {
    if (m_detail.guid.empty()) return;
    m_detail.watched = ctx.watched.Resolve(m_detail.guid, m_detail.watched);
    for (auto& season : m_seasons)
      season.watched = ctx.watched.Resolve(season.guid, season.watched);
  }

  void Frame(ScreenContext&, double dtSeconds) override
  {
    m_clock += dtSeconds;
    m_page.Begin(dtSeconds, Metrics());
    m_profileScroll.Update(dtSeconds);

    const std::string& focused = Host().Focus().FocusedId();
    // 背景随焦点淡入淡出（官方 `BgCoverView.setGoneBlurImage`）：焦点落到季卡上时压暗封面。
    m_backdropFade.Update(dtSeconds, focused.rfind("detail-season-", 0) == 0);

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

    constexpr float pad = detail::tokens::pagePadTv;
    constexpr float infoW = detail::tokens::infoWidth;

    // 错误态：官方 `T9` 用 MultipleStatusView 给「重试」（`P9` case 1 → `W()` 重新请求）。
    if (!m_error.empty())
    {
      m_retryRect = detail::LayoutRetryButton(kDesignWidth * 0.5f, 640.0f);
      AddFocus("detail-retry", m_retryRect, [this]() { Reload(); }, -1.0f);
      m_page.Mark(m_retryRect.Bottom());
      m_page.End();
      return;
    }

    float y = m_page.ContentTop();

    m_logoRect = Rect{};
    m_titleRect = Rect{pad, y, infoW, detail::tokens::titleHeight};
    if (!m_detail.logoUrl.empty())
    {
      m_logoRect = Rect{pad, y, infoW, detail::tokens::logoHeight};
      y += detail::tokens::logoHeight + detail::tokens::logoGap;
    }
    else
    {
      y += detail::tokens::titleHeight + 8.0f;
    }

    // 元信息流（官方 `IntroduceFlowView`）：段 + 分隔符、最多两行、超了补「…」。
    {
      const TextStyle metaStyle = Text(28.0f, style::textTitle);
      const float lineH = std::max(detail::LineHeight(tm, metaStyle), 1.0f);
      m_metaRects = detail::LayoutMetaRuns(tm, BuildDetailMetaRuns(m_detail, false), pad, y, infoW,
                                          detail::tokens::metaMaxLines, lineH);
      float bottom = y;
      for (auto const& run : m_metaRects) bottom = std::max(bottom, run.rect.Bottom());
      y = bottom + detail::tokens::metaBottom;
    }

    m_typeRect = Rect{pad, y, infoW, detail::tokens::typeRowH};
    y += detail::tokens::typeRowH + 16.0f;

    // 简介：官方 `ProfileView` 28sp、TV 最多 3 行（`T9.java:200`）+ ellipsize END，可聚焦 → 弹窗。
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
        m_overviewLines =
            detail::SplitLines(tm, source, overviewStyle, infoW, detail::tokens::overviewLinesTv);
      }
      const float h = m_overviewLineH * static_cast<float>(m_overviewLines.size());
      m_overviewRect = Rect{pad, y, infoW, h};
      if (!m_overviewLines.empty())
      {
        AddFocus("detail-overview", m_overviewRect, [this]() { OpenProfile(); }, 12.0f);
      }
      y += h + 28.0f;
    }

    // 按钮行（官方 `MediaButtonView`）：80 高、间距 28、播放按钮 wrap_content。
    const std::wstring playLabel = PlayLabel();
    m_buttons = detail::LayoutActionButtons(tm, pad, y, playLabel);
    m_playRect = m_buttons.play;
    m_favRect = m_buttons.fav;
    m_watchedRect = m_buttons.watched;
    AddFocus("detail-play", m_playRect, [this]() { Play(); }, -1.0f,
             detail::tokens::focusZoom);
    AddFocus("detail-fav", m_favRect, [this]() { ToggleFavorite(); }, -1.0f,
             detail::tokens::focusZoom);
    AddFocus("detail-watched", m_watchedRect, [this]() { ToggleWatched(); }, -1.0f,
             detail::tokens::focusZoom);
    y += detail::tokens::buttonHeight + detail::tokens::seasonCountTop;

    const int seasonCount =
        m_detail.localNumberOfSeasons > 0 ? m_detail.localNumberOfSeasons : m_detail.numberOfSeasons;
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
        AddFocus("detail-season-" + m_seasons[i].guid, rect,
                 [this, index]() { OpenSeason(static_cast<int>(index)); }, -1.0f,
                 detail::tokens::focusZoom,
                 detail::tokens::cardPosterH + detail::tokens::cardTitleTop +
                     detail::tokens::cardTitleH + detail::tokens::cardSubH);
      }
      const int rows = (static_cast<int>(m_seasons.size()) + cols - 1) / cols;
      y += static_cast<float>(rows) * pitch;
    }

    m_page.Mark(y);

    // 简介弹窗几何：官方 `dialog_profile`（104 padding、logo 540×180、标题 56sp、正文 36sp）。
    // 正文在官方是 `NestedScrollView` 里的可滚区，单独一个滚动模型，别跟页面滚动混用。
    if (m_profileOpen)
    {
      m_profilePanel = Rect{(kDesignWidth - detail::tokens::profilePanelW) * 0.5f, 80.0f,
                            detail::tokens::profilePanelW, detail::tokens::profilePanelH};
      m_profileCloseRect =
          Rect{m_profilePanel.Right() - detail::tokens::profilePad - detail::tokens::profileCloseW,
               m_profilePanel.Bottom() - detail::tokens::profilePad - detail::tokens::profileCloseH,
               detail::tokens::profileCloseW, detail::tokens::profileCloseH};
      Host().Focus().AddModal("detail-profile-close", m_profileCloseRect, true,
                              [this]() { CloseProfile(); }, {}, 36.0f);

      const float contentX = m_profilePanel.x + detail::tokens::profilePad;
      const float contentW = m_profilePanel.w - detail::tokens::profilePad * 2.0f;
      float bodyTop = m_profilePanel.y + detail::tokens::profilePad;
      if (m_logo && m_logo->Width() > 0 && m_logo->Height() > 0)
      {
        const float scale =
            std::min(detail::tokens::profileLogoW / static_cast<float>(m_logo->Width()),
                     detail::tokens::profileLogoH / static_cast<float>(m_logo->Height()));
        bodyTop += static_cast<float>(m_logo->Height()) * scale + 40.0f;
      }
      bodyTop += detail::tokens::profileTitleH + 40.0f;
      m_profileBodyRect =
          Rect{contentX, bodyTop, contentW,
               std::max(m_profileCloseRect.y - 40.0f - bodyTop, 0.0f)};
      TextStyle body = Text(36.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Top,
                            Overflow::Wrap);
      body.lineSpacing = 1.5f;
      m_profileBodyH = m_profileBodyRect.h > 0.0f ? tm.MeasureText(Wide(m_detail.overview), body).h
                                                  : 0.0f;
      m_profileScroll.SetExtents(m_profileBodyRect.h,
                                 std::max(m_profileBodyH, m_profileBodyRect.h));
    }
    else
    {
      m_profileScroll = ScrollModel{};
    }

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
      DrawCover(dc, m_backdrop, Rect{0, 0, kDesignWidth, kDesignHeight}, 0.0f, style::bgContent0,
                m_backdropFade.opacity);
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

    // 页面内容裁剪到滚动视口（官方 `TrBoxScrollView` 等价物）：卡片放大到 1.1 时不许溢出屏幕边缘。
    m_page.PushClip(rf);

    if (m_logo && m_logo->Height() > 0 && m_logo->Width() > 0)
    {
      const float scale = std::min(m_logoRect.w / static_cast<float>(m_logo->Width()),
                                   m_logoRect.h / static_cast<float>(m_logo->Height()));
      const float w = static_cast<float>(m_logo->Width()) * scale;
      const float h = static_cast<float>(m_logo->Height()) * scale;
      dc.DrawBitmap(m_logo, Rect{m_logoRect.x, m_logoRect.y + (m_logoRect.h - h) * 0.5f, w, h},
                    Rect{}, 1.0f);
    }
    else
    {
      TextStyle title = Text(56.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Middle);
      dc.DrawText(Wide(m_detail.title), m_titleRect, title);
    }

    detail::DrawMetaRuns(dc, m_metaRects);

    const std::wstring type = BuildDetailTypeLabel(m_detail);
    if (!type.empty())
    {
      IconStyle icon;
      icon.size = 28.0f;
      icon.color = color::textProse;
      dc.DrawIcon(kIconTv, Rect{m_typeRect.x, m_typeRect.y + 8.0f, 28.0f, 28.0f}, icon);
      TextStyle typeStyle = Text(28.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(type, Rect{m_typeRect.x + 40.0f, m_typeRect.y, 700.0f, 44.0f}, typeStyle);
    }

    TextStyle overview = Text(28.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Top,
                              Overflow::Clip);
    overview.lineSpacing = detail::tokens::overviewLineSpacing;
    detail::DrawLines(dc, m_overviewLines, m_overviewRect, overview, m_overviewLineH);

    detail::DrawActionButtons(dc, Host().Focus(), {"detail-play", "detail-fav", "detail-watched"},
                              m_buttons, PlayLabel(), m_detail.favorite,
                              m_detail.watched);

    const int seasonCount =
        m_detail.localNumberOfSeasons > 0 ? m_detail.localNumberOfSeasons : m_detail.numberOfSeasons;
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

    m_page.PopClip(rf);

    if (m_profileOpen) DrawProfile(dc);
  }

  std::string DebugState() const override
  {
    return "guid=" + m_guid + " type=TV seasons=" + std::to_string(m_seasons.size()) +
           " localSeasons=" + std::to_string(m_detail.localNumberOfSeasons) +
           " episodes=0 loading=" + (m_loading ? "1" : "0") +
           " error=" + (m_error.empty() ? "0" : "1");
  }

  bool OnBack(ScreenContext&) override
  {
    if (m_profileOpen)
    {
      CloseProfile();
      return true;
    }
    return false;
  }

  // 方向键：弹窗打开时滚弹窗正文（官方 `dialog_profile` 的 NestedScrollView），不滚底页。
  bool OnInput(ScreenContext&, InputEvent const& ev) override
  {
    if (m_profileOpen)
    {
      if ((ev.kind == InputKind::KeyDown || ev.kind == InputKind::Repeat) &&
          (ev.key == Key::Up || ev.key == Key::Down) && m_profileScroll.MaxOffset() > 0.5f)
      {
        const float step = m_profileBodyRect.h / 3.0f;
        m_profileScroll.ScrollBy(ev.key == Key::Down ? step : -step);
        return true;
      }
      return false;
    }
    return m_page.OnDirection(ev, Host().Focus());
  }

private:
  struct FocusRect
  {
    std::string id;
    Rect content;
  };

  // scrollH：焦点项在「滚动可见性」里占的高度。季卡的可聚焦矩形只有海报（描边/放大都画在海报上），
  // 但标题与副标题画在海报下方，不把它们算进可见高度时，聚焦季卡不会滚动，两行文字被 1080 裁掉。
  void AddFocus(std::string const& id, Rect const& rect, std::function<void()> activate,
                float radius, float zoom = 1.0f, float scrollH = 0.0f)
  {
    const float height = scrollH > 0.0f ? scrollH : rect.h;
    m_focusRects.push_back(
        FocusRect{id, Rect{rect.x, rect.y + m_page.scroll.offset, rect.w, height}});
    Host().Focus().Add(id, rect, true, std::move(activate), {}, radius, {}, false, zoom);
  }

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
        // 背景按画布同宽取图（官方 `Oh0.g(1920, url)` + 1920×1080 目标）；1280 会被压到 1280。
        RequestImage(m_detail.backdropUrl, 1920, 1080, true);
        RequestImage(m_detail.logoUrl, 900, 300, false);
        LoadSeasons();
      });
    });
  }

  void LoadSeasons()
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    Host().Context().vod.GetSeasonsAsync(
        guid, [this, queue, token, epoch, guid](ApiResult result, std::vector<MediaCard> seasons) {
          queue->Post(0, [this, token, epoch, guid, result, seasons = std::move(seasons)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (!result.transportOk || result.code != 0)
            {
              m_error = Narrow(detail::kErrorEpisodeList);
              return;
            }
            m_seasons = std::move(seasons);
            for (auto const& season : m_seasons) RequestSeasonPoster(season.posterUrl);
            FnTv::Log("UI TV 详情：季 %zu", m_seasons.size());
            LoadPlayLabel();
          });
        });
  }

  // 官方 `C2638wb0.e()` 的输入是当前那一集：默认取第一季 + 该季第一集。
  // 剧集级条目的 `season_number/episode_number` 服务端恒为 0/0，直接用就永远拼出
  // 「特别篇 第 1 集」（所有剧一样），所以这里补一次 episode/list 拿真实集号。
  void LoadPlayLabel()
  {
    if (m_seasons.empty())
    {
      m_playLabel = detail::kPlay;
      return;
    }
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    const int seasonNumber = m_seasons.front().seasonNumber;
    const std::string seasonGuid = m_seasons.front().guid;
    const bool multiSeason = m_detail.localNumberOfSeasons != 1;
    Host().Context().vod.GetEpisodesAsync(
        seasonGuid, [this, queue, token, epoch, guid, seasonNumber, multiSeason](
                        ApiResult result, std::vector<EpisodeItem> episodes) {
          queue->Post(0, [this, token, epoch, guid, seasonNumber, multiSeason, result,
                          episodes = std::move(episodes)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (!result.transportOk || result.code != 0)
            {
              m_playLabel = detail::kPlay;
              return;
            }
            const int episodeNumber = (!episodes.empty() && episodes.front().index > 0)
                                          ? episodes.front().index
                                          : -1;
            m_playLabel = BuildPlayLabelFor(seasonNumber, episodeNumber, multiSeason);
          });
        });
  }

  std::wstring PlayLabel() const
  {
    return m_playLabel.empty() ? std::wstring(detail::kPlay) : m_playLabel;
  }

  void RequestImage(std::string const& url, int width, int height, bool backdrop)
  {
    if (url.empty()) return;
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    Host().Context().services.Posters().Request(
        url, width, height, [this, queue, token, backdrop, url](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, token, backdrop, url, bitmap = std::move(bitmap)]() {
            if (!token->alive) return;
            if (backdrop) m_backdrop = bitmap;
            else m_logo = bitmap;
          });
        });
  }

  void RequestSeasonPoster(std::string const& url)
  {
    if (url.empty() || m_seasonRequests.count(url) != 0) return;
    auto token = m_token;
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

  // 简介弹窗：官方 `ProfileView` 可聚焦 → `dialog_profile`。用模态作用域而不是自建状态机，
  // 这样弹窗打开时页面条目不会被方向键够到、B 键由 OnBack 关窗而不是退页。
  void OpenProfile()
  {
    if (m_profileOpen)
      return;
    m_profileOpen = true;
    Host().Focus().PushModal("detail-profile");
  }

  void CloseProfile()
  {
    if (!m_profileOpen)
      return;
    m_profileOpen = false;
    Host().Focus().PopModal();
  }

  void DrawProfile(IDrawContext& dc)
  {
    dc.FillRect(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight}, style::overlayDim);
    dc.FillRoundedRect(m_profilePanel, 40.0f, style::bgContent2);

    const float contentX = m_profileBodyRect.x;
    const float contentW = m_profileBodyRect.w;
    float y = m_profilePanel.y + detail::tokens::profilePad;
    if (m_logo && m_logo->Width() > 0 && m_logo->Height() > 0)
    {
      const float scale =
          std::min(detail::tokens::profileLogoW / static_cast<float>(m_logo->Width()),
                   detail::tokens::profileLogoH / static_cast<float>(m_logo->Height()));
      const float w = static_cast<float>(m_logo->Width()) * scale;
      const float h = static_cast<float>(m_logo->Height()) * scale;
      dc.DrawBitmap(m_logo, Rect{contentX + (contentW - w) * 0.5f, y, w, h}, Rect{}, 1.0f);
      y += h + 40.0f;
    }

    TextStyle title = Text(56.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Middle);
    dc.DrawText(Wide(m_detail.title), Rect{contentX, y, contentW, detail::tokens::profileTitleH},
                title);

    // 正文：官方 `NestedScrollView` 的可滚内容区（裁剪 + 按偏移平移）。
    if (m_profileBodyRect.h > 0.0f && m_profileBodyH > 0.0f)
    {
      TextStyle body = Text(36.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Top,
                            Overflow::Wrap);
      body.lineSpacing = 1.5f;
      dc.PushClip(m_profileBodyRect);
      dc.PushTransform(0.0f, -m_profileScroll.offset, 1.0f, Point{0.0f, 0.0f});
      dc.DrawText(Wide(m_detail.overview),
                  Rect{m_profileBodyRect.x, m_profileBodyRect.y, m_profileBodyRect.w,
                       m_profileBodyH},
                  body);
      dc.PopTransform();
      dc.PopClip();
    }

    DrawPill(dc, m_profileCloseRect, detail::kClose,
             Host().Focus().IsFocused("detail-profile-close"));
  }

  // 官方 `P9` case 1：错误态重试重新请求详情（页面不重建，滚动位置回到顶部）。
  void Reload()
  {
    if (m_token) m_token->alive = false;
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_detail = MediaDetail{};
    m_seasons.clear();
    m_playLabel.clear();
    m_seasonPosters.clear();
    m_seasonRequests.clear();
    m_backdrop.reset();
    m_logo.reset();
    m_metaRects.clear();
    m_overviewSource.clear();
    m_overviewLines.clear();
    m_error.clear();
    m_loading = true;
    m_page = ScrollablePage{};
    m_profileScroll = ScrollModel{};
    Load(Host().Context());
    FnTv::Log("UI TV 详情：重试 %s", m_guid.c_str());
  }

  void Play()
  {
    if (m_detail.guid.empty()) return;
    ScreenParams params;
    params.guid = m_detail.guid;
    params.title = m_detail.title;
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
            // 官方 `C0637Yf`：成功弹 collection_success / cancel_collection_success，失败弹 collection_fail。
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
              FnTv::Log("UI TV 详情：已看写入未确认（transport=%d code=%d data=%d）",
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

  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  std::string m_guid;
  MediaDetail m_detail;
  std::vector<MediaCard> m_seasons;
  std::wstring m_playLabel;   // 官方 `C2638wb0.e()`：第一季 + 该季第一集的季/集文案
  std::vector<FocusRect> m_focusRects;
  ScrollablePage m_page;
  ScrollModel m_profileScroll;   // 简介弹窗正文（官方 `dialog_profile` 的 NestedScrollView）
  Rect m_profileBodyRect{};
  float m_profileBodyH = 0.0f;
  std::shared_ptr<IBitmap> m_backdrop;
  std::shared_ptr<IBitmap> m_logo;
  std::map<std::string, std::shared_ptr<IBitmap>> m_seasonPosters;
  std::set<std::string> m_seasonRequests;
  std::string m_lastFocus;
  std::string m_error;
  // 简介按行切好的结果（官方 TextView `maxLines` 语义），文本/宽度变化时才重算。
  std::vector<std::wstring> m_overviewLines;
  std::wstring m_overviewSource;
  float m_overviewWidth = 0.0f;
  float m_overviewLineH = 0.0f;
  double m_clock = 0.0;
  bool m_loading = false;
  bool m_profileOpen = false;
  detail::BackdropFade m_backdropFade;

  Rect m_logoRect{};
  Rect m_titleRect{};
  Rect m_typeRect{};
  Rect m_overviewRect{};
  Rect m_playRect{};
  Rect m_favRect{};
  Rect m_watchedRect{};
  Rect m_seasonCountRect{};
  Rect m_retryRect{};
  Rect m_profilePanel{};
  Rect m_profileCloseRect{};
  detail::ActionButtonLayout m_buttons;
  std::vector<detail::MetaRunRect> m_metaRects;
  std::vector<Rect> m_seasonRects;
};

UI_REGISTER_SCREEN("detail-tv", TvDetailScreen, false);

} // namespace
} // namespace ui::screens
