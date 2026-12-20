// SPDX-License-Identifier: AGPL-3.0-or-later
// 账号管理（C# AccountPage）：标题 48sp @96,96；切换服务器胶囊；服务器名/IP；账号卡 320×440。
// 多账号语义对齐官方 AccountManagerActivity：
//   · 添加用户 = 带当前服务器打开登录页，登录成功由登录页重建栈进首页；
//   · 切换账号 = 簿记里有 token 直接换会话，没有则打开登录页重新登；
//   · 退出登录 = 登出接口 + 从本地簿记删除该账号，还有其它账号就留在本页。
// 手势对齐官方 W1：当前账号短按弹退出确认；非当前账号短按直接切换（无 token 进登录页）；
// 长按只对非当前账号弹移除确认，当前账号长按无动作。宿主对「KeyDown 未被屏消费」的 A 会在
// 当帧激活焦点，因此短按/长按互斥状态机放在本屏 OnInput（KeyDown 先消费）+ Frame（按住计时）。
#include "ui/framework/Focus.h"
#include "ui/framework/FocusZoom.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"

#include "Log.h"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ui::screens
{
namespace
{

// 长按阈值：与播放页外挂字幕删除（PlayerScreen 的 800ms）保持同一手柄手感。
// 官方走 Android ViewConfiguration 长按超时（系统值，未在 APK 写死），这里取项目既有的防误触值。
constexpr double kLongPressSeconds = 0.8;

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

// 焦点 id → 账号名：卡片 `account-card-<user>` 与卡内动作按钮 `account-action-<user>` 都算。
// 其它焦点（添加用户卡、切换服务器、对话框按钮）返回空串。
std::string AccountFromFocusId(std::string const& focusedId)
{
  static constexpr std::string_view kCardPrefix = "account-card-";
  static constexpr std::string_view kActionPrefix = "account-action-";
  if (focusedId.rfind(kCardPrefix, 0) == 0)
    return focusedId.substr(kCardPrefix.size());
  if (focusedId.rfind(kActionPrefix, 0) == 0)
    return focusedId.substr(kActionPrefix.size());
  return {};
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
    if (!m_current.empty() &&
        std::find(m_accounts.begin(), m_accounts.end(), m_current) == m_accounts.end())
      m_accounts.insert(m_accounts.begin(), m_current);
    FnTv::Log("UI 账号：host=%s current=%s accounts=%zu", m_viewHost.c_str(), m_current.c_str(),
              m_accounts.size());
    m_serverName.clear();
    m_admin = false;
    m_dialogOpen = false;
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
    if (!m_current.empty() &&
        std::find(m_accounts.begin(), m_accounts.end(), m_current) == m_accounts.end())
      m_accounts.insert(m_accounts.begin(), m_current);
    m_autoFocus = true;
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
    m_pressArmed = false;
    m_pressLongFired = false;
    m_pressUser.clear();
    m_pressHeld = 0.0;
  }

  void Frame(ScreenContext&, double dtSeconds) override
  {
    UpdatePress(dtSeconds);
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

    m_accountRects.clear();
    // 官方 `activity_account_manager.xml` + `item_account_manager.xml`：卡 320×440、
    // 列表内边距 96/40/96/80，5 列（5×320 + 4×32 = 1728 = 1824-96）。
    // 顺序是 [添加用户, 账号…]：adapter 第 0 项是 String（添加用户），
    // 进入时 `setSelectedPositionSmooth(1)` 选中的是第一个账号。
    const float cardW = 320.0f;
    const float cardH = 440.0f;
    const float gapX = 32.0f;
    const float gapY = 40.0f;
    const auto cardRect = [&](size_t slot) {
      return Rect{96.0f + static_cast<float>(slot % 5) * (cardW + gapX),
                  355.0f + static_cast<float>(slot / 5) * (cardH + gapY), cardW, cardH};
    };
    m_addRect = cardRect(0);
    // 官方卡片聚焦缩放：`AbstractC1454ik0.G()` → `C1865nb0(1)` = `lb_focus_zoom_factor_small`
    // = 109.99756% ≈ 1.10，150ms AccelerateDecelerate（与我们 FocusManager 的缩放同一条曲线）。
    Host().Focus().Add("account-add", m_addRect, true, [this]() { AddAccount(); }, {}, -1.0f, {},
                       false, style::focusZoomSmall);
    for (size_t i = 0; i < m_accounts.size(); ++i)
    {
      const Rect rect = cardRect(i + 1);
      m_accountRects.push_back(rect);
      const std::string user = m_accounts[i];
      Host().Focus().Add("account-card-" + user, rect, true, [this, user]() { Activate(user); },
                         {}, -1.0f, {}, false, style::focusZoomSmall);
      // 官方 `tv_account_login`：只在卡片聚焦时显示的动作按钮（当前账号「退出登录」/其它「切换到该账号」）。
      // 注册成卡片的子项 —— 卡片聚焦时 DOWN 进入；子项有焦点时父项 IsFocused 仍为 true，卡片不会闪。
      if (Host().Focus().IsFocused("account-card-" + user))
      {
        Host().Focus().AddChild("account-action-" + user, ActionRect(rect, user == m_current),
                                "account-card-" + user, [this, user]() { Activate(user); },
                                -1.0f, style::focusZoomSmall);
      }
    }
    // 进入时把焦点落在当前账号卡上（官方 `rlUserList.requestFocus()` + 选中第 1 位）。
    // 账号列表是异步填充的，所以等它至少有一张卡再落焦点。
    if (m_autoFocus && !m_accounts.empty())
    {
      m_autoFocus = false;
      const std::string current =
          std::find(m_accounts.begin(), m_accounts.end(), m_current) != m_accounts.end()
              ? m_current
              : m_accounts.front();
      Host().Focus().SetFocusById("account-card-" + current);
    }

    if (m_dialogOpen)
    {
      // 官方 `dialog_logout.xml`：534 宽、24 圆角、2dp #26FFFFFF；两枚 26sp / 68 高胶囊按钮，
      // 聚焦才白底 + 1.04 缩放（ZOOM_FACTOR_XXSMALL），默认焦点在「移除」。
      const Rect card = DialogRect();
      m_dialogPrimaryRect = Rect{card.x + 32.0f, card.y + 200.0f, card.w - 64.0f, 68.0f};
      m_dialogSecondaryRect = Rect{card.x + 32.0f, card.y + 274.0f, card.w - 64.0f, 68.0f};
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
    // 焦点在「非当前账号」卡/按钮上时，服务器行右侧显示官方操作提示（当前账号不显示）。
    const std::string focusedUser = AccountFromFocusId(Host().Focus().FocusedId());
    m_hintUser = (!focusedUser.empty() && focusedUser != m_current) ? focusedUser : std::string();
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
      dc.DrawText(L"长按【OK 键】移除账号", Rect{1000.0f, 222.0f, 774.0f, 52.0f}, hint);
    }

    for (size_t i = 0; i < m_accountRects.size() && i < m_accounts.size(); ++i)
      DrawAccountCard(dc, m_accounts[i], m_accountRects[i]);
    DrawAddCard(dc, m_addRect);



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
    // A/Enter 的短按/长按互斥状态机（对齐官方 W1.f 短按 / W1.a 长按）。
    // KeyDown 先于焦点激活到达本屏（host 对未消费的 KeyDown 会当帧 ActivateFocus），
    // 因此卡片上的 KeyDown 必须消费并自行在 KeyUp 补发短按，否则长按判定会被短按激活吞掉。
    if (ev.key == Key::A || ev.key == Key::Enter)
    {
      // KeyUp 的复位无条件执行：长按到点可能已在 Frame 里弹出对话框（m_dialogOpen 变 true），
      // 不能再被下面的「无对话框」门控跳过，否则按压状态会残留到下一次按键。
      if (ev.kind == InputKind::KeyUp && m_pressArmed)
      {
        const std::string pressed = m_pressUser;
        const bool longFired = m_pressLongFired;
        m_pressArmed = false;
        m_pressLongFired = false;
        m_pressUser.clear();
        m_pressHeld = 0.0;
        // 长按已在到点时立即执行（或当前账号长按被官方语义吞掉），抬手不得再补短按。
        if (!longFired && !m_dialogOpen) Activate(pressed);
        return true;
      }
      if (ev.kind == InputKind::KeyDown)
      {
        // 一次按压还没收到配对 KeyUp：系统重复 DOWN、或 InputSource 在 1500ms 后因 KeyUp 丢失
        // 过期重放的 DOWN，都必须吞掉。否则长按已弹出模态框时，重放 DOWN 会因本屏不消费而落到
        // host 的 ActivateFocus，在用户未二次确认前误触「移除/退出」主按钮。
        if (m_pressArmed) return true;
        if (!m_dialogOpen)
        {
          const std::string user = AccountFromFocusId(Host().Focus().FocusedId());
          if (!user.empty())
          {
            // 锁定按下时的目标：按住期间焦点变化也不改写删除/切换对象。
            m_pressUser = user;
            m_pressHeld = 0.0;
            m_pressArmed = true;
            m_pressLongFired = false;
            return true;
          }
        }
        // 对话框打开且是上一按压已结束后的全新 DOWN：不消费，交给 host 激活模态主按钮。
      }
    }
    // X 是我们自加的手柄快捷入口（官方无 X 手势，遥控器也没有该键）：只对非当前账号打开
    // 移除框。当前账号的正确出口是短按 → Logout（成对清会话+删簿记），不能用只删簿记的 Remove。
    if (!m_dialogOpen && ev.kind == InputKind::KeyDown && ev.key == Key::X)
    {
      const std::string user = AccountFromFocusId(Host().Focus().FocusedId());
      if (!user.empty())
      {
        if (user != m_current) OpenDialog(DialogKind::Remove, user);
        return true;
      }
    }
    return false;
  }

  // 按住计时由帧推进（而非墙钟睡眠）：离线自测可用一次大 dt 确定性触发长按。
  // 按压态保留到配对 KeyUp（见 OnInput）：armed 期间 InputSource 因 1500ms 丢 UP 过期而重放的
  // DOWN 也必须被吞，否则会在用户仍按住时落到 host 的 ActivateFocus 误确认破坏性对话框。
  void UpdatePress(double dtSeconds)
  {
    if (!m_pressArmed || m_pressLongFired || m_dialogOpen) return;
    m_pressHeld += dtSeconds;
    if (m_pressHeld < kLongPressSeconds) return;
    m_pressLongFired = true;
    const std::string user = m_pressUser;
    if (user.empty()) return;
    FnTv::Log("UI 账号：长按 %s（当前=%s）", user.c_str(), m_current.c_str());
    // 官方 W1.a：非当前账号弹移除确认（确认只删本地簿记）；当前账号长按无动作，
    // 仅靠 longFired 吞掉本次抬手，避免又触发短按 Logout。
    if (user != m_current) OpenDialog(DialogKind::Remove, user);
  }

  bool OnBack(ScreenContext&) override
  {
    if (!m_dialogOpen) return false;
    CloseDialog();
    return true;
  }

  std::string DebugState() const override
  {
    // m_hintUser 由 Render 按当前焦点刷新：仅当焦点在非当前账号卡/按钮上时为该账号。
    const char* kind = m_dialogKind == DialogKind::Remove ? "remove" : "logout";
    return "accounts=" + std::to_string(m_accounts.size()) + " current=" + m_current +
           " server=" + m_serverName + " admin=" + (m_admin ? "1" : "0") +
           " dialog=" + (m_dialogOpen ? "1" : "0") + " kind=" + kind + " dlguser=" +
           m_dialogUser + " hint=" + m_hintUser + " armed=" + (m_pressArmed ? "1" : "0") +
           " longfired=" + (m_pressLongFired ? "1" : "0");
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
    if (user == m_current)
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
    // 官方 LogoutDialog 是独立 Dialog 窗口：打开后账号卡不可聚焦，B 只关对话框。
    Host().Focus().PushModal("account-confirm");
    Host().Focus().SetFocusById("account-dialog-primary");
  }

  void CloseDialog()
  {
    m_dialogOpen = false;
    Host().Focus().PopModal();
    if (!m_dialogUser.empty()) Host().Focus().SetFocusById("account-card-" + m_dialogUser);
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
      Host().Focus().SetFocusById("account-card-" + m_accounts.front());
    else
      Host().Focus().SetFocusById("account-add");
  }

  void ShowStatus(std::wstring text)
  {
    m_status = std::move(text);
    m_statusSeconds = 0.0;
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
    const bool current = (user == m_current);
    const bool focused = Host().Focus().IsFocused("account-card-" + user);
    const bool actionFocused = Host().Focus().IsFocused("account-action-" + user);
    // 官方 `C1951ob0`：聚焦时整卡（含边框）放到 1.10，150ms AccelerateDecelerate。
    FocusZoomScope zoom(dc, Host().Focus(), "account-card-" + user, rect);
    dc.FillRoundedRect(rect, 24.0f, style::fillFill2);
    dc.StrokeRoundedRect(rect, 24.0f, focused ? 4.0f : 2.0f,
                         focused ? style::borderBorder4 : style::borderBorder1);
    // 官方是纵向 packed 链、整体居中：头像圆 142（图标 66 + 内边距 38×2）→ 26 → 名字 → 4 → 账号类型。
    // 「当前账号」只有当前账号卡上有（官方 `tv_account_type` 对其它账号 gone），链短 38。
    const bool showAction = focused; // 卡片聚焦（或卡内按钮聚焦）时才出现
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
      // 官方 `tv_account_login`：26sp 白底黑字、圆角 100、220×60。按钮自己聚焦时加粗并放大 1.10。
      const Rect button = ActionRect(rect, current);
      FocusZoomScope actionZoom(dc, Host().Focus(), "account-action-" + user, button);
      dc.FillRoundedRect(button, 50.0f, style::bgTabFocus);
      TextStyle text = Text(26.0f, style::textTitleFix,
                            actionFocused ? style::weightBold : style::weightRegular,
                            HAlign::Center, VAlign::Middle);
      dc.DrawText(current ? L"退出登录" : L"切换到该账号", button, text);
    }
  }

  void DrawAddCard(IDrawContext& dc, Rect const& rect)
  {
    if (rect.IsEmpty()) return;
    const bool focused = Host().Focus().IsFocused("account-add");
    FocusZoomScope zoom(dc, Host().Focus(), "account-add", rect); // 官方同一套 1.10 缩放
    dc.FillRoundedRect(rect, 24.0f, style::fillFill2);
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

  static Rect DialogRect() { return Rect{(kDesignWidth - 534.0f) * 0.5f, 330.0f, 534.0f, 420.0f}; }

  void RenderDialog(IDrawContext& dc)
  {
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::dialogScrim);
    const Rect card = DialogRect();
    // 官方对话框底是 `bg_pop_1`（不透明 #2F3035）：用 90% 的浮条色会让下面的卡片透出来。
    dc.FillRoundedRect(card, 24.0f, style::popBg);
    dc.StrokeRoundedRect(card, 24.0f, 2.0f, style::borderBorder1);
    // 官方 `dialog_logout.xml`：24sp 小标题「移除账号」+ 28sp 加粗「确定移除 %s 账号？」，
    // 两枚 26sp / 68 高胶囊按钮（`tv_exit` / `tv_canle`）。按钮未聚焦时没有底色
    // （XML 只配了 `stv_bg_color_focus`），聚焦才是白底黑字 + 1.04 缩放。
    TextStyle caption = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top);
    dc.DrawText(L"移除账号", Rect{card.x, card.y + 32.0f, card.w, 34.0f}, caption);
    TextStyle hint = Text(28.0f, style::textTitle, style::weightBold, HAlign::Center,
                          VAlign::Top);
    dc.DrawText(L"确定移除 " + Wide(m_dialogUser) + L" 账号？",
                Rect{card.x + 32.0f, card.y + 96.0f, card.w - 64.0f, 44.0f}, hint);
    const auto drawButton = [&](Rect const& rect, char const* id, wchar_t const* label) {
      const bool focused = Host().Focus().IsFocused(id);
      FocusZoomScope zoom(dc, Host().Focus(), id, rect);
      if (focused) dc.FillRoundedRect(rect, 50.0f, style::bgTabFocus);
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
  std::vector<Rect> m_accountRects;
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
  Rect m_addRect{};
  // A/Enter 按住互斥状态机（见 OnInput/UpdatePress）。
  std::string m_pressUser;
  double m_pressHeld = 0.0;
  bool m_pressArmed = false;
  bool m_pressLongFired = false;
  Rect m_dialogPrimaryRect{};
  Rect m_dialogSecondaryRect{};
};

UI_REGISTER_SCREEN("account", AccountScreen, false);

} // namespace
} // namespace ui::screens
