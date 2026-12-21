// SPDX-License-Identifier: AGPL-3.0-or-later
// 账号管理（C# AccountPage）：标题 48sp @96,96；切换服务器胶囊；服务器名/IP；账号卡 320×440。
// 多账号语义对齐官方 AccountManagerActivity：
//   · 添加用户 = 带当前服务器打开登录页，登录成功由登录页重建栈进首页；
//   · 切换账号 = 簿记里有 token 直接换会话，没有则打开登录页重新登；
//   · 退出登录 = 登出接口 + 从本地簿记删除该账号，还有其它账号就留在本页。
// 手势对齐官方 W1：当前账号短按弹退出确认；非当前账号短按直接切换（无 token 进登录页）；
// 长按只对非当前账号弹移除确认，当前账号长按无动作。宿主对「KeyDown 未被屏消费」的 A 会在
// 当帧激活焦点，因此短按/长按互斥由 `LongPressGesture` 在 OnInput（KeyDown 先消费）+
// Frame（帧 dt 推进，issue #68 统一组件）里完成。
#include "ui/framework/Focus.h"
#include "ui/framework/FocusZoom.h"
#include "ui/framework/LongPressGesture.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/ScrollAnim.h"
#include "ui/framework/Style.h"
#include "ui/screens/AssetView.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"

#include "Log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ui::screens
{
namespace
{

// 官方 `getRealHost()` 只显示到主机（不带端口，形如 `fnv 192.168.1.10`）；
// 我们的会话 host 是 `ip:port`，这里把纯数字端口剥掉。IPv6 带方括号时不处理（本项目不用）。
std::wstring HostLabel(std::string const& host)
{
  const size_t colon = host.rfind(':');
  if (colon != std::string::npos && colon + 1 < host.size() &&
      host.find_first_not_of("0123456789", colon + 1) == std::string::npos)
    return Wide(host.substr(0, colon));
  return Wide(host);
}

// 焦点 id → 账号名：只认卡片 `account-card-<user>`（卡内动作按钮只是视觉，不参与焦点）。
// 其它焦点（添加用户卡、切换服务器、对话框按钮）返回空串。
std::string AccountFromFocusId(std::string const& focusedId)
{
  static constexpr std::string_view kCardPrefix = "account-card-";
  if (focusedId.rfind(kCardPrefix, 0) == 0) return focusedId.substr(kCardPrefix.size());
  return {};
}

// 对话框布局常量：宽/内边距/按钮尺寸来自官方 `dialog_logout.xml`，纵向节奏为 8 的倍数：
// 标题→提示 24、提示→按钮 32、按钮间 12（比官方 6 宽，1.04 聚焦放大后仍清晰分离）。
// 高度与 y 不写死，由内容实测高度撑开并垂直居中（issue #70）。
constexpr float kDialogW = 534.0f;
constexpr float kDialogPad = 32.0f;
constexpr float kDialogBtnH = 68.0f;
constexpr float kDialogBtnGap = 12.0f;
constexpr float kTitleHintGap = 24.0f;
constexpr float kHintActionGap = 32.0f;
constexpr float kDialogRadius = 24.0f;
constexpr float kDialogBtnRadius = 50.0f;

// 手柄提示条（右下角、单行、随焦点变化）：右缘 1824（与「切换服务器」胶囊右缘一致）、
// 底边 1000（下留 80，同首页 pageMargin）；不注册焦点。徽标 40、徽标↔标签 12、项间距 40、
// 标签 26sp textDesc（对 bgContent1 对比度约 8:1，XAG 101 最小 26px / 102 ≥4.5:1）。
constexpr float kHintBadge = 40.0f;
constexpr float kHintBadgeGap = 12.0f;
constexpr float kHintItemGap = 40.0f;
constexpr float kHintRowH = 48.0f;
constexpr float kHintRight = 1824.0f;
constexpr float kHintBottom = 1000.0f;

// 单行账号轨道（issue #71）：卡尺寸/间距沿用官方账号网格；96 左骨架不变。
// 右裁剪放到物理右缘，给第 6 张卡保留 64px 的弱 peek；聚焦卡停在 1896 内，
// 为 1.10 放大和 4px 白框留净空。左裁剪外扩到 68，容纳聚焦卡向左放大的外溢。
constexpr float kCardW = 320.0f;
constexpr float kCardH = 440.0f;
constexpr float kCardGap = 32.0f;
constexpr float kCardStep = kCardW + kCardGap;
constexpr float kCardY = 355.0f;
constexpr float kRailLeft = 96.0f;
constexpr float kRailClipLeft = 68.0f;
constexpr float kRailClipTop = 315.0f;
constexpr float kRailClipRight = 1920.0f;
constexpr float kRailClipBottom = 835.0f;
constexpr float kRailViewportWidth = kRailClipRight - kRailLeft;
// 总项数达到 6（添加卡 + 5 个账号）时，第 6 张恰在右缘露出 64px；更少时整行放得下，
// 环绕仍在逻辑层成立，但不制造无意义的循环副本和滚动。
constexpr int kRailPeekItemCount = 6;
// 聚焦卡的未缩放右缘收口在 1896：1.10 放大与 4px 白框外溢后仍不越过 1920 物理边。
constexpr float kFocusRight = 1896.0f;
constexpr float kRailFadeWidth = 96.0f;
constexpr float kRailCullMargin = 56.0f;

enum class HintKey
{
  Arrows,
  A,
  B,
  X,
};

struct HintItem
{
  HintKey key;
  wchar_t const* label;
};

enum class HintState
{
  Default,
  Current,
  Other,
  Switch,
};

char const* HintStateName(HintState state)
{
  switch (state)
  {
  case HintState::Default: return "default";
  case HintState::Current: return "current";
  case HintState::Other: return "other";
  case HintState::Switch: return "switch";
  }
  return "default";
}

struct HintList
{
  HintItem const* items = nullptr;
  size_t count = 0;
};

HintList HintItems(HintState state)
{
  static constexpr HintItem kDefault[] = {
      {HintKey::Arrows, L"选择"}, {HintKey::A, L"确认"}, {HintKey::B, L"返回"}};
  static constexpr HintItem kCurrent[] = {
      {HintKey::Arrows, L"选择"}, {HintKey::A, L"退出登录"}, {HintKey::B, L"返回"}};
  // 移除账号有两个入口：长按 A（官方）与 X（自加快捷）——两条都列出来。
  static constexpr HintItem kOther[] = {{HintKey::Arrows, L"选择"},
                                        {HintKey::A, L"切换账号"},
                                        {HintKey::A, L"长按移除账号"},
                                        {HintKey::X, L"移除账号"},
                                        {HintKey::B, L"返回"}};
  static constexpr HintItem kSwitch[] = {{HintKey::A, L"切换服务器"}, {HintKey::B, L"返回"}};
  switch (state)
  {
  case HintState::Current: return {kCurrent, sizeof(kCurrent) / sizeof(kCurrent[0])};
  case HintState::Other: return {kOther, sizeof(kOther) / sizeof(kOther[0])};
  case HintState::Switch: return {kSwitch, sizeof(kSwitch) / sizeof(kSwitch[0])};
  case HintState::Default:
  default: return {kDefault, sizeof(kDefault) / sizeof(kDefault[0])};
  }
}

// 账号列表里是否已有该账号（忽略大小写，与 AccountStore 的去重口径一致）。
bool AccountsContain(std::vector<std::string> const& accounts, std::string const& user)
{
  return std::any_of(accounts.begin(), accounts.end(),
                     [&user](std::string const& entry) { return SameUser(entry, user); });
}

// 取列表里与 user 匹配的条目原名（用于焦点 id：`account-card-<列表里的名字>`）；
// 匹配不到返回空串。忽略大小写的原因见 SameUser。
std::string FindAccountName(std::vector<std::string> const& accounts, std::string const& user)
{
  for (std::string const& entry : accounts)
  {
    if (SameUser(entry, user)) return entry;
  }
  return {};
}

// 循环轨道序号取模：单调序号可以为负（向左环绕时），逻辑下标始终落在 [0,count)。
int ModRailIndex(int value, int count)
{
  int result = value % count;
  if (result < 0) result += count;
  return result;
}

// 外部 SetFocusById（自动落焦/关框回焦/删除）后，把焦点序号收敛到 logical 离 pivot 最近的
// 一份循环副本：向右取 pivot 前方、向左取后方，避免序号无故横跨整条轨道。
int NearestRailOrdinal(int logical, int pivot, int count)
{
  const int canonical = ModRailIndex(logical, count);
  const int forwardDelta = (canonical - ModRailIndex(pivot, count) + count) % count;
  const int forward = pivot + forwardDelta;
  return forwardDelta <= count - forwardDelta ? forward : forward - count;
}

Rect RailCardRect(int ordinal, float offset)
{
  return Rect{kRailLeft + static_cast<float>(ordinal) * kCardStep - offset, kCardY, kCardW,
              kCardH};
}

// 轨道相机是遍历序号的纯函数（不依赖当前偏移），保证左右移动严格可逆、环绕方向与按键一致：
//   · ordinal 0..4（添加卡 + 前 4 账号）在 P1 视口内，偏移恒 0；ordinal=5 的第 6 项左缘 1856，
//     右缘露出屏幕 64px，正是 P1 的弱 peek 引导；
//   · 从 ordinal=5 起把聚焦卡右缘锚到安全线 1896（左缘 1576，给 1.10 缩放 + 4px 白框留净空），
//     之后每越过一个循环序号偏移 +352（一个卡距），末→首环绕时轨道继续同向滑动而非反向长滚；
//   · 负序号（首项继续按左）对称地把左绕副本锚到左缘 96，偏移允许为负。
float RailTargetForOrdinal(int ordinal)
{
  if (ordinal < 0) return static_cast<float>(ordinal) * kCardStep;
  constexpr int kFirstRightAnchored = 5;
  if (ordinal < kFirstRightAnchored) return 0.0f;
  const float firstLeft = kRailLeft + kFirstRightAnchored * kCardStep; // 1856
  const float firstOffset = firstLeft - (kFocusRight - kCardW);        // 280
  return firstOffset + static_cast<float>(ordinal - kFirstRightAnchored) * kCardStep;
}

class AccountScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "account"; }
  char const* DebugName() const override { return "账号管理"; }
  // 官方进入时焦点在账号网格（选中第一个账号），不是「切换服务器」。
  std::string_view InitialFocusId() const override { return {}; }

  void OnEnter(ScreenContext& ctx, ScreenParams const& params) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_switchBusy = false;
    m_railOrdinal = 0;
    m_railClock = 0.0;
    m_railScroll.Reset();
    // issue #61：从「选服务器复用校验失败」收敛到本屏时带 host 参数，展示的是目标服务器的账号，
    // 不是当前会话所在服务器；缺省（常规从首页进入）用当前会话 host。统一去掉可能的 scheme。
    const std::string paramHost = NormalizeScreenHost(params.Get("host"));
    const std::string sessionHost = NormalizeScreenHost(ctx.session.Host());
    m_viewHost = paramHost.empty() ? sessionHost : paramHost;
    m_viewingOtherServer = !paramHost.empty() && !SameHost(m_viewHost, sessionHost);
    m_accounts = ctx.accounts.List(m_viewHost);
    // 只有看的正是当前会话服务器且会话有 token 时，才有「当前账号」标记。
    // 没有 token 时会话里的 user 只是「上次是谁」（ClearToken 保留 host/user，N2），
    // 不是当前账号：退出登录后若把它当 current，会把它塞回列表并标成「当前账号」。
    m_current = (!m_viewingOtherServer && ctx.session.HasToken()) ? ctx.session.User()
                                                                  : std::string();
    // 用 dev-session 免登录进来的账号不在 AccountStore 里，但它是当前账号，卡片必须显示。
    if (!m_current.empty() && !AccountsContain(m_accounts, m_current))
      m_accounts.insert(m_accounts.begin(), m_current);
    FnTv::Log("UI 账号：host=%s current=%s accounts=%zu", m_viewHost.c_str(), m_current.c_str(),
              m_accounts.size());
    m_serverName.clear();
    m_admin = false;
    m_dialogOpen = false;
    m_dialogCardRect = Rect{};
    m_dialogTitleRect = Rect{};
    m_dialogHintRect = Rect{};
    m_dialogPrimaryRect = Rect{};
    m_dialogSecondaryRect = Rect{};
    m_hintState = HintState::Default;
    m_status.clear();
    RefreshServerConfig();
    RefreshUserInfo();
    FnTv::Log("UI 账号：进入（%zu 个账号，当前 %s）", m_accounts.size(), m_current.c_str());
  }

  // 从登录子屏返回（Pop 会调 OnResume）：账号列表可能多了新账号 / 少了退出掉的，
  // 当前账号也可能变了（切服务器场景由登录页重建栈，不会回到这里；添加用户会）。
  void OnResume(ScreenContext& ctx) override
  {
    // 当前会话 host 可能因切服务器/重新登录而变，重算本屏视图归属，避免 stale 标记。
    m_viewingOtherServer =
        !m_viewHost.empty() && !SameHost(m_viewHost, NormalizeScreenHost(ctx.session.Host()));
    m_accounts = ctx.accounts.List(m_viewHost);
    m_current = (!m_viewingOtherServer && ctx.session.HasToken()) ? ctx.session.User()
                                                                  : std::string();
    if (!m_current.empty() && !AccountsContain(m_accounts, m_current))
      m_accounts.insert(m_accounts.begin(), m_current);
    m_autoFocus = true;
    m_railOrdinal = 0;
    m_railScroll.Reset();
    FnTv::Log("UI 账号：返回刷新 host=%s current=%s accounts=%zu", m_viewHost.c_str(),
              m_current.c_str(), m_accounts.size());
    RefreshServerConfig();
    RefreshUserInfo();
  }

  void RefreshServerConfig()
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string host = m_viewHost;
    if (host.empty()) return;
    Host().Context().vod.GetServerConfigAsync(host, [this, queue, token, epoch](
                                                        ApiResult result, std::string name) {
      queue->Post(0, [this, token, epoch, result, name = std::move(name)]() {
        if (!token->alive || epoch != m_epoch) return;
        if (result.transportOk && result.code == 0) m_serverName = name;
      });
    });
  }

  void RefreshUserInfo()
  {
    // 只有本屏展示的就是当前会话服务器时，/user/info 才拿得到当前账号信息；
    // 展示其它服务器（复用校验失败后的剩余账号）时不查，避免用当前 token 打错服务器。
    if (m_viewingOtherServer || !Host().Context().session.HasToken()) return;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    Host().Context().vod.GetUserInfoAsync([this, queue, token, epoch](ApiResult result,
                                                                     UserInfo info) {
      queue->Post(0, [this, token, epoch, result, info]() {
        if (!token->alive || epoch != m_epoch) return;
        if (result.transportOk && result.code == 0)
        {
          m_admin = info.admin;
          if (!info.username.empty()) m_current = info.username;
        }
      });
    });
  }

  void OnLeave(ScreenContext& ctx) override
  {
    (void)ctx;
    if (m_token) m_token->alive = false;
    ++m_epoch;
    m_press.Reset();
  }

  void Frame(ScreenContext&, double dtSeconds) override
  {
    UpdatePress(dtSeconds);
    m_railClock += dtSeconds;
    const int railCount = static_cast<int>(m_accounts.size()) + 1;
    const int railItem = RailLogicalFromFocusId(Host().Focus().FocusedId());
    if (railCount < kRailPeekItemCount)
    {
      // 少量账号整行放得下：只做逻辑首尾环绕，轨道位置恒为初始态。
      if (railItem >= 0) m_railOrdinal = railItem;
      m_railScroll.JumpTo(0.0f);
    }
    else if (!m_dialogOpen)
    {
      // 相机是焦点单调序号的纯函数；HandleRailDirection 负责推进序号与滑动窗口。
      m_railScroll.Aim(RailTargetForOrdinal(m_railOrdinal), kRailViewportWidth, m_railClock,
                      ScrollCurve::Quint);
    }
    m_railScroll.Step(m_railClock);
    // 「切换服务器」选完（服务器列表把结果写进 Pending 再 Pop 回来）。
    // issue #61：该服务器簿记里有带 token 的账号时，先经 startup 屏校验复用，对齐官方
    // ConnectDeviceActivity；没有可复用凭据才打开该服务器的登录页（原流程）。
    if (Pending().valid)
    {
      PendingServer pending = TakePendingServer();
      if (BeginServerCredentialCheck(Host(), pending))
        return;
      const std::string bareHost = NormalizeScreenHost(pending.host);
      FnTv::Log("UI 账号：切换服务器 → %s，无已保存 token，打开登录页", bareHost.c_str());
      ScreenParams params;
      params.extra.emplace_back("host", bareHost);
      Host().Nav().Push("login", std::move(params));
      return;
    }
    if (!m_status.empty())
    {
      m_statusSeconds += dtSeconds;
      if (m_statusSeconds > 3.0) m_status.clear();
    }
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    m_switchRect = Rect{1920.0f - 96.0f - 264.0f, 96.0f, 264.0f, 80.0f};
    // 官方 `tv_switch`：`stv_bg_color_focus=text_title`（纯白底）+ `ZOOM_FACTOR_XSMALL`，没有外框。
    Host().Focus().Add("account-switch", m_switchRect, true, [this]() {
      Host().Nav().Push("server-list", ScreenParams{});
    }, {}, -1.0f, {}, false, style::focusZoomXSmall);

    const int railCount = static_cast<int>(m_accounts.size()) + 1;
    const int focusedLogical = RailLogicalFromFocusId(Host().Focus().FocusedId());
    if (railCount >= kRailPeekItemCount && focusedLogical >= 0 &&
        ModRailIndex(m_railOrdinal, railCount) != focusedLogical)
    {
      // 外部 SetFocusById（自动落焦/关框回焦）后，把单调序号收敛到最近的循环副本。
      m_railOrdinal = NearestRailOrdinal(focusedLogical, m_railOrdinal, railCount);
    }
    const auto addRailFocus = [&](int logical, std::string id,
                                  std::function<void()> activate) {
      // 焦点卡注册在当前遍历序号（环绕时是相邻的新序号）；其余卡保持规范序号 0..N-1。
      // 左右键由 OnInput 统一拦截（需要识别 Repeat），这里不再注册 onDirection。
      const int ordinal =
          (railCount >= kRailPeekItemCount && logical == focusedLogical) ? m_railOrdinal : logical;
      const Rect rect = RailCardRect(ordinal, m_railScroll.value);
      Host().Focus().Add(std::move(id), rect, true, std::move(activate), {}, -1.0f,
                         "account-cards", false, style::focusZoomSmall);
    };

    addRailFocus(0, "account-add", [this]() { AddAccount(); });
    for (size_t i = 0; i < m_accounts.size(); ++i)
    {
      const std::string user = m_accounts[i];
      addRailFocus(static_cast<int>(i) + 1, "account-card-" + user,
                   [this, user]() { Activate(user); });
    }
    // 进入时把焦点落在当前账号卡上（官方 `rlUserList.requestFocus()` + 选中第 1 位）。
    // 账号列表是异步填充的，所以等它至少有一张卡再落焦点。
    if (m_autoFocus && !m_accounts.empty())
    {
      m_autoFocus = false;
      const std::string existing = FindAccountName(m_accounts, m_current);
      const std::string current = existing.empty() ? m_accounts.front() : existing;
      const int logical = RailLogicalFromFocusId("account-card-" + current);
      if (logical >= 0)
      {
        m_railOrdinal = logical;
        m_railScroll.JumpTo(railCount >= kRailPeekItemCount ? RailTargetForOrdinal(logical)
                                                            : 0.0f);
      }
      Host().Focus().SetFocusById("account-card-" + current);
    }

    if (m_dialogOpen)
    {
      // 官方 `dialog_logout.xml`：534 宽、24 圆角、2dp #26FFFFFF；两枚 26sp / 68 高胶囊按钮，
      // 聚焦才白底 + 1.04 缩放（ZOOM_FACTOR_XXSMALL），默认焦点在「移除」。
      // 高度/位置由内容实测撑开并垂直居中（不再写死 534×420 与内部偏移）；矩形存成员，
      // RenderDialog 与 AddModal / FocusZoomScope 共用同一份，焦点框与绘制不会错位。
      const TextStyle titleStyle = Text(24.0f, style::textDesc);
      const TextStyle hintStyle = Text(28.0f, style::textTitle, style::weightBold);
      const float titleH =
          std::max(tm.MeasureText(L"移除账号", titleStyle).h,
                   titleStyle.size * titleStyle.lineSpacing);
      const float hintH =
          std::max(tm.MeasureText(L"确定移除 " + Wide(m_dialogUser) + L" 账号？", hintStyle).h,
                   hintStyle.size * hintStyle.lineSpacing);
      const float cardH = kDialogPad + titleH + kTitleHintGap + hintH + kHintActionGap +
                          kDialogBtnH + kDialogBtnGap + kDialogBtnH + kDialogPad;
      const float cardX = (kDesignWidth - kDialogW) * 0.5f;
      const float cardY = (kDesignHeight - cardH) * 0.5f;
      m_dialogCardRect = Rect{cardX, cardY, kDialogW, cardH};
      const float innerX = cardX + kDialogPad;
      const float innerW = kDialogW - 2.0f * kDialogPad;
      m_dialogTitleRect = Rect{innerX, cardY + kDialogPad, innerW, titleH};
      m_dialogHintRect = Rect{innerX, m_dialogTitleRect.Bottom() + kTitleHintGap, innerW, hintH};
      m_dialogPrimaryRect = Rect{innerX, m_dialogHintRect.Bottom() + kHintActionGap, innerW,
                                 kDialogBtnH};
      m_dialogSecondaryRect = Rect{innerX, m_dialogPrimaryRect.Bottom() + kDialogBtnGap, innerW,
                                   kDialogBtnH};
      Host().Focus().AddModal("account-dialog-primary", m_dialogPrimaryRect, true,
                              [this]() { ConfirmDialog(); }, {}, -1.0f, {}, false,
                              style::focusZoomXXSmall);
      Host().Focus().AddModal("account-dialog-cancel", m_dialogSecondaryRect, true,
                              [this]() { CloseDialog(); }, {}, -1.0f, {}, false,
                              style::focusZoomXXSmall);
    }
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    // 焦点在「非当前账号」卡上时，服务器行右侧显示官方操作提示（当前账号不显示）。
    const std::string focusedId = Host().Focus().FocusedId();
    const std::string focusedUser = AccountFromFocusId(focusedId);
    m_hintUser =
        (!focusedUser.empty() && !SameUser(focusedUser, m_current)) ? focusedUser : std::string();
    // 右下角手柄提示条按焦点状态切换（弹窗/状态条期间不画，提示失效或会与 toast 重叠）。
    m_hintState = HintState::Default;
    if (focusedId == "account-switch")
      m_hintState = HintState::Switch;
    else if (!focusedUser.empty())
      m_hintState = SameUser(focusedUser, m_current) ? HintState::Current : HintState::Other;
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent1);
    TextStyle title = Text(48.0f, color::textProse);
    dc.DrawText(L"账号管理", Rect{96.0f, 96.0f, 600.0f, 64.0f}, title);
    {
      // 官方 tv_switch 聚焦放大 1.06（ZOOM_FACTOR_XSMALL），只缩绘制、不改布局矩形。
      FocusZoomScope zoom(dc, Host().Focus(), "account-switch", m_switchRect);
      DrawPill(dc, m_switchRect, L"切换服务器", Host().Focus().IsFocused("account-switch"), false,
               32.0f);
    }

    TextStyle server = Text(40.0f, style::textTitle);
    const std::wstring serverLabel =
        m_serverName.empty() ? HostLabel(m_viewHost) : Wide(m_serverName);
    dc.DrawText(serverLabel, Rect{96.0f, 222.0f, 900.0f, 52.0f}, server);
    const float nameWidth = dc.MeasureText(serverLabel, server).w;
    TextStyle ip = Text(36.0f, style::textDesc);
    dc.DrawText(HostLabel(m_viewHost),
                Rect{96.0f + nameWidth + 10.0f, 222.0f, 1200.0f, 52.0f}, ip);
    // 官方 tv_other_account_hint（36sp text_desc）：与服务器名同一行带，右缘对齐切换胶囊右端
    // 内缩 50dp（1824-50=1774）。仅非当前账号聚焦时可见（C0866c2 case 0 的可见性逻辑）。
    if (!m_hintUser.empty())
    {
      TextStyle hint = Text(36.0f, style::textDesc, 400.0f, HAlign::Right, VAlign::Middle);
      dc.DrawText(L"长按【A 键】移除账号", Rect{1000.0f, 222.0f, 774.0f, 52.0f}, hint);
    }

    RenderRail(dc);

    if (!m_dialogOpen && m_status.empty()) DrawHintBar(dc, rf);

    if (!m_status.empty())
    {
      const Rect toast{(kDesignWidth - 800.0f) * 0.5f, 960.0f, 800.0f, 64.0f};
      dc.FillRoundedRect(toast, 32.0f, style::toastDark);
      TextStyle text = Text(28.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(m_status, toast, text);
    }
    if (m_dialogOpen) RenderDialog(dc);
  }

  bool OnInput(ScreenContext&, InputEvent const& ev) override
  {
    // A/Enter 的短按/长按互斥（对齐官方 W1.f 短按 / W1.a 长按），由框架 LongPressGesture 统一：
    // KeyDown 先于焦点激活到达本屏（host 对未消费的 KeyDown 会当帧 ActivateFocus），
    // 因此卡片上的 KeyDown 必须消费并自行在 KeyUp 补发短按，否则长按判定会被短按激活吞掉。
    if (ev.key == Key::A || ev.key == Key::Enter)
    {
      // 对话框打开时不再起新手势（此时的新 DOWN 应交给 host 激活模态主按钮）；
      // 已在按住中的手势仍由手势对象接管到配对 KeyUp / 合成 KeyUp，确保状态复位。
      const bool canStart = !m_dialogOpen;
      const std::string user = AccountFromFocusId(Host().Focus().FocusedId());
      const LongPressGesture::Action action =
          m_press.OnInput(ev, canStart && !user.empty(), user);
      switch (action)
      {
      case LongPressGesture::Action::None:
        break;
      case LongPressGesture::Action::Swallowed:
        return true;
      case LongPressGesture::Action::Tap:
        if (!m_dialogOpen) Activate(m_press.Target());
        return true;
      }
      // 对话框打开且是上一按压已结束后的全新 DOWN：不消费，交给 host 激活模态主按钮。
    }
    // 左右方向在轨道卡上统一处理（含按住连发 Repeat）。必须在屏层拦截而不是用 FocusManager
    // 的 onDirection：那个钩子只收得到 Key、收不到 InputKind，无法区分连发。消费后 host 不再
    // 调 Focus.Move，环绕与相机完全由本屏状态机控制。
    if (!m_dialogOpen && (ev.kind == InputKind::KeyDown || ev.kind == InputKind::Repeat))
    {
      const int railLogical = RailLogicalFromFocusId(Host().Focus().FocusedId());
      if (railLogical >= 0 && HandleRailDirection(ev.key, railLogical,
                                                  ev.kind == InputKind::Repeat))
        return true;
    }
    // X 是我们自加的手柄快捷入口（官方无 X 手势，遥控器也没有该键）：只对非当前账号打开
    // 移除框。当前账号的正确出口是短按 → Logout（成对清会话+删簿记），不能用只删簿记的 Remove。
    if (!m_dialogOpen && ev.kind == InputKind::KeyDown && ev.key == Key::X)
    {
      const std::string user = AccountFromFocusId(Host().Focus().FocusedId());
      if (!user.empty())
      {
        if (!SameUser(user, m_current)) OpenDialog(DialogKind::Remove, user);
        return true;
      }
    }
    return false;
  }

  int RailLogicalFromFocusId(std::string const& id) const
  {
    if (id == "account-add") return 0;
    const std::string user = AccountFromFocusId(id);
    if (user.empty()) return -1;
    const std::string name = FindAccountName(m_accounts, user);
    if (name.empty()) return -1;
    for (size_t i = 0; i < m_accounts.size(); ++i)
      if (SameUser(m_accounts[i], name)) return static_cast<int>(i) + 1;
    return -1;
  }

  // 左右键在卡片轨道上统一由 OnInput 调用（onDirection 钩子拿不到事件类型，无法区分
  // 按住连发）。不能用 FocusManager 的 rowWrap：那是网格行末绕到相邻行，不是同一行首尾循环。
  // repeat=InputSource 合成的按住连发；burst=上一段滚动动画还没结束又来新方向（摇杆节流/快按）。
  // 这两种情况直接把相机落到新目标，避免 ScrollAnim 每 ~100ms 被重开、动画追不上连发而把
  // 聚焦卡滞留在裁剪区外；只有「静止轨道上的首次按下」走 Quint 平滑滚动。
  bool HandleRailDirection(Key key, int logical, bool repeat)
  {
    if (m_dialogOpen) return false;
    int delta = 0;
    switch (key)
    {
    case Key::DPadLeft:
    case Key::LeftThumbLeft:
    case Key::Left: delta = -1; break;
    case Key::DPadRight:
    case Key::LeftThumbRight:
    case Key::Right: delta = 1; break;
    default: return false;
    }
    const int count = static_cast<int>(m_accounts.size()) + 1;
    if (count <= 1) return true;
    if (ModRailIndex(m_railOrdinal, count) != logical)
      m_railOrdinal = NearestRailOrdinal(logical, m_railOrdinal, count);
    m_railOrdinal += delta;
    const int targetLogical = ModRailIndex(m_railOrdinal, count);
    const std::string targetId =
        targetLogical == 0 ? "account-add"
                            : "account-card-" + m_accounts[static_cast<size_t>(targetLogical - 1)];
    Host().Focus().SetFocusById(targetId);
    if (repeat || m_railScroll.Running(m_railClock))
      m_railScroll.JumpTo(RailTargetForOrdinal(m_railOrdinal));
    return true;
  }

  // 按住计时由帧推进（而非墙钟睡眠）：离线自测可用一次大 dt 确定性触发长按。
  // 手势对象在 KeyUp / InputSource 合成 KeyUp 之前一直保持按下态：其间重复 DOWN 一律被吞，
  // 不会在用户仍按住时落到 host 的 ActivateFocus 误确认破坏性对话框（issue #68）。
  void UpdatePress(double dtSeconds)
  {
    if (m_dialogOpen) return;
    if (!m_press.Frame(dtSeconds)) return;
    const std::string user = m_press.Target();
    if (user.empty()) return;
    FnTv::Log("UI 账号：长按 %s（当前=%s）", user.c_str(), m_current.c_str());
    // 官方 W1.a：非当前账号弹移除确认（确认只删本地簿记）；当前账号长按无动作，
    // 仅靠 longFired 吞掉本次抬手，避免又触发短按 Logout。
    if (!SameUser(user, m_current)) OpenDialog(DialogKind::Remove, user);
  }

  bool OnBack(ScreenContext&) override
  {
    if (!m_dialogOpen) return false;
    CloseDialog();
    return true;
  }

  std::string DebugState() const override
  {
    // m_hintUser 由 Render 按当前焦点刷新：仅当焦点在非当前账号卡上时为该账号。
    const char* kind = m_dialogKind == DialogKind::Remove ? "remove" : "logout";
    char card[64] = {};
    char title[64] = {};
    char hintRect[64] = {};
    char rail[128] = {};
    snprintf(card, sizeof(card), "%.1f,%.1f,%.1f,%.1f", m_dialogCardRect.x, m_dialogCardRect.y,
             m_dialogCardRect.w, m_dialogCardRect.h);
    snprintf(title, sizeof(title), "%.1f,%.1f,%.1f,%.1f", m_dialogTitleRect.x, m_dialogTitleRect.y,
             m_dialogTitleRect.w, m_dialogTitleRect.h);
    snprintf(hintRect, sizeof(hintRect), "%.1f,%.1f,%.1f,%.1f", m_dialogHintRect.x,
             m_dialogHintRect.y, m_dialogHintRect.w, m_dialogHintRect.h);
    snprintf(rail, sizeof(rail), " ordinal=%d off=%.1f target=%.1f", m_railOrdinal,
             m_railScroll.value, m_railScroll.target);
    return "accounts=" + std::to_string(m_accounts.size()) + " current=" + m_current +
           " server=" + m_serverName + " admin=" + (m_admin ? "1" : "0") +
           " dialog=" + (m_dialogOpen ? "1" : "0") + " kind=" + kind + " dlguser=" +
           m_dialogUser + " hint=" + m_hintUser + " hintstate=" + HintStateName(m_hintState) +
           " dlgcard=" + card + " dlgtitle=" + title + " dlghint=" + hintRect + rail +
           " armed=" + (m_press.Active() ? "1" : "0") +
           " longfired=" + (m_press.LongFired() ? "1" : "0");
  }

private:
  // 账号页的两种确认，视觉共用官方唯一的 LogoutDialog（同一套「移除」文案）：
  //   Logout = 当前账号短按确认（logout 接口 + 清会话 + 删簿记）；
  //   Remove = 非当前账号长按/X 确认（只删本地簿记，不碰当前会话）。
  enum class DialogKind
  {
    Logout,
    Remove,
  };

  void AddAccount()
  {
    // 官方「添加用户」卡：带当前展示的服务器打开登录页（`C2064pr.G`），扫码/密码都行；
    // 登录成功后由登录页重建栈直接进新首页，本页随之销毁（等价官方 finish()+MainActivity）。
    FnTv::Log("UI 账号：添加用户 → 打开登录页（服务器 %s）", m_viewHost.c_str());
    ScreenParams params;
    params.extra.emplace_back("host", m_viewHost);
    Host().Nav().Push("login", std::move(params));
  }

  // 官方 W1.f 短按分流：当前账号弹 LogoutDialog；非当前账号有 token 直接切换、无 token 进登录页，
  // 都不弹确认框（旧实现给切换也套了移除文案的确认框，是 #66 的缺陷）。
  void Activate(std::string const& user)
  {
    if (SameUser(user, m_current))
      OpenDialog(DialogKind::Logout, user);
    else
      SwitchAccount(user);
  }

  void OpenDialog(DialogKind kind, std::string const& user)
  {
    // 幂等：任何通道（A/Enter 状态机、焦点激活、PC 空格 Char）在对话框已开时重复进入，
    // 只把焦点送回主按钮，不重复 PushModal（否则会残留无条目的模态作用域，PopModal 只弹一层）。
    if (m_dialogOpen)
    {
      Host().Focus().SetFocusById("account-dialog-primary");
      return;
    }
    m_dialogOpen = true;
    m_dialogKind = kind;
    m_dialogUser = user;
    // 打开者只可能是卡片（卡内动作按钮不再参与焦点），取消后 PopModal 会回到原焦点项。
    // 官方 LogoutDialog 是独立 Dialog 窗口：打开后账号卡不可聚焦，B 只关对话框。
    Host().Focus().PushModal("account-confirm");
    Host().Focus().SetFocusById("account-dialog-primary");
  }

  void CloseDialog()
  {
    m_dialogOpen = false;
    Host().Focus().PopModal();
    // 回打开者：优先列表里该账号的原名（大小写可能与 m_dialogUser 不同），
    // 卡片不存在时退回 m_dialogUser。
    const std::string cardName = FindAccountName(m_accounts, m_dialogUser);
    const std::string target = cardName.empty() ? m_dialogUser : cardName;
    if (!target.empty()) Host().Focus().SetFocusById("account-card-" + target);
  }

  void ConfirmDialog()
  {
    const std::string user = m_dialogUser;
    const DialogKind kind = m_dialogKind;
    m_dialogOpen = false;
    // 确认后可能立刻 Replace 到首页；先关作用域，避免模态栈留到下一屏。
    Host().Focus().PopModal();
    switch (kind)
    {
      case DialogKind::Logout: Logout(); break;
      case DialogKind::Remove: RemoveAccount(user); break;
    }
  }

  // 官方「切换到该账号」（W1.f → C0963d2 case 0）：簿记里有该账号 token 时先调
  // status/check，校验通过才换会话进首页；无效则保留账号卡、清空其簿记 token 并打开登录页；
  // 网络失败不清任何 token，就地提示可再次点按重试。
  void SwitchAccount(std::string const& user)
  {
    if (m_switchBusy) return;
    // 用本屏展示的服务器 host：可能是当前会话服务器，也可能是「选服务器复用失败」后
    // 带 host 参数展示的其它服务器（此时切过去等于正式切换到该服务器账号）。
    const std::string host = m_viewHost;
    const std::string token = Host().Context().accounts.TokenFor(host, user);
    if (token.empty())
    {
      // 直接进登录页，不再弹状态条：它会被随后的 Push 立刻盖掉，用户什么也看不到；
      // 日志足够定位。
      FnTv::Log("UI 账号：切换 %s 失败（簿记无 token），打开登录页重新登录", user.c_str());
      AddAccount();
      return;
    }

    m_switchBusy = true;
    ShowStatus(L"正在校验账号…");
    auto alive = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    Host().Context().vod.CheckTokenAsync(
        host, token, [this, queue, alive, epoch, host, user, token](ApiResult result) {
          queue->Post(0, [this, alive, epoch, host, user, token, result]() {
            if (!alive->alive || epoch != m_epoch) return;
            m_switchBusy = false;
            switch (ClassifyTokenCheck(result))
            {
            case TokenCheck::Valid:
              FnTv::Log("UI 账号：切换到 %s（status/check 通过）", user.c_str());
              Host().Context().session.Set(host, user, token);
              // 重插簿记置为最近登录（FirstCredential 取 get(0)，对齐登录路径的写法）。
              Host().Context().accounts.Add(host, user, token);
              // 已看覆盖层属于「本次会话」：不清的话上一个账号的标记会带进新账号。
              Host().Context().watched.Clear();
              // 重建栈而不是 Replace：账号页压在首页上，只替换栈顶会留下旧首页（官方同样重建 MainActivity）。
              Host().Nav().ResetRoot("home", ScreenParams{});
              break;
            case TokenCheck::Invalid:
              // 留卡清 token（区别于选服务器路径的整卡删除）：卡片还在，再点走无 token 登录分支。
              FnTv::Log("UI 账号：切换 %s 校验无效，清空簿记 token 并打开登录页", user.c_str());
              Host().Context().accounts.ClearToken(host, user);
              m_accounts = Host().Context().accounts.List(host);
              AddAccount();
              break;
            case TokenCheck::Unavailable:
              // 网络/协议层失败：保留当前会话与目标 token，允许再次点按重试。
              FnTv::Log("UI 账号：切换 %s 校验遇服务器不可用（transport=%d code=%d），保留登录态",
                        user.c_str(), result.transportOk ? 1 : 0, result.code);
              ShowStatus(L"连不上服务器，请重试");
              break;
            }
          });
        });
  }

  // 官方 Z1（LogoutDialog 确认，当前账号）：登出接口 + 从本地簿记删除该账号；
  // 还有其它账号就留在本页并刷新列表，没有了才回登录流程（官方此时 finish() → G()）。
  // 清 token 与删簿记由 VodApi::LogoutAsync 在回包里成对完成 —— 不依赖本回调，
  // 用户确认后立刻按 B 离开账号页也会正确删掉（否则会留下「token 已清、簿记还是死 token」）。
  void Logout()
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    Host().Context().vod.LogoutAsync([this, queue, token, epoch](ApiResult result) {
      queue->Post(0, [this, token, epoch, result]() {
        if (!token->alive || epoch != m_epoch) return;
        // 接口失败也照样清本地会话：token 过期时服务端必然拒绝退出登录，
        // 中止的话用户就被锁在「退不出去、也读不到数据」的死角里（实机 0.1.0.67 复现）。
        if (!result.transportOk || result.code != 0)
          FnTv::Log("UI 账号：退出登录接口失败（transport=%d code=%d），仍清本地会话",
                    result.transportOk ? 1 : 0, result.code);
        const std::string host = Host().Context().session.Host();
        // 已看覆盖层属于「本次会话」：退出登录按契约清空，防止带进下一个登录的账号。
        Host().Context().watched.Clear();
        m_current.clear();

        m_accounts = Host().Context().accounts.List(host);
        if (m_accounts.empty())
        {
          FnTv::Log("UI 账号：已退出登录，无其它账号，回登录页");
          // 不能只 Replace 栈顶：旧首页会垫在登录页下面，且它没有 token（空 token 的 -2
          // 不会触发「token 失效」清理，会永久停在「读取媒体库失败」）。
          Host().Nav().ResetRoot("login", ScreenParams{});
          return;
        }
        FnTv::Log("UI 账号：已退出登录，剩余 %zu 个账号，留在账号页", m_accounts.size());
        Host().ShowToast(L"已退出当前账号");
        // 栈里压着的旧首页已经没有 token（空 token 的 -2 不会触发「token 失效」清理，
        // 会永久停在「读取媒体库失败」）。把栈收敛成「登录页垫底 + 新的账号页」：
        // B 退回登录可直接重新登录，切账号仍走 ResetRoot(home)。
        Host().Nav().ResetRoot("login", ScreenParams{});
        Host().Nav().Push("account", ScreenParams{});
      });
    });
  }

  void RemoveAccount(std::string const& user)
  {
    if (user.empty()) return;
    Host().Context().accounts.Remove(m_viewHost, user);
    m_accounts = Host().Context().accounts.List(m_viewHost);
    ShowStatus(L"已移除账号 " + Wide(user));
    if (!m_accounts.empty())
    {
      // 删除会改变循环长度；显式回到第一张账号卡和初始偏移，避免旧序号把新列表滚到错误位置。
      m_railOrdinal = 1;
      m_railScroll.JumpTo(0.0f);
      Host().Focus().SetFocusById("account-card-" + m_accounts.front());
    }
    else
    {
      m_railOrdinal = 0;
      m_railScroll.JumpTo(0.0f);
      Host().Focus().SetFocusById("account-add");
    }
  }

  void ShowStatus(std::wstring text)
  {
    m_status = std::move(text);
    m_statusSeconds = 0.0;
  }

  // 轨道绘制与焦点注册分离：焦点系统里每个稳定账号 id 只有一个矩形；绘制层按无限序号窗口
  // 取模，允许环绕动画期间在左右边缘看到同一轨道的循环副本。聚焦卡最后画，避免边缘渐变压住它。
  struct RailDraw
  {
    int ordinal = 0;
    int logical = 0;
    Rect rect{};
    bool add = false;
    std::string user;
  };

  void RenderRail(IDrawContext& dc)
  {
    const int count = static_cast<int>(m_accounts.size()) + 1;
    if (count <= 0) return;

    std::vector<RailDraw> draws;
    const int focusedLogical = RailLogicalFromFocusId(Host().Focus().FocusedId());
    int focusedOrdinal = m_railOrdinal;
    if (focusedLogical >= 0 &&
        ModRailIndex(m_railOrdinal, count) != focusedLogical)
    {
      focusedOrdinal = NearestRailOrdinal(focusedLogical, m_railOrdinal, count);
    }

    if (count < kRailPeekItemCount)
    {
      for (int logical = 0; logical < count; ++logical)
      {
        RailDraw item;
        item.ordinal = logical;
        item.logical = logical;
        item.rect = RailCardRect(logical, 0.0f);
        item.add = logical == 0;
        if (!item.add) item.user = m_accounts[static_cast<size_t>(logical - 1)];
        draws.push_back(std::move(item));
      }
    }
    else
    {
      const float low = (kRailClipLeft - kCardW - kRailCullMargin - kRailLeft +
                          m_railScroll.value) /
                         kCardStep;
      const float high = (kRailClipRight + kRailCullMargin - kRailLeft + m_railScroll.value) /
                         kCardStep;
      const int ordinalMin = static_cast<int>(std::floor(low)) - 1;
      const int ordinalMax = static_cast<int>(std::ceil(high)) + 1;
      for (int ordinal = ordinalMin; ordinal <= ordinalMax; ++ordinal)
      {
        const int logical = ModRailIndex(ordinal, count);
        // 同一逻辑项在循环窗口中出现多个副本时，焦点 id 只有一份：只画焦点所在序号的那份，
        // 其余非聚焦副本即使逻辑 id 相同也可绘制（绘制层不做焦点状态查询）。
        if (logical == focusedLogical && ordinal != focusedOrdinal) continue;
        RailDraw item;
        item.ordinal = ordinal;
        item.logical = logical;
        item.rect = RailCardRect(ordinal, m_railScroll.value);
        item.add = logical == 0;
        if (!item.add) item.user = m_accounts[static_cast<size_t>(logical - 1)];
        draws.push_back(std::move(item));
      }
    }

    const Rect clip{kRailClipLeft, kRailClipTop, kRailClipRight - kRailClipLeft,
                    kRailClipBottom - kRailClipTop};
    dc.PushClip(clip);

    bool leftPeek = false;
    bool rightPeek = false;
    auto isFocusDraw = [&](RailDraw const& item) {
      return item.logical == focusedLogical && item.ordinal == focusedOrdinal;
    };
    for (RailDraw const& item : draws)
    {
      if (isFocusDraw(item)) continue;
      if (item.rect.x < kRailClipLeft - 0.5f && item.rect.Right() > kRailClipLeft)
        leftPeek = true;
      if (item.rect.Right() > kRailClipRight + 0.5f && item.rect.x < kRailClipRight)
        rightPeek = true;
      if (item.add) DrawAddCard(dc, item.rect);
      else DrawAccountCard(dc, item.user, item.rect);
    }

    // 渐变只压边缘 peek 卡，不压聚焦卡：聚焦卡在渐变之后绘制。左渐变从实际裁剪边开始，
    // 覆盖 clipL..96 这段外扩裁剪区，避免硬接缝。
    const Color fadeClear = Color::FromBytes(0x15, 0x17, 0x1A, 0);
    if (leftPeek)
    {
      dc.FillGradientRect(Rect{kRailClipLeft, kRailClipTop,
                               kRailFadeWidth + (kRailLeft - kRailClipLeft),
                               kRailClipBottom - kRailClipTop},
                          style::bgContent1, fadeClear, Gradient::Horizontal);
    }
    if (rightPeek)
    {
      dc.FillGradientRect(Rect{kRailClipRight - kRailFadeWidth, kRailClipTop, kRailFadeWidth,
                               kRailClipBottom - kRailClipTop},
                          fadeClear, style::bgContent1, Gradient::Horizontal);
    }

    for (RailDraw const& item : draws)
    {
      if (!isFocusDraw(item)) continue;
      if (item.add) DrawAddCard(dc, item.rect);
      else DrawAccountCard(dc, item.user, item.rect);
    }
    dc.PopClip();
  }

  // 官方 `tv_account_login` 的位置：整条纵向链（头像 142 → 26 → 名字 52 → 4 → 账号类型 34 →
  // 26 → 按钮 60）packed 居中，所以按钮在最下面、两边各留 48；非当前账号少「当前账号」那 38，
  // 整链矮 38，按钮随之低 19。
  Rect ActionRect(Rect const& card, bool current) const
  {
    const float above = 142.0f + 26.0f + 52.0f + (current ? 4.0f + 34.0f : 0.0f) + 26.0f;
    const float chainH = above + 60.0f;
    const float top = card.y + (card.h - chainH) * 0.5f;
    return Rect{card.x + (card.w - 220.0f) * 0.5f, top + above, 220.0f, 60.0f};
  }

  void DrawAccountCard(IDrawContext& dc, std::string const& user, Rect const& rect)
  {
    const bool current = SameUser(user, m_current);
    // RenderRail 保证同一账号只有焦点所在序号会走到焦点样式，循环副本按普通卡绘制。
    const bool focused = Host().Focus().IsFocused("account-card-" + user);
    // 官方 `C1951ob0`：聚焦时整卡（含边框）放到 1.10，150ms AccelerateDecelerate。
    FocusZoomScope zoom(dc, Host().Focus(), "account-card-" + user, rect);
    dc.FillRoundedRect(rect, 24.0f, style::fillFill2);
    dc.StrokeRoundedRect(rect, 24.0f, focused ? 4.0f : 2.0f,
                         focused ? style::borderBorder4 : style::borderBorder1);
    // 官方是纵向 packed 链、整体居中：头像圆 142（图标 66 + 内边距 38×2）→ 26 → 名字 → 4 → 账号类型。
    // 「当前账号」只有当前账号卡上有（官方 `tv_account_type` 对其它账号 gone），链短 38。
    // 卡内动作按钮（tv_account_login）只在卡片聚焦时显示，是视觉提示而不单独拿焦点
    // （issue #70：每张卡只有一个动作，上下键不应进入按钮）。
    const bool showAction = focused;
    const float chainH = 142.0f + 26.0f + 52.0f + (current ? 4.0f + 34.0f : 0.0f) +
                         (showAction ? 26.0f + 60.0f : 0.0f);
    const float top = rect.y + (rect.h - chainH) * 0.5f;
    const Rect avatar{rect.x + (rect.w - 142.0f) * 0.5f, top, 142.0f, 142.0f};
    dc.FillRoundedRect(avatar, 71.0f, style::fillFill2);
    // 官方 `shape_fill_fill2_corners`：圆底还有 1dp `border_border_0` 描边。
    dc.StrokeRoundedRect(avatar, 71.0f, 1.0f, style::borderBorder0);
    IconStyle icon;
    icon.size = 66.0f;
    icon.color = style::textTitle;
    dc.DrawIcon(kIconUser,
                Rect{rect.x + (rect.w - 66.0f) * 0.5f, top + 38.0f, 66.0f, 66.0f}, icon);
    TextStyle name = Text(40.0f, color::textProse, style::weightBold, HAlign::Center,
                          VAlign::Top);
    // 官方 `tv_user_name`：maxWidth 272 + marquee（单行滚动）。这里按 272 宽省略，超长不溢出卡片。
    dc.DrawText(Wide(user),
                Rect{rect.x + (rect.w - 272.0f) * 0.5f, top + 142.0f + 26.0f, 272.0f, 52.0f},
                name);
    if (current)
    {
      TextStyle type = Text(26.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top);
      dc.DrawText(L"当前账号", Rect{rect.x, top + 142.0f + 26.0f + 52.0f + 4.0f, rect.w, 34.0f},
                  type);
    }
    if (showAction)
    {
      // 官方 `tv_account_login`：26sp 白底黑字、圆角 100、220×60（与卡同缩放，不再单独放大/加粗）。
      const Rect button = ActionRect(rect, current);
      dc.FillRoundedRect(button, 50.0f, style::bgTabFocus);
      TextStyle text = Text(26.0f, style::textTitleFix, style::weightRegular, HAlign::Center,
                            VAlign::Middle);
      dc.DrawText(current ? L"退出登录" : L"切换到该账号", button, text);
    }
  }

  void DrawAddCard(IDrawContext& dc, Rect const& rect)
  {
    if (rect.IsEmpty()) return;
    const bool focused = Host().Focus().IsFocused("account-add");
    FocusZoomScope zoom(dc, Host().Focus(), "account-add", rect); // 官方同一套 1.10 缩放
    dc.FillRoundedRect(rect, 24.0f, style::fillFill2);
    // 官方 `item_account_manager` 根背景 `bg_border_24` 对「添加用户」卡同样生效：
    // 常态 2dp border_border_1，聚焦 4dp border_border_4（与账号卡同一套描边规则，issue #70）。
    dc.StrokeRoundedRect(rect, 24.0f, focused ? 4.0f : 2.0f,
                         focused ? style::borderBorder4 : style::borderBorder1);
    // 官方 `iv_add_user` 143×143（`ic_add_video_server`：灰圆底 + 白色加号）→ 48 → 32sp 粗体「添加用户」，
    // 整链 packed 居中。清单里没有那张 mipmap，用同尺寸圆底 + 66sp 加号复现（形状一致、无位图依赖）。
    const float chainH = 143.0f + 48.0f + 44.0f;
    const float top = rect.y + (rect.h - chainH) * 0.5f;
    const Rect circle{rect.x + (rect.w - 143.0f) * 0.5f, top, 143.0f, 143.0f};
    dc.FillRoundedRect(circle, 71.5f, style::fillFill2);
    TextStyle plus = Text(66.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Middle);
    dc.DrawText(L"+", circle, plus);
    TextStyle label = Text(32.0f, style::textTitle, style::weightBold, HAlign::Center,
                           VAlign::Top);
    dc.DrawText(L"添加用户", Rect{rect.x, top + 143.0f + 48.0f, rect.w, 44.0f}, label);
  }

  // 右下角手柄提示条：不可聚焦、无底板（纯展示）；右侧锚定，从右往左排。
  void DrawHintBar(IDrawContext& dc, TextMetrics& tm)
  {
    struct Row
    {
      HintItem item;
      std::wstring label;
      float labelW = 0.0f;
      Rect badge{};
      Rect text{};
    };
    const TextStyle labelStyle =
        Text(26.0f, style::textDesc, style::weightRegular, HAlign::Left, VAlign::Middle,
             Overflow::Clip);
    const HintList hint = HintItems(m_hintState);
    std::vector<Row> rows;
    rows.reserve(hint.count);
    float totalW = 0.0f;
    for (size_t i = 0; i < hint.count; ++i)
    {
      Row row;
      row.item = hint.items[i];
      row.label = row.item.label;
      row.labelW = tm.MeasureText(row.label, labelStyle).w;
      totalW += kHintBadge + kHintBadgeGap + row.labelW;
      rows.push_back(std::move(row));
    }
    if (rows.size() > 1) totalW += kHintItemGap * static_cast<float>(rows.size() - 1);
    const float rowY = kHintBottom - kHintRowH;
    const float badgeY = rowY + (kHintRowH - kHintBadge) * 0.5f;
    float x = kHintRight - totalW;
    for (Row& row : rows)
    {
      row.badge = Rect{x, badgeY, kHintBadge, kHintBadge};
      row.text = Rect{x + kHintBadge + kHintBadgeGap, rowY, row.labelW, kHintRowH};
      x = row.text.Right() + kHintItemGap;
    }
    for (Row const& row : rows)
    {
      char const* asset = nullptr;
      switch (row.item.key)
      {
      case HintKey::A: asset = kAssetGamepadA; break;
      case HintKey::B: asset = kAssetGamepadB; break;
      case HintKey::X: asset = kAssetGamepadX; break;
      case HintKey::Arrows: asset = kAssetGamepadArrows; break;
      }
      auto bitmap = asset ? Asset(Host().Context(), asset) : nullptr;
      if (bitmap)
      {
        dc.DrawBitmap(bitmap, row.badge, Rect{}, 1.0f);
      }
      else
      {
        // 资源缺失（包内缺图/自测替身）时画几何兜底，保证提示条仍可读：
        // 方向用深色圆底 + 官方 icon.ttf 的左右箭头（U+E868）；ABX 用彩色圆 + 白色字母。
        if (row.item.key == HintKey::Arrows)
        {
          dc.FillRoundedRect(row.badge, 20.0f, style::popBg);
          IconStyle arrow;
          arrow.size = 24.0f;
          arrow.color = style::textTitle;
          dc.DrawIcon(L"\uE868", row.badge, arrow);
        }
        else
        {
          const Color fill = row.item.key == HintKey::A   ? Color::FromBytes(0x10, 0x7C, 0x10)
                             : row.item.key == HintKey::B ? Color::FromBytes(0xE8, 0x11, 0x23)
                                                          : Color::FromBytes(0x00, 0x78, 0xD7);
          dc.FillRoundedRect(row.badge, 20.0f, fill);
          wchar_t const* letter = row.item.key == HintKey::A   ? L"A"
                                  : row.item.key == HintKey::B ? L"B"
                                                               : L"X";
          TextStyle glyph = Text(26.0f, style::textTitle, style::weightBold, HAlign::Center,
                                 VAlign::Middle);
          dc.DrawText(letter, row.badge, glyph);
        }
      }
      dc.DrawText(row.label, row.text, labelStyle);
    }
  }

  void RenderDialog(IDrawContext& dc)
  {
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::dialogScrim);
    const Rect& card = m_dialogCardRect;
    if (card.IsEmpty()) return;
    // 官方对话框底是 `bg_pop_1`（不透明 #2F3035）：用 90% 的浮条色会让下面的卡片透出来。
    dc.FillRoundedRect(card, kDialogRadius, style::popBg);
    dc.StrokeRoundedRect(card, kDialogRadius, 2.0f, style::borderBorder1);
    // 官方 `dialog_logout.xml`：24sp 小标题「移除账号」+ 28sp 加粗「确定移除 %s 账号？」，
    // 两枚 26sp / 68 高胶囊按钮（`tv_exit` / `tv_canle`）。按钮未聚焦时没有底色
    // （XML 只配了 `stv_bg_color_focus`），聚焦才是白底黑字 + 1.04 缩放。
    // 矩形全部来自 Layout 存下的成员（与焦点/缩放同一份），这里不重新计算坐标。
    TextStyle caption = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
    dc.DrawText(L"移除账号", m_dialogTitleRect, caption);
    TextStyle hint = Text(28.0f, style::textTitle, style::weightBold, HAlign::Center,
                          VAlign::Middle);
    dc.DrawText(L"确定移除 " + Wide(m_dialogUser) + L" 账号？", m_dialogHintRect, hint);
    const auto drawButton = [&](Rect const& rect, char const* id, wchar_t const* label) {
      const bool focused = Host().Focus().IsFocused(id);
      FocusZoomScope zoom(dc, Host().Focus(), id, rect);
      if (focused) dc.FillRoundedRect(rect, kDialogBtnRadius, style::bgTabFocus);
      TextStyle text = Text(26.0f, focused ? style::textTitleFix : color::textProse, 400.0f,
                            HAlign::Center, VAlign::Middle);
      dc.DrawText(label, rect, text);
    };
    drawButton(m_dialogPrimaryRect, "account-dialog-primary", L"移除");
    drawButton(m_dialogSecondaryRect, "account-dialog-cancel", L"取消");
  }

  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  std::vector<std::string> m_accounts;
  std::string m_current;
  // 本屏当前展示哪个服务器的账号：常规进入 = 当前会话 host；带 ScreenParams["host"] 进入
  // （选服务器复用校验失败后的剩余账号）时是目标服务器。所有列表/增删/切账号操作都按它走。
  std::string m_viewHost;
  bool m_viewingOtherServer = false;
  std::string m_serverName;
  bool m_admin = false;
  bool m_autoFocus = true;
  bool m_dialogOpen = false;
  DialogKind m_dialogKind = DialogKind::Logout;
  std::string m_dialogUser;
  // 每帧 Render 按焦点刷新：非当前账号聚焦时为该账号，驱动顶部提示条与 DebugState。
  std::string m_hintUser;
  bool m_switchBusy = false;
  std::wstring m_status;
  double m_statusSeconds = 0.0;
  Rect m_switchRect{};
  // 单行循环轨道状态：ordinal 是可越界的单调序号，scroll 复用首页横滚的时长/Quint 曲线。
  int m_railOrdinal = 0;
  double m_railClock = 0.0;
  ScrollAnim m_railScroll;
  // A/Enter 短按/长按互斥（框架统一组件，见 OnInput/UpdatePress）。
  LongPressGesture m_press;
  // 对话框布局矩形：Layout 按内容实测高度算一次，RenderDialog 与 AddModal 共用。
  Rect m_dialogCardRect{};
  Rect m_dialogTitleRect{};
  Rect m_dialogHintRect{};
  Rect m_dialogPrimaryRect{};
  Rect m_dialogSecondaryRect{};
  // 右下角提示条状态（Render 按焦点刷新，供 DebugState/自测）。
  HintState m_hintState = HintState::Default;
};

UI_REGISTER_SCREEN("account", AccountScreen, false);

} // namespace
} // namespace ui::screens
