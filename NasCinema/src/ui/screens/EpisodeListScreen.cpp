// SPDX-License-Identifier: AGPL-3.0-or-later
// 全部剧集（官方 `EpisodeListActivity` + `activity_episode_list.xml`）：
// 单季全量剧集网格 + 顶部每 30 集区间胶囊。胶囊只做分段定位跳转与选中联动，不过滤网格
// （官方 `C0387Op.a` 始终把整季剧集灌给适配器，`C1308h3.j` case 6 只滚动到该组第一集）。
#include "ui/framework/Focus.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollablePage.h"
#include "ui/framework/ScrollModel.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AccountPrefs.h"
#include "ui/screens/EpisodeGroups.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/ViewTypeSwitcher.h"
#include "ui/screens/detail/DetailStyle.h"

#include "Log.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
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

// activity_episode_list.xml（1dp = 1px）：头部 paddingTop 40；胶囊行 paddingTop 150、bottom 14；
// 网格 paddingTop 230、左右 80、bottom 100；标题与胶囊行是固定叠层，只有网格滚动。
constexpr float kSidePad = 80.0f;
constexpr float kHeaderTop = 40.0f;
constexpr float kTitleH = 70.0f;           // 60sp 标题行高
constexpr float kGroupTop = 150.0f;        // rl_episode_group paddingTop
constexpr float kGroupH = 64.0f;           // item_episode_group 根高
constexpr float kGroupBottomGap = 14.0f;   // rl_episode_group paddingBottom
constexpr float kGridTop = 230.0f;         // rl_episode paddingTop
constexpr float kGridBottom = 100.0f;      // rl_episode paddingBottom
constexpr float kFixedBandBottom = kGroupTop + kGroupH + kGroupBottomGap;
// item_episode_group.xml + C0335Mp / C0968d40：胶囊 56 高、28sp、左右 padding 28、圆角 12；
// 首项 marginStart 80（叠在 rl_episode_group 的 paddingLeft 80 上），项间距 28。
constexpr float kCapsuleH = 56.0f;
constexpr float kCapsulePadH = 28.0f;
constexpr float kCapsuleRadius = 12.0f;
constexpr float kCapsuleGap = 28.0f;
constexpr float kCapsuleFirstMargin = 80.0f;

bool IsDownKey(Key key)
{
  return key == Key::DPadDown || key == Key::LeftThumbDown || key == Key::Down;
}
bool IsUpKey(Key key)
{
  return key == Key::DPadUp || key == Key::LeftThumbUp || key == Key::Up;
}
bool IsLeftKey(Key key)
{
  return key == Key::DPadLeft || key == Key::LeftThumbLeft || key == Key::Left;
}
bool IsRightKey(Key key)
{
  return key == Key::DPadRight || key == Key::LeftThumbRight || key == Key::Right;
}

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
    m_playId = params.Get("play_id");
    m_groups.clear();
    m_episodes.clear();
    m_episodeGroup.clear();
    m_guidToIndex.clear();
    m_groupRects.clear();
    m_episodeRects.clear();
    m_episodeButtonRects.clear();
    m_activeGroup = 0;
    m_groupStripOffset = 0.0f;
    m_pendingFocusGuid.clear();
    m_error.clear();
    m_loading = true;
    m_page = ScrollablePage{};
    m_lastFocus.clear();
    m_clock = 0.0;
    // 官方 `EpisodeListActivity.z()`：`isCard` 来自入口（季页当前视图模式），随后
    // `C1310h4` case 4 异步回显 `playlist:setting` 的 view_type。
    m_cardMode = params.Get("is_card") != "0";
    m_prefSeq = 0;
    m_viewTypeLayout = {};
    LoadPlaylistPreference(ctx);
    LoadEpisodes(ctx);
    FnTv::Log("UI 剧集：进入 %s（%s）", m_title.c_str(), m_guid.c_str());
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
    SyncGroupFromFocus();
    EnsureFocusedVisible();
  }

  // 官方 `EpisodeListRootView.dispatchKeyEvent`：头部 / 胶囊行 / 网格首行之间的焦点路由
  // 由页面接管（按几何找最近会把首行按上落点变成别的组胶囊，进而误改选中组）。
  bool OnInput(ScreenContext&, InputEvent const& ev) override
  {
    if (ev.kind == InputKind::KeyDown || ev.kind == InputKind::Repeat)
    {
      const std::string& focused = Host().Focus().FocusedId();
      const bool up = IsUpKey(ev.key);
      const bool down = IsDownKey(ev.key);
      const int episodeIndex = EpisodeIndexFromFocusId(focused);
      if (episodeIndex >= 0)
      {
        // 网格首行按上 → 聚焦当前组胶囊（官方 `a()`，不改选中组）。
        const int cols = m_cardMode ? 4 : 15;
        if (up && episodeIndex < cols && !m_groups.empty())
        {
          Host().Focus().SetFocusById("ep-group-" + std::to_string(m_activeGroup));
          return true;
        }
      }
      else if (focused.rfind("ep-group-", 0) == 0)
      {
        // 胶囊行：上 → 当前模式的切换器图标；下 → 回到最后聚焦的那一集（官方 q）。
        if (up)
        {
          Host().Focus().SetFocusById(m_cardMode ? viewtype::CardId("eplist-vt-")
                                                 : viewtype::ButtonId("eplist-vt-"));
          return true;
        }
        if (down)
        {
          if (m_currentEpisode >= 0 && m_currentEpisode < static_cast<int>(m_episodes.size()))
            Host().Focus().SetFocusById((m_cardMode ? "ep-card-" : "ep-button-") +
                                        m_episodes[static_cast<size_t>(m_currentEpisode)].guid);
          return true;
        }
      }
      else if (focused == viewtype::CardId("eplist-vt-") ||
               focused == viewtype::ButtonId("eplist-vt-"))
      {
        // 切换器图标：超出一对图标的方向与上键都消费掉（官方 `ic_card`/`ic_button` 分支）；
        // 下 → 当前组胶囊。
        const bool cardIcon = focused == viewtype::CardId("eplist-vt-");
        if (up || (cardIcon && IsLeftKey(ev.key)) || (!cardIcon && IsRightKey(ev.key)))
          return true;
        if (down)
        {
          if (!m_groups.empty())
            Host().Focus().SetFocusById("ep-group-" + std::to_string(m_activeGroup));
          return true;
        }
      }
    }
    return m_page.OnDirection(ev, Host().Focus());
  }

  // 官方 `EpisodeListActivity.onKeyDown(KEYCODE_BACK)`：焦点在剧集网格里时先回当前组胶囊；
  // 否则退出页面（返回 false 交给宿主 Pop）。
  bool OnBack(ScreenContext&) override
  {
    const std::string& focused = Host().Focus().FocusedId();
    const bool inGrid = focused.rfind("ep-card-", 0) == 0 || focused.rfind("ep-button-", 0) == 0;
    if (!inGrid) return false;
    if (m_activeGroup < 0 || m_activeGroup >= static_cast<int>(m_groups.size())) return false;
    Host().Focus().SetFocusById("ep-group-" + std::to_string(m_activeGroup));
    return true;
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    m_groupRects.clear();
    m_episodeRects.clear();
    m_episodeButtonRects.clear();
    m_viewTypeLayout = {};

    // 头部行（固定）：60sp 标题 + 右侧 ViewTypeSwitcher。
    m_titleRect = Rect{kSidePad, kHeaderTop, 1500.0f, kTitleH};
    {
      const Point origin{kDesignWidth - kSidePad - viewtype::kContainerW, kHeaderTop};
      m_viewTypeLayout = viewtype::ComputeLayout(origin);
      viewtype::RegisterFocus(Host().Focus(), m_viewTypeLayout, "eplist-vt-",
                              [this](bool cardMode) { SelectViewMode(cardMode); });
    }

    // 区间胶囊行（固定）：官方 RecyclerView 横向滚动，首项 marginStart 80 + paddingLeft 80。
    const TextStyle capsuleStyle =
        Text(detail::tokens::episodeCapsuleFont, style::textDesc, 400.0f, HAlign::Center,
             VAlign::Middle, Overflow::Clip);
    std::vector<float> rawX(m_groups.size(), 0.0f);
    std::vector<float> widths(m_groups.size(), 0.0f);
    float cursor = kSidePad + kCapsuleFirstMargin;
    for (size_t i = 0; i < m_groups.size(); ++i)
    {
      widths[i] = tm.MeasureText(m_groups[i].title, capsuleStyle).w + kCapsulePadH * 2.0f;
      rawX[i] = cursor;
      cursor += widths[i] + kCapsuleGap;
    }
    const float contentRight = cursor > 0.0f ? cursor - kCapsuleGap : 0.0f;
    const float maxOffset = std::max(0.0f, contentRight + kSidePad - kDesignWidth);
    int anchor = -1;
    for (size_t i = 0; i < m_groups.size(); ++i)
    {
      if (Host().Focus().IsFocused("ep-group-" + std::to_string(i)))
      {
        anchor = static_cast<int>(i);
        break;
      }
    }
    if (anchor < 0 && m_activeGroup >= 0 && m_activeGroup < static_cast<int>(m_groups.size()))
      anchor = m_activeGroup;
    if (anchor >= 0)
    {
      const size_t a = static_cast<size_t>(anchor);
      const float rightEdge = kDesignWidth - kSidePad;
      if (rawX[a] + widths[a] - m_groupStripOffset > rightEdge)
        m_groupStripOffset = rawX[a] + widths[a] - rightEdge;
      if (rawX[a] - m_groupStripOffset < kSidePad) m_groupStripOffset = rawX[a] - kSidePad;
    }
    m_groupStripOffset = std::clamp(m_groupStripOffset, 0.0f, maxOffset);
    const float capsuleY = kGroupTop + (kGroupH - kCapsuleH) * 0.5f;
    for (size_t i = 0; i < m_groups.size(); ++i)
    {
      const Rect rect{rawX[i] - m_groupStripOffset, capsuleY, widths[i], kCapsuleH};
      m_groupRects.push_back(rect);
      const int index = static_cast<int>(i);
      Host().Focus().Add("ep-group-" + std::to_string(index), rect, true, []() {},
                         [this, index](bool focused) {
                           if (focused) SelectGroup(index);
                         },
                         -1.0f, "ep-groups");
    }

    // 剧集网格（滚动）：滚动区顶部 = paddingTop 230，底部留白 100。
    float y = m_page.ContentTop();
    if (m_cardMode)
    {
      for (size_t i = 0; i < m_episodes.size(); ++i)
      {
        const int col = static_cast<int>(i % 4);
        const int row = static_cast<int>(i / 4);
        const Rect rect{kSidePad + col * (size::episodeCardW + 40.0f),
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
          (kDesignWidth - kSidePad * 2.0f - static_cast<float>(cols - 1) * gap) / static_cast<float>(cols);
      for (size_t i = 0; i < m_episodes.size(); ++i)
      {
        const int col = static_cast<int>(i % cols);
        const int row = static_cast<int>(i / cols);
        const Rect rect{kSidePad + static_cast<float>(col) * (cellW + gap),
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
    m_stateArea = Rect{kSidePad, kGridTop + 40.0f, kDesignWidth - kSidePad * 2.0f, 400.0f};
    m_retryRect = Rect{860.0f, kGridTop + 300.0f, 200.0f, 64.0f};
    if (!m_error.empty())
      Host().Focus().Add("ep-retry", m_retryRect, true, [this]() { Retry(); }, {}, 32.0f);
    m_page.Mark(y);
    m_page.End();

    // 官方 `c0387Op.a(v, isCard, true, true)`：数据就绪后聚焦并滚到当前/续播集。
    if (!m_pendingFocusGuid.empty())
    {
      Host().Focus().SetFocusById((m_cardMode ? "ep-card-" : "ep-button-") + m_pendingFocusGuid);
      m_pendingFocusGuid.clear();
    }
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    // 官方 `activity_episode_list.xml` 内容区是 `bg_content_0`。
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent0);
    m_page.PushClip(rf);
    // 网格先画（可滚到固定叠层底下）；头部与胶囊行的背景后画，盖住滚上来的网格。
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
    dc.FillRect(Rect{0, 0, kDesignWidth, kFixedBandBottom}, style::bgContent0);

    // 区间胶囊（官方 item_episode_group + C0335Mp）：未聚焦选中 = fill_fill_2 底 + 品牌蓝字；
    // 聚焦 = 白底深字；默认 = fill_fill_2 底 + text_desc。
    const TextStyle capsuleStyle =
        Text(detail::tokens::episodeCapsuleFont, style::textDesc, 400.0f, HAlign::Center,
             VAlign::Middle, Overflow::Clip);
    for (size_t i = 0; i < m_groupRects.size() && i < m_groups.size(); ++i)
    {
      const bool focused = Host().Focus().IsFocused("ep-group-" + std::to_string(i));
      const bool active = static_cast<int>(i) == m_activeGroup;
      dc.FillRoundedRect(m_groupRects[i], kCapsuleRadius, focused ? style::textTitle : style::fillFill2);
      TextStyle text = capsuleStyle;
      text.color = focused ? detail::tokens::capsuleFocusedText
                           : (active ? detail::tokens::capsuleSelectedText : style::textDesc);
      dc.DrawText(m_groups[i].title, m_groupRects[i], text);
    }

    TextStyle title = Text(60.0f, style::textTitle);
    dc.DrawText(Wide(m_title), m_titleRect, title);
    if (!m_viewTypeLayout.card.IsEmpty())
    {
      const Point origin{m_viewTypeLayout.card.x - viewtype::kContainerPad,
                         m_viewTypeLayout.card.y - viewtype::kContainerPad};
      viewtype::DrawContainer(dc, origin);
      viewtype::Draw(dc, m_viewTypeLayout, m_cardMode,
                     Host().Focus().IsFocused(viewtype::CardId("eplist-vt-")),
                     Host().Focus().IsFocused(viewtype::ButtonId("eplist-vt-")));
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
    std::string titles;
    for (size_t i = 0; i < m_groups.size(); ++i)
    {
      if (i > 0) titles += "|";
      titles += Narrow(m_groups[i].title);
    }
    return "title=" + m_title + " seasons=0 episodes=" + std::to_string(m_episodes.size()) +
           " groups=" + std::to_string(m_groups.size()) +
           " group=" + std::to_string(m_activeGroup) +
           " selected=" + (m_groups.empty() ? std::string()
                                            : Narrow(m_groups[static_cast<size_t>(std::clamp(
                                                  m_activeGroup, 0,
                                                  static_cast<int>(m_groups.size()) - 1))].title)) +
           " cards=" + std::to_string(m_episodeRects.size()) +
           " scroll=" + std::to_string(static_cast<int>(std::lround(m_page.scroll.offset))) +
           " titles=" + titles +
           " error=" + (m_error.empty() ? "0" : "1") +
           " view=" + (m_cardMode ? std::string("card") : std::string("button")) +
           " buttons=" + std::to_string(m_episodeButtonRects.size());
  }

private:
  static PageScrollMetrics Metrics()
  {
    PageScrollMetrics metrics;
    metrics.padTop = kGridTop;
    metrics.padBottom = kGridBottom;
    metrics.viewportInset = 0.0f;
    metrics.focusFraction = 0.30f;
    return metrics;
  }

  static std::string EpisodeGuidFromFocusId(std::string const& focused)
  {
    if (focused.rfind("ep-card-", 0) == 0) return focused.substr(8);
    if (focused.rfind("ep-button-", 0) == 0) return focused.substr(10);
    return {};
  }

  int EpisodeIndexFromFocusId(std::string const& focused) const
  {
    const std::string guid = EpisodeGuidFromFocusId(focused);
    if (guid.empty()) return -1;
    auto it = m_guidToIndex.find(guid);
    return it == m_guidToIndex.end() ? -1 : it->second;
  }

  // 官方 `C0387Op.j`：网格里的剧集获焦时，把顶部胶囊选中同步到该集所属组。
  void SyncGroupFromFocus()
  {
    const std::string& focused = Host().Focus().FocusedId();
    if (focused.empty() || focused == m_lastFocus) return;
    const int index = EpisodeIndexFromFocusId(focused);
    if (index >= 0 && index < static_cast<int>(m_episodeGroup.size()))
    {
      m_activeGroup = m_episodeGroup[static_cast<size_t>(index)];
      m_currentEpisode = index;
    }
  }

  void EnsureFocusedVisible()
  {
    const std::string& focused = Host().Focus().FocusedId();
    if (focused.empty() || focused == m_lastFocus) return;
    m_lastFocus = focused;
    // 头部与胶囊行是固定叠层，不参与页面滚动；只有网格里的剧集需要露出。
    if (EpisodeIndexFromFocusId(focused) < 0) return;
    for (auto const& entry : Host().Focus().Entries())
    {
      if (entry.id != focused) continue;
      m_page.EnsureVisible(entry.rect.y + m_page.scroll.offset,
                           entry.rect.Bottom() + m_page.scroll.offset);
      break;
    }
  }

  float GridRowTop(size_t episodeIndex) const
  {
    if (m_cardMode)
      return static_cast<float>(episodeIndex / 4) * (size::episodeCardH + 96.0f + 40.0f);
    return static_cast<float>(episodeIndex / 15) * (64.0f + 18.0f);
  }

  // 官方 `C1308h3.j` case 6：胶囊选中随焦点变化，并把网格滚到该组第一集（不抢焦点）。
  void SelectGroup(int index)
  {
    if (index < 0 || index >= static_cast<int>(m_groups.size()) || index == m_activeGroup) return;
    m_activeGroup = index;
    const auto& order = m_groups[static_cast<size_t>(index)].order;
    if (order.empty()) return;
    // 切换组后「最后聚焦集」跟着落到该组首集，否则胶囊按下会跳回旧组并回退胶囊/网格。
    m_currentEpisode = static_cast<int>(order.front());
    // 滚到该组第一集贴网格顶（屏幕坐标 230 处），对应偏移就是它的行顶。
    m_page.scroll.SetTarget(GridRowTop(order.front()));
  }

  void LoadEpisodes(ScreenContext& ctx)
  {
    m_loading = true;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.GetEpisodesAsync(m_guid, [this, queue, token, epoch](ApiResult result,
                                                                 std::vector<EpisodeItem> eps) {
      queue->Post(0, [this, token, epoch, result, eps = std::move(eps)]() {
        if (!token->alive || epoch != m_epoch) return;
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
        m_groups = BuildEpisodeGroups(m_episodes);
        m_episodeGroup.assign(m_episodes.size(), 0);
        for (size_t g = 0; g < m_groups.size(); ++g)
          for (size_t idx : m_groups[g].order)
            if (idx < m_episodeGroup.size()) m_episodeGroup[idx] = static_cast<int>(g);
        m_guidToIndex.clear();
        for (size_t i = 0; i < m_episodes.size(); ++i)
          m_guidToIndex[m_episodes[i].guid] = static_cast<int>(i);
        const EpisodePosition pos = FindEpisodePosition(m_groups, m_episodes, m_playId);
        m_activeGroup = m_groups.empty() ? 0 : static_cast<int>(pos.group);
        m_currentEpisode = pos.episode < m_episodes.size() ? static_cast<int>(pos.episode) : 0;
        m_page.scroll.SetOffset(0.0f);
        if (pos.episode < m_episodes.size()) m_pendingFocusGuid = m_episodes[pos.episode].guid;
        FnTv::Log("UI 剧集：季 %s -> %zu 集 %zu 组，定位组 %d 集 %zu", m_guid.c_str(),
                  m_episodes.size(), m_groups.size(), m_activeGroup, pos.episode);
      });
    });
  }

  void Retry()
  {
    m_error.clear();
    m_loading = true;
    LoadEpisodes(Host().Context());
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
            const bool cardMode = services::accountsettings::Normalized(pref.viewType) != "button";
            if (cardMode == m_cardMode) return;
            m_cardMode = cardMode;
            // 官方回调只重灌适配器，不改选中组；若当前焦点落在剧集上，切到新模式的同一条目。
            const std::string guid = EpisodeGuidFromFocusId(Host().Focus().FocusedId());
            if (!guid.empty()) m_pendingFocusGuid = guid;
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
  std::string m_playId;
  std::vector<EpisodeGroup> m_groups;
  int m_activeGroup = 0;
  int m_currentEpisode = 0;  // 最后聚焦的剧集下标（官方 rootView.setEpisodeIndex 的 q）
  float m_groupStripOffset = 0.0f;
  std::vector<EpisodeItem> m_episodes;
  std::vector<int> m_episodeGroup;
  std::map<std::string, int> m_guidToIndex;
  std::vector<Rect> m_groupRects;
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
  std::string m_pendingFocusGuid;
  std::string m_error;
  bool m_loading = true;
  ScrollablePage m_page;
  std::string m_lastFocus;
  double m_clock = 0.0;
};

UI_REGISTER_SCREEN("episode-list", EpisodeListScreen, false);

} // namespace
} // namespace ui::screens
