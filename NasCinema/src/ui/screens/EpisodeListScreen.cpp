// SPDX-License-Identifier: AGPL-3.0-or-later
// 全部剧集（C# EpisodeListPage）：季切换 + 剧集网格。布局照 EpisodeListPage.xaml：
// 页头 60sp / 区间胶囊行 / 410×232 卡 + 204 描述区、4 列、间距 40。
#include "ui/framework/Focus.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollablePage.h"
#include "ui/framework/ScrollModel.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AccountPrefs.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/ViewTypeSwitcher.h"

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

class EpisodeListScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "episode-list"; }
  char const* DebugName() const override { return "全部剧集"; }
  std::string_view InitialFocusId() const override { return {}; }

  void OnEnter(ScreenContext& ctx, ScreenParams const& params) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_guid = params.guid;
    m_title = params.title.empty() ? "全部剧集" : params.title;
    m_selectedSeason = params.Get("season");
    m_direct = params.Get("direct") == "1";
    m_seasons.clear();
    m_episodes.clear();
    m_seasonRects.clear();
    m_episodeRects.clear();
    m_episodeButtonRects.clear();
    m_error.clear();
    m_loading = true;
    m_page = ScrollablePage{};
    m_lastFocus.clear();
    m_clock = 0.0;
    // 官方 `EpisodeListActivity`：`isCard` 默认 true，并读 `playlist:setting` 的 view_type 回显
    // （`C1310h4` case 4 写回）。与季详情同一基准表。
    m_cardMode = true;
    m_prefSeq = 0;
    m_viewTypeLayout = {};
    LoadPlaylistPreference(ctx);
    if (m_direct)
    {
      // 季页「全部」入口（官网 `tv_all_episode`）：季 guid 直接当剧集容器，不先取季列表。
      if (m_selectedSeason.empty()) m_selectedSeason = m_guid;
      LoadEpisodes(ctx, m_guid);
    }
    else
    {
      LoadSeasons(ctx);
    }
    FnTv::Log("UI 剧集：进入 %s%s", m_title.c_str(), m_direct ? "（直达季）" : "");
  }

  void OnLeave(ScreenContext& ctx) override
  {
    (void)ctx;
    if (m_token) m_token->alive = false;
    ++m_epoch;
    ++m_prefSeq;
  }

  void Frame(ScreenContext&, double dtSeconds) override
  {
    m_clock += dtSeconds;
    m_page.Begin(dtSeconds, Metrics());
    EnsureFocusedVisible();
  }

  bool OnInput(ScreenContext&, InputEvent const& ev) override
  {
    return m_page.OnDirection(ev, Host().Focus());
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    m_seasonRects.clear();
    m_episodeRects.clear();
    m_episodeButtonRects.clear();
    m_viewTypeLayout = {};
    float y = m_page.ContentTop();
    // 官方 `activity_episode_list.xml`：页头行 60sp 标题（0.5 权重）+ 右侧 ViewTypeSwitcher，
    // 上下 padding 40 / 左右 80。标题行高 = 切换器容器 56；我们标题行按 40..96（文字 70 高）。
    m_titleRect = Rect{80.0f, y, 1500.0f, 70.0f};
    {
      const Point origin{kDesignWidth - 80.0f - viewtype::kContainerW, y};
      m_viewTypeLayout = viewtype::ComputeLayout(origin);
      viewtype::RegisterFocus(Host().Focus(), m_viewTypeLayout, "eplist-vt-",
                              [this](bool cardMode) { SelectViewMode(cardMode); });
    }

    y += 110.0f;
    TextStyle pill = Text(28.0f, style::textTitle);
    float x = 80.0f;
    for (size_t i = 0; i < m_seasons.size(); ++i)
    {
      const float width = tm.MeasureText(Wide(m_seasons[i].title), pill).w + 56.0f;
      const Rect rect{x, y, width, 56.0f};
      m_seasonRects.push_back(rect);
      const std::string season = m_seasons[i].guid;
      Host().Focus().Add("ep-season-" + season, rect, true,
                         [this, season]() { SelectSeason(season); }, {}, 12.0f);
      x += width + 28.0f;
    }
    y += 56.0f + 24.0f;

    if (m_cardMode)
    {
      for (size_t i = 0; i < m_episodes.size(); ++i)
      {
        const int col = static_cast<int>(i % 4);
        const int row = static_cast<int>(i / 4);
        const Rect rect{80.0f + col * (size::episodeCardW + 40.0f),
                        y + row * (size::episodeCardH + 96.0f + 40.0f), size::episodeCardW,
                        size::episodeCardH + 96.0f};
        m_episodeRects.push_back(rect);
        const EpisodeItem& episode = m_episodes[i];
        Host().Focus().Add("ep-card-" + episode.guid, rect, true,
                           [this, i]() { PlayEpisode(static_cast<int>(i)); }, {}, 16.0f);
      }
      if (!m_episodes.empty())
      {
        const int rows = (static_cast<int>(m_episodes.size()) + 3) / 4;
        y += static_cast<float>(rows) * (size::episodeCardH + 96.0f + 40.0f);
      }
    }
    else
    {
      // 官方 `rl_episode_button`：15 列、间距 18、格子 64 高。
      constexpr int cols = 15;
      constexpr float cellH = 64.0f;
      constexpr float gap = 18.0f;
      const float cellW =
          (kDesignWidth - 80.0f * 2.0f - static_cast<float>(cols - 1) * gap) / static_cast<float>(cols);
      for (size_t i = 0; i < m_episodes.size(); ++i)
      {
        const int col = static_cast<int>(i % cols);
        const int row = static_cast<int>(i / cols);
        const Rect rect{80.0f + static_cast<float>(col) * (cellW + gap),
                        y + static_cast<float>(row) * (cellH + gap), cellW, cellH};
        m_episodeButtonRects.push_back(rect);
        const EpisodeItem& episode = m_episodes[i];
        Host().Focus().Add("ep-button-" + episode.guid, rect, true,
                           [this, i]() { PlayEpisode(static_cast<int>(i)); }, {}, 10.0f);
      }
      if (!m_episodes.empty())
      {
        const int rows = (static_cast<int>(m_episodes.size()) + cols - 1) / cols;
        y += static_cast<float>(rows) * (cellH + gap);
      }
    }
    m_stateArea = Rect{80.0f, m_page.ContentTop() + 260.0f, 1760.0f, 400.0f};
    m_retryRect = Rect{860.0f, m_page.ContentTop() + 520.0f, 200.0f, 64.0f};
    if (!m_error.empty())
      Host().Focus().Add("ep-retry", m_retryRect, true, [this]() { Retry(); }, {}, 32.0f);
    m_page.Mark(y);
    m_page.End();
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    // 官方 `activity_episode_list.xml` 内容区是 `bg_content_0`。
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent0);
    m_page.PushClip(rf);
    TextStyle title = Text(60.0f, style::textTitle);
    dc.DrawText(Wide(m_title), m_titleRect, title);

    for (size_t i = 0; i < m_seasonRects.size() && i < m_seasons.size(); ++i)
    {
      const bool selected = m_seasons[i].guid == m_selectedSeason;
      const bool focused = Host().Focus().IsFocused("ep-season-" + m_seasons[i].guid);
      dc.FillRoundedRect(m_seasonRects[i], 12.0f,
                         selected ? style::bgTabFocus
                                  : (focused ? style::fillFill3 : style::fillFill2));
      TextStyle text = Text(28.0f, selected ? style::textTitleFix : style::textTitle, 400.0f,
                            HAlign::Center, VAlign::Middle);
      dc.DrawText(Wide(m_seasons[i].title), m_seasonRects[i], text);
    }

    if (!m_viewTypeLayout.card.IsEmpty())
    {
      const Point origin{m_viewTypeLayout.card.x - viewtype::kContainerPad,
                         m_viewTypeLayout.card.y - viewtype::kContainerPad};
      viewtype::DrawContainer(dc, origin);
      viewtype::Draw(dc, m_viewTypeLayout, m_cardMode,
                     Host().Focus().IsFocused(viewtype::CardId("eplist-vt-")),
                     Host().Focus().IsFocused(viewtype::ButtonId("eplist-vt-")));
    }
    if (m_cardMode)
    {
      for (size_t i = 0; i < m_episodeRects.size() && i < m_episodes.size(); ++i)
        DrawEpisode(dc, m_episodes[i], m_episodeRects[i]);
    }
    else
    {
      for (size_t i = 0; i < m_episodeButtonRects.size() && i < m_episodes.size(); ++i)
        DrawEpisodeButton(dc, m_episodes[i], m_episodeButtonRects[i]);
    }

    if (!m_error.empty())
    {
      DrawStateMessage(dc, m_stateArea, Wide(m_error), L"按 A 重试", true);
      DrawPill(dc, m_retryRect, L"重试", Host().Focus().IsFocused("ep-retry"), false, 28.0f);
    }
    else if (m_episodes.empty() && !m_loading)
    {
      DrawStateMessage(dc, m_stateArea, L"这一季还没有剧集", L"", false);
    }
    else if (m_loading)
    {
      DrawStateMessage(dc, m_stateArea, L"正在加载…", L"", false);
    }
    m_page.PopClip(rf);
  }

  std::string DebugState() const override
  {
    return "title=" + m_title + " seasons=" + std::to_string(m_seasons.size()) +
           " episodes=" + std::to_string(m_episodes.size()) +
           " selected=" + m_selectedSeason + " error=" + (m_error.empty() ? "0" : "1") +
           " view=" + (m_cardMode ? std::string("card") : std::string("button")) +
           " buttons=" + std::to_string(m_episodeButtonRects.size());
  }

private:
  static PageScrollMetrics Metrics()
  {
    PageScrollMetrics metrics;
    metrics.padTop = 40.0f;
    metrics.padBottom = 40.0f;
    metrics.viewportInset = 0.0f;
    metrics.focusFraction = 0.30f;
    return metrics;
  }

  void EnsureFocusedVisible()
  {
    const std::string& focused = Host().Focus().FocusedId();
    if (focused.empty() || focused == m_lastFocus) return;
    m_lastFocus = focused;
    for (auto const& entry : Host().Focus().Entries())
    {
      if (entry.id != focused) continue;
      m_page.EnsureVisible(entry.rect.y + m_page.scroll.offset,
                           entry.rect.Bottom() + m_page.scroll.offset);
      break;
    }
  }

  void LoadSeasons(ScreenContext& ctx)
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    ctx.vod.GetSeasonsAsync(guid, [this, queue, token, epoch, guid](ApiResult result,
                                                                   std::vector<MediaCard> seasons) {
      queue->Post(0, [this, token, epoch, guid, result, seasons = std::move(seasons)]() {
        if (!token->alive || epoch != m_epoch) return;
        m_loading = false;
        if (!result.transportOk)
        {
          m_error = "连不上服务器";
          return;
        }
        if (result.code != 0)
        {
          m_error = "读取季失败（code=" + std::to_string(result.code) + "）";
          return;
        }
        m_seasons = std::move(seasons);
        if (!m_seasons.empty())
        {
          bool found = false;
          for (auto const& season : m_seasons)
            if (season.guid == m_selectedSeason) found = true;
          if (!found) m_selectedSeason = m_seasons.front().guid;
          LoadEpisodes(Host().Context(), m_selectedSeason);
        }
        else
        {
          // 单集/无季的条目：直接把 guid 当季取一次。
          LoadEpisodes(Host().Context(), m_guid);
        }
      });
    });
  }

  void SelectSeason(std::string const& season)
  {
    if (season.empty() || season == m_selectedSeason) return;
    m_selectedSeason = season;
    m_episodes.clear();
    LoadEpisodes(Host().Context(), season);
  }

  void LoadEpisodes(ScreenContext& ctx, std::string const& season)
  {
    m_loading = true;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.GetEpisodesAsync(season, [this, queue, token, epoch, season](ApiResult result,
                                                                        std::vector<EpisodeItem> eps) {
      queue->Post(0, [this, token, epoch, season, result, eps = std::move(eps)]() {
        if (!token->alive || epoch != m_epoch || season != m_selectedSeason) return;
        m_loading = false;
        if (!result.transportOk)
        {
          m_error = "连不上服务器";
          return;
        }
        if (result.code != 0)
        {
          m_error = "读取剧集失败（code=" + std::to_string(result.code) + "）";
          return;
        }
        m_episodes = std::move(eps);
        FnTv::Log("UI 剧集：季 %s -> %zu 集", season.c_str(), m_episodes.size());
      });
    });
  }

  void Retry()
  {
    m_error.clear();
    m_loading = true;
    LoadEpisodes(Host().Context(), m_selectedSeason.empty() ? m_guid : m_selectedSeason);
  }

  void EnsurePoster(std::string const& url)
  {
    if (url.empty() || m_posters.count(url) != 0 || m_posterRequests.count(url) != 0) return;
    m_posterRequests.insert(url);
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    Host().Context().services.Posters().Request(
        url, 410, 232, [this, queue, token, url](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, token, url, bitmap = std::move(bitmap)]() {
            if (!token->alive) return;
            m_posters[url] = bitmap;
          });
        });
  }

  void PlayEpisode(int index)
  {
    if (index < 0 || index >= static_cast<int>(m_episodes.size())) return;
    const EpisodeItem& episode = m_episodes[static_cast<size_t>(index)];
    ScreenParams params;
    params.guid = episode.guid;
    params.title = m_title + " · " + episode.title;
    params.index = index;
    // 不传季 guid：播放页的「选集」判据只认 play/info 的 parent_guid（见 PlayerScreen::HasEpisodeTab）。
    params.extra.push_back({"series", m_title});
    Host().Nav().Push("player", std::move(params));
  }

  // 读取 / 写回 `playlist:setting` 的 view_type（与季详情页同一基准表）。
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
            m_cardMode = services::accountsettings::Normalized(pref.viewType) != "button";
          });
        });
  }

  void SelectViewMode(bool cardMode)
  {
    if (m_cardMode == cardMode) return;
    ++m_prefSeq;  // 作废在飞的 LoadPlaylistPreference，迟到的账号回显不能盖掉手动切换
    m_cardMode = cardMode;
    const std::string value = cardMode ? "card" : "button";
    accountpref::UpdateListPreference(
        Host().Context(), &Host().Messages(), accountpref::PlaylistKey(), "view_type", value,
        [value](bool ok) {
          if (!ok) FnTv::Log("UI 剧集：playlist:setting 保存失败（%s）", value.c_str());
        });
  }

  // 编号格子（官方 `item_episode_button.xml`）：圆角 10、fill_fill_2 底、1dp border_border_0、
  // 聚焦 2dp 白边；26sp 居中；已看右下角小勾。
  void DrawEpisodeButton(IDrawContext& dc, EpisodeItem const& episode, Rect const& rect)
  {
    const bool focused = Host().Focus().IsFocused("ep-button-" + episode.guid);
    dc.FillRoundedRect(rect, 10.0f, style::fillFill2);
    dc.StrokeRoundedRect(rect, 10.0f, focused ? 2.0f : 1.0f,
                         focused ? style::borderBorder4 : style::borderBorder0);
    const std::wstring number =
        episode.index < 0 ? L"?" : std::to_wstring(episode.index > 0 ? episode.index : 0);
    TextStyle labelStyle = Text(26.0f, focused ? style::textTitleFix : style::textTitle, 400.0f,
                                HAlign::Center, VAlign::Middle);
    dc.DrawText(number, rect, labelStyle);
    if (episode.watched)
    {
      const Rect badge{rect.Right() - 26.0f, rect.Bottom() - 20.0f, 24.0f, 20.0f};
      dc.FillRoundedRect(badge, 6.0f, Color::FromBytes(0xFF, 0xFF, 0xFF, focused ? 0x33 : 0x1A));
      IconStyle is{14.0f, focused ? style::textTitleFix : style::textTitle};
      dc.DrawIcon(kIconCheck, Rect{badge.x + 4.0f, badge.y + 3.0f, 14.0f, 14.0f}, is);
    }
  }

  void DrawEpisode(IDrawContext& dc, EpisodeItem const& episode, Rect const& rect)
  {
    const bool focused = Host().Focus().IsFocused("ep-card-" + episode.guid);
    const Rect poster{rect.x, rect.y, size::episodeCardW, size::episodeCardH};
    dc.FillRoundedRect(poster, 16.0f, style::bgPlaceholder);
    if (!episode.posterUrl.empty())
    {
      EnsurePoster(episode.posterUrl);
      auto it = m_posters.find(episode.posterUrl);
      DrawCover(dc, it == m_posters.end() ? nullptr : it->second, poster, 16.0f,
                style::bgPlaceholder);
    }
    dc.StrokeRoundedRect(poster, 16.0f, focused ? 4.0f : 1.0f,
                         focused ? style::borderBorder4 : style::borderBorder0);
    TextStyle title = Text(32.0f, style::textTitle, style::weightBold);
    const std::wstring number = episode.index > 0 ? std::to_wstring(episode.index) + L"." : L"";
    dc.DrawText(number + Wide(episode.title),
                Rect{rect.x, poster.Bottom() + 16.0f, rect.w, 44.0f}, title);
    if (episode.durationSec > 0)
    {
      TextStyle duration = Text(24.0f, style::textDesc);
      dc.DrawText(FmtTime(static_cast<int64_t>(episode.durationSec) * 1000),
                  Rect{rect.x, poster.Bottom() + 60.0f, rect.w, 32.0f}, duration);
    }
    if (episode.watched)
    {
      IconStyle eye;
      eye.size = 28.0f;
      eye.color = style::textTitle;
      dc.DrawIcon(kIconEyeCheck, Rect{rect.Right() - 48.0f, poster.Bottom() + 20.0f, 28.0f, 28.0f},
                  eye);
    }
  }

  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  std::string m_guid;
  std::string m_title;
  std::string m_selectedSeason;
  std::vector<MediaCard> m_seasons;
  std::vector<EpisodeItem> m_episodes;
  std::vector<Rect> m_seasonRects;
  std::vector<Rect> m_episodeRects;
  std::vector<Rect> m_episodeButtonRects;
  bool m_cardMode = true;
  uint64_t m_prefSeq = 0;
  viewtype::Layout m_viewTypeLayout{};
  std::map<std::string, std::shared_ptr<IBitmap>> m_posters;
  std::set<std::string> m_posterRequests;
  Rect m_titleRect{};
  Rect m_stateArea{};
  Rect m_retryRect{};
  std::string m_error;
  bool m_loading = true;
  bool m_direct = false;
  ScrollablePage m_page;
  std::string m_lastFocus;
  double m_clock = 0.0;
};

UI_REGISTER_SCREEN("episode-list", EpisodeListScreen, false);

} // namespace
} // namespace ui::screens
