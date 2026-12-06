// SPDX-License-Identifier: AGPL-3.0-or-later
// 账号管理（C# AccountPage）：标题 48sp @96,96；切换服务器胶囊；服务器名/IP；账号卡 320×440。
// 差异：C# 的长按 OK 退出在纯 CoreWindow 宿主里拿不到 A 长按，改成可聚焦的「退出登录」按钮
// 并移除账号确认框；账号切换缺 token（契约 IAccountBook 只列用户名）。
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

#include <chrono>
#include <algorithm>
#include <memory>
#include <string>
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

class AccountScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "account"; }
  char const* DebugName() const override { return "账号管理"; }
  // 官方进入时焦点在账号网格（选中第一个账号），不是「切换服务器」。
  std::string_view InitialFocusId() const override { return {}; }

  void OnEnter(ScreenContext& ctx, ScreenParams const&) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_accounts = ctx.accounts.List(ctx.session.Host());
    m_current = ctx.session.User();
    // 用 dev-session 免登录进来的账号不在 AccountStore 里，但它是当前账号，卡片必须显示。
    if (!m_current.empty() &&
        std::find(m_accounts.begin(), m_accounts.end(), m_current) == m_accounts.end())
      m_accounts.insert(m_accounts.begin(), m_current);
    FnTv::Log("UI 账号：current=%s accounts=%zu", m_current.c_str(), m_accounts.size());
    m_serverName.clear();
    m_admin = false;
    m_dialogOpen = false;
    m_error.clear();
    m_status.clear();

    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string host = ctx.session.Host();
    ctx.vod.GetServerConfigAsync(host, [this, queue, token, epoch](ApiResult result,
                                                                  std::string name) {
      queue->Post(0, [this, token, epoch, result, name = std::move(name)]() {
        if (!token->alive || epoch != m_epoch) return;
        if (result.transportOk && result.code == 0) m_serverName = name;
      });
    });
    ctx.vod.GetUserInfoAsync([this, queue, token, epoch](ApiResult result, UserInfo info) {
      queue->Post(0, [this, token, epoch, result, info]() {
        if (!token->alive || epoch != m_epoch) return;
        if (result.transportOk && result.code == 0)
        {
          m_admin = info.admin;
          if (!info.username.empty()) m_current = info.username;
        }
      });
    });
    FnTv::Log("UI 账号：进入（%zu 个账号，当前 %s）", m_accounts.size(), m_current.c_str());
  }

  void OnLeave(ScreenContext& ctx) override
  {
    (void)ctx;
    if (m_token) m_token->alive = false;
    ++m_epoch;
  }

  void Frame(ScreenContext&, double dtSeconds) override
  {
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
        m_serverName.empty() ? HostLabel(Host().Context().session.Host()) : Wide(m_serverName);
    dc.DrawText(serverLabel, Rect{96.0f, 222.0f, 900.0f, 52.0f}, server);
    const float nameWidth = dc.MeasureText(serverLabel, server).w;
    TextStyle ip = Text(36.0f, style::textDesc);
    dc.DrawText(HostLabel(Host().Context().session.Host()),
                Rect{96.0f + nameWidth + 10.0f, 222.0f, 1200.0f, 52.0f}, ip);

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
    // 官方账号卡是「长按 OK 退出登录」（strings.long_press_ok_exit）。
    // A/Enter 的短按仍走正常激活（切换账号），按住 ≥800ms 才当长按。
    if (!m_dialogOpen && (ev.key == Key::A || ev.key == Key::Enter) &&
        Host().Focus().FocusedId().rfind("account-card-", 0) == 0)
    {
      if (ev.kind == InputKind::KeyDown)
      {
        m_pressStart = std::chrono::steady_clock::now();
        m_pressing = true;
        return false;
      }
      if (ev.kind == InputKind::KeyUp && m_pressing)
      {
        m_pressing = false;
        const auto held = std::chrono::steady_clock::now() - m_pressStart;
        if (std::chrono::duration_cast<std::chrono::milliseconds>(held).count() >= 800)
        {
          FnTv::Log("UI 账号：长按 OK → 打开账号对话框");
          OpenDialog(DialogKind::Remove, m_current);
          return true;
        }
      }
      return false;
    }
    if (!m_dialogOpen && ev.kind == InputKind::KeyDown && ev.key == Key::X)
    {
      const std::string& focused = Host().Focus().FocusedId();
      const std::string prefix = "account-card-";
      if (focused.rfind(prefix, 0) == 0)
      {
        OpenDialog(DialogKind::Remove, focused.substr(prefix.size()));
        return true;
      }
    }
    return false;
  }

  bool OnBack(ScreenContext&) override
  {
    if (!m_dialogOpen) return false;
    CloseDialog();
    return true;
  }

  std::string DebugState() const override
  {
    return "accounts=" + std::to_string(m_accounts.size()) + " current=" + m_current +
           " server=" + m_serverName + " admin=" + (m_admin ? "1" : "0") +
           " dialog=" + (m_dialogOpen ? "1" : "0");
  }

private:
  // 账号页的三种确认（官方只有 LogoutDialog 一种视觉，这里复用到移除）
  enum class DialogKind
  {
    Logout,
    Switch,
    Remove,
  };

  void AddAccount()
  {
    // 官方「添加用户」卡走 `ScanDeviceActivity`（同服务器再登一个账号，不换服务器）；
    // 我们的登录页承担同一职责，但会替换当前会话，所以先给明确提示而不是静默失败。
    ShowStatus(L"添加账号：请退出后在登录页登录第二个账号");
  }

  // 官方：卡片或卡片内按钮激活 → LogoutDialog（当前账号）/ 切换确认（其它账号）。
  void Activate(std::string const& user)
  {
    OpenDialog(user == m_current ? DialogKind::Logout : DialogKind::Switch, user);
  }

  void OpenDialog(DialogKind kind, std::string const& user)
  {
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
      case DialogKind::Switch: SwitchAccount(user); break;
      case DialogKind::Remove: RemoveAccount(user); break;
    }
  }

  // 官方「切换到该账号」：簿记里有该账号 token 就直接换会话，否则引导重新登录
  // （`W1.f` 里 token 为空走 `G()` = 扫码/登录页）。
  void SwitchAccount(std::string const& user)
  {
    const std::string host = Host().Context().session.Host();
    const std::string token = Host().Context().accounts.TokenFor(host, user);
    if (token.empty())
    {
      ShowStatus(L"该账号需要重新登录（本机没有它的登录凭据）");
      FnTv::Log("UI 账号：切换 %s 失败（簿记无 token）", user.c_str());
      return;
    }
    Host().Context().session.Set(host, user, token);
    FnTv::Log("UI 账号：已切换到 %s", user.c_str());
    Host().Nav().Replace("home", ScreenParams{});
  }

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
        Host().Context().session.ClearToken();
        FnTv::Log("UI 账号：已退出登录，回登录页");
        Host().Nav().Replace("login", ScreenParams{});
      });
    });
  }

  void RemoveAccount(std::string const& user)
  {
    if (user.empty()) return;
    Host().Context().accounts.Remove(Host().Context().session.Host(), user);
    m_accounts = Host().Context().accounts.List(Host().Context().session.Host());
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
  std::string m_serverName;
  bool m_admin = false;
  bool m_autoFocus = true;
  bool m_dialogOpen = false;
  DialogKind m_dialogKind = DialogKind::Logout;
  std::string m_dialogUser;
  std::wstring m_status;
  double m_statusSeconds = 0.0;
  std::string m_error;
  Rect m_switchRect{};
  Rect m_addRect{};
  std::chrono::steady_clock::time_point m_pressStart{};
  bool m_pressing = false;
  Rect m_dialogPrimaryRect{};
  Rect m_dialogSecondaryRect{};
};

UI_REGISTER_SCREEN("account", AccountScreen, false);

} // namespace
} // namespace ui::screens
