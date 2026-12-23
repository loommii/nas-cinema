// SPDX-License-Identifier: AGPL-3.0-or-later
// 首页作品墙：继续播放 → 媒体库 → 分类 → 每库一行（官方 `MainActivity` + `TrBoxGarbleListView`）。
// 三条与 C# 版不同的硬规矩：
//   1) 行布局根是 FrameLayout：标题与列表叠放，列表顶 = 行顶 + 84（不是标题底 + 84）；
//   2) 行间距只由下一行的 marginTop 提供（分类/库行 52、媒体库行 0），续播行自己的列表留 52；
//   3) 卡片间距 40（ItemDecoration），首末项再各留 80（item margin）。
#include "ui/framework/Animator.h"
#include "ui/framework/Focus.h"
#include "ui/framework/FocusZoom.h"
#include "ui/framework/LongPressGesture.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollAnim.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AssetView.h"
#include "ui/screens/CardPaint.h"
#include "ui/screens/CardRouter.h"
#include "ui/screens/DetailCommon.h"
#include "ui/screens/Skeleton.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"

#include "Log.h"

#include <cwchar>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ui::screens
{
namespace
{

// 顶栏四颗按钮（官方 `view_menu_info.xml` + `FocusButtonView.java`）：折叠 60×60；
// 聚焦时背景换纯白胶囊、宽度动画展开成「14 + 图标 + 10 + 文字 + 14」，右锚固定、左侧相邻项连续左移
// （官方是 LinearLayout + weight 1 的弹性空当，见 `view_menu_info.xml` 第 6 行）。
inline constexpr float kTopButton = 60.0f;
inline constexpr float kTopGap = 28.0f;       // 彼此间距（`fb_*` marginEnd=28）
inline constexpr float kTopConnectGap = 56.0f; // 设置与「局域网连接」之间（`fb_setting` marginEnd=56）
inline constexpr float kTopPad = 14.0f;       // `fb_*` paddingLeft/Right=14
inline constexpr float kTopIcon = 32.0f;      // 图标 32sp（view_focus_button_inner）
inline constexpr float kTopText = 28.0f;      // 文字 28sp、常规字重
inline constexpr float kTopTextGap = 10.0f;   // 图标与文字间距（tv_text marginStart=10dp）
inline constexpr float kTopY = 72.0f;         // 60 高在 85 内容行里垂直居中
inline constexpr float kTopConnectRight = 1720.0f; // 连接文案右沿（时钟 1840 − 80 − 分隔线 20 − 20）
// 用户名过长时截断，别把整排按钮顶出屏幕（官方 `maxLines=1` 但没有上限，会溢出）。
inline constexpr float kTopLabelMax = 200.0f;
// 官方时长：宽度 200ms（`b()`）、文字淡入淡出 150ms（`c()`）；
// 曲线 AccelerateDecelerate = 0.5−0.5cos(πt)，即 `Animator::EaseInOutSine`。
inline constexpr double kTopWidthSeconds = 0.200;
inline constexpr double kTopTextSeconds = 0.150;

// 顶栏按钮的几何与动画状态。几何只有这一份：Layout 写 rect，注册焦点与 DrawTopBar 都只读它，
// 否则焦点框与胶囊各算一份，「圈和字」就会错开。
struct TopButton
{
  char const* id = "";
  wchar_t const* icon = nullptr;
  std::wstring label;       // 空 = 只有图标（用户按钮取到用户名后才展开）
  std::wstring shown;       // 实际绘制的文字（过长时省略号）
  float labelW = 0.0f;      // 文字宽（Layout 里量）
  Rect rect;                // 当前帧矩形（含动画中间态），命中与绘制共用
  float w = kTopButton;     // 当前宽
  float fromW = kTopButton;
  float toW = kTopButton;
  // 目标宽最近一次变化的时刻。进度 = (时钟 − startClock) / 时长，不做帧累加：
  // 掉帧只影响采样点，不影响曲线，且 t>1 时精确停在端点。
  double startClock = -1.0e9;
  float textAlpha = 0.0f;
};

// 分类卡数据（官方 `ClassifyModel`：type/count/背景图/标题，收藏固定排第一）。
struct ClassifyCard
{
  std::string type;   // "" = 全部、Movie、TV、LiveChannel、Video、Favorite
  std::wstring title;
  char const* asset = nullptr;
  int count = 0;
};

struct HomeRow
{
  enum class Kind
  {
    Continue,
    Libraries,
    Classify,
    Library,
  };
  std::string title;
  Kind kind = Kind::Library;
  std::string libraryGuid;
  std::vector<MediaCard> cards;
  std::vector<ClassifyCard> classify;
  float topMargin = 0.0f;     // 官方 item_main_* 的 layout_marginTop
  float bottomMargin = 0.0f;  // 续播行列表的 layout_marginBottom
  float y = 0.0f;             // 行顶（内容坐标，0 = 屏幕顶）
  float listTop = 0.0f;
  float itemH = 0.0f;
  float h = 0.0f;
  ScrollAnim scroll;          // 行内横向
};

struct CardSlot
{
  std::string id;
  Rect rect;        // 含滚动偏移的绘制矩形（整项：海报 + 文字）
  int rowIndex = 0;
  int cardIndex = 0;
};

// ---- issue #85：续播卡长按菜单（官方 `PlayListMenuDialog` + `dialog_play_list_menu.xml`）----
// 504 宽居中、圆角 48、底 bg_pop #2F3035 + 1dp #26FFFFFF 描边；左右内边距 32 → 按钮宽 440。
// 标题 32sp 粗体、marginTop 48；按钮 28sp 粗体、常态底 btn_default #B2525459 / 聚焦白底、
// 文字常态 text_title / 聚焦 text_prose_fix，聚焦 1.04 放大（O4.a：120ms Decelerate）。
// 高度与间距逐项抄 XML：66/66/68/68/68/66，按钮下边距 16/16/16/16/32/32。
// 官方 Dialog 窗口高度 f() = 663（非直播）/ 417（直播）dp：XML 根布局写死的 565 只是不含
// 取消按钮（初始 gone）的和，打开时取消项可见，卡片高度按实际可见项累计。
enum class MenuAction
{
  Remove,
  Detail,
  PlayFromStart,
  Watch,
  Favorite,
  Cancel,
};

struct MenuButtonSpec
{
  MenuAction action;
  char const* id;
  float height;
  float marginBottom;
};

inline constexpr MenuButtonSpec kMenuButtons[] = {
    {MenuAction::Remove, "home-menu-remove", 66.0f, 16.0f},
    {MenuAction::Detail, "home-menu-detail", 66.0f, 16.0f},
    {MenuAction::PlayFromStart, "home-menu-start", 68.0f, 16.0f},
    {MenuAction::Watch, "home-menu-watch", 68.0f, 16.0f},
    {MenuAction::Favorite, "home-menu-favorite", 68.0f, 32.0f},
    {MenuAction::Cancel, "home-menu-cancel", 66.0f, 32.0f},
};
inline constexpr float kMenuWidth = 504.0f;
inline constexpr float kMenuPadX = 32.0f;
inline constexpr float kMenuTitleTop = 48.0f;
inline constexpr float kMenuTitleH = 42.0f;      // 32sp 粗体单行行盒（官方 wrap_content，约 42）
inline constexpr float kMenuTitleToButtons = 43.0f;
inline constexpr float kMenuRadius = 48.0f;
inline constexpr float kMenuButtonRadius = 16.0f;
inline constexpr float kMenuButtonText = 28.0f;
inline constexpr float kMenuTitleText = 32.0f;
inline constexpr char const* kMenuModalId = "home-continue-menu";

struct MenuRow
{
  MenuAction action = MenuAction::Cancel;
  std::string id;
  std::wstring label;
  Rect rect{};
};

inline std::string MenuActionKey(MenuAction action)
{
  switch (action)
  {
  case MenuAction::Remove: return "remove";
  case MenuAction::Detail: return "detail";
  case MenuAction::PlayFromStart: return "start";
  case MenuAction::Watch: return "watch";
  case MenuAction::Favorite: return "favorite";
  case MenuAction::Cancel: return "cancel";
  }
  return "?";
}

class HomeScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "home"; }
  char const* DebugName() const override { return "首页"; }
  std::string_view InitialFocusId() const override { return {}; }

  void OnEnter(ScreenContext& ctx, ScreenParams const&) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_rows.clear();
    m_slots.clear();
    m_continue.clear();
    m_favoriteOverlay.clear();
    m_libraries.clear();
    m_itemsByLib.clear();
    m_pendingRows.clear();
    m_batchRows.clear();
    m_rowRoundActive = false;
    m_rowBatchLeft = 0;
    m_sums.clear();
    m_posters.clear();
    m_posterInFlight.clear();
    m_posterFailed.clear();
    m_error.clear();
    m_toast.clear();
    m_press.Reset();
    m_menuOpen = false;
    m_menuCard = MediaCard{};
    m_menuTitle.clear();
    m_menuRows.clear();
    m_menuRect = Rect{};
    m_menuTitleRect = Rect{};
    m_vscroll = ScrollAnim{};
    // issue #70：进入首页直接聚焦顶栏「搜索」按钮，让用户一眼看到当前选中项
    // （官方是 1×1 的不可见 `temp_focus_view` 占位，用户要按方向键才知道焦点在哪）。
    // 顶栏在 Layout 里注册，SetFocusById 记为 pending 等下一帧解析；不自动聚焦首张卡，
    // 否则数据回来时会落到「收藏」卡上把整页滚 264px。
    Host().Focus().SetFocusById("home-search");
    m_lastFocus.clear();
    Load(ctx);
  }

  void OnLeave(ScreenContext& ctx) override
  {
    (void)ctx;
    if (m_token) m_token->alive = false;
    ++m_epoch;
    // 菜单占着模态作用域：离屏（ResetRoot/Replace 等不经过 OnBack 的路径）必须弹掉，
    // 否则下一屏的焦点会被残留的模态层挡住。
    if (m_menuOpen)
    {
      m_menuOpen = false;
      m_menuRows.clear();
      Host().Focus().PopModal();
    }
    m_press.Reset();
    // 本屏实例会留在导航栈里，OnLeave 已让这一批的回调全部作废；把还没回来的库塞回队列，
    // 否则返回首页后这些行永远空着（官方 viewModel 活得比页面久，没这个问题）。
    for (auto it = m_batchRows.rbegin(); it != m_batchRows.rend(); ++it)
    {
      m_pendingRows.push_front(*it);
    }
    m_batchRows.clear();
    m_rowRoundActive = false;
    m_rowBatchLeft = 0;
    // 在飞的海报请求回调带的是旧 token，回来即作废、不会再把自己从在飞集合里摘掉。
    // 不清掉的话，返回首页后这些 URL 会被当成「已请求过」永久挡住（#17 的同类问题）。
    m_posterInFlight.clear();
  }

  // 从其它屏返回：重拉「继续播放」+ 分类计数（播放页退出后进度条、条目数都会变）。
  // 库行不重拉：卡片已看眼睛是绘制时经 `IWatchedState::Resolve` 覆盖的（DrawCard），
  // 会话覆盖层一变下一帧就对；整页重拉只会打乱滚动位置与行序。
  // 本屏实例在导航栈里存活，OnLeave 已把 m_token 置死，这里必须开新一轮。
  void OnResume(ScreenContext& ctx) override
  {
    // 与 OnLeave 对称：旧 token 必须在这里置死。推子屏不调 OnLeave，旧 token 的 alive
    // 一直是 true —— 若只换新 token，旧一轮在飞的海报回调仍会通过 alive 检查。
    if (m_token) m_token->alive = false;
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    // 旧一代在飞的海报请求回来会被 token/epoch 挡掉，不会再把自己从在飞集合摘掉；
    // 不清掉的话这些 URL 会被永久当成「已请求过」，那几张卡到下次整页刷新前都是空的
    // （与 OnLeave 同一理由）。
    m_posterInFlight.clear();
    // 首次加载还没完成就离开过（用户手快）：旧 token 已死，库行/首页行不会再来了，
    // 整页重来。Load 只置 m_loading、不改焦点，导航恢复的焦点不会被抢走。
    if (m_libraries.empty() && m_error.empty())
    {
      Load(ctx);
      return;
    }
    // 推子屏不会让首页 OnLeave（Push 只对新屏调 OnEnter），所以上一轮的库行请求多半还在飞。
    // 这里换了 token 与 epoch，它们回来会被丢弃、也不会再走 FinishRowRequest ——
    // 于是 m_batchRows / m_rowRoundActive 永远挂着：轮级守卫卡死，后续批次再也发不出去
    // （表现就是这几行一直空白，直到整页 Reload）。把这批放回队列重发一遍。
    if (!m_batchRows.empty())
    {
      for (auto it = m_batchRows.rbegin(); it != m_batchRows.rend(); ++it)
      {
        m_pendingRows.push_front(*it);
      }
      m_batchRows.clear();
      m_rowBatchLeft = 0;
      m_rowRoundActive = false;
      PumpRowRound();
    }
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.GetPlayListAsync([this, queue, token, epoch](ApiResult result,
                                                         std::vector<MediaCard> cards) {
      queue->Post(0, [this, token, epoch, result, cards = std::move(cards)]() {
        if (!token->alive || epoch != m_epoch) return;
        if (!result.transportOk || result.code != 0) return;
        m_continue = std::move(cards);
        m_favoriteOverlay.clear();  // 新回包是权威值
        RebuildRows();
        FnTv::Log("UI 首页：返回刷新继续播放 %zu", m_continue.size());
      });
    });
    ctx.vod.GetCategorySumAsync(
        [this, queue, token, epoch](ApiResult result, std::map<std::string, int> sums) {
          queue->Post(0, [this, token, epoch, result, sums = std::move(sums)]() {
            if (!token->alive || epoch != m_epoch) return;
            if (!result.transportOk || result.code != 0) return;
            m_sums = std::move(sums);
            RebuildRows();
          });
        });
  }

  void Frame(ScreenContext& ctx, double dtSeconds) override
  {
    StepTopBar(dtSeconds);
    m_blink += dtSeconds;
    m_prefsTimer += dtSeconds;
    if (m_prefsTimer >= 1.0)
    {
      m_prefsTimer = 0.0;
      ReadPrefs(ctx);  // 设置页改了角标开关，返回首页后 1 秒内生效
    }
    m_clockTimer += dtSeconds;
    if (m_clockTimer >= 20.0)
    {
      m_clockTimer = 0.0;
      UpdateClock();
    }
    if (!m_toast.empty())
    {
      m_toastSeconds += dtSeconds;
      if (m_toastSeconds > 3.0) m_toast.clear();
    }
    // 续播卡长按：按住计时由帧 dt 推进（LongPressGesture），到点立即打开菜单（不等抬手）。
    if (!m_menuOpen && m_press.Frame(dtSeconds))
    {
      const std::string target = m_press.Target();
      const int index = ContinueCardIndexFromFocusId(target);
      if (index >= 0)
      {
        FnTv::Log("UI 首页：长按续播卡 %s → 打开菜单", target.c_str());
        OpenMenu(index);
      }
    }

    // 滚动目标跟随焦点：横向把聚焦卡摆到 960、竖向把聚焦行摆到 540（官方两个 LayoutManager 的
    // `requestChildRectangleOnScreen` 就是这两条）。
    const std::string& focused = Host().Focus().FocusedId();
    if (focused != m_lastFocus)
    {
      m_lastFocus = focused;
      if (!m_lastFocus.empty()) FnTv::Log("UI 首页：焦点 -> %s", m_lastFocus.c_str());
    }
    int rowIndex = -1;
    int cardIndex = -1;
    for (auto const& slot : m_slots)
    {
      if (slot.id != focused) continue;
      rowIndex = slot.rowIndex;
      cardIndex = slot.cardIndex;
      break;
    }
    if (m_menuOpen) return;  // 菜单打开时底页不滚动（官方 Dialog 是独立窗口）
    if (rowIndex >= 0 && rowIndex < static_cast<int>(m_rows.size()) && !m_rows.empty())
    {
      HomeRow& row = m_rows[static_cast<size_t>(rowIndex)];
      const float cardW = CardWidth(row.kind);
      const float center =
          size::homeSideInset + static_cast<float>(cardIndex) * (cardW + size::homeCardGap) + cardW * 0.5f;
      row.scroll.Aim(std::clamp(center - kDesignWidth * 0.5f, 0.0f, MaxRowScroll(row)),
                     m_uiClock, ScrollCurve::Quint);
      m_vscroll.Aim(
          std::clamp(row.y + row.h * 0.5f - kDesignHeight * 0.5f, 0.0f, MaxContentScroll()),
          m_uiClock, ScrollCurve::Quart);
    }
    for (auto& row : m_rows) row.scroll.Step(m_uiClock);
    m_vscroll.Step(m_uiClock);

    MaybeLoadMoreRows();
  }

  // issue #85：续播卡长按菜单与焦点系统。
  // A/Enter 的短按/长按互斥由 LongPressGesture 统一（与账号页、播放页字幕删除同一套）：
  // KeyDown 必须先消费，否则宿主当帧 ActivateFocus 直接起播、长按永远走不到。
  // 菜单打开后新的 A/Enter 不归手势（canStart=false → None），交给宿主激活模态项；
  // 但上一次长按的抬手 KeyUp 仍喂给手势复位（否则下一次按压会被当成「还按着」吞掉）。
  // X 键是「长按 A 开菜单」的等价快捷入口（与账号页 X=长按 A 同款约定，官方无 X 手势）。
  bool OnInput(ScreenContext& ctx, InputEvent const& ev) override
  {
    if (ev.key == Key::A || ev.key == Key::Enter)
    {
      const std::string& focused = Host().Focus().FocusedId();
      const bool canStart = !m_menuOpen && ContinueCardIndexFromFocusId(focused) >= 0;
      const LongPressGesture::Action action = m_press.OnInput(ev, canStart, focused);
      switch (action)
      {
      case LongPressGesture::Action::None:
        return false;  // 交给宿主（菜单项激活 / 非续播卡的默认激活）
      case LongPressGesture::Action::Swallowed:
        return true;
      case LongPressGesture::Action::Tap:
      {
        // 按下时锁定的卡片仍是当前焦点才短按起播（按住期间焦点变了不误触发别的卡）。
        const std::string target = m_press.Target();
        if (!m_menuOpen && Host().Focus().FocusedId() == target)
        {
          const int index = ContinueCardIndexFromFocusId(target);
          if (index >= 0) PlayContinueCard(m_continue[static_cast<size_t>(index)]);
        }
        return true;
      }
      }
    }
    // X 只对续播卡打开菜单（其余焦点不吞，避免抢走别的屏/控件的 X 语义）；
    // 菜单已打开时 X 落到下面的吞键分支，不会重复开或误关。
    if (!m_menuOpen && ev.kind == InputKind::KeyDown && ev.key == Key::X)
    {
      const std::string& focused = Host().Focus().FocusedId();
      const int index = ContinueCardIndexFromFocusId(focused);
      if (index >= 0)
      {
        FnTv::Log("UI 首页：按 X 续播卡 %s → 打开菜单", focused.c_str());
        // 若此时 A 还按着（长按计时中），先复位手势，免得菜单关掉后那次抬手又触发短按/长按。
        m_press.Reset();
        OpenMenu(index);
        return true;
      }
      return false;
    }
    // 菜单打开时方向键交给焦点系统（模态作用域里只有菜单项）；B 交给宿主走 OnBack 关菜单；
    // 其余键（X/Y/Menu…）吞掉。
    if (m_menuOpen && ev.kind != InputKind::KeyUp)
    {
      switch (ev.key)
      {
      case Key::DPadUp:
      case Key::DPadDown:
      case Key::LeftThumbUp:
      case Key::LeftThumbDown:
      case Key::Up:
      case Key::Down:
      case Key::B:
      case Key::Escape:
      case Key::Backspace:
        return false;
      default:
        return true;
      }
    }
    (void)ctx;
    return false;
  }

  bool OnBack(ScreenContext& ctx) override
  {
    (void)ctx;
    if (!m_menuOpen) return false;
    CloseMenu();
    return true;
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    m_slots.clear();
    float cursor = size::homeContentTop;
    for (size_t rowIndex = 0; rowIndex < m_rows.size(); ++rowIndex)
    {
      HomeRow& row = m_rows[rowIndex];
      const float cardW = CardWidth(row.kind);
      row.itemH = ItemHeight(row.kind);
      row.y = cursor + row.topMargin;
      row.listTop = row.y + size::homeTitleGap;
      row.h = size::homeTitleGap + row.itemH + row.bottomMargin;
      cursor = row.y + row.h;

      row.scroll.Clamp(RowContentWidth(row), kDesignWidth);
      const int count = CardCount(row);
      for (int i = 0; i < count; ++i)
      {
        const float x = size::homeSideInset + static_cast<float>(i) * (cardW + size::homeCardGap) -
                        row.scroll.value;
        const Rect rect{x, row.listTop - m_vscroll.value, cardW, row.itemH};
        const std::string id = SlotId(row, i);
        m_slots.push_back(CardSlot{id, rect, static_cast<int>(rowIndex), i});
        // 官方海报卡：聚焦放大 1.1、120ms、Decelerate（`O4.a`），不是 Leanback 的 150ms。
        // 媒体库卡例外：官方这条链上只有 `UI.b`（名称条反白 + 描边），没有 `O4.a` → 不缩放。
        const float zoom = row.kind == HomeRow::Kind::Libraries ? 1.0f : style::focusZoomSmall;
        Host().Focus().Add(id, rect, true,
                           [this, rowIndex, i]() { Activate(static_cast<int>(rowIndex), i); }, {},
                           -1.0f, "home-row-" + std::to_string(rowIndex), false, zoom,
                           ZoomTiming::ListCard);
      }
    }
    m_contentHeight = cursor;
    m_vscroll.Clamp(m_contentHeight, kDesignHeight);

    // 顶栏四项：几何在 LayoutTopBar 里算一次（右锚 → 从右往左串），这里不再存第二份坐标。
    LayoutTopBar(tm);
    // issue #70：不再注册不可见的 1×1 `home-surface` 占位；焦点直接落顶栏「搜索」。
    // 顶栏按钮在 `home-topbar` 一行，UP 从卡片行进顶栏、DOWN 进第一行卡片，几何都可达。
    if (!m_error.empty())
    {
      Host().Focus().Add("home-retry", m_retryRect, true, [this]() { Reload(); }, {}, -1.0f);
    }
    // 菜单项属于模态作用域（AddModal）：必须在 PushModal 之后注册；高亮与放大跟 Focus 走。
    if (m_menuOpen) LayoutMenu();
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent1);

    // 内容只按屏幕裁剪（官方 `clipToPadding=false`：滚动后内容会钻到顶栏下面，由顶栏的不透明
    // 背景盖住）。额外在 180 处裁一刀会切掉第一行上沿与放大后的卡边。
    dc.PushClip(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight});
    for (size_t rowIndex = 0; rowIndex < m_rows.size(); ++rowIndex)
    {
      const HomeRow& row = m_rows[rowIndex];
      TextStyle title = Text(40.0f, style::textTitle, style::weightBold);
      dc.DrawText(Wide(row.title), Rect{size::homeSideInset, row.y - m_vscroll.value, 1600.0f, 47.0f},
                  title);
    }
    // 聚焦卡最后画：官方 `TrBoxRecyclerView.getChildDrawingOrder` 把聚焦项排到最后。
    //
    // 只画屏幕内的卡。Layout 会给「所有行的所有卡」建 slot（首页每个媒体库一整行、
    // 每行是该库全部条目），而 DrawSlot 里还要取海报纹理、画渐变/描边/角标。
    // 主机实测：一屏 68 个 slot 全画要 40.6 ms/帧，只画可见的 35 个降到 11.0 ms，
    // 滚到底部只剩 3 个时 2.8 ms —— 帧时间与实画数成正比。
    // 屏外的卡本来就被 PushClip 裁掉，画了也看不见，纯属白烧。
    //
    // 边界留 200：焦点放大（1.1 倍）与卡外描边会越出卡框，裁得太紧会在边缘闪。
    auto onScreen = [](CardSlot const& slot) {
      constexpr float kCullMargin = 200.0f;
      return slot.rect.Bottom() > -kCullMargin && slot.rect.y < kDesignHeight + kCullMargin;
    };
    for (auto const& slot : m_slots)
    {
      if (Host().Focus().IsFocused(slot.id) || !onScreen(slot)) continue;
      DrawSlot(dc, slot);
    }
    for (auto const& slot : m_slots)
    {
      if (!Host().Focus().IsFocused(slot.id)) continue;
      DrawSlot(dc, slot);
    }
    dc.PopClip();

    DrawTopBar(dc);

    if (!m_error.empty())
    {
      TextStyle err = Text(32.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(Wide(m_error), Rect{0.0f, 500.0f, kDesignWidth, 60.0f}, err);
      DrawPill(dc, m_retryRect, L"重试", Host().Focus().IsFocused("home-retry"), false, 32.0f);
    }
    else if (m_loading && m_rows.empty())
    {
      // 官方 `skeleton_home`：3 组「标题条 + 一排 4 张 220 高块」，1 s 一圈扫光。
      SkeletonStyle skeleton;
      DrawSkeletonHome(dc, skeleton, SkeletonPhase(m_uiClock, skeleton.periodSec));
    }
    else if (m_rows.empty())
    {
      TextStyle empty = Text(32.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"还没有媒体库", Rect{0.0f, 500.0f, kDesignWidth, 60.0f}, empty);
    }

    if (!m_toast.empty())
    {
      const Rect toast{(kDesignWidth - 760.0f) * 0.5f, 952.0f, 760.0f, 64.0f};
      dc.FillRoundedRect(toast, 32.0f, style::overlayDim);
      TextStyle text = Text(28.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(m_toast, toast, text);
    }

    if (m_menuOpen) DrawMenu(dc);
  }

  std::string DebugState() const override
  {
    std::string state = "rows=" + std::to_string(m_rows.size()) + " libraries=" +
                        std::to_string(m_libraries.size()) +
                        " continue=" + std::to_string(m_continue.size()) +
                        " posters=" + std::to_string(m_posters.size()) +
                        " scorePref=" + (m_badges.score ? "1" : "0") +
                        " watchedPref=" + (m_badges.watched ? "1" : "0") +
                        " resolutionPref=" + (m_badges.resolution ? "1" : "0") +
                        " vscroll=" + std::to_string(static_cast<int>(m_vscroll.value)) +
                        " tokgen=" + std::to_string(m_epoch) +
                        " postinflight=" + std::to_string(m_posterInFlight.size()) +
                        " error=" + (m_error.empty() ? "0" : "1") +
                        " loading=" + (m_loading ? "1" : "0");
    if (m_menuOpen)
    {
      state += " menu=1 guid=" + m_menuCard.guid + " title=" + Narrow(m_menuTitle) +
               " n=" + std::to_string(m_menuRows.size()) + " items=";
      for (size_t i = 0; i < m_menuRows.size(); ++i)
      {
        if (i != 0) state += ",";
        state += MenuActionKey(m_menuRows[i].action) + ":" + Narrow(m_menuRows[i].label);
      }
      state += " rect=" + std::to_string(static_cast<int>(m_menuRect.x)) + "," +
               std::to_string(static_cast<int>(m_menuRect.y)) + "," +
               std::to_string(static_cast<int>(m_menuRect.w)) + "," +
               std::to_string(static_cast<int>(m_menuRect.h));
    }
    else
    {
      state += " menu=0 armed=" + std::string(m_press.Active() ? "1" : "0") +
               " longfired=" + std::string(m_press.LongFired() ? "1" : "0");
    }
    return state;
  }

private:
  // ---- 行几何（官方 item_main_* 的实测值）----
  static float CardWidth(HomeRow::Kind kind)
  {
    switch (kind)
    {
    case HomeRow::Kind::Continue: return size::wideCardW;
    case HomeRow::Kind::Libraries: return size::libraryCardW;
    case HomeRow::Kind::Classify: return size::classifyCardW;
    default: return style::cardWidth;
    }
  }

  static float ItemHeight(HomeRow::Kind kind)
  {
    switch (kind)
    {
    case HomeRow::Kind::Continue:
      return size::wideCardH + size::cardTitleTop + size::cardTitleH + size::cardSubH;
    case HomeRow::Kind::Libraries: return size::libraryCardH;
    case HomeRow::Kind::Classify: return size::classifyCardH;
    default:
      return style::cardHeight + size::cardTitleTop + size::cardTitleH + size::cardSubH;
    }
  }

  static int CardCount(HomeRow const& row)
  {
    return row.kind == HomeRow::Kind::Classify ? static_cast<int>(row.classify.size())
                                               : static_cast<int>(row.cards.size());
  }

  static float RowContentWidth(HomeRow const& row)
  {
    const int count = CardCount(row);
    if (count <= 0) return kDesignWidth;
    return 2.0f * size::homeSideInset + static_cast<float>(count) * CardWidth(row.kind) +
           static_cast<float>(count - 1) * size::homeCardGap;
  }

  float MaxRowScroll(HomeRow const& row) const
  {
    return std::max(0.0f, RowContentWidth(row) - kDesignWidth);
  }

  float MaxContentScroll() const { return std::max(0.0f, m_contentHeight - kDesignHeight); }

  // 最后一个可见行（行索引按 m_rows 算，与官方 adapter 的 item 一一对应）。
  int LastVisibleRowIndex() const
  {
    const float top = m_vscroll.value;
    const float bottom = top + kDesignHeight;
    int last = -1;
    for (size_t i = 0; i < m_rows.size(); ++i)
    {
      const HomeRow& row = m_rows[i];
      if (row.h <= 0.0f) continue;  // 还没 Layout 过
      if (row.y + row.h <= top) continue;
      if (row.y >= bottom) break;
      last = static_cast<int>(i);
    }
    return last;
  }

  // 官方 `LCW` 模式 3（首页 `MI` 用 `super(3, 5)`）：条目数 > 5 且最后一个可见项
  // >= itemCount - 5 时回调一次 `c()` → `HomeViewModel.i()`。`d` 那个「已在加载」标志
  // 由 m_rowRoundActive 承担：官方在行插入后把它置回 false，等价于这里一轮结束即可再触发。
  void MaybeLoadMoreRows()
  {
    if (m_rowRoundActive || m_pendingRows.empty() || !m_error.empty()) return;
    const int count = static_cast<int>(m_rows.size());
    if (count <= 5) return;
    const int last = LastVisibleRowIndex();
    if (last < 0 || last < count - 5) return;
    PumpRowRound();
  }

  static std::string SlotId(HomeRow const& row, int index)
  {
    switch (row.kind)
    {
    case HomeRow::Kind::Continue: return "home-c-" + row.cards[static_cast<size_t>(index)].guid;
    case HomeRow::Kind::Libraries: return "home-lib-" + row.cards[static_cast<size_t>(index)].guid;
    case HomeRow::Kind::Classify:
    {
      const std::string& type = row.classify[static_cast<size_t>(index)].type;
      return type.empty() ? "home-cls-all" : "home-cls-" + type;
    }
    default: return "home-p-" + row.cards[static_cast<size_t>(index)].guid;
    }
  }

  // 顶栏动画：聚焦才展开，进度 = (时钟 − 目标变化时刻) / 时长；曲线 AccelerateDecelerate。
  void StepTopBar(double dtSeconds)
  {
    m_uiClock += dtSeconds;
    for (auto& button : m_top)
    {
      const bool focused = Host().Focus().IsFocused(button.id);
      const float target =
          (focused && button.labelW > 0.0f) ? kTopButton + kTopTextGap + button.labelW : kTopButton;
      if (std::abs(target - button.toW) > 0.01f)
      {
        button.fromW = button.w;
        button.toW = target;
        button.startClock = m_uiClock;
      }
      const double elapsed = m_uiClock - button.startClock;
      const float widthT = Animator::EaseInOutSine(static_cast<float>(elapsed / kTopWidthSeconds));
      button.w = button.fromW + (button.toW - button.fromW) * widthT;
      // 文字单独一条 150ms：宽 200ms、字 150ms，两者不同步才和官方一致。
      const float textT = Animator::Clamp01(static_cast<float>(elapsed / kTopTextSeconds));
      button.textAlpha = focused ? textT : 1.0f - textT;
    }
  }

  // 顶栏几何在这里算一次：右锚固定，从右往左串（等价官方 LinearLayout + weight 1 弹性空当），
  // 宽度取当前动画值，所以左侧相邻按钮连续左移、不会压到别人。焦点矩形直接用 rect。
  void LayoutTopBar(TextMetrics& tm)
  {
    const float connectLeft = kTopConnectRight - tm.MeasureText(
                                                   L"局域网连接",
                                                   Text(size::font30, color::textProse,
                                                        style::weightRegular, HAlign::Right,
                                                        VAlign::Middle))
                                                   .w;
    float right = connectLeft - kTopConnectGap;
    for (int i = 3; i >= 0; --i)
    {
      TopButton& button = m_top[i];
      button.labelW = 0.0f;
      if (!button.label.empty())
      {
        const TextStyle text =
            Text(kTopText, style::textTitleFix, style::weightRegular, HAlign::Left, VAlign::Middle);
        float width = tm.MeasureText(button.label, text).w;
        if (width > kTopLabelMax)
        {
          tm.Ellipsize(button.label, text, kTopLabelMax, button.shown);
          width = kTopLabelMax;
        }
        else
        {
          button.shown = button.label;
        }
        button.labelW = width;
      }
      button.rect = Rect{right - button.w, kTopY, button.w, kTopButton};
      right = button.rect.x - kTopGap;
      // ringRadius < 0 = 自绘焦点态（白胶囊），FocusManager 不再叠外框。
      // 顶栏是一行（UP/DOWN 按行几何落到卡片行；左右在本行内走）。
      Host().Focus().Add(button.id, button.rect, true, [this, i]() { ActivateTopBar(i); }, {},
                         -1.0f, "home-topbar");
    }
  }

  void ActivateTopBar(int index)
  {
    switch (index)
    {
      case 0: Host().Nav().Push("search", ScreenParams{}); break;
      case 1: Reload(); break;
      case 2: Host().Nav().Push("account", ScreenParams{}); break;
      // 官方顶栏第 4 个按钮（☰，聚焦时展开的标签是「设置」）进的是 MoreActivity，
      // 设置页还要再点更多页的「设置」卡；直接跳设置页会少一层官方页面。
      case 3: Host().Nav().Push("more", ScreenParams{}); break;
      default: break;
    }
  }

  void ReadPrefs(ScreenContext& ctx)
  {
    m_badges = ReadCardBadgeStyle(ctx);
  }

  void Load(ScreenContext& ctx)
  {
    m_loading = true;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    UpdateClock();

    // 顶栏用户按钮的文字 = 登录用户名（官方 `MainActivity:287 fbPerson.setText(username)`）。
    // 取不到就保持纯图标，不重试、不弹错（与官方未登录态一致）。
    ctx.vod.GetUserInfoAsync([this, queue, token, epoch](ApiResult result, UserInfo info) {
      queue->Post(0, [this, token, epoch, result, info = std::move(info)]() {
        if (!token->alive || epoch != m_epoch) return;
        if (result.transportOk && result.code == 0 && !info.username.empty())
          m_top[2].label = Wide(info.username);
      });
    });

    // 分类行的 6 个数字（收藏/全部/电影/电视节目/直播/其他）：`GET /v/api/v1/mediadb/sum`。
    ctx.vod.GetCategorySumAsync([this, queue, token, epoch](
                                    ApiResult result, std::map<std::string, int> sums) {
      queue->Post(0, [this, token, epoch, result, sums = std::move(sums)]() {
        if (!token->alive || epoch != m_epoch) return;
        if (result.transportOk && result.code == 0)
        {
          m_sums = std::move(sums);
          RebuildRows();
        }
      });
    });

    ctx.vod.GetPlayListAsync([this, queue, token, epoch](ApiResult result, std::vector<MediaCard> cards) {
      queue->Post(0, [this, token, epoch, result, cards = std::move(cards)]() {
        if (!token->alive || epoch != m_epoch) return;
        if (result.transportOk && result.code == 0)
        {
          m_continue = cards;
          m_favoriteOverlay.clear();
          RebuildRows();
        }
      });
    });

    ctx.vod.GetMediaLibrariesAsync(
        [this, queue, token, epoch](ApiResult result, std::vector<MediaCard> libs) {
      queue->Post(0, [this, token, epoch, result, libs = std::move(libs)]() {
        if (!token->alive || epoch != m_epoch) return;
        if (!result.transportOk)
        {
          m_loading = false;
          m_error = "读取媒体库失败：网络未连通";
          FnTv::Log("UI 首页：取媒体库失败（transport）");
          return;
        }
        if (result.code != 0)
        {
          m_loading = false;
          m_error = "读取媒体库失败（code=" + std::to_string(result.code) + "）";
          return;
        }
        m_libraries = libs;
        if (m_libraries.empty()) m_error.clear();
        RebuildRows();
        QueueAllRows();
      });
    });
  }

  // 官方 `HomeViewModel.m`：待拉行数据的库队列（`MainActivity.C()` 里 `m.clear()` 后重填）。
  // 首页行不是进页面就把所有库一次打完，也不是按可见行打：见 PumpRowRound。
  void QueueAllRows()
  {
    m_pendingRows.clear();
    for (auto const& lib : m_libraries)
    {
      if (!lib.guid.empty()) m_pendingRows.push_back(lib.guid);
    }
    // 官方 `i()` 的轮级守卫 `w` 在重新拉取时先被 `MainActivity.C()` 置回 false。
    m_rowRoundActive = false;
    m_rowBatchLeft = 0;
    m_batchRows.clear();
    PumpRowRound();
  }

  // 一轮 = 从待加载队列里取最多 8 个库并发请求，等这一批全部回来。
  // 依据 `h1 k=6`：`take(8)` → 逐个 `async` → `awaitAll`；批里只要有库回了数据就停，
  // 等列表滚到倒数第 5 行再触发下一轮；整批都空则立刻继续下一批（`if (map.isEmpty()) continue`）。
  // `m_rowRoundActive` 是官方 `w`：一轮在飞时再进来直接返回，避免同一批重复发出。
  void PumpRowRound()
  {
    if (m_rowRoundActive || m_pendingRows.empty()) return;
    m_rowRoundActive = true;
    m_rowBatchHadData = false;
    m_rowBatchLeft = 0;
    m_batchRows.clear();
    constexpr int kRowBatch = 8;
    for (int i = 0; i < kRowBatch && !m_pendingRows.empty(); ++i)
    {
      const std::string guid = m_pendingRows.front();
      m_pendingRows.pop_front();
      ++m_rowBatchLeft;
      m_batchRows.push_back(guid);
      QueueLibraryRow(guid);
    }
    // 真机上「还剩几个库没拉」只能靠这行分辨：待加载数 > 0 就说明本轮停了、等滚到倒数第 5 行。
    FnTv::Log("UI 首页：行装载本轮 %zu 个，剩余待加载 %zu", m_batchRows.size(), m_pendingRows.size());
  }

  void FinishRowRequest(std::string const& guid, bool hadData)
  {
    if (hadData) m_rowBatchHadData = true;
    m_batchRows.erase(std::remove(m_batchRows.begin(), m_batchRows.end(), guid), m_batchRows.end());
    if (m_rowBatchLeft > 0) --m_rowBatchLeft;
    if (m_rowBatchLeft > 0 || !m_rowRoundActive) return;
    m_rowRoundActive = false;
    if (!m_rowBatchHadData)
    {
      // 官方 `if (map.isEmpty()) continue`：整批没数据就立刻下一批，不等滚动。
      PumpRowRound();
      return;
    }
    FnTv::Log("UI 首页：行装载本轮结束，剩余待加载 %zu（滚到倒数第 5 行才继续）",
              m_pendingRows.size());
  }

  void QueueLibraryRow(std::string guid)
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    // 首页每库行是「合集层」查询：五类 type + exclude_grouped_video=1，不能和库根/分类页共用
    // 一套策略（MakeHomeRowQuery 与）。
    Host().Context().vod.GetItemsAsync(
        MakeHomeRowQuery(guid),
        [this, queue, token, epoch, guid](ApiResult result, std::vector<MediaCard> cards,
                                          int total) {
          (void)total;  // 行内只取首屏，不显示计数（t102）
          queue->Post(0, [this, token, epoch, guid, result, cards = std::move(cards)]() {
            if (!token->alive || epoch != m_epoch) return;
            FnTv::Log("UI 首页：库 %s 第一页 ok=%d code=%d n=%zu", guid.c_str(),
                      result.transportOk ? 1 : 0, result.code, cards.size());
            // 失败也算这一批回来了，否则轮级守卫会一直挂着、后续批次再也发不出去。
            const bool ok = result.transportOk && result.code == 0;
            if (ok)
            {
              m_itemsByLib[guid] = cards;
              RebuildRows();
            }
            FinishRowRequest(guid, ok && !cards.empty());
          });
        });
  }

  // 官方行顺序（`KI.java` case 0）：继续播放（有才加）→ 媒体库 → 分类 → 每库一行。
  void RebuildRows()
  {
    m_loading = false;
    m_rows.clear();    if (!m_continue.empty())
    {
      HomeRow row;
      row.title = "继续播放";
      row.kind = HomeRow::Kind::Continue;
      row.cards = m_continue;
      row.topMargin = 0.0f;
      row.bottomMargin = size::homeRowGap;  // 官方续播行的列表 marginBottom=52
      m_rows.push_back(std::move(row));
    }
    if (!m_libraries.empty())
    {
      HomeRow row;
      row.title = "媒体库";
      row.kind = HomeRow::Kind::Libraries;
      row.cards = m_libraries;
      row.topMargin = 0.0f;                 // 官方媒体库行没有 marginTop
      m_rows.push_back(std::move(row));
    }
    {
      HomeRow row;
      row.title = "分类";
      row.kind = HomeRow::Kind::Classify;
      row.topMargin = size::homeRowGap;
      row.classify = ClassifyCards();
      m_rows.push_back(std::move(row));
    }
    for (auto const& lib : m_libraries)
    {
      HomeRow row;
      row.title = lib.title;
      row.kind = HomeRow::Kind::Library;
      row.libraryGuid = lib.guid;
      row.topMargin = size::homeRowGap;
      auto it = m_itemsByLib.find(lib.guid);
      if (it != m_itemsByLib.end()) row.cards = it->second;
      m_rows.push_back(std::move(row));
    }
    // 一行摘要（连库行卡片数）：真机上「库行是空的」这类问题只能靠日志分辨是接口没回还是行没建。
    std::string summary;
    for (auto const& row : m_rows)
    {
      if (!summary.empty()) summary += ' ';
      summary += (row.kind == HomeRow::Kind::Classify ? "k" : "c") +
                 std::to_string(CardCount(row));
    }
    FnTv::Log("UI 首页：行 %zu（%s）", m_rows.size(), summary.c_str());
  }

  // 分类卡（官方 `HomeViewModel.l` + 运行期插入的收藏卡）：收藏固定第一张，其余按官方顺序。
  std::vector<ClassifyCard> ClassifyCards() const
  {
    auto count = [this](char const* key) {
      auto it = m_sums.find(key);
      return it == m_sums.end() ? 0 : it->second;
    };
    return {
        {"Favorite", L"收藏", kAssetClassifyFavorite, count("favorite")},
        {"", L"全部", kAssetClassifyAll, count("total")},
        {"Movie", L"电影", kAssetClassifyMovie, count("movie")},
        {"TV", L"电视节目", kAssetClassifyTv, count("tv")},
        {"LiveChannel", L"直播", kAssetClassifyLive, count("live")},
        {"Video", L"其他", kAssetClassifyOther, count("video")},
    };
  }

  void Reload()
  {
    m_rows.clear();
    m_continue.clear();
    m_favoriteOverlay.clear();
    m_libraries.clear();
    m_itemsByLib.clear();
    m_pendingRows.clear();
    m_batchRows.clear();
    m_rowRoundActive = false;
    m_rowBatchLeft = 0;
    m_sums.clear();
    m_error.clear();
    // 刷新是「这张海报已经放弃重试」的唯一人工出口：给达上限的 URL 重开一次机会。
    // 在飞的请求不动（它们回来时会自己从在飞集合里摘掉）。
    m_posterFailed.clear();
    m_vscroll = ScrollAnim{};
    ++m_epoch;
    // 刷新后焦点回到顶栏「搜索」（不再落到不可见的占位项）。
    Host().Focus().SetFocusById("home-search");
    Load(Host().Context());
  }

  void UpdateClock()
  {
    std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    wchar_t buffer[16] = {};
    swprintf_s(buffer, L"%02d:%02d", local.tm_hour, local.tm_min);
    m_clock = buffer;
  }

  void ShowToast(std::wstring text)
  {
    m_toast = std::move(text);
    m_toastSeconds = 0.0;
  }

  void Activate(int rowIndex, int cardIndex)
  {
    if (rowIndex < 0 || rowIndex >= static_cast<int>(m_rows.size())) return;
    HomeRow& row = m_rows[static_cast<size_t>(rowIndex)];
    if (row.kind == HomeRow::Kind::Classify)
    {
      if (cardIndex < 0 || cardIndex >= static_cast<int>(row.classify.size())) return;
      const ClassifyCard& card = row.classify[static_cast<size_t>(cardIndex)];
      ScreenParams params;
      if (card.type == "Favorite")
      {
        params.title = "收藏";
        params.extra.push_back({"favorite", "1"});
        params.extra.push_back({"favoriteType", ""});
      }
      else
      {
        // 官方走 `CategoryListActivity(type)`：整类列表，不限定媒体库。这里用媒体库页的
        // 「按类型」模式（`tags.type`），查询形状一致。
        params.title = Narrow(card.title);
        params.extra.push_back({"classify", "1"});
        params.extra.push_back({"classifyType", card.type});
      }
      Host().Nav().Push("library", std::move(params));
      return;
    }
    if (cardIndex < 0 || cardIndex >= static_cast<int>(row.cards.size())) return;
    MediaCard const& card = row.cards[static_cast<size_t>(cardIndex)];
    if (row.kind == HomeRow::Kind::Libraries)
    {
      ScreenParams params;
      params.guid = card.guid;
      params.title = card.title;
      params.library = card.title;
      params.extra.push_back({"libraryKind", LibraryKindName(card.libraryKind)});
      if (card.tiled) params.extra.push_back({"libraryTiled", "1"});
      Host().Nav().Push("library", std::move(params));
      return;
    }
    if (card.isFolder)
    {
      ScreenParams params;
      params.guid = card.guid;
      params.title = card.title;
      params.library = row.title;
      params.extra.push_back({"folder", "1"});
      params.extra.push_back({"parentTitle", row.title});
      Host().Nav().Push("library", std::move(params));
      return;
    }
    if (card.guid.empty()) return;
    // 续播卡按 A 直接起播（官方实测：按下去就进播放页并「已自动跳转至上次观看位置」，
    // 不经过详情页）；库里/推荐里的普通卡才进详情。
    ScreenParams params;
    params.guid = card.guid;
    params.title = card.title;
    if (row.kind == HomeRow::Kind::Continue)
      Host().Nav().Push("player", std::move(params));
    else
      OpenMediaCard(Host(), card);
  }

  // ---------------- issue #85：续播卡长按菜单（官方 `PlayListMenuDialog`）----------------

  // Focus id `home-c-<guid>` → `m_continue` 下标（-1 = 不是续播卡）。
  // 只在「继续播放」行存在时成立：行是 `m_rows[0]`（`RebuildRows` 的顺序）。
  int ContinueCardIndexFromFocusId(std::string const& focusId) const
  {
    static constexpr std::string_view kPrefix = "home-c-";
    if (focusId.rfind(kPrefix, 0) != 0) return -1;
    if (m_rows.empty() || m_rows[0].kind != HomeRow::Kind::Continue) return -1;
    const std::string guid = focusId.substr(kPrefix.size());
    for (size_t i = 0; i < m_continue.size(); ++i)
      if (m_continue[i].guid == guid) return static_cast<int>(i);
    return -1;
  }

  // 打开菜单：锁定卡片、推模态作用域、焦点落第一项（官方 PlayListMenuDialog 的第一个
  // 可聚焦项 tv_play_move =「从“继续观看”中移除」）。
  void OpenMenu(int index)
  {
    if (index < 0 || index >= static_cast<int>(m_continue.size()) || m_menuOpen) return;
    m_menuOpen = true;
    m_menuCard = m_continue[static_cast<size_t>(index)];
    m_menuTitle = Wide(m_menuCard.title);
    m_menuRows.clear();
    BuildMenuRows();
    // 打开者（卡片）的焦点 id 记在模态作用域里：PopModal 时恢复，卡片被移除时另说。
    Host().Focus().PushModal(kMenuModalId);
    const std::string cardFocusId = "home-c-" + m_menuCard.guid;
    Host().Focus().SetFocusById(m_menuRows.empty() ? cardFocusId : m_menuRows.front().id);
  }

  void CloseMenu()
  {
    if (!m_menuOpen) return;
    m_menuOpen = false;
    m_menuRows.clear();
    m_menuRect = Rect{};
    m_menuTitleRect = Rect{};
    Host().Focus().PopModal();
  }

  // 菜单文案与可见项（官方 `PlayListMenuDialog.j()`）：
  //   标题：Episode 用 `tv_title`（续播卡标题本来就是它），其余用 `title`；
  //   「标记成未观看 / 标记为已观看」按当前 watched 切换（官方 mark_unwatched / menu_mark_watched）；
  //   「取消收藏 / 收藏」按 isFavorite 切换（cancel_collection / menu_collect）；
  //   LiveChannel 只保留「从“继续观看”中移除 / 收藏|取消收藏 / 取消」（详情/从头/已看隐藏）。
  // 状态读取：watched 走会话覆盖层（详情页/播放页刚改过的值及时反映），favorite 用卡片字段。
  void BuildMenuRows()
  {
    const bool live = m_menuCard.type == "LiveChannel";
    const bool watched = Host().Context().watched.Resolve(m_menuCard.guid, m_menuCard.watched);
    const bool favorite = ResolveFavorite(m_menuCard.guid, m_menuCard.favorite);
    for (auto const& spec : kMenuButtons)
    {
      if (live && (spec.action == MenuAction::Detail || spec.action == MenuAction::PlayFromStart ||
                   spec.action == MenuAction::Watch))
        continue;
      MenuRow row;
      row.action = spec.action;
      row.id = spec.id;
      switch (spec.action)
      {
      case MenuAction::Remove: row.label = L"从“继续观看”中移除"; break;
      case MenuAction::Detail: row.label = L"查看影片详情"; break;
      case MenuAction::PlayFromStart: row.label = L"从头开始播放"; break;
      case MenuAction::Watch: row.label = watched ? L"标记成未观看" : L"标记为已观看"; break;
      case MenuAction::Favorite: row.label = favorite ? L"取消收藏" : L"收藏"; break;
      case MenuAction::Cancel: row.label = L"取消"; break;
      }
      m_menuRows.push_back(std::move(row));
    }
  }

  // 收藏状态：本屏没有独立的收藏覆盖层（官方靠 EventBus `movie_favorite` 刷新首页卡），
  // 所以菜单打开期间改过的值先记在 `m_favoriteOverlay`（`guid → favorite`），下次打开同一张卡
  // 或重拉继续播放时生效；重拉继续播放后清空（服务端回包是权威值）。
  bool ResolveFavorite(std::string const& guid, bool fallback) const
  {
    auto it = m_favoriteOverlay.find(guid);
    return it == m_favoriteOverlay.end() ? fallback : it->second;
  }

  // 弹窗卡片几何（官方 dialog_play_list_menu.xml，1080p 下 1dp = 1px）：
  //   宽 504，水平居中；Dialog 窗口高 f() = 663（非直播）/ 417（直播），gravity=Center。
  //   左右 padding 32 → 按钮宽 440；标题 marginTop 48、32sp 粗体单行盒 42；标题→按钮 43；
  //   每个按钮按下边距串下去：66/16、66/16、68/16、68/16、68/32、取消 66/32 ——
  //   全项合计 48+42+43+82+82+84+84+100+98 = 663，正好是官方窗口高；直播隐藏详情/从头/
  //   已看三项后内容高 413，窗口高 417（官方 f() 的 LiveChannel 分支）。
  void LayoutMenu()
  {
    const bool live = m_menuCard.type == "LiveChannel";
    const float cardH = live ? 417.0f : 663.0f;
    const float cardX = (kDesignWidth - kMenuWidth) * 0.5f;
    const float cardY = (kDesignHeight - cardH) * 0.5f;
    m_menuRect = Rect{cardX, cardY, kMenuWidth, cardH};
    m_menuTitleRect = Rect{cardX + kMenuPadX, cardY + kMenuTitleTop, kMenuWidth - 2.0f * kMenuPadX,
                           kMenuTitleH};
    float y = cardY + kMenuTitleTop + kMenuTitleH + kMenuTitleToButtons;
    const float btnX = cardX + kMenuPadX;
    const float btnW = kMenuWidth - 2.0f * kMenuPadX;
    for (auto& row : m_menuRows)
    {
      float h = 66.0f;
      float mb = 16.0f;
      for (auto const& spec : kMenuButtons)
      {
        if (spec.action != row.action) continue;
        h = spec.height;
        mb = spec.marginBottom;
        break;
      }
      row.rect = Rect{btnX, y, btnW, h};
      y += h + mb;
    }
    // 注册模态焦点项：激活回调只拷贝动作（回调里关菜单会清空 m_menuRows）。
    for (auto const& row : m_menuRows)
    {
      const MenuAction action = row.action;
      Host().Focus().AddModal(row.id, row.rect, true, [this, action]() { OnMenuAction(action); },
                              {}, -1.0f, {}, false, style::focusZoomXXSmall, ZoomTiming::ListCard);
    }
  }

  // 菜单绘制：全屏 50% 黑遮罩（Dialog 默认 dimAmount 0.5）→ 504 宽的圆角 48 卡片
  // （bg_pop + 1dp border_border_1）→ 32sp 粗体标题 → 纵向按钮（常态 btn_default #B2525459 /
  // 聚焦白底，圆角 16，28sp 粗体，常态字 text_title / 聚焦字 text_prose_fix，聚焦放大 1.04）。
  void DrawMenu(IDrawContext& dc)
  {
    dc.FillRect(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight}, color::scrim);
    if (m_menuRect.IsEmpty()) return;
    dc.FillRoundedRect(m_menuRect, kMenuRadius, style::popBg);
    dc.StrokeRoundedRect(m_menuRect, kMenuRadius, 1.0f, style::borderBorder1);
    TextStyle title = Text(kMenuTitleText, style::textTitle, style::weightBold, HAlign::Center,
                           VAlign::Middle);
    dc.DrawText(m_menuTitle, m_menuTitleRect, title);
    for (auto const& row : m_menuRows)
    {
      const bool focused = Host().Focus().IsFocused(row.id);
      FocusZoomScope zoom(dc, Host().Focus(), row.id, row.rect);
      dc.FillRoundedRect(row.rect, kMenuButtonRadius,
                         focused ? style::bgTabFocus : style::btnDefault);
      TextStyle text = Text(kMenuButtonText, focused ? style::textProseFix : style::textTitle,
                            style::weightBold, HAlign::Center, VAlign::Middle);
      dc.DrawText(row.label, row.rect, text);
    }
  }

  void OnMenuAction(MenuAction action)
  {
    // 关闭菜单后执行动作：焦点由 PopModal 恢复回卡片（卡片被移除时由调用方重指）。
    const MediaCard card = m_menuCard;
    CloseMenu();
    switch (action)
    {
    case MenuAction::Remove: RemoveContinueCard(card); break;
    case MenuAction::Detail: OpenContinueDetail(card); break;
    case MenuAction::PlayFromStart: PlayContinueFromStart(card); break;
    case MenuAction::Watch: ToggleContinueWatched(card); break;
    case MenuAction::Favorite: ToggleContinueFavorite(card); break;
    case MenuAction::Cancel:
    default: break;
    }
  }

  // 从“继续观看”中移除：`DELETE play/record` 成功后把卡片从 m_continue 摘掉并重建行
  // （官方 `C0910cb` 的 case 6：本地 remove → 空列表时把行清空）。失败不摘（保持原样）。
  void RemoveContinueCard(MediaCard const& card)
  {
    if (card.guid.empty()) return;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = card.guid;
    int removedIndex = -1;
    for (size_t i = 0; i < m_continue.size(); ++i)
      if (m_continue[i].guid == guid) { removedIndex = static_cast<int>(i); break; }
    Host().Context().vod.RemovePlayRecordAsync(
        guid, [this, queue, token, epoch, guid, removedIndex](ApiResult result) {
          queue->Post(0, [this, token, epoch, guid, removedIndex, result]() {
            if (!token->alive || epoch != m_epoch) return;
            if (!result.transportOk || result.code != 0)
            {
              // 官方 `C0637Yf(15)`：移除失败的 onFail 是空的（静默），卡片保持原样。
              FnTv::Log("UI 首页：移除续播记录失败（guid=%s transport=%d code=%d）", guid.c_str(),
                        result.transportOk ? 1 : 0, result.code);
              return;
            }
            const size_t before = m_continue.size();
            m_continue.erase(
                std::remove_if(m_continue.begin(), m_continue.end(),
                               [&guid](MediaCard const& c) { return c.guid == guid; }),
                m_continue.end());
            if (m_continue.size() == before) return;
            m_favoriteOverlay.erase(guid);
            FnTv::Log("UI 首页：已从继续播放移除 %s（剩 %zu）", guid.c_str(), m_continue.size());
            RebuildRows();
            // 焦点回同位置（被删卡的下一张 / 删的是最后一张则回上一张；空了回顶栏搜索）。
            if (!m_continue.empty())
            {
              const size_t next =
                  std::min(static_cast<size_t>(std::max(removedIndex, 0)), m_continue.size() - 1);
              Host().Focus().SetFocusById("home-c-" + m_continue[next].guid);
            }
            else
            {
              Host().Focus().SetFocusById("home-search");
            }
          });
        });
  }

  // 查看影片详情（官方 `PlayListMenuDialog` case 0 的 `Yh0.y`）：
  //   Episode → 季详情（`parent_guid` + type Season）；
  //   Video 且 `parent_guid` 非空 → 目录页（官方传的标题是 null）；
  //   Video 无父 / Movie / TV / Season → 对应详情页（`OpenMediaCard` 的既有路由）。
  void OpenContinueDetail(MediaCard const& card)
  {
    if (card.guid.empty()) return;
    if (card.type == "Episode" && !card.parentGuid.empty())
    {
      ScreenParams params;
      params.guid = card.parentGuid;
      params.title = card.title;
      params.type = "Season";
      Host().Nav().Push("detail-season", std::move(params));
      return;
    }
    if (card.type == "Video" && !card.parentGuid.empty())
    {
      ScreenParams params;
      params.guid = card.parentGuid;
      params.extra.push_back({"folder", "1"});
      Host().Nav().Push("library", std::move(params));
      return;
    }
    MediaCard target = card;
    target.isFolder = false;
    OpenMediaCard(Host(), target);
  }

  // 从头播放（官方 case 3）：先 `POST play/record {item_guid, ts:0, media_guid}` 把服务端
  // 续播点清成 0，成功后起播（`Yh0.x` → 播放页；`play/info` 回来 `watched_ts=0` 就不会
  // 自动跳转、也不弹续播提示条）。请求失败按官方 `C0637Yf(14)` 静默处理，不起播。
  void PlayContinueFromStart(MediaCard const& card)
  {
    if (card.guid.empty()) return;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = card.guid;
    PlayRecordReport report;
    report.itemGuid = guid;
    report.ts = 0;
    report.mediaGuid = card.mediaGuid;
    // 服务端记录接口对 ts=0 的语义就是「从 0 开始」；`VodApiImpl::ReportPlayRecordAsync`
    // 无条件写 ts（`writer.Key("ts").Int(report.ts)`），所以这里可以复用同一条上报链路。
    Host().Context().vod.ReportPlayRecordAsync(report, [this, queue, token, epoch, guid, card](
                                                           ApiResult result) {
      queue->Post(0, [this, token, epoch, guid, card, result]() {
        if (!token->alive || epoch != m_epoch) return;
        if (!result.transportOk || result.code != 0)
        {
          // 官方 `C0637Yf(14)`：失败静默，不提示也不起播。
          FnTv::Log("UI 首页：从头播放清续播点失败（guid=%s transport=%d code=%d）", guid.c_str(),
                    result.transportOk ? 1 : 0, result.code);
          return;
        }
        PlayContinueCard(card);
      });
    });
  }

  // 起播续播卡（短按与「从头播放」共用）：入口参数与 `Activate` 的续播分支持平。
  void PlayContinueCard(MediaCard const& card)
  {
    if (card.guid.empty()) return;
    ScreenParams params;
    params.guid = card.guid;
    params.title = card.title;
    Host().Nav().Push("player", std::move(params));
  }

  // 标记已看/未看（官方 case 2→vS pswitch_2：`Luo.Y(guid, !watched)` → POST/DELETE item/watched）。
  // 成功后写会话覆盖层（已看则同步把进度写成 0 墓碑）并弹官方成功 Toast；失败静默。
  void ToggleContinueWatched(MediaCard const& card)
  {
    if (card.guid.empty()) return;
    const bool want = !Host().Context().watched.Resolve(card.guid, card.watched);
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ScreenHost* host = &Host();
    const std::string guid = card.guid;
    const int progressBefore = Host().Context().watched.Progress(guid);
    Host().Context().vod.SetWatchedAsync(
        guid, want, [this, queue, token, epoch, host, guid, want, progressBefore](
                        ApiResult result) {
          queue->Post(0, [this, token, epoch, host, guid, want, progressBefore, result]() {
            if (!result.transportOk || result.code != 0 || !result.dataTrue)
            {
              FnTv::Log("UI 首页：已看写入未确认（guid=%s transport=%d code=%d data=%d）",
                        guid.c_str(), result.transportOk ? 1 : 0, result.code,
                        result.dataTrue ? 1 : 0);
              return;
            }
            if (token->alive && epoch == m_epoch)
            {
              for (auto& c : m_continue)
                if (c.guid == guid) c.watched = want;
            }
            // 会话覆盖层与提示归窗口，不随本屏存活（退出后回首页仍要对）。
            IWatchedState& watched = host->Context().watched;
            watched.Set(guid, want);
            if (want && watched.Progress(guid) == progressBefore) watched.SetProgress(guid, 0);
            host->ShowToast(want ? detail::kToastMarkWatched : detail::kToastMarkUnwatched);
          });
        });
  }

  // 收藏/取消收藏（官方 case 1→vS pswitch_3：`Luo.W(guid, !favorite)` → PUT/DELETE item/favorite）。
  // 成功后记会话内覆盖并弹官方成功 Toast（collection_success / cancel_collection_success），
  // 失败弹 collection_fail；菜单里没有卡片心形，覆盖只影响下次打开菜单的文案。
  // 与详情页口径一致（官方同时看 data==true）：`SetFavoriteAsync` 在服务层把 data 映射成
  // `dataTrue`，所以成功判据是 `transportOk && code==0`（失败分支已含 dataTrue==false 之外的 code）。
  void ToggleContinueFavorite(MediaCard const& card)
  {
    if (card.guid.empty()) return;
    const bool want = !ResolveFavorite(card.guid, card.favorite);
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ScreenHost* host = &Host();
    const std::string guid = card.guid;
    Host().Context().vod.SetFavoriteAsync(
        guid, want, [this, queue, token, epoch, host, guid, want](ApiResult result) {
          queue->Post(0, [this, token, epoch, host, guid, want, result]() {
            if (!result.transportOk || result.code != 0 || !result.dataTrue)
            {
              host->ShowToast(detail::kToastCollectFail);
              return;
            }
            if (token->alive && epoch == m_epoch)
            {
              m_favoriteOverlay[guid] = want;
              for (auto& c : m_continue)
                if (c.guid == guid) c.favorite = want;
            }
            host->ShowToast(want ? detail::kToastCollectOk : detail::kToastUncollectOk);
          });
        });
  }

  // 一个 URL 失败后不能永久钉死。旧实现用只增不减的 `m_requested` 做去重，回调里
  // `if (!bitmap) return;` 直接把 URL 留在集合里 —— 任何一次失败（网络抖动、token 过期、
  // 解码失败、纹理上传失败）都会让这张海报在本屏生命周期内永远空着，重试入口不存在。
  //
  // 现在拆成「在飞」+「失败次数」：回调一回来（不论成败）先从在飞里摘掉；失败累计次数，
  // 冷却后允许再试，到上限才彻底放弃。冷却不能省：否则一个坏 URL 每帧重发，
  // 3 个海报 worker 会被它占满，同屏其它海报全被拖住。
  void EnsurePoster(std::string const& url, int width, int height)
  {
    if (url.empty() || m_posters.count(url) != 0 || m_posterInFlight.count(url) != 0) return;
    auto failed = m_posterFailed.find(url);
    if (failed != m_posterFailed.end())
    {
      if (failed->second.attempts >= kPosterMaxAttempts) return;
      if (m_uiClock - failed->second.atClock < kPosterRetryCooldownSec) return;
    }
    m_posterInFlight.insert(url);
    auto token = m_token;
    // epoch 必须一起捕获：海报回调此前只查 `token->alive`，而 OnResume 换 token 后旧
    // token 若还活着（Push 子屏不调 OnLeave 的时期），迟到的回调会写进已换代的屏状态。
    // 与同屏其它回调统一成「存活 + 序号」双判据。
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    Host().Context().services.Posters().Request(
        url, width, height, [this, queue, token, epoch, url](std::shared_ptr<IBitmap> bitmap) {
          queue->Post(0, [this, token, epoch, url, bitmap = std::move(bitmap)]() {
            // 屏已离开或已换代：这一批请求作废（OnLeave/OnResume 会清掉在飞集合）。
            if (!token->alive || epoch != m_epoch) return;
            m_posterInFlight.erase(url);
            if (!bitmap)
            {
              PosterFailure& record = m_posterFailed[url];
              ++record.attempts;
              record.atClock = m_uiClock;
              return;
            }
            m_posterFailed.erase(url);
            m_posters[url] = std::move(bitmap);
          });
        });
  }

  void DrawTopBar(IDrawContext& dc)
  {
    // 官方 `activity_main.xml` 的 `MenuInfoView`：高 = 85 内容 + paddingTop 60 + paddingBottom 26 = 171。
    // 内部从左到右：85 高的 logo → 弹性空 → 四颗 60×60 按钮 → 局域网连接 30sp →
    // 1×26 分隔线 → 时钟 32sp（右边距 80）。聚焦时按钮向右展开成「图标 + 文字」白底胶囊。
    dc.FillRect(Rect{0.0f, 0.0f, kDesignWidth, 171.0f}, style::bgContent1);
    auto logo = Asset(Host().Context(), kAssetSmallLogo);
    if (!DrawAssetFit(dc, logo, Rect{80.0f, 60.0f, 480.0f, 85.0f}))
    {
      TextStyle text =
          Text(40.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Middle);
      dc.DrawText(L"NAS 影院", Rect{80.0f, 60.0f, 480.0f, 85.0f}, text);
    }

    for (auto const& button : m_top)
    {
      const bool focused = Host().Focus().IsFocused(button.id);
      // 官方 `bg_focus_button` selector：聚焦 fill_fill_5(纯白)，未聚焦 fill_fill_2(深盘)，
      // radius 1000dp = 全胶囊。焦点态就是这块填充，不再叠焦点框。
      dc.FillRoundedRect(button.rect, button.rect.h * 0.5f,
                         focused ? style::bgTabFocus : style::fillFill2);
      IconStyle icon;
      icon.size = kTopIcon;
      icon.color = focused ? style::textTitleFix : style::textDesc;
      // 框只决定横向定位（左内距 14），高度取胶囊满高：DrawIcon 走
      // DrawTextLayout(D2D1_DRAW_TEXT_OPTIONS_CLIP)，框高小于图标字体行高（≈1.19×size）时
      // 会裁掉字形顶部——32×32 的框会让四个图标全部削顶。
      dc.DrawIcon(button.icon, Rect{button.rect.x + kTopPad, button.rect.y, kTopIcon, button.rect.h},
                  icon);
      if (button.labelW > 0.0f && button.textAlpha > 0.01f)
      {
        // 颜色随焦点瞬时切换（官方 setTextColor），只有 alpha 渐变；
        // 失焦那一瞬是「深盘上的浅灰字」淡出，与官方一致。
        const Color tint = focused ? style::textTitleFix : style::textDesc;
        TextStyle text = Text(kTopText, tint.WithAlpha(tint.a * button.textAlpha),
                              style::weightRegular, HAlign::Left, VAlign::Middle);
        dc.DrawText(button.shown,
                    Rect{button.rect.x + kTopPad + kTopIcon + kTopTextGap, button.rect.y,
                         button.labelW, button.rect.h},
                    text);
      }
    }

    TextStyle connect = Text(size::font30, color::textProse, 400.0f, HAlign::Right, VAlign::Middle);
    dc.DrawText(L"局域网连接", Rect{kTopConnectRight - 220.0f, 60.0f, 220.0f, 85.0f}, connect);
    dc.FillRect(Rect{1740.0f, 88.0f, 1.0f, 26.0f}, color::divider);
    TextStyle clock = Text(32.0f, color::textProse, 400.0f, HAlign::Right, VAlign::Middle);
    dc.DrawText(m_clock, Rect{1740.0f, 60.0f, 100.0f, 85.0f}, clock);
  }

  // ---------------- 卡片 ----------------

  void DrawSlot(IDrawContext& dc, CardSlot const& slot)
  {
    const HomeRow& row = m_rows[static_cast<size_t>(slot.rowIndex)];
    switch (row.kind)
    {
    case HomeRow::Kind::Continue:
      DrawContinueCard(dc, slot, row.cards[static_cast<size_t>(slot.cardIndex)]);
      break;
    case HomeRow::Kind::Libraries:
      DrawLibraryTile(dc, slot, row.cards[static_cast<size_t>(slot.cardIndex)]);
      break;
    case HomeRow::Kind::Classify:
      DrawClassifyTile(dc, slot, row.classify[static_cast<size_t>(slot.cardIndex)]);
      break;
    default:
      DrawMovieCard(dc, slot, row.cards[static_cast<size_t>(slot.cardIndex)]);
      break;
    }
  }

  // 官方 `item_movies`：海报 260×390 + 12 + 标题 28sp + 副标题 24sp；海报内底部 96 高渐变、
  // 44 高清晰度行（左端 36dp 眼睛）、左上 40 高评分角标（22sp #FFC700、padding 8、margin 14）。
  void DrawMovieCard(IDrawContext& dc, CardSlot const& slot, MediaCard const& card)
  {
    FocusZoomScope zoom(dc, Host().Focus(), slot.id, slot.rect);
    const bool focused = Host().Focus().IsFocused(slot.id);
    const Rect poster{slot.rect.x, slot.rect.y, slot.rect.w, style::cardHeight};
    EnsurePoster(card.posterUrl, 400, 600);

    if (card.isFolder)
    {
      DrawFolderCollage(dc, card, poster);
    }
    else
    {
      auto it = m_posters.find(card.posterUrl);
      DrawCover(dc, it == m_posters.end() ? nullptr : it->second, poster, style::radiusCard,
                style::bgPlaceholder);
    }

    // 底部渐变（官方 `bg_shadow`）：与列表页共用一份实现
    if (!card.isFolder) DrawCardShadow(dc, poster, style::radiusCard, size::shadowH);

    // 描边：聚焦 4dp 白、否则 1dp border_border_0（官方 `bg_item_movies` + NiceImageView 边框）
    dc.StrokeRoundedRect(poster, style::radiusCard, focused ? 4.0f : 1.0f,
                         focused ? style::borderBorder4 : style::borderBorder0);

    // 评分角标（官方 tv_score：22sp、40 高、margin 14、padding 8/8、底 #b2000000 r8）
    if (m_badges.score) DrawScoreBadge(dc, poster, card.rating);

    if (m_badges.resolution)
      DrawResolutionBadges(dc, Host().Context(), card, poster, size::resRowH);

    // 眼睛角标：官方放在清晰度行左端（36dp、text_desc、marginStart 16）。
    // 已观看状态优先读本次会话的覆盖层，详情页刚点过的值返回首页立即生效。
    if (m_badges.watched && card.type != "LiveChannel" &&
        Host().Context().watched.Resolve(card.guid, card.watched))
      DrawWatchedBadge(dc, poster, true, size::resRowH);

    DrawCardText(dc, slot.rect, poster.Bottom(), card);
  }

  // 目录条目（官方 item_directory）：8dp 内衬的四图拼贴 + 左上 folder 角标。
  void DrawFolderCollage(IDrawContext& dc, MediaCard const& card, Rect const& poster)
  {
    dc.PushClipRounded(poster, style::radiusCard);
    dc.FillRect(poster, style::bgPlaceholder);
    const Rect inner{poster.x + 8.0f, poster.y + 8.0f, poster.w - 16.0f, poster.h - 16.0f};
    if (card.posterList.size() >= 2)
    {
      const float halfW = (inner.w - 8.0f) * 0.5f;
      const float halfH = (inner.h - 8.0f) * 0.5f;
      for (size_t i = 0; i < 4 && i < card.posterList.size(); ++i)
      {
        EnsurePoster(card.posterList[i], 200, 200);
        auto it = m_posters.find(card.posterList[i]);
        const float x = inner.x + (i % 2 == 0 ? 0.0f : halfW + 8.0f);
        const float y = inner.y + (i < 2 ? 0.0f : halfH + 8.0f);
        DrawCover(dc, it == m_posters.end() ? nullptr : it->second, Rect{x, y, halfW, halfH}, 8.0f,
                  style::bgContent2);
      }
    }
    else
    {
      IconStyle first;
      first.size = std::min(inner.w, inner.h) * 0.34f;
      first.color = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x66);
      dc.DrawIcon(kIconFolder, inner, first);
    }
    dc.PopClip();

    const Rect tag{poster.x + 14.0f, poster.y + 14.0f, 52.0f, 52.0f};
    dc.FillRoundedRect(tag, size::radiusChip, color::scrim);
    IconStyle folder;
    folder.size = 24.0f;
    folder.color = color::textProse;
    dc.DrawIcon(kIconFolder, tag, folder);
  }

  // 卡片下方两行文字：标题 28sp `text_prose`、副标题 24sp `text_desc`，都居中（官方 item_movies）。
  void DrawCardText(IDrawContext& dc, Rect const& slotRect, float posterBottom, MediaCard const& card,
                    bool continueCard = false)
  {
    TextStyle title = Text(28.0f, color::textProse, 400.0f, HAlign::Center, VAlign::Top,
                           Overflow::Ellipsis);
    dc.DrawText(Wide(card.title),
                Rect{slotRect.x, posterBottom + size::cardTitleTop, slotRect.w, size::cardTitleH},
                title);
    const std::wstring sub = continueCard ? ContinueSubtitle(card) : CardSubtitle(card);
    if (!sub.empty())
    {
      TextStyle subStyle =
          Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top, Overflow::Ellipsis);
      dc.DrawText(sub,
                  Rect{slotRect.x, posterBottom + size::cardTitleTop + size::cardTitleH, slotRect.w,
                       size::cardSubH},
                  subStyle);
    }
  }

  // 续播卡副标题（官方 `GA.onBindViewHolder`）：Movie →「电影」、Episode →「第 N 季 · 第 N 集」、
  // Season →「共 N 集」、LiveChannel →「直播」。Movie 不带年份（列表卡才带）。
  std::wstring ContinueSubtitle(MediaCard const& card) const
  {
    if (card.type == "Movie") return L"电影";
    if (card.type == "LiveChannel") return L"直播";
    if (card.type == "Season")
      return card.numberOfEpisodes > 0 ? (L"共 " + std::to_wstring(card.numberOfEpisodes) + L" 集")
                                       : std::wstring();
    if (card.type == "Episode")
    {
      std::wstring out;
      if (card.seasonNumber > 0) out = L"第 " + std::to_wstring(card.seasonNumber) + L" 季";
      if (card.episodeNumber > 0)
      {
        if (!out.empty()) out += L" · ";
        out += L"第 " + std::to_wstring(card.episodeNumber) + L" 集";
      }
      return out;
    }
    return {};
  }

  // 副标题（官方 `C2638wb0.h`）：Movie → 年份/「电影」，TV → 「共 N 集|季」+ 年份，
  // Season → 「共 N 集」，Episode → 「第 N 季 · 第 N 集」，Directory/Video → 空。
  std::wstring CardSubtitle(MediaCard const& card) const
  {
    std::wstring out;
    auto append = [&out](std::wstring const& part) {
      if (part.empty()) return;
      if (!out.empty()) out += L" · ";
      out += part;
    };
    if (card.type == "Movie")
    {
      append(card.year > 0 ? std::to_wstring(card.year) : std::wstring(L"电影"));
    }
    else if (card.type == "TV")
    {
      if (card.numberOfEpisodes > 0)
        append(L"共 " + std::to_wstring(card.numberOfEpisodes) + L" 集");
      else if (card.seasonNumber > 1)
        append(L"共 " + std::to_wstring(card.seasonNumber) + L" 季");
      if (card.year > 0) append(std::to_wstring(card.year));
    }
    else if (card.type == "Season")
    {
      if (card.numberOfEpisodes > 0) append(L"共 " + std::to_wstring(card.numberOfEpisodes) + L" 集");
      if (card.year > 0) append(std::to_wstring(card.year));
    }
    else if (card.type == "Episode")
    {
      if (card.seasonNumber > 0) append(L"第 " + std::to_wstring(card.seasonNumber) + L" 季");
      if (card.episodeNumber > 0) append(L"第 " + std::to_wstring(card.episodeNumber) + L" 集");
    }
    else if (card.type == "LiveChannel")
    {
      append(L"直播");
    }
    return out;
  }

  // 官方 `item_movies_play`：398×224 海报 + 12 + 标题 28sp + 副标题 24sp；
  // 海报内底部进度条（6 高、margin 16、圆角 10、轨道 #4dffffff、进度 brand_default），
  // 右上「已观看」角标（22sp、padding 8/4、margin 12/8、底 #cc000000 r8）。
  void DrawContinueCard(IDrawContext& dc, CardSlot const& slot, MediaCard const& card)
  {
    FocusZoomScope zoom(dc, Host().Focus(), slot.id, slot.rect);
    const bool focused = Host().Focus().IsFocused(slot.id);
    const Rect poster{slot.rect.x, slot.rect.y, slot.rect.w, size::wideCardH};
    EnsurePoster(card.posterUrl, 400, 300);
    auto it = m_posters.find(card.posterUrl);
    DrawCover(dc, it == m_posters.end() ? nullptr : it->second, poster, style::radiusCard,
              style::bgPlaceholder);
    // 官方未聚焦时 `niceImageView.i(0, ...)` = 不描边（不是 1dp），只有聚焦才加 4dp 白边。
    if (focused) dc.StrokeRoundedRect(poster, style::radiusCard, 4.0f, style::borderBorder4);

    if (card.type != "LiveChannel" && card.progressPercent > 0)
    {
      const Rect track{poster.x + 16.0f, poster.Bottom() - 16.0f - 6.0f, poster.w - 32.0f, 6.0f};
      dc.FillRoundedRect(track, 3.0f, Color::FromBytes(0xFF, 0xFF, 0xFF, 0x4D));
      const float percent = static_cast<float>(card.progressPercent) / 100.0f;
      if (percent > 0.0f)
        dc.FillRoundedRect(Rect{track.x, track.y, track.w * percent, track.h}, 3.0f,
                           style::textBrand);
    }

    if (Host().Context().watched.Resolve(card.guid, card.watched))
    {
      const std::wstring label = L"已观看";
      TextStyle tag = Text(22.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Middle);
      const Rect box{poster.Right() - 12.0f - (16.0f + 66.0f), poster.y + 8.0f, 16.0f + 66.0f, 32.0f};
      dc.FillRoundedRect(box, size::radiusChip, Color::FromBytes(0x00, 0x00, 0x00, 0xCC));
      dc.DrawText(label, box, tag);
    }

    // 续播卡副标题优先显示「第 N 季 · 第 N 集」这类位置信息；Movie 显示「电影」。
    DrawCardText(dc, slot.rect, poster.Bottom(), card, true);
  }

  // 官方 `item_main_list_item_media_library`：410×298、内衬 8、3 张 130 宽海报（缝 2）；
  // 底部 60 是「倒影（同图 scaleY=-1）+ 名称条（`bg_media_text #e6111418`）」，两者同锚父底、
  // 完全重叠，所以海报高 = 内高 − 60，由容器现推（`size::LibraryPosterH`），不写常量。
  // 内层内容按 `cl_media` 的 10dp 圆角裁切（外层背景/描边仍是 16）。
  // 聚焦只加 4dp 白边 + 名称条反白（官方 `UI.b`：底 `text_title` #FFFFFF、字 `text_title_fix` #101114）。
  void DrawLibraryTile(IDrawContext& dc, CardSlot const& slot, MediaCard const& card)
  {
    const bool focused = Host().Focus().IsFocused(slot.id);
    const Rect rect = slot.rect;
    const Rect inner{rect.x + size::libraryPad, rect.y + size::libraryPad,
                     rect.w - 2.0f * size::libraryPad, rect.h - 2.0f * size::libraryPad};
    const float posterH = size::LibraryPosterH(rect.h);
    const float posterW = size::LibraryPosterW(rect.w);
    const Rect bar{inner.x, inner.y + posterH, inner.w, size::libraryNameBarH};

    dc.FillRoundedRect(rect, style::radiusCard, style::bgPlaceholder);
    dc.PushClipRounded(inner, size::libraryInnerRadius);

    if (card.customPoster)
    {
      // 官方自定义封面分支（`UI.java:141-158`）：`poster` 宽 MATCH_PARENT（394），高度仍是
      // 0dp 约束出来的 222；另外两格与倒影全隐藏，所以底部 60 只剩名称条压着卡片底色。
      const Rect area{inner.x, inner.y, inner.w, posterH};
      EnsurePoster(card.posterUrl, 400, 400);
      auto it = m_posters.find(card.posterUrl);
      DrawCover(dc, it == m_posters.end() ? nullptr : it->second, area, 0.0f, style::bgPlaceholder);
    }
    else
    {
      int count = static_cast<int>(card.posterList.size());
      if (count > size::libraryColumns) count = size::libraryColumns;
      // 官方三格是 packed 链：不足 3 张时整条居中，不是左对齐留空。
      const float stripW = count > 0 ? static_cast<float>(count) * posterW +
                                           static_cast<float>(count - 1) * size::libraryPosterGap
                                     : 0.0f;
      const float stripX = inner.x + (inner.w - stripW) * 0.5f;
      for (int i = 0; i < count; ++i)
      {
        const Rect cell{stripX + static_cast<float>(i) * (posterW + size::libraryPosterGap),
                        inner.y, posterW, posterH};
        EnsurePoster(card.posterList[static_cast<size_t>(i)], 260, 400);
        auto it = m_posters.find(card.posterList[static_cast<size_t>(i)]);
        auto const& bitmap = it == m_posters.end() ? nullptr : it->second;
        DrawCover(dc, bitmap, cell, 0.0f, style::bgPlaceholder);
        // 倒影：官方对 130×60 的倒影位再做一次 centerCrop 后镜像（`UI.j` 的 Matrix）。这里只做
        // centerCrop、不镜像——倒影被 90% 不透明的名称条压住，镜像与否实测差 ≤5/255；
        // 为它给 IDrawContext 加竖向翻转不值得（Kodi 也只翻贴图，不给普通控件加任意变换）。
        if (bitmap)
          DrawCover(dc, bitmap, Rect{cell.x, bar.y, cell.w, bar.h}, 0.0f, style::bgPlaceholder);
      }
      if (count == 0)
      {
        // 官方第 1 格填 `big_video_placeholder`（centerCrop）、其余 GONE；只有一格，等同居中。
        const Rect cell{inner.x + (inner.w - posterW) * 0.5f, inner.y, posterW, posterH};
        auto placeholder = Asset(Host().Context(), kAssetBigVideoPlaceholder);
        if (placeholder)
          DrawCover(dc, placeholder, cell, 0.0f, style::bgPlaceholder);
        else
        {
          IconStyle glyph;
          glyph.size = 96.0f;
          glyph.color = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x33);
          dc.DrawIcon(kIconFolder,
                      Rect{cell.x + (cell.w - 96.0f) * 0.5f, cell.y + (cell.h - 96.0f) * 0.5f, 96.0f,
                           96.0f},
                      glyph);
        }
      }
    }

    // 名称条：贴内衬底、全宽、60 高；聚焦时整条反白、字转深色（官方 `UI.b`）。
    dc.FillRect(bar, focused ? style::bgTabFocus : color::nameBar);
    TextStyle name = Text(28.0f, focused ? style::textTitleFix : style::textTitle, 400.0f,
                          HAlign::Center, VAlign::Middle, Overflow::Ellipsis);
    dc.DrawText(Wide(card.title), bar, name);
    dc.PopClip();

    dc.StrokeRoundedRect(rect, style::radiusCard, focused ? 4.0f : 2.0f,
                         focused ? style::borderBorder4 : style::borderBorder0);
  }

  // 官方 `item_main_item_classify`：410×180、圆角 20、背景是分类图；名称 40sp 粗体 +
  // 数量 28sp `text_prose`，两者作为一组在卡内垂直居中；聚焦 4dp 白边（未聚焦不描边）。
  void DrawClassifyTile(IDrawContext& dc, CardSlot const& slot, ClassifyCard const& card)
  {
    FocusZoomScope zoom(dc, Host().Focus(), slot.id, slot.rect);
    const bool focused = Host().Focus().IsFocused(slot.id);
    const Rect rect = slot.rect;
    dc.PushClipRounded(rect, size::classifyRadius);
    dc.FillRect(rect, style::bgPlaceholder);
    auto bitmap = Asset(Host().Context(), card.asset);
    if (bitmap)
      dc.DrawBitmap(bitmap, rect, Rect{}, 1.0f);

    constexpr float kGroupH = 47.0f + 28.0f;
    const float top = rect.y + (rect.h - kGroupH) * 0.5f;
    TextStyle name = Text(40.0f, style::textTitle, style::weightBold, HAlign::Center, VAlign::Middle,
                          Overflow::Ellipsis);
    dc.DrawText(card.title, Rect{rect.x, top, rect.w, 47.0f}, name);
    TextStyle count =
        Text(28.0f, color::textProse, 400.0f, HAlign::Center, VAlign::Middle, Overflow::Ellipsis);
    dc.DrawText(std::to_wstring(card.count), Rect{rect.x, top + 47.0f, rect.w, 28.0f}, count);
    dc.PopClip();

    if (focused)
      dc.StrokeRoundedRect(rect, size::classifyRadius, 4.0f, style::borderBorder4);
  }

  std::vector<HomeRow> m_rows;
  std::vector<CardSlot> m_slots;
  std::vector<MediaCard> m_continue;
  std::vector<MediaCard> m_libraries;
  std::map<std::string, std::vector<MediaCard>> m_itemsByLib;
  std::map<std::string, int> m_sums;
  struct PosterFailure
  {
    int attempts = 0;
    double atClock = 0.0;  // 上次失败时的 m_uiClock（秒），用于退避冷却
  };
  // 单张海报最多试 3 次；两次之间至少隔 2 秒（见 EnsurePoster 的注释）。
  static constexpr int kPosterMaxAttempts = 3;
  static constexpr double kPosterRetryCooldownSec = 2.0;

  std::map<std::string, std::shared_ptr<IBitmap>> m_posters;
  std::set<std::string> m_posterInFlight;
  std::map<std::string, PosterFailure> m_posterFailed;
  // 首页行分库拉取的调度状态（官方 `HomeViewModel.m` / `w`）：见 QueueAllRows / PumpRowRound。
  std::deque<std::string> m_pendingRows;
  std::vector<std::string> m_batchRows;  // 本批已发出、还没回来的库
  bool m_rowRoundActive = false;
  int m_rowBatchLeft = 0;
  bool m_rowBatchHadData = false;
  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  ScrollAnim m_vscroll;
  float m_contentHeight = 900.0f;
  std::wstring m_clock = L"--:--";
  double m_clockTimer = 0.0;
  double m_blink = 0.0;
  double m_prefsTimer = 0.0;
  double m_toastSeconds = 0.0;
  std::wstring m_toast;
  std::string m_error;
  bool m_loading = true;
  CardBadgeStyle m_badges{};
  std::string m_lastFocus;

  // 顶栏四项（官方顺序：搜索/刷新/用户/设置）。label 空 = 只画图标，
  // 用户按钮在取到用户名后才展开（官方 `fbPerson.setText(username)`）。
  TopButton m_top[4] = {
      {"home-search", kIconSearch, L"搜索"},
      {"home-refresh", kIconRefresh, L"刷新"},
      {"home-user", kIconUser, L""},
      {"home-settings", kIconSettings, L"设置"},
  };
  // 顶栏动画时钟：由 dt 累加出的单调时刻（宿主已把单帧 dt 压到 0.25s）。
  // 只用来算「距目标变化多久」，进度本身不累加，掉帧只影响采样、不影响曲线。
  double m_uiClock = 0.0;
  const Rect m_retryRect{(kDesignWidth - 240.0f) * 0.5f, 580.0f, 240.0f, 64.0f};

  // issue #85：续播卡长按菜单状态（LongPressGesture：短按起播 / 长按到点开菜单）。
  LongPressGesture m_press;
  bool m_menuOpen = false;
  MediaCard m_menuCard;
  std::wstring m_menuTitle;
  std::vector<MenuRow> m_menuRows;
  Rect m_menuRect{};
  Rect m_menuTitleRect{};
  // 本屏会话内的收藏覆盖（打开菜单时改过的收藏状态；重拉继续播放后以服务端为准）。
  std::map<std::string, bool> m_favoriteOverlay;
};

UI_REGISTER_SCREEN("home", HomeScreen, false);

} // namespace
} // namespace ui::screens
