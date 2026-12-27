// SPDX-License-Identifier: AGPL-3.0-or-later
// Season 详情（官方 `FragmentSeason` + `fragment_season.xml`）：
// 316×474 海报在左、信息在右、按钮行；下面是区间胶囊行（与视图切换器同一行）+
// 横向剧集大卡（544×308 + 描述区）或 15 列编号网格；最下方是「演职人员」圆形头像横排。
// 剧集分组照官方 `AbstractC0402Pe.a`：按集号每 30 集切一段，<=30 集只有单组（胶囊行隐藏）。
#include "ui/framework/Focus.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollablePage.h"
#include "ui/framework/ScrollModel.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AccountPrefs.h"
#include "ui/screens/AssetView.h"
#include "ui/screens/CardPaint.h"
#include "ui/screens/DetailCommon.h"
#include "ui/screens/LinearRowScroll.h"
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
#include <cctype>
#include <cmath>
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

struct SeasonEpisodeGroup
{
  std::wstring title;
  std::vector<size_t> order;  // m_episodes 下标
};

// 官方 `AbstractC0402Pe.a`：正集号按 30 集一段切区间，无集号（null / -1）归「未知集」；
// 正集号 + 未知集总数 <= 30 时只产出一个 `all` 组（胶囊行隐藏）。
std::vector<SeasonEpisodeGroup> BuildEpisodeGroups(std::vector<EpisodeItem> const& episodes)
{
  std::vector<SeasonEpisodeGroup> groups;
  std::vector<size_t> positive;
  std::vector<size_t> unknown;
  for (size_t i = 0; i < episodes.size(); ++i)
  {
    if (episodes[i].index > 0)
      positive.push_back(i);
    else if (episodes[i].index < 0)
      unknown.push_back(i);
  }
  std::stable_sort(positive.begin(), positive.end(), [&episodes](size_t a, size_t b) {
    return episodes[a].index < episodes[b].index;
  });
  if (positive.size() + unknown.size() <= 30)
  {
    if (episodes.empty()) return groups;
    SeasonEpisodeGroup all;
    all.title = L"all";
    for (size_t i = 0; i < episodes.size(); ++i) all.order.push_back(i);
    groups.push_back(std::move(all));
    return groups;
  }
  const int maxPos = positive.empty() ? 0 : episodes[positive.back()].index;
  for (size_t idx : positive)
  {
    const int number = episodes[idx].index;
    const int base = ((number - 1) / 30) * 30;
    const int start = base + 1;
    const int end = base + 30;
    std::wstring label;
    if (end <= maxPos)
      label = std::to_wstring(start) + L" - " + std::to_wstring(end);
    else if (start == maxPos)
      label = std::to_wstring(start);
    else
      label = std::to_wstring(start) + L" - " + std::to_wstring(maxPos);
    if (groups.empty() || groups.back().title != label)
    {
      SeasonEpisodeGroup group;
      group.title = label;
      groups.push_back(std::move(group));
    }
    groups.back().order.push_back(idx);
  }
  if (!unknown.empty())
  {
    SeasonEpisodeGroup group;
    group.title = detail::kUnknownEpisode;
    group.order = std::move(unknown);
    groups.push_back(std::move(group));
  }
  return groups;
}

bool IsDownKey(Key key)
{
  return key == Key::DPadDown || key == Key::LeftThumbDown || key == Key::Down;
}
bool IsUpKey(Key key)
{
  return key == Key::DPadUp || key == Key::LeftThumbUp || key == Key::Up;
}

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
    m_groups.clear();
    m_activeGroup = 0;
    m_error.clear();
    m_loading = true;
    m_page = ScrollablePage{};
    m_profile = detail::ProfileDialog{};
    m_profileCover.reset();
    m_backdrop.reset();
    m_poster.reset();
    m_lastFocus.clear();
    m_overviewSource.clear();
    m_overviewLines.clear();
    m_metaRects.clear();
    m_episodePosters.clear();
    m_episodeRequests.clear();
    m_cardLayouts.clear();
    m_cardTexts.clear();
    m_cardsDirty = true;
    m_episodeRow = LinearRowScroll{};
    m_castRow = LinearRowScroll{};
    m_episodeRowH = 0.0f;
    m_rowRepeat = false;
    m_episodeSubFocus = EpisodeSubFocus::Poster;
    m_groupRects.clear();
    m_allRect = Rect{};
    m_subtitleRect = Rect{};
    m_selectRect = Rect{};
    m_actors.clear();
    m_avatars.clear();
    m_avatarRequests.clear();
    m_actorTitleRect = Rect{};
    m_actorRects.clear();
    m_actorCardH = 0.0f;
    m_actorNameLineH = 0.0f;
    m_actorRoleLineH = 0.0f;
    m_badges = ReadCardBadgeStyle(ctx);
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
    m_rowRepeat = false;
    // 简介弹窗占着一个模态作用域，离屏必须弹掉，否则下一个屏的焦点会被它的条目挡住。
    if (m_profile.IsOpen())
    {
      m_profile.Close();
      Host().Focus().PopModal();
    }
  }

  // 从播放页/选集页返回：已看覆盖层落到当前详情与剧集（官方 `refresh_movie_detail`）。
  void OnResume(ScreenContext& ctx) override
  {
    m_badges = ReadCardBadgeStyle(ctx);
    if (m_detail.guid.empty()) return;
    m_detail.watched = ctx.watched.Resolve(m_detail.guid, m_detail.watched);
    for (auto& episode : m_episodes)
    {
      episode.watched = ctx.watched.Resolve(episode.guid, episode.watched);
      const int progress = ctx.watched.Progress(episode.guid);
      if (progress >= 0) episode.watchedSec = progress;
    }
  }

  void Frame(ScreenContext&, double dtSeconds) override
  {
    m_clock += dtSeconds;
    m_page.Begin(dtSeconds, Metrics());
    m_profile.Update(dtSeconds);

    const std::string& focused = Host().Focus().FocusedId();
    if (!focused.empty() && focused != m_lastFocus)
    {
      m_lastFocus = focused;
      m_episodeSubFocus = EpisodeSubFocus::Poster;
      const bool immediate = m_rowRepeat || m_episodeRow.scroll.Running(m_clock) ||
                             m_castRow.scroll.Running(m_clock);
      const int cardIndex = CardIndexFromFocusId(focused);
      if (cardIndex >= 0) m_episodeRow.Follow(cardIndex, m_clock, immediate);
      const int actorIndex = ActorIndexFromFocusId(focused);
      if (actorIndex >= 0) m_castRow.Follow(actorIndex, m_clock, immediate);
      for (auto const& item : m_focusRects)
      {
        if (item.id != focused) continue;
        m_page.EnsureVisible(item.content.y, item.content.Bottom());
        break;
      }
    }
    m_rowRepeat = false;
    m_episodeRow.Step(m_clock);
    m_castRow.Step(m_clock);
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    m_focusRects.clear();
    m_cardLayouts.clear();
    m_episodeButtonRects.clear();
    m_groupRects.clear();
    m_allRect = Rect{};
    m_subtitleRect = Rect{};
    m_selectRect = Rect{};
    m_actorTitleRect = Rect{};
    m_actorRects.clear();
    m_viewTypeLayout = {};
    if (m_loading && m_detail.guid.empty() && m_error.empty())
    {
      Host().Focus().Add("detail-loading", Rect{0, 0, 1, 1}, true, []() {}, {}, -1.0f);
      return;
    }

    constexpr float pad = detail::tokens::seasonSidePad;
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
    m_titleRect = Rect{infoX, y, infoW, detail::tokens::titleHeight};
    m_subtitleRect = Rect{};
    float infoY = y + detail::tokens::titleHeight;

    // 标题下方副标题（官方 view_media_detail_info.xml tv_sub_title：32sp、marginTop 8、maxLines 1）。
    const std::wstring subtitle = SubtitleText();
    if (!subtitle.empty())
    {
      infoY += detail::tokens::seasonSubtitleTop;
      m_subtitleRect = Rect{infoX, infoY, infoW, detail::tokens::seasonSubtitleH};
      infoY += detail::tokens::seasonSubtitleH;
    }
    // IntroduceFlowView layout_marginTop 8：无元信息时段高为 0，但 margin 仍占位。
    infoY += detail::tokens::introduceTopGap;

    // 元信息流（官方 IntroduceFlowView）：季详情显示评分，段宽按右侧信息列算。
    {
      const TextStyle metaStyle = Text(28.0f, style::textTitle);
      const float lineH = std::max(detail::LineHeight(tm, metaStyle), 1.0f);
      m_metaRects = detail::LayoutMetaRuns(tm, BuildDetailMetaRuns(m_detail, true), infoX, infoY,
                                          infoW, detail::tokens::metaMaxLines, lineH);
      if (!m_metaRects.empty())
      {
        float bottom = infoY;
        for (auto const& run : m_metaRects) bottom = std::max(bottom, run.rect.Bottom());
        infoY = bottom + detail::tokens::metaBottom;
      }
    }

    // 简介：官方 `ProfileView`（view_profile.xml）非 TV 4 行（T9.java:200）+ ellipsize=end，
    // 可聚焦 → 弹 `ProfileDialog`；marginTop 8（view_media_detail_info.xml）。
    {
      infoY += detail::tokens::profileTopGap;
      const std::wstring source = Wide(m_detail.overview);
      if (source != m_overviewSource || infoW != m_overviewWidth)
      {
        m_overviewSource = source;
        m_overviewWidth = infoW;
        m_overviewLines = detail::SplitLines(tm, source, detail::ProfileTextStyle(),
                                             detail::ProfileTextWidth(infoW, 0.0f),
                                             detail::tokens::overviewLinesOther);
      }
      m_overviewMetrics = detail::LayoutProfileView(tm, infoX, infoY, infoW, 0.0f, m_overviewLines);
      m_overviewRect = m_overviewMetrics.textBox;
      if (!m_overviewLines.empty())
      {
        AddFocus("detail-overview", m_overviewMetrics.focusBox, [this]() { OpenProfile(); }, -1.0f,
                 detail::tokens::profileFocusZoom);
        infoY = m_overviewMetrics.focusBox.Bottom() + 28.0f;
      }
      else
      {
        infoY += 28.0f;
      }
    }

    // 官方季页隐藏收藏按钮（`C1417i20.V` 把 ic_collect 置 GONE），按钮行只剩「播放 + 已看」。
    const std::wstring playLabel = PlayLabel();
    m_buttons = detail::LayoutActionButtons(tm, infoX, infoY, playLabel, false);
    m_playRect = m_buttons.play;
    m_favRect = Rect{};
    m_watchedRect = m_buttons.watched;
    AddFocus("detail-play", m_playRect, [this]() { Play(); }, -1.0f,
             detail::tokens::focusZoom);
    AddFocus("detail-watched", m_watchedRect, [this]() { ToggleWatched(); }, -1.0f,
             detail::tokens::focusZoom);

    y = std::max(y + posterH, infoY + detail::tokens::buttonHeight);

    if (!m_episodes.empty())
    {
      // 官方 `fragment_season.xml`：区间胶囊行与 `view_type_switcher` 同在一条 LinearLayout
      // （paddingTop 26、gravity=end|center）：胶囊从 x=80 起，切换器贴右（marginEnd 80），
      // 组数 > 7 时在切换器左侧出现「全部」胶囊。
      const float stripTop = y + detail::tokens::episodeStripTop;
      const bool showGroups = m_groups.size() > 1;
      const float rowH =
          showGroups ? detail::tokens::episodeStripH : viewtype::kContainerH;
      const float switcherY = stripTop + (rowH - viewtype::kContainerH) * 0.5f;
      const float switcherX = kDesignWidth - pad - viewtype::kContainerW;
      const Point origin{switcherX, switcherY};
      m_viewTypeLayout = viewtype::ComputeLayout(origin);
      viewtype::RegisterFocus(Host().Focus(), m_viewTypeLayout, "detail-vt-",
                              [this](bool cardMode) { SelectViewMode(cardMode); },
                              "detail-ep-top");
      // 单组（<=30 集）时官方把 tv_select_text「选集」置 VISIBLE、区间胶囊 GONE；
      // 多组时反过来（`C1328h20` case 1）。
      if (!showGroups)
      {
        const TextStyle selectStyle = Text(detail::tokens::seasonSelectFont, color::textProse,
                                           400.0f, HAlign::Left, VAlign::Middle, Overflow::Clip);
        const float selectLineH = std::max(detail::LineHeight(tm, selectStyle), 1.0f);
        m_selectRect = Rect{pad, stripTop + (rowH - selectLineH) * 0.5f,
                            std::max(0.0f, switcherX - pad - detail::tokens::allEpisodeMargin),
                            selectLineH};
      }
      if (showGroups)
      {
        const TextStyle capsuleStyle =
            Text(detail::tokens::episodeCapsuleFont, style::textTitle, 400.0f, HAlign::Center,
                 VAlign::Middle, Overflow::Clip);
        float x = pad;
        for (size_t i = 0; i < m_groups.size(); ++i)
        {
          const std::wstring title = m_groups[i].title;
          const float w = tm.MeasureText(title, capsuleStyle).w +
                          detail::tokens::episodeCapsulePadH * 2.0f;
          const Rect rect{x, stripTop + (rowH - detail::tokens::episodeCapsuleH) * 0.5f, w,
                          detail::tokens::episodeCapsuleH};
          m_groupRects.push_back(rect);
          const int index = static_cast<int>(i);
          AddFocus("detail-ep-group-" + std::to_string(i), rect,
                   [this, index]() { SelectEpisodeGroup(index); }, -1.0f, 1.0f, "detail-ep-top");
          x += w + detail::tokens::episodeCapsuleGap;
        }
        if (m_groups.size() > 7)
        {
          const float w = tm.MeasureText(detail::kAllEpisodes, capsuleStyle).w +
                          detail::tokens::episodeCapsulePadH * 2.0f;
          const float right = switcherX - detail::tokens::allEpisodeMargin;
          m_allRect = Rect{right - w, stripTop + (rowH - detail::tokens::episodeCapsuleH) * 0.5f,
                           w, detail::tokens::episodeCapsuleH};
          AddFocus("detail-ep-all", m_allRect, [this]() { OpenAllEpisodes(); }, -1.0f, 1.0f,
                   "detail-ep-top");
        }
      }
      y = stripTop + rowH + detail::tokens::episodeListTop;

      if (m_cardsDirty) RebuildCardTexts(tm);
      if (m_cardMode)
      {
        // 官方 `rl_episode`：横向列表、paddingLeft/Right 80、项间距 40（卡片 544×308 + 描述区）。
        m_episodeRowH = 0.0f;
        const auto& order = ActiveOrder();
        for (size_t i = 0; i < order.size() && i < m_cardTexts.size(); ++i)
        {
          EpisodeCardText const& text = m_cardTexts[i];
          EpisodeCardLayout layout;
          layout.episode = order[i];
          const float x = m_episodeRow.X(static_cast<int>(i));
          layout.poster = Rect{x, y, detail::tokens::episodeCardW,
                               detail::tokens::episodeCardPosterH};
          layout.desc = Rect{x,
                             layout.poster.Bottom() + detail::tokens::episodeDescTop,
                             detail::tokens::episodeCardW, text.descH};
          layout.card = Rect{x, y, detail::tokens::episodeCardW,
                             detail::tokens::episodeCardPosterH + detail::tokens::episodeDescTop +
                                 text.descH};
          const float textW =
              detail::tokens::episodeCardW - detail::tokens::episodeDescPadH * 2.0f;
          float ty = layout.desc.y + detail::tokens::episodeDescPadV;
          layout.title = Rect{layout.desc.x + detail::tokens::episodeDescPadH, ty, textW,
                              text.titleLineH};
          ty += text.titleLineH;
          if (!text.overview.empty())
          {
            ty += detail::tokens::episodeOverviewTop;
            const float overviewH = text.overviewLineH * static_cast<float>(text.overview.size());
            layout.overview = Rect{layout.desc.x + detail::tokens::episodeDescPadH, ty, textW,
                                   overviewH};
            ty += overviewH;
          }
          ty += detail::tokens::episodeTimeTop;
          layout.time = Rect{layout.desc.x + detail::tokens::episodeDescPadH, ty, textW,
                             text.timeLineH};
          m_cardLayouts.push_back(layout);
          m_episodeRowH = std::max(m_episodeRowH, layout.card.h);
          const EpisodeItem& episode = m_episodes[layout.episode];
          const size_t index = layout.episode;
          AddFocus("detail-ep-" + episode.guid, layout.card,
                   [this, index]() { PlayEpisode(static_cast<int>(index)); }, -1.0f, 1.0f,
                   "detail-ep-row");
        }
        y += m_episodeRowH;
      }
      else
      {
        // 官方 `rl_episode_button`：marginTop 34、左右 80、15 列编号网格（间距 18、格子 64 高）。
        constexpr int cols = 15;
        constexpr float cellH = 64.0f;
        constexpr float gap = 18.0f;
        const float cellW = (kDesignWidth - pad * 2.0f - static_cast<float>(cols - 1) * gap) /
                            static_cast<float>(cols);
        const auto& order = ActiveOrder();
        for (size_t i = 0; i < order.size(); ++i)
        {
          const int col = static_cast<int>(i % cols);
          const int row = static_cast<int>(i / cols);
          const Rect rect{pad + static_cast<float>(col) * (cellW + gap),
                          y + static_cast<float>(row) * (cellH + gap), cellW, cellH};
          m_episodeButtonRects.push_back(rect);
          const size_t index = order[i];
          const EpisodeItem& episode = m_episodes[index];
          AddFocus("detail-epb-" + episode.guid, rect,
                   [this, index]() { PlayEpisode(static_cast<int>(index)); }, -1.0f);
        }
        const int rows = (static_cast<int>(order.size()) + cols - 1) / cols;
        y += static_cast<float>(rows) * (cellH + gap);
      }
    }

    // 演职人员（官方 `tv_members` + `rl_members` + `item_actor.xml`）：标题 marginTop 70，
    // 头像行 marginTop 24，200×200 圆形头像 + 名字 28sp（上距 20）+ 角色 24sp（上距 4），项间距 50。
    if (!m_actors.empty())
    {
      y += detail::tokens::castTitleTop;
      m_actorTitleRect = Rect{pad, y, 400.0f, detail::tokens::castTitleH};
      y += detail::tokens::castTitleH + detail::tokens::castListTop;
      const TextStyle nameStyle = Text(detail::tokens::castNameFont, style::textTitle);
      const TextStyle roleStyle = Text(detail::tokens::castRoleFont, style::textDesc);
      m_actorNameLineH = std::max(detail::LineHeight(tm, nameStyle), 1.0f);
      m_actorRoleLineH = std::max(detail::LineHeight(tm, roleStyle), 1.0f);
      m_actorCardH = detail::tokens::castAvatarSize + detail::tokens::castNameTop +
                     m_actorNameLineH + detail::tokens::castRoleTop + m_actorRoleLineH;
      for (size_t i = 0; i < m_actors.size(); ++i)
      {
        const Rect card{m_castRow.X(static_cast<int>(i)), y, detail::tokens::castCardW,
                        m_actorCardH};
        m_actorRects.push_back(card);
        const size_t index = i;
        AddFocus("detail-actor-" + m_actors[i].guid, card,
                 [this, index]() { OpenPerson(static_cast<int>(index)); }, -1.0f, 1.0f,
                 "detail-cast-row");
      }
      y += m_actorCardH;
    }

    m_page.Mark(y);

    // 简介弹窗（官方 dialog_profile）：全屏 BgCoverView + NestedScrollView；打开时模态挡住底页。
    if (m_profile.IsOpen())
    {
      m_profile.ApplyProfile(tm, BuildProfileSpec());
      Host().Focus().AddModal("detail-profile-body", Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight},
                              true, []() {}, {}, -1.0f);
    }
    m_page.End();
  }

  void Render(ScreenContext& ctx, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent1);

    if (m_loading && m_detail.guid.empty() && m_error.empty())
    {
      SkeletonStyle skeleton;
      DrawSkeletonDetail(dc, skeleton, SkeletonPhase(m_clock, skeleton.periodSec));
      return;
    }

    // 官方 `BgCoverView`：bg_details 渐变 + 模糊封面 + bg_details_trans_deep 遮罩（季页不随焦点淡出）。
    detail::DrawBgCover(dc, m_backdrop, 1.0f);

    if (!m_error.empty())
    {
      DrawStateMessage(dc, Rect{104, 420, 1712, 180}, Wide(m_error), L"", true);
      detail::DrawRetryButton(dc, m_retryRect, Host().Focus().IsFocused("detail-retry"));
      return;
    }

    // 页面内容裁剪到滚动视口（官方 `TrBoxScrollView` 的等价物）。
    m_page.PushClip(rf);

    DrawCover(dc, m_poster, m_posterRect, 16.0f, style::bgPlaceholder);

    TextStyle title = Text(56.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Middle,
                           Overflow::Ellipsis);
    dc.DrawText(TitleText(), m_titleRect, title);
    if (!m_subtitleRect.IsEmpty())
    {
      TextStyle subtitleStyle = Text(detail::tokens::seasonSubtitleFont, style::textTitle, 400.0f,
                                     HAlign::Left, VAlign::Middle, Overflow::Ellipsis);
      dc.DrawText(SubtitleText(), m_subtitleRect, subtitleStyle);
    }
    detail::DrawMetaRuns(dc, m_metaRects);
    if (!m_overviewLines.empty())
      detail::DrawProfileView(dc, Host().Focus(), "detail-overview", m_overviewMetrics,
                              m_overviewLines);
    detail::DrawActionButtons(dc, Host().Focus(), {"detail-play", "", "detail-watched"}, m_buttons,
                              PlayLabel(), m_detail.favorite, m_detail.watched, false);

    if (!m_episodes.empty())
    {
      if (!m_selectRect.IsEmpty())
      {
        TextStyle selectStyle = Text(detail::tokens::seasonSelectFont, color::textProse, 400.0f,
                                     HAlign::Left, VAlign::Middle, Overflow::Clip);
        dc.DrawText(detail::kSelectEpisodes, m_selectRect, selectStyle);
      }
      // 区间胶囊（官方 item_episode_group：圆角 12、高 56、28sp；当前组品牌蓝，聚焦白底深字）。
      const TextStyle capsuleStyle =
          Text(detail::tokens::episodeCapsuleFont, style::textDesc, 400.0f, HAlign::Center,
               VAlign::Middle, Overflow::Clip);
      for (size_t i = 0; i < m_groupRects.size() && i < m_groups.size(); ++i)
      {
        const bool focused = Host().Focus().IsFocused("detail-ep-group-" + std::to_string(i));
        const bool active = static_cast<int>(i) == m_activeGroup;
        dc.FillRoundedRect(m_groupRects[i], detail::tokens::episodeCapsuleRadius,
                           focused ? style::textTitle : style::fillFill2);
        TextStyle text = capsuleStyle;
        text.color = focused ? detail::tokens::capsuleFocusedText
                             : (active ? detail::tokens::capsuleSelectedText : style::textDesc);
        dc.DrawText(m_groups[i].title, m_groupRects[i], text);
      }
      if (!m_allRect.IsEmpty())
      {
        const bool focused = Host().Focus().IsFocused("detail-ep-all");
        dc.FillRoundedRect(m_allRect, detail::tokens::episodeCapsuleRadius,
                           focused ? style::textTitle : style::fillFill2);
        TextStyle text = capsuleStyle;
        text.color = focused ? detail::tokens::capsuleFocusedText : style::textDesc;
        dc.DrawText(detail::kAllEpisodes, m_allRect, text);
      }
      if (!m_viewTypeLayout.card.IsEmpty())
      {
        const Point origin{m_viewTypeLayout.card.x - viewtype::kContainerPad,
                           m_viewTypeLayout.card.y - viewtype::kContainerPad};
        viewtype::DrawContainer(dc, origin);
        viewtype::Draw(dc, m_viewTypeLayout, m_cardMode,
                       Host().Focus().IsFocused(viewtype::CardId("detail-vt-")),
                       Host().Focus().IsFocused(viewtype::ButtonId("detail-vt-")));
      }
      if (m_cardMode)
      {
        // 聚焦卡最后画，避免 1.04 放大被相邻卡的下沿盖住（官方不移 z 序，间距足够）。
        int focusedIndex = -1;
        for (size_t i = 0; i < m_cardLayouts.size(); ++i)
        {
          if (Host().Focus().IsFocused(
                  "detail-ep-" + m_episodes[m_cardLayouts[i].episode].guid))
          {
            focusedIndex = static_cast<int>(i);
            break;
          }
        }
        for (size_t i = 0; i < m_cardLayouts.size(); ++i)
        {
          if (static_cast<int>(i) == focusedIndex) continue;
          DrawEpisodeCard(dc, ctx, i, false);
        }
        if (focusedIndex >= 0) DrawEpisodeCard(dc, ctx, static_cast<size_t>(focusedIndex), true);
      }
      else
      {
        const auto& order = ActiveOrder();
        for (size_t i = 0; i < m_episodeButtonRects.size() && i < order.size(); ++i)
          DrawEpisodeButton(dc, m_episodes[order[i]], m_episodeButtonRects[i]);
      }
    }

    // 演职人员：标题 32sp + 圆形头像横排（官方 `tv_members` / `rl_members`）。
    if (!m_actors.empty() && m_actorTitleRect.w > 0.0f)
    {
      TextStyle sectionTitle =
          Text(detail::tokens::castTitleFont, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(detail::kCastMembers, m_actorTitleRect, sectionTitle);
      const float nameY = detail::tokens::castAvatarSize + detail::tokens::castNameTop;
      const float roleY = nameY + m_actorNameLineH + detail::tokens::castRoleTop;
      for (size_t i = 0; i < m_actorRects.size() && i < m_actors.size(); ++i)
      {
        const Rect& card = m_actorRects[i];
        if (card.Right() < 0.0f || card.x > kDesignWidth || card.Bottom() < 0.0f ||
            card.y > kDesignHeight)
          continue;
        EnsureActorAvatar(i);
        const bool focused = Host().Focus().IsFocused("detail-actor-" + m_actors[i].guid);
        const Rect avatar{card.x, card.y, detail::tokens::castAvatarSize,
                          detail::tokens::castAvatarSize};
        auto found = m_avatars.find(m_actors[i].avatarUrl);
        DrawCover(dc, found == m_avatars.end() ? nullptr : found->second, avatar,
                  detail::tokens::castAvatarRadius, style::bgPlaceholder);
        if (focused)
          dc.StrokeRoundedRect(avatar, detail::tokens::castAvatarRadius,
                               detail::tokens::castFocusBorder, style::borderBorder4);
        TextStyle nameStyle =
            Text(detail::tokens::castNameFont, style::textTitle, 400.0f, HAlign::Center,
                 VAlign::Top, Overflow::Ellipsis);
        dc.DrawText(Wide(m_actors[i].name),
                    Rect{card.x, card.y + nameY, detail::tokens::castCardW, m_actorNameLineH},
                    nameStyle);
        if (!m_actors[i].role.empty())
        {
          TextStyle roleStyle =
              Text(detail::tokens::castRoleFont, style::textDesc, 400.0f, HAlign::Center,
                   VAlign::Top, Overflow::Ellipsis);
          dc.DrawText(Wide(m_actors[i].role),
                      Rect{card.x, card.y + roleY, detail::tokens::castCardW, m_actorRoleLineH},
                      roleStyle);
        }
      }
    }

    m_page.PopClip(rf);

    // 弹窗画在整页之上（官方是独立 Dialog 窗口）。
    if (m_profile.IsOpen()) m_profile.Draw(dc, rf);
  }

  std::string DebugState() const override
  {
    return "guid=" + m_guid + " type=Season episodes=" + std::to_string(m_episodes.size()) +
           " loading=" + (m_loading ? "1" : "0") +
           " error=" + (m_error.empty() ? "0" : "1") +
           " view=" + (m_cardMode ? std::string("card") : std::string("button")) +
           " cards=" + std::to_string(m_cardLayouts.size()) +
           " buttons=" + std::to_string(m_episodeButtonRects.size()) +
           " groups=" + std::to_string(m_groups.size()) +
           " group=" + std::to_string(m_activeGroup) +
           " row=" + std::to_string(static_cast<int>(std::lround(m_episodeRow.scroll.value))) +
           " actors=" + std::to_string(m_actors.size()) +
           " castcards=" + std::to_string(m_actorRects.size()) +
           " sub=" + (m_episodeSubFocus == EpisodeSubFocus::Poster ? "poster" : "desc") + " " +
           m_profile.StateText();
  }

  bool OnBack(ScreenContext&) override
  {
    if (m_profile.IsOpen())
    {
      CloseProfile();
      return true;
    }
    return false;
  }

  // 方向键：弹窗打开时全部转给弹窗（官方 dialog_profile 的 NestedScrollView），不动底页；
  // 卡片聚焦时上下键先在「海报 ↔ 描述区」两段焦点间切换（官方 EpisodeLargeCardView 的
  // dispatchKeyEvent），其余走页面滚动/焦点管理器。
  bool OnInput(ScreenContext&, InputEvent const& ev) override
  {
    if (m_profile.IsOpen()) return m_profile.OnDirection(ev);
    if (ev.kind == InputKind::KeyDown || ev.kind == InputKind::Repeat)
    {
      m_rowRepeat = ev.kind == InputKind::Repeat;
      if (CardIndexFromFocusId(Host().Focus().FocusedId()) >= 0)
      {
        if (IsDownKey(ev.key) && m_episodeSubFocus == EpisodeSubFocus::Poster)
        {
          m_episodeSubFocus = EpisodeSubFocus::Desc;
          return true;
        }
        if (IsUpKey(ev.key) && m_episodeSubFocus == EpisodeSubFocus::Desc)
        {
          m_episodeSubFocus = EpisodeSubFocus::Poster;
          return true;
        }
      }
    }
    return m_page.OnDirection(ev, Host().Focus());
  }

private:
  struct FocusRect
  {
    std::string id;
    Rect content;
  };

  struct EpisodeCardText
  {
    std::wstring title;
    std::wstring time;
    std::vector<std::wstring> overview;
    float titleLineH = 0.0f;
    float overviewLineH = 0.0f;
    float timeLineH = 0.0f;
    float descH = 0.0f;
  };

  struct EpisodeCardLayout
  {
    size_t episode = 0;  // m_episodes 下标
    Rect card{};
    Rect poster{};
    Rect desc{};
    Rect title{};
    Rect overview{};
    Rect time{};
  };

  enum class EpisodeSubFocus
  {
    Poster = 0,
    Desc,
  };

  void AddFocus(std::string const& id, Rect const& rect, std::function<void()> activate,
                float radius, float zoom = 1.0f, std::string const& row = {})
  {
    m_focusRects.push_back(FocusRect{id, Rect{rect.x, rect.y + m_page.scroll.offset, rect.w, rect.h}});
    Host().Focus().Add(id, rect, true, std::move(activate), {}, radius, row, false, zoom);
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

  // 当前播放目标在 m_episodes 里的下标：按 `play_item_guid` 匹配当前集，未命中退回列表最后
  // 一集（官方 `C0835be0.e()` 的 Season 分支口径）；列表为空返回 -1。按钮文案与 A 键起播
  // 共用同一口径，避免「文案显示第 N 集、按下却播第一集」（#120）。
  int PlayTargetIndex() const
  {
    if (m_episodes.empty()) return -1;
    if (!m_detail.playItemGuid.empty())
    {
      for (size_t i = 0; i < m_episodes.size(); ++i)
      {
        if (m_episodes[i].guid == m_detail.playItemGuid) return static_cast<int>(i);
      }
    }
    return static_cast<int>(m_episodes.size()) - 1;
  }

  // 官方 `C0835be0.e()` 的 Season 分支：用当前集的 `episode_number` 拼「第 N 集」；
  // 多季且当前季与总季数不同才带季前缀。
  std::wstring PlayLabel() const
  {
    const int index = PlayTargetIndex();
    if (index < 0) return detail::kPlay;
    const EpisodeItem& current = m_episodes[static_cast<size_t>(index)];
    if (current.index == -1) return detail::kUnknownEpisode;
    if (m_detail.numberOfSeasons > 0 && m_detail.seasonNumber != -1 &&
        m_detail.numberOfSeasons != 1 && m_detail.numberOfSeasons != m_detail.seasonNumber)
      return BuildSeasonEpisodeLabel(m_detail.seasonNumber, current.index);
    return detail::TxtEpisode(current.index);
  }

  // 官方 `T9.X` / 1.5.2 `U9.Z`：`type == "Season"` 时主标题取 `tv_title`（剧名），副标题取
  // item.title；item.title 为空时按 `season_number` 拼「第 N 季」/「未知季」，与主标题相同则隐藏。
  bool IsSeasonType() const { return m_detail.type == "Season"; }

  std::wstring TitleText() const
  {
    return Wide(IsSeasonType() ? m_detail.tvTitle : m_detail.title);
  }

  std::wstring SubtitleText() const
  {
    if (!IsSeasonType()) return {};
    if (!m_detail.title.empty())
    {
      const std::wstring title = Wide(m_detail.title);
      return title == TitleText() ? std::wstring() : title;
    }
    if (m_detail.seasonNumber > 0) return detail::TxtSeasonNumber(m_detail.seasonNumber);
    return detail::kUnknownSeason;
  }

  // 当前区间组的 m_episodes 下标序列（组为空时返回空）。
  std::vector<size_t> const& ActiveOrder() const
  {
    static std::vector<size_t> const kEmpty;
    if (m_activeGroup < 0 || m_activeGroup >= static_cast<int>(m_groups.size())) return kEmpty;
    return m_groups[static_cast<size_t>(m_activeGroup)].order;
  }

  void ConfigureEpisodeRow()
  {
    m_episodeRow.Configure(static_cast<int>(ActiveOrder().size()),
                           detail::tokens::episodeCardW, detail::tokens::episodeCardGap,
                           detail::tokens::seasonSidePad, detail::tokens::seasonSidePad,
                           kDesignWidth);
    m_episodeRowH = 0.0f;
  }

  int CardIndexFromFocusId(std::string const& id) const
  {
    const auto& order = ActiveOrder();
    for (size_t i = 0; i < order.size(); ++i)
    {
      if (id == "detail-ep-" + m_episodes[order[i]].guid) return static_cast<int>(i);
    }
    return -1;
  }

  int ActorIndexFromFocusId(std::string const& id) const
  {
    for (size_t i = 0; i < m_actors.size(); ++i)
      if (id == "detail-actor-" + m_actors[i].guid) return static_cast<int>(i);
    return -1;
  }

  static std::wstring EpisodeCardTitle(EpisodeItem const& episode)
  {
    const std::wstring label = episode.index < 0 ? std::wstring(detail::kUnknownEpisode)
                                                  : std::to_wstring(episode.index);
    if (episode.title.empty()) return detail::TxtWhichEpisode(label);
    return label + L"." + Wide(episode.title);
  }

  // 大卡描述区的文本与高度：按当前区间组缓存，组切换/数据到达时重建。
  void RebuildCardTexts(TextMetrics& tm)
  {
    m_cardsDirty = false;
    m_cardTexts.clear();
    const TextStyle titleStyle =
        Text(detail::tokens::episodeTitleFont, color::textProse, 400.0f, HAlign::Left, VAlign::Top,
             Overflow::Clip);
    const TextStyle overviewStyle =
        Text(detail::tokens::episodeOverviewFont, color::textProse, 400.0f, HAlign::Left,
             VAlign::Top, Overflow::Clip);
    const TextStyle timeStyle =
        Text(detail::tokens::episodeTimeFont, color::textProse, 400.0f, HAlign::Left, VAlign::Top,
             Overflow::Clip);
    const float titleLineH = std::max(detail::LineHeight(tm, titleStyle), 1.0f);
    const float overviewLineH = std::max(detail::LineHeight(tm, overviewStyle), 1.0f);
    const float timeLineH = std::max(detail::LineHeight(tm, timeStyle), 1.0f);
    const float textW = detail::tokens::episodeCardW - detail::tokens::episodeDescPadH * 2.0f;
    const auto& order = ActiveOrder();
    for (size_t idx : order)
    {
      const EpisodeItem& episode = m_episodes[idx];
      EpisodeCardText text;
      text.title = EpisodeCardTitle(episode);
      text.time = detail::TxtEpisodeTime(episode.durationSec);
      text.titleLineH = titleLineH;
      text.overviewLineH = overviewLineH;
      text.timeLineH = timeLineH;
      text.overview = detail::SplitLines(tm, Wide(episode.overview), overviewStyle, textW,
                                         detail::tokens::episodeOverviewMaxLines);
      float h = detail::tokens::episodeDescPadV + titleLineH;
      if (!text.overview.empty())
        h += detail::tokens::episodeOverviewTop +
             overviewLineH * static_cast<float>(text.overview.size());
      h += detail::tokens::episodeTimeTop + (text.time.empty() ? 0.0f : timeLineH);
      h += detail::tokens::episodeDescPadV;
      text.descH = h;
      m_cardTexts.push_back(std::move(text));
    }
  }

  void Load(ScreenContext& ctx)
  {
    LoadActors();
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
        // 官方 `C1417i20.f0`：季详情底图只认 `parentBackdrops`，为空就保留 `bg_details` 渐变；
        // 不能退回季自己的海报（服务端季条目通常不给 parentBackdrops，退回海报会变成模糊海报背景）。
        RequestImage(m_detail.parentBackdropUrl, 1920, 1080, true);
        RequestImage(m_detail.posterUrl, 600, 900, false);
        RequestImage(m_detail.logoUrl, 900, 300, false, true);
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
            m_groups = BuildEpisodeGroups(m_episodes);
            m_activeGroup = 0;
            int itemIndex = 0;
            if (!m_detail.playItemGuid.empty())
            {
              bool found = false;
              for (size_t g = 0; g < m_groups.size() && !found; ++g)
              {
                for (size_t i = 0; i < m_groups[g].order.size(); ++i)
                {
                  if (m_episodes[m_groups[g].order[i]].guid == m_detail.playItemGuid)
                  {
                    m_activeGroup = static_cast<int>(g);
                    itemIndex = static_cast<int>(i);
                    found = true;
                    break;
                  }
                }
              }
            }
            ConfigureEpisodeRow();
            m_episodeRow.JumpToOffset(m_episodeRow.TargetFor(itemIndex));
            m_cardsDirty = true;
            RequestGroupPosters();
            FnTv::Log("UI Season 详情：剧集 %zu 组 %zu", m_episodes.size(), m_groups.size());
          });
        });
  }

  // 演职人员（官方 `person/list/{季 guid}` 实测有数据，父剧集 guid 反而为空）。
  void LoadActors()
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    Host().Context().vod.GetActorListAsync(
        guid, [this, queue, token, epoch, guid](ApiResult result,
                                                std::vector<PersonInfo> persons) {
          queue->Post(0, [this, token, epoch, guid, result, persons = std::move(persons)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (!result.transportOk || result.code != 0) return;
            m_actors = std::move(persons);
            m_castRow.Configure(static_cast<int>(m_actors.size()), detail::tokens::castCardW,
                                detail::tokens::castItemGap, detail::tokens::seasonSidePad,
                                detail::tokens::seasonSidePad, kDesignWidth);
            m_castRow.JumpToOffset(0.0f);
            FnTv::Log("UI Season 详情：演职人员 %zu 人", m_actors.size());
          });
        });
  }

  void EnsureActorAvatar(size_t index)
  {
    if (index >= m_actors.size()) return;
    const std::string& url = m_actors[index].avatarUrl;
    if (url.empty() || m_avatarRequests.count(url) != 0) return;
    m_avatarRequests.insert(url);
    m_avatars[url] = nullptr;
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    Host().Context().services.Posters().Request(
        url, 400, 400, [this, queue, token, url](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, token, url, bitmap = std::move(bitmap)]() {
            if (!token->alive) return;
            m_avatars[url] = bitmap;
          });
        });
  }

  void OpenPerson(int index)
  {
    if (index < 0 || index >= static_cast<int>(m_actors.size())) return;
    ScreenParams params;
    params.guid = m_actors[static_cast<size_t>(index)].guid;
    params.title = m_actors[static_cast<size_t>(index)].name;
    Host().Nav().Push("person", std::move(params));
  }

  void SelectEpisodeGroup(int index)
  {
    if (index < 0 || index >= static_cast<int>(m_groups.size()) || index == m_activeGroup) return;
    m_activeGroup = index;
    ConfigureEpisodeRow();
    m_episodeRow.JumpToOffset(0.0f);
    m_cardsDirty = true;
    m_episodeSubFocus = EpisodeSubFocus::Poster;
    RequestGroupPosters();
    FnTv::Log("UI Season 详情：区间组 %s", Narrow(m_groups[static_cast<size_t>(index)].title).c_str());
  }

  // 「全部」胶囊（组数 > 7 时才出现）：跳全部剧集页，季 guid 直达该季剧集。
  void OpenAllEpisodes()
  {
    ScreenParams params;
    params.guid = m_guid;
    params.title = !m_detail.tvTitle.empty() ? m_detail.tvTitle : m_detail.title;
    params.extra.push_back({"direct", "1"});
    params.extra.push_back({"season", m_guid});
    Host().Nav().Push("episode-list", std::move(params));
  }

  // 官方详情页的错误态「重试」：清空本轮数据后重新拉 item + episode。
  void Reload()
  {
    if (m_token) m_token->alive = false;
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_detail = MediaDetail{};
    m_episodes.clear();
    m_groups.clear();
    m_activeGroup = 0;
    m_episodePosters.clear();
    m_episodeRequests.clear();
    m_cardLayouts.clear();
    m_cardTexts.clear();
    m_cardsDirty = true;
    m_episodeRow = LinearRowScroll{};
    m_castRow = LinearRowScroll{};
    m_episodeRowH = 0.0f;
    m_rowRepeat = false;
    m_episodeSubFocus = EpisodeSubFocus::Poster;
    m_groupRects.clear();
    m_allRect = Rect{};
    m_subtitleRect = Rect{};
    m_selectRect = Rect{};
    m_actors.clear();
    m_avatars.clear();
    m_avatarRequests.clear();
    m_actorTitleRect = Rect{};
    m_actorRects.clear();
    m_actorCardH = 0.0f;
    m_backdrop.reset();
    m_poster.reset();
    m_error.clear();
    m_overviewSource.clear();
    m_overviewLines.clear();
    m_metaRects.clear();
    m_loading = true;
    m_page = ScrollablePage{};
    m_profile = detail::ProfileDialog{};
    m_profileCover.reset();
    Load(Host().Context());
    FnTv::Log("UI Season 详情：重试 %s", m_guid.c_str());
  }

  // 简介弹窗（官方 ProfileDialog / dialog_profile）：`T9.X` 的 ProfileView 参数为
  // title = tvTitle（Season 才用它，空则退回 title）、subtitle 不传、body = overview、
  // logo = logoUrl、bg = bgImageUrl（季条目自身的 backdrops ?: posters）。
  detail::ProfileSpec BuildProfileSpec() const
  {
    detail::ProfileSpec spec;
    // 官方 `T9.X`：type == "Season" 时 title 取 tvTitle（剧名）；为空退回季名（第 1 季）。
    const std::string& title = !m_detail.tvTitle.empty() ? m_detail.tvTitle : m_detail.title;
    spec.title = Wide(title);
    spec.body = Wide(m_detail.overview);
    spec.hasLogo = !m_detail.logoUrl.empty();
    spec.logo = m_logo;
    return spec;
  }

  void OpenProfile()
  {
    if (m_profile.IsOpen()) return;
    m_profile.Open();
    m_profile.SetBackground(m_profileCover);
    Host().Focus().PushModal(detail::ProfileDialog::kModalId);
    RequestProfileCover();
  }

  void CloseProfile()
  {
    if (!m_profile.IsOpen()) return;
    m_profile.Close();
    Host().Focus().PopModal();
  }

  // 弹窗背景：官方 `BgCoverView.a(null, bgImageUrl)` → 1920×1080 解码、下采样 3、半径 25 模糊。
  void RequestProfileCover()
  {
    if (!m_detail.backdropUrl.empty() && !m_profileCover)
    {
      auto token = m_token;
      MessageQueue* queue = &Host().Messages();
      const std::string url = m_detail.backdropUrl;
      Host().Context().services.Posters().RequestBlurred(
          url, 1920, 1080, detail::tokens::bgBlurRadius,
          detail::tokens::bgBlurSampling,
          [this, queue, token, url](std::shared_ptr<IBitmap> bitmap) {
            if (!bitmap) return;
            queue->Post(0, [this, token, url, bitmap = std::move(bitmap)]() {
              if (!token->alive || url != m_detail.backdropUrl) return;
              m_profileCover = bitmap;
              m_profile.SetBackground(m_profileCover);
            });
          });
    }
  }

  // 页面背景走 `BgCoverView.a(null, url)` 的模糊变体；海报走清晰图。
  void RequestImage(std::string const& url, int width, int height, bool backdrop,
                    bool logo = false)
  {
    if (url.empty()) return;
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    auto done = [this, queue, token, backdrop, logo](std::shared_ptr<IBitmap> bitmap) {
      if (!bitmap) return;
      queue->Post(0, [this, token, backdrop, logo, bitmap = std::move(bitmap)]() {
        if (!token->alive) return;
        if (logo) m_logo = bitmap;
        else if (backdrop) m_backdrop = bitmap;
        else m_poster = bitmap;
      });
    };
    if (backdrop)
      Host().Context().services.Posters().RequestBlurred(
          url, width, height, detail::tokens::bgBlurRadius,
          detail::tokens::bgBlurSampling, done);
    else
      Host().Context().services.Posters().Request(url, width, height, done);
  }

  // 只保留当前组的剧集海报（每组最多 30 张），切换区间时旧的清掉，避免整季页累积位图。
  void RequestGroupPosters()
  {
    const auto& order = ActiveOrder();
    std::set<std::string> keep;
    for (size_t idx : order)
    {
      const std::string& url = m_episodes[idx].posterUrl;
      if (!url.empty()) keep.insert(url);
    }
    for (auto it = m_episodePosters.begin(); it != m_episodePosters.end();)
    {
      if (keep.count(it->first) == 0)
      {
        m_episodeRequests.erase(it->first);
        it = m_episodePosters.erase(it);
      }
      else
      {
        ++it;
      }
    }
    for (size_t idx : order) RequestEpisodePoster(m_episodes[idx].posterUrl);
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
            // 切组时已清理旧组海报：迟到的旧组回包不再写回缓存。
            if (m_episodeRequests.count(url) == 0) return;
            m_episodePosters[url] = bitmap;
          });
        });
  }

  // 剧集大卡清晰度角标（官方 `EpisodeCardViewCore.y`：去重后最多 3 枚，只认 4 种官方向量；
  // 组内靠右排列，间距 12，底边在 ll_resolutions 底）。
  void DrawEpisodeResolutions(IDrawContext& dc, ScreenContext& ctx,
                              std::vector<std::string> const& raw, Rect const& poster,
                              float bottom)
  {
    if (raw.empty()) return;
    std::vector<std::string> picked;
    for (auto const& value : raw)
    {
      std::string lower = value;
      std::transform(lower.begin(), lower.end(), lower.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (std::find(picked.begin(), picked.end(), lower) != picked.end()) continue;
      picked.push_back(std::move(lower));
      if (static_cast<int>(picked.size()) >= detail::tokens::episodeResMax) break;
    }
    float cursor = poster.Right() - detail::tokens::episodeResPadH;
    for (auto it = picked.rbegin(); it != picked.rend(); ++it)
    {
      char const* asset = *it == "4k"      ? kAssetRes4k
                          : *it == "8k"    ? kAssetRes8k
                          : *it == "1080p" ? kAssetRes1080
                          : *it == "720p"  ? kAssetRes720
                                           : nullptr;
      if (!asset) continue;
      auto bitmap = Asset(ctx, asset);
      if (!bitmap || bitmap->Height() <= 0) continue;
      const float h = detail::tokens::episodeResH;
      const float w = h * static_cast<float>(bitmap->Width()) / static_cast<float>(bitmap->Height());
      const Rect dst{cursor - w, bottom - h, w, h};
      dc.DrawBitmap(bitmap, dst, Rect{}, 1.0f);
      cursor = dst.x - detail::tokens::episodeResGap;
    }
  }

  // 官方 `EpisodeLargeCardView`：544×308 海报 + 16 间距 + 描述块（标题 32sp 1 行、
  // 简介 26sp 2 行、时长 24sp）；聚焦时海报放大 1.04 + 4dp 白边，下键切到描述块
  // （描述块常亮选中底、聚焦时放大 1.04）。
  void DrawEpisodeCard(IDrawContext& dc, ScreenContext& ctx, size_t cardIndex, bool focused)
  {
    if (cardIndex >= m_cardLayouts.size() || cardIndex >= m_cardTexts.size()) return;
    EpisodeCardLayout const& layout = m_cardLayouts[cardIndex];
    EpisodeItem const& episode = m_episodes[layout.episode];
    EpisodeCardText const& text = m_cardTexts[cardIndex];
    const bool posterFocused = focused && m_episodeSubFocus == EpisodeSubFocus::Poster;
    const bool descFocused = focused && m_episodeSubFocus == EpisodeSubFocus::Desc;

    const Rect& poster = layout.poster;
    if (posterFocused)
      dc.PushTransform(0.0f, 0.0f, detail::tokens::episodeSubFocusScale,
                       Point{poster.x + poster.w * 0.5f, poster.y + poster.h * 0.5f});
    dc.FillRoundedRect(poster, detail::tokens::episodeCardRadius, style::bgPlaceholder);
    auto found = m_episodePosters.find(episode.posterUrl);
    DrawCover(dc, found == m_episodePosters.end() ? nullptr : found->second, poster,
              detail::tokens::episodeCardRadius, style::bgPlaceholder);
    DrawCardShadow(dc, poster, detail::tokens::episodeCardRadius,
                   detail::tokens::episodeCardShadowH);

    // 进度条：官方 `EpisodeCardViewCore.x` 只要 duration>0 且 duration>watched_ts>0 就显示；
    // 百分比按 (int)(watched/duration*100) 截断。`pb_episode` GONE 时高度折叠，但其
    // 12dp 底边距保留 → ll_resolutions 底边随进度条显隐在 28 / 22 之间切换。
    const bool progressVisible =
        episode.durationSec > 0 && episode.watchedSec > 0 && episode.durationSec > episode.watchedSec;
    const float pbTop = progressVisible
                            ? poster.Bottom() - detail::tokens::episodeProgressBottom -
                                  detail::tokens::episodeProgressH
                            : poster.Bottom() - detail::tokens::episodeProgressBottom;
    const float resBottom = pbTop - detail::tokens::episodeResBottomGap;
    if (m_badges.resolution) DrawEpisodeResolutions(dc, ctx, episode.resolutions, poster, resBottom);

    if (m_badges.watched && episode.watched)
    {
      IconStyle eye;
      eye.size = detail::tokens::episodeWatchIcon;
      eye.color = style::textDesc;
      const float eyeH = detail::tokens::episodeResH;
      dc.DrawIcon(kIconEyeCheck,
                  Rect{poster.x + detail::tokens::episodeWatchStart,
                       resBottom - eyeH + (eyeH - detail::tokens::episodeWatchIcon) * 0.5f,
                       detail::tokens::episodeWatchIcon, detail::tokens::episodeWatchIcon},
                  eye);
    }
    if (progressVisible)
    {
      const Rect track{poster.x + detail::tokens::episodeProgressPadH, pbTop,
                       poster.w - detail::tokens::episodeProgressPadH * 2.0f,
                       detail::tokens::episodeProgressH};
      dc.FillRoundedRect(track, detail::tokens::episodeProgressRadius,
                         detail::tokens::progressTrack);
      const int percent = static_cast<int>(static_cast<double>(episode.watchedSec) /
                                           static_cast<double>(episode.durationSec) * 100.0);
      const float fillW = track.w * static_cast<float>(percent) / 100.0f;
      if (fillW > 0.0f)
        dc.FillRoundedRect(Rect{track.x, track.y, fillW, track.h},
                           detail::tokens::episodeProgressRadius, detail::tokens::progressFill);
    }
    if (posterFocused)
      dc.StrokeRoundedRect(poster, detail::tokens::episodeCardRadius,
                           detail::tokens::episodeCardFocusBorder, style::borderBorder4);
    if (posterFocused) dc.PopTransform();

    // 描述区：与官方 bg_episode_card_desc_selector 一致，卡片聚焦期间常亮 fill_fill_2 + 1dp 描边。
    const Rect& desc = layout.desc;
    if (descFocused)
      dc.PushTransform(0.0f, 0.0f, detail::tokens::episodeSubFocusScale,
                       Point{desc.x + desc.w * 0.5f, desc.y + desc.h * 0.5f});
    if (focused)
    {
      dc.FillRoundedRect(desc, detail::tokens::episodeDescRadius, style::fillFill2);
      dc.StrokeRoundedRect(desc, detail::tokens::episodeDescRadius, 1.0f, style::borderBorder0);
    }
    TextStyle titleStyle =
        Text(detail::tokens::episodeTitleFont, color::textProse, 400.0f, HAlign::Left, VAlign::Top,
             Overflow::Ellipsis);
    dc.DrawText(text.title, layout.title, titleStyle);
    if (!text.overview.empty())
    {
      TextStyle overviewStyle =
          Text(detail::tokens::episodeOverviewFont, color::textProse, 400.0f, HAlign::Left,
               VAlign::Top, Overflow::Clip);
      detail::DrawLines(dc, text.overview, layout.overview, overviewStyle, text.overviewLineH);
    }
    if (!text.time.empty())
    {
      TextStyle timeStyle =
          Text(detail::tokens::episodeTimeFont, color::textProse, 400.0f, HAlign::Left,
               VAlign::Top, Overflow::Ellipsis);
      dc.DrawText(text.time, layout.time, timeStyle);
    }
    if (descFocused) dc.PopTransform();
  }

  void Play()
  {
    const int index = PlayTargetIndex();
    if (index >= 0)
    {
      PlayEpisode(index);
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
    m_episodeSubFocus = EpisodeSubFocus::Poster;
    if (cardMode) m_episodeRow.JumpToOffset(m_episodeRow.TargetFor(0));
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
    if (episode.index < 0) number = detail::kUnknownEpisode;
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
  std::vector<SeasonEpisodeGroup> m_groups;
  int m_activeGroup = 0;
  LinearRowScroll m_episodeRow;
  LinearRowScroll m_castRow;
  bool m_cardsDirty = true;
  bool m_rowRepeat = false;
  EpisodeSubFocus m_episodeSubFocus = EpisodeSubFocus::Poster;
  std::vector<EpisodeCardText> m_cardTexts;
  std::vector<EpisodeCardLayout> m_cardLayouts;
  float m_episodeRowH = 0.0f;
  std::vector<Rect> m_groupRects;
  Rect m_allRect{};
  // playlist:setting 的 view_type：true=卡片（默认），false=编号网格（官方 `x0`）。
  bool m_cardMode = true;
  uint64_t m_prefSeq = 0;
  viewtype::Layout m_viewTypeLayout{};
  std::vector<Rect> m_episodeButtonRects;
  std::vector<FocusRect> m_focusRects;
  ScrollablePage m_page;
  detail::ProfileDialog m_profile;          // 简介弹窗（官方 dialog_profile）
  std::shared_ptr<IBitmap> m_profileCover;  // 弹窗背景模糊变体（懒加载）
  std::shared_ptr<IBitmap> m_logo;          // 标题 logo（官方 riv_logo，季条目通常没有）
  std::shared_ptr<IBitmap> m_backdrop;
  std::shared_ptr<IBitmap> m_poster;
  std::map<std::string, std::shared_ptr<IBitmap>> m_episodePosters;
  std::set<std::string> m_episodeRequests;
  std::vector<PersonInfo> m_actors;
  std::map<std::string, std::shared_ptr<IBitmap>> m_avatars;
  std::set<std::string> m_avatarRequests;
  Rect m_actorTitleRect{};
  std::vector<Rect> m_actorRects;
  float m_actorCardH = 0.0f;
  float m_actorNameLineH = 0.0f;
  float m_actorRoleLineH = 0.0f;
  CardBadgeStyle m_badges{};
  std::string m_lastFocus;
  std::string m_error;
  std::vector<std::wstring> m_overviewLines;
  std::wstring m_overviewSource;
  float m_overviewWidth = 0.0f;
  detail::ProfileViewMetrics m_overviewMetrics{};
  double m_clock = 0.0;
  bool m_loading = false;

  Rect m_posterRect{};
  Rect m_titleRect{};
  Rect m_subtitleRect{};
  Rect m_selectRect{};
  Rect m_overviewRect{};
  Rect m_playRect{};
  Rect m_favRect{};
  Rect m_watchedRect{};
  Rect m_retryRect{};
  detail::ActionButtonLayout m_buttons;
  std::vector<detail::MetaRunRect> m_metaRects;
};

UI_REGISTER_SCREEN("detail-season", SeasonDetailScreen, false);

} // namespace
} // namespace ui::screens
