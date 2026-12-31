// SPDX-License-Identifier: AGPL-3.0-or-later
// 登录屏（C# LoginPage）：mDNS 服务器列表入口 + 扫码登录（两步）+ 账号密码。
// 布局照 LoginPage.xaml：顶栏 96/60、tab 194/96、扫码区 330、账号面板 330（540 宽）。
#include "ui/framework/Focus.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/AssetView.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/TextEditBox.h"

#include "Log.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace ui::screens
{
namespace
{

// 隐私政策入口（issue #81）：底部一行提示的几何（设计稿 v2：y=1018..1064，整行居中；
// 链接带左右 10 内边距，聚焦底色是圆角 8 的 fillFill3）。
constexpr float kPrivacyRowTop = 1018.0f;
constexpr float kPrivacyGap = 4.0f;
constexpr float kPrivacyLinkPadX = 10.0f;

class LoginScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "login"; }
  char const* DebugName() const override { return "登录"; }
  std::string_view InitialFocusId() const override { return m_initialFocus; }

  void OnEnter(ScreenContext& ctx, ScreenParams const& params) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_initialFocus.clear();
    m_host.clear();
    m_serverName.clear();
    m_qrState = QrState::Idle;
    m_matrix = QrMatrix{};
    m_ticket.clear();
    m_status.clear();
    m_loginStatus.clear();
    m_pollInFlight = false;
    m_age = 0.0;
    m_pollTimer = 0.0;
    m_tab = Tab::Qr;

    m_user.Configure(&ctx.textInput, L"", [this]() { m_loginStatus.clear(); },
                     [this](TextInputCloseReason reason) { OnFieldClosed(0, reason); });
    m_pass.Configure(&ctx.textInput, L"", [this]() { m_loginStatus.clear(); },
                     [this](TextInputCloseReason reason) { OnFieldClosed(1, reason); });
    m_pass.SetPassword(true);

    std::string host = params.Get("host");
    if (host.empty()) host = ctx.session.Host();
    if (host.empty())
    {
      m_needServerList = true;
      m_initialFocus = "login-select";
      FnTv::Log("UI 登录：无可用服务器，先进入选择服务器页");
      return;
    }
    SetHost(ctx, host);
  }

  void OnLeave(ScreenContext& ctx) override
  {
    if (m_editing == 0) m_user.EndEdit(false);
    if (m_editing == 1) m_pass.EndEdit(false);
    m_editing = -1;
    if (!m_ticket.empty() && !m_host.empty()) ctx.vod.CancelQrLoginAsync(m_host, m_ticket);
    m_ticket.clear();
    if (m_token) m_token->alive = false;
    ++m_epoch;
  }

  void Frame(ScreenContext& ctx, double dtSeconds) override
  {
    m_blink += dtSeconds;

    if (Pending().valid)
    {
      PendingServer pending = TakePendingServer();
      // issue #61：选中的服务器在簿记里有最近登录账号的 token 时，先校验复用（对齐官方
      // ConnectDeviceActivity）；校验屏压在登录页上，失效/取消仍可回到登录流程。
      if (BeginServerCredentialCheck(Host(), pending))
        return;
      // 来源屏（服务器列表/添加服务器）已带 /sys/config 校验过的名字，SetHost 不再重复请求。
      SetHost(ctx, pending.host, pending.name);
    }

    if (m_needServerList)
    {
      m_needServerList = false;
      if (m_host.empty() && !Host().Nav().InTransition())
        Host().Nav().Push("server-list", ScreenParams{});
    }

    if (m_host.empty())
    {
      m_initialFocus = "login-select";
      return;
    }

    // 账号 tab 编辑中按遮挡区上移：只保证当前输入框完整可见（键盘顶边 y=636）。
    m_accountShift = 0.0;
    if (m_tab == Tab::Account && m_editing >= 0)
    {
      const Rect occluded = m_editing == 0 ? m_user.Occluded() : m_pass.Occluded();
      float occludedTop = m_forcedOccludedTop;
      if (!occluded.IsEmpty()) occludedTop = occluded.y;
      if (occludedTop >= 0.0f)
      {
        const float baseBottom = 330.0f + (m_editing == 0 ? 82.0f + 88.0f : 252.0f + 88.0f);
        m_accountShift = std::max(0.0f, baseBottom + 24.0f - occludedTop);
      }
    }

    if (m_qrState == QrState::Ready)
    {
      m_age += dtSeconds;
      m_pollTimer += dtSeconds;
      if (m_age > static_cast<double>(m_expiresInSec) + 10.0)
      {
        FnTv::Log("UI 登录：登录码超过 %d 秒，本地兜底换码", m_expiresInSec);
        ctx.vod.CancelQrLoginAsync(m_host, m_ticket);
        StartQr(ctx);
      }
      else if (m_pollTimer >= 1.0 && !m_pollInFlight)
      {
        m_pollTimer = 0.0;
        PollQr(ctx);
      }
    }
  }

  void Layout(ScreenContext& ctx, TextMetrics& tm, Size) override
  {
    (void)ctx;
    if (m_host.empty())
    {
      m_selectRect = Rect{(kDesignWidth - 540.0f) * 0.5f, 520.0f, 540.0f, 88.0f};
      Host().Focus().Add("login-select", m_selectRect, true,
                         [this]() { m_needServerList = true; }, {}, 40.0f);
      LayoutPrivacy(tm);
      return;
    }

    // 顶栏
    m_switchRect = Rect{kDesignWidth - 96.0f - 264.0f, 60.0f, 264.0f, 80.0f};
    Host().Focus().Add("login-switch", m_switchRect, true,
                       [this]() { Host().Nav().Push("server-list", ScreenParams{}); }, {}, 40.0f);

    // tab 容器：按文字宽度 + 左右 52 内边距
    TextStyle tabStyle = Text(32.0f, style::textDesc, style::weightSemiBold);
    const float qrTextW = tm.MeasureText(L"扫码登录", tabStyle).w;
    const float accountTextW = tm.MeasureText(L"账号密码登录", tabStyle).w;
    const float qrW = qrTextW + 104.0f;
    const float accountW = accountTextW + 104.0f;
    const float containerW = qrW + accountW + 24.0f;
    m_tabHostRect = Rect{(kDesignWidth - containerW) * 0.5f, 194.0f, containerW, 96.0f};
    m_tabQrRect = Rect{m_tabHostRect.x + 12.0f, 202.0f, qrW, 80.0f};
    m_tabAccountRect = Rect{m_tabQrRect.Right(), 202.0f, accountW, 80.0f};
    Host().Focus().Add("login-tab-qr", m_tabQrRect, true, [this]() { SwitchTab(Tab::Qr); }, {},
                       40.0f);
    Host().Focus().Add("login-tab-account", m_tabAccountRect, true,
                       [this]() { SwitchTab(Tab::Account); }, {}, 40.0f);

    if (m_tab == Tab::Qr)
    {
      m_qrRect = Rect{1246.0f, 405.0f, 560.0f, 560.0f};
      m_retryRect = Rect{m_qrRect.x + (m_qrRect.w - 240.0f) * 0.5f,
                         m_qrRect.y + m_qrRect.h * 0.5f + 48.0f, 240.0f, 64.0f};
      if (m_qrState == QrState::Error)
        Host().Focus().Add("login-retry", m_retryRect, true, [this]() { StartQr(Host().Context()); },
                           {}, 32.0f);
      LayoutPrivacy(tm);
      return;
    }

    // 账号面板（330 起）：编辑中按遮挡区上移，只保证当前输入框完整可见
    const float panelTop = 330.0f - m_accountShift;
    m_userRect = Rect{(kDesignWidth - 540.0f) * 0.5f, panelTop + 82.0f, 540.0f, 88.0f};
    m_passRect = Rect{(kDesignWidth - 540.0f) * 0.5f, panelTop + 252.0f, 520.0f, 88.0f};
    m_eyeRect = Rect{m_passRect.Right() + 20.0f, m_passRect.y, 88.0f, 88.0f};
    m_submitRect = Rect{(kDesignWidth - 540.0f) * 0.5f, panelTop + 380.0f, 540.0f, 88.0f};

    Host().Focus().Add("login-user", m_userRect, true, [this]() { BeginField(0); }, {}, 12.0f);
    Host().Focus().Add("login-pass", m_passRect, true, [this]() { BeginField(1); }, {}, 12.0f);
    Host().Focus().Add("login-eye", m_eyeRect, true,
                       [this]() { m_passwordVisible = !m_passwordVisible; }, {}, 16.0f);
    Host().Focus().Add("login-submit", m_submitRect, true, [this]() { SubmitPassword(); }, {},
                       12.0f);
    LayoutPrivacy(tm);
  }

  // 隐私政策入口（issue #81）：底部一行「登录即表示你已阅读并同意《隐私政策》」，整行居中，
  // 链接独立可聚焦，A 进原生隐私页（不嵌网页/不跳浏览器）。账号 tab 编辑时表单上移，这行固定
  // 在屏幕底不动；扫码 tab 状态行底 y≈1017，提示行 y=1018 起。没有服务器（首启）时也显示，
  // 因为那正是用户第一次填写/选择服务器之前。
  void LayoutPrivacy(TextMetrics& tm)
  {
    const float leadW = tm.MeasureText(L"登录即表示你已阅读并同意", PrivacyLeadStyle()).w;
    const float linkTextW = tm.MeasureText(L"《隐私政策》", PrivacyLinkStyle(false)).w;
    const float linkW = linkTextW + kPrivacyLinkPadX * 2.0f;
    const float totalW = leadW + kPrivacyGap + linkW;
    const float startX = (kDesignWidth - totalW) * 0.5f;
    m_privacyLeadX = startX;
    m_privacyLeadW = leadW;
    m_privacyRect = Rect{startX + leadW + kPrivacyGap, kPrivacyRowTop + 5.0f, linkW, 36.0f};
    Host().Focus().Add("login-privacy", m_privacyRect, true,
                       [this]() { Host().Nav().Push("privacy"); }, {}, -1.0f);
  }


  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent1);

    DrawLogo(dc);

    if (m_host.empty())
    {
      TextStyle title = Text(44.0f, style::textTitle, style::weightBold, HAlign::Center,
                            VAlign::Middle);
      dc.DrawText(L"请选择影视服务器", Rect{0.0f, 380.0f, kDesignWidth, 60.0f}, title);
      TextStyle hint = Text(style::fontDesc28, style::textDesc, 400.0f, HAlign::Center,
                            VAlign::Middle);
      dc.DrawText(L"局域网自动发现失败时，可手动添加服务器", Rect{0.0f, 446.0f, kDesignWidth, 40.0f},
                  hint);
      DrawPill(dc, m_selectRect, L"选择服务器", Host().Focus().IsFocused("login-select"), false,
               32.0f);
      DrawPrivacyFooter(dc);
      return;
    }

    DrawTopBar(dc);
    DrawTabs(dc);

    if (m_tab == Tab::Qr) DrawQr(dc);
    else DrawAccount(dc);
    DrawPrivacyFooter(dc);
  }

  std::wstring InputText() const override
  {
    if (m_editing == 0) return m_user.Text();
    if (m_editing == 1) return m_pass.Text();
    return {};
  }

  bool Editing() const override { return m_editing >= 0; }
  void DebugInjectOccluded(float topY) override { m_forcedOccludedTop = topY; }

  std::string DebugState() const override
  {
    std::string state = "host=" + m_host + " tab=" + (m_tab == Tab::Qr ? "qr" : "account") +
                        " qr=" + std::to_string(static_cast<int>(m_qrState));
    if (m_matrix.size > 0) state += " matrix=" + std::to_string(m_matrix.size);
    if (!m_editingText.empty()) state += " edit=" + m_editingText;
    state += " shift=" + std::to_string(static_cast<int>(m_accountShift));
    return state;
  }

private:
  enum class Tab
  {
    Qr,
    Account,
  };
  enum class QrState
  {
    Idle,
    Loading,
    Ready,
    Error,
  };

  bool CaretVisible() const { return m_blink < 0.5; }

  void SetHost(ScreenContext& ctx, std::string host, std::string knownName = {})
  {
    host = NormalizeScreenHost(std::move(host));
    if (host.empty()) return;
    m_host = std::move(host);
    m_needServerList = false;
    m_initialFocus = "login-tab-qr";
    m_serverName = std::move(knownName);
    m_qrState = QrState::Idle;

    if (m_serverName.empty())
    {
      auto token = m_token;
      const unsigned epoch = m_epoch;
      MessageQueue* queue = &Host().Messages();
      const std::string requestHost = m_host;
      ctx.vod.GetServerConfigAsync(requestHost, [this, queue, token, epoch, requestHost](
                                                    ApiResult result, std::string name) {
        queue->Post(0, [this, token, epoch, requestHost, result, name = std::move(name)]() {
          if (!token->alive || epoch != m_epoch || requestHost != m_host) return;
          if (result.transportOk && result.code == 0 && !name.empty()) m_serverName = name;
        });
      });
    }

    FnTv::Log("UI 登录：服务器 %s（%s）", m_host.c_str(), m_serverName.c_str());
    StartQr(ctx);
  }

  void StartQr(ScreenContext& ctx)
  {
    if (m_host.empty()) return;
    m_qrState = QrState::Loading;
    m_matrix = QrMatrix{};
    m_ticket.clear();
    m_status.clear();
    m_age = 0.0;
    m_pollTimer = 0.0;
    m_pollInFlight = false;
    ++m_qrSeq;
    const unsigned seq = m_qrSeq;
    const std::string host = m_host;

    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.BeginQrLoginAsync(host, [this, queue, token, epoch, seq, host](ApiResult result,
                                                                           QrTicket ticket) {
      queue->Post(0, [this, token, epoch, seq, host, result, ticket = std::move(ticket)]() {
        if (!token->alive || epoch != m_epoch || seq != m_qrSeq || host != m_host) return;
        if (!result.transportOk || result.code != 0 || ticket.qrText.empty())
        {
          m_qrState = QrState::Error;
          m_status = L"二维码加载失败";
          FnTv::Log("UI 登录：生成二维码失败（transport=%d code=%d）", result.transportOk ? 1 : 0,
                    result.code);
          return;
        }
        m_ticket = ticket.ticketId;
        m_expiresInSec = ticket.expiresInSec > 0 ? ticket.expiresInSec : 120;
        m_matrix = Host().Context().services.Qr().Encode(ticket.qrText);
        m_qrState = m_matrix.size > 0 ? QrState::Ready : QrState::Error;
        m_status = m_qrState == QrState::Ready ? L"请用飞牛 App 扫描二维码" : L"二维码生成失败";
        m_age = 0.0;
        m_pollTimer = 0.0;
        FnTv::Log("UI 登录：二维码就绪（ticket=%s，%dx%d）", m_ticket.c_str(), m_matrix.size,
                  m_matrix.size);
      });
    });
  }

  void PollQr(ScreenContext& ctx)
  {
    if (m_ticket.empty() || m_pollInFlight) return;
    m_pollInFlight = true;
    const std::string host = m_host;
    const std::string ticket = m_ticket;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    const unsigned seq = m_qrSeq;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.PollQrLoginAsync(host, ticket, [this, queue, token, epoch, seq, host, ticket](
                                                QrLoginStatus status) {
      queue->Post(0, [this, token, epoch, seq, host, ticket, status]() {
        if (!token->alive || epoch != m_epoch || seq != m_qrSeq || host != m_host ||
            ticket != m_ticket)
          return;
        m_pollInFlight = false;
        switch (status)
        {
        case QrLoginStatus::Pending:
          m_status = L"等待扫码";
          break;
        case QrLoginStatus::Scanned:
          m_status = L"已扫码，请在手机上确认";
          break;
        case QrLoginStatus::Confirmed:
          m_status = L"登录成功";
          FnTv::Log("UI 登录：扫码确认，进入首页");
          // 新登录周期开始：上一个会话的已看覆盖层必须清掉（契约 IWatchedState）。
          Host().Context().watched.Clear();
          // 重建整个栈而不是只替换栈顶：本屏可能是账号页打开的登录子屏（添加用户/切换服务器），
          // 只替换会留下「旧首页 + 账号页」压在新首页底下。语义对齐官方 finish()+startActivity。
          Host().Nav().ResetRoot("home", ScreenParams{});
          break;
        case QrLoginStatus::Expired:
          FnTv::Log("UI 登录：二维码过期，重新生成");
          Host().Context().vod.CancelQrLoginAsync(host, ticket);
          StartQr(Host().Context());
          break;
        case QrLoginStatus::Cancelled:
          StartQr(Host().Context());
          break;
        }
      });
    });
  }

  void SwitchTab(Tab tab)
  {
    if (m_tab == tab) return;
    m_tab = tab;
    if (tab == Tab::Account)
    {
      if (m_qrState == QrState::Ready || m_qrState == QrState::Loading)
      {
        if (!m_ticket.empty()) Host().Context().vod.CancelQrLoginAsync(m_host, m_ticket);
        m_ticket.clear();
      }
      Host().Focus().SetFocusById("login-user");
    }
    else
    {
      m_initialFocus = "login-tab-qr";
      StartQr(Host().Context());
    }
  }

  void BeginField(int index)
  {
    if (m_editing == index) return;
    if (m_editing == 0) m_user.EndEdit(false);
    if (m_editing == 1) m_pass.EndEdit(false);
    m_editing = -1;
    TextEditBox& box = index == 0 ? m_user : m_pass;
    const Rect rect = index == 0 ? m_userRect : m_passRect;
    if (box.BeginEdit(rect))
    {
      m_editing = index;
      m_editingText = index == 0 ? "user" : "pass";
      m_blink = 0.0;
      FnTv::Log("UI 登录：开始编辑 %s", m_editingText.c_str());
    }
  }

  void OnFieldClosed(int index, TextInputCloseReason reason)
  {
    if (m_editing != index) return;
    m_editing = -1;
    FnTv::Log("UI 登录：结束编辑 %s reason=%d", index == 0 ? "用户名" : "密码",
              static_cast<int>(reason));
    if (reason == TextInputCloseReason::Submitted)
      Host().Focus().SetFocusById(index == 0 ? "login-pass" : "login-submit");
  }

  void SubmitPassword()
  {
    if (m_busy) return;
    const std::string user = Narrow(m_user.Text());
    const std::string pass = Narrow(m_pass.Text());
    if (user.empty())
    {
      m_loginStatus = L"请输入用户名";
      Host().Focus().SetFocusById("login-user");
      return;
    }
    if (pass.empty())
    {
      m_loginStatus = L"请输入密码";
      Host().Focus().SetFocusById("login-pass");
      return;
    }
    m_busy = true;
    m_loginStatus = L"正在登录…";
    ++m_loginSeq;
    const unsigned seq = m_loginSeq;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string host = m_host;
    FnTv::Log("UI 登录：账号密码登录 %s", user.c_str());
    Host().Context().vod.LoginAsync(
        host, user, pass,
        [this, queue, token, epoch, seq](ApiResult result) {
          queue->Post(0, [this, token, epoch, seq, result]() {
            if (!token->alive || epoch != m_epoch || seq != m_loginSeq) return;
            m_busy = false;
            if (result.transportOk && result.code == 0)
            {
              m_loginStatus = L"登录成功";
              FnTv::Log("UI 登录：账号密码登录成功，进入首页");
              // 新登录周期开始：上一个会话的已看覆盖层必须清掉（契约 IWatchedState）。
              Host().Context().watched.Clear();
              Host().Nav().ResetRoot("home", ScreenParams{});
              return;
            }
            if (!result.transportOk)
            {
              m_loginStatus = L"连不上服务器";
            }
            else
            {
              switch (result.code)
              {
              case -15: m_loginStatus = L"密码错误"; break;
              case -14: m_loginStatus = L"用户名不存在"; break;
              case -16: m_loginStatus = L"账号不可用"; break;
              case -1: m_loginStatus = L"参数不合法"; break;
              case -2: m_loginStatus = L"鉴权失败"; break;
              default:
                m_loginStatus = L"登录失败（code=" + std::to_wstring(result.code) + L"）";
                break;
              }
            }
            FnTv::Log("UI 登录：登录失败 transport=%d code=%d", result.transportOk ? 1 : 0,
                      result.code);
          });
        });
  }

  void DrawLogo(IDrawContext& dc)
  {
    auto logo = Asset(Host().Context(), kAssetLogo);
    if (DrawAssetFit(dc, logo, Rect{96.0f, 60.0f, 512.0f, 85.0f})) return;
    TextStyle text = Text(46.0f, style::textTitle, style::weightBold);
    dc.DrawText(L"NAS 影院", Rect{96.0f, 60.0f, 512.0f, 85.0f}, text);
  }

  void DrawTopBar(IDrawContext& dc)
  {
    const std::string shownName =
        m_serverName.empty() ? NormalizeScreenHost(m_host) : m_serverName;
    TextStyle name = Text(36.0f, style::textTitle, 400.0f, HAlign::Right, VAlign::Middle);
    dc.DrawText(Wide(shownName), Rect{700.0f, 60.0f, 440.0f, 80.0f}, name);
    TextStyle ip = Text(36.0f, style::textDesc, 400.0f, HAlign::Right, VAlign::Middle);
    dc.DrawText(Wide(NormalizeScreenHost(m_host)), Rect{1140.0f, 60.0f, 350.0f, 80.0f}, ip);
    DrawPill(dc, m_switchRect, L"切换服务器", Host().Focus().IsFocused("login-switch"), false,
             32.0f);
  }

  void DrawTabs(IDrawContext& dc)
  {
    dc.FillRoundedRect(m_tabHostRect, size::radiusTabHost, style::fillFill2);
    const bool qrSelected = m_tab == Tab::Qr;
    const bool qrFocused = Host().Focus().IsFocused("login-tab-qr");
    dc.FillRoundedRect(m_tabQrRect, style::radiusPill,
                       qrSelected ? style::bgTabFocus
                                  : (qrFocused ? style::white20
                                               : Color::FromBytes(0, 0, 0, 0)));
    TextStyle qrText = Text(32.0f, qrSelected ? style::textTitleFix : style::textDesc,
                            style::weightSemiBold, HAlign::Center, VAlign::Middle);
    dc.DrawText(L"扫码登录", m_tabQrRect, qrText);

    const bool accountSelected = m_tab == Tab::Account;
    const bool accountFocused = Host().Focus().IsFocused("login-tab-account");
    dc.FillRoundedRect(m_tabAccountRect, style::radiusPill,
                       accountSelected ? style::bgTabFocus
                                       : (accountFocused ? style::white20
                                                         : Color::FromBytes(0, 0, 0, 0)));
    TextStyle accountText = Text(32.0f, accountSelected ? style::textTitleFix : style::textDesc,
                                 style::weightSemiBold, HAlign::Center, VAlign::Middle);
    dc.DrawText(L"账号密码登录", m_tabAccountRect, accountText);
  }

  void DrawQr(IDrawContext& dc)
  {
    // 左侧扫码提示插画：官方 qr_hint.png（1066×709，Stretch=Fill）。
    const Rect hintRect{114.0f, 330.0f, 1066.0f, 709.0f};
    auto hintBitmap = Asset(Host().Context(), kAssetQrHint);
    if (!hintBitmap)
    {
      dc.FillRoundedRect(hintRect, 32.0f, Color::FromBytes(0x1C, 0x1D, 0x21));
      dc.StrokeRoundedRect(hintRect, 32.0f, 1.0f, style::borderBorder0);
      // 占位插画：手机轮廓 + 屏幕上三个方块（与二维码视觉呼应）。
      const Rect phone{hintRect.x + 170.0f, hintRect.y + 180.0f, 220.0f, 360.0f};
      dc.StrokeRoundedRect(phone, 28.0f, 3.0f, Color::FromBytes(0xFF, 0xFF, 0xFF, 0x66));
      dc.FillRect(Rect{phone.x + 92.0f, phone.y + 18.0f, 36.0f, 4.0f},
                  Color::FromBytes(0xFF, 0xFF, 0xFF, 0x66));
      for (int i = 0; i < 3; ++i)
        dc.FillRect(Rect{phone.x + 52.0f + i * 44.0f, phone.y + 210.0f, 32.0f, 32.0f},
                    Color::FromBytes(0xFF, 0xFF, 0xFF, 0x99));
      TextStyle hint = Text(34.0f, style::textDesc);
      dc.DrawText(L"打开飞牛 App · 扫一扫登录", Rect{hintRect.x + 440.0f, hintRect.y + 280.0f,
                                                     560.0f, 60.0f},
                  hint);
    }
    else
    {
      dc.DrawBitmap(hintBitmap, hintRect, Rect{});
    }

    dc.FillRoundedRect(m_qrRect, size::radiusQR, Color::FromBytes(0x23, 0x24, 0x2B));
    if (m_qrState == QrState::Ready && m_matrix.size > 0)
    {
      dc.FillRoundedRect(m_qrRect, size::radiusQR, style::bgTabFocus);
      const int quiet = 4;
      const int total = m_matrix.size + quiet * 2;
      const float module = std::floor(m_qrRect.w / static_cast<float>(total));
      const float drawn = module * static_cast<float>(total);
      const float originX = m_qrRect.x + (m_qrRect.w - drawn) * 0.5f;
      const float originY = m_qrRect.y + (m_qrRect.h - drawn) * 0.5f;
      for (int y = 0; y < m_matrix.size; ++y)
      {
        for (int x = 0; x < m_matrix.size; ++x)
        {
          if (m_matrix.modules[static_cast<size_t>(y) * m_matrix.size + x] == 0) continue;
          dc.FillRect(Rect{originX + static_cast<float>(x + quiet) * module,
                           originY + static_cast<float>(y + quiet) * module, module, module},
                      Color::FromBytes(0x10, 0x11, 0x14));
        }
      }
      // 中心 logo：112×112 白底圆角 26 + qr_logo.png（C# LoginPage.xaml:255-264）。
      const Rect logoBox{m_qrRect.x + (m_qrRect.w - 112.0f) * 0.5f,
                         m_qrRect.y + (m_qrRect.h - 112.0f) * 0.5f, 112.0f, 112.0f};
      auto logo = Asset(Host().Context(), kAssetQrLogo);
      if (logo)
      {
        dc.FillRoundedRect(logoBox, 26.0f, style::bgTabFocus);
        DrawAssetFit(dc, logo, logoBox.Inset(12.0f, 12.0f, 12.0f, 12.0f));
      }
    }
    else if (m_qrState == QrState::Error)
    {
      TextStyle err = Text(36.0f, style::textTitle, style::weightBold, HAlign::Center,
                           VAlign::Middle);
      dc.DrawText(L"二维码加载失败", Rect{m_qrRect.x, m_qrRect.y + 190.0f, m_qrRect.w, 60.0f},
                  err);
      DrawPill(dc, m_retryRect, L"重试", Host().Focus().IsFocused("login-retry"), false, 32.0f);
    }
    else
    {
      const int dots = static_cast<int>(m_blink * 2.0) % 4;
      std::wstring loading = L"二维码生成中";
      loading.append(static_cast<size_t>(dots), L'.');
      TextStyle text = Text(36.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(loading, m_qrRect, text);
    }

    if (!m_status.empty())
    {
      TextStyle status = Text(style::fontDesc26, style::textDesc, 400.0f, HAlign::Center,
                              VAlign::Top);
      dc.DrawText(m_status, Rect{m_qrRect.x, m_qrRect.Bottom() + 20.0f, m_qrRect.w, 40.0f},
                  status);
    }
  }

  // 隐私政策入口的样式与几何（见 LayoutPrivacy）：前文 24sp/42% 白，链接 24sp SemiBold
  // textDesc，聚焦 fillFill3 底 + 白字、圆角 8；整行 y=1018 起，底边 1064 在 1080 之内。
  static TextStyle PrivacyLeadStyle()
  {
    return Text(24.0f, Color::FromBytes(0xFF, 0xFF, 0xFF, 0x6B), 400.0f, HAlign::Left,
                VAlign::Middle, Overflow::Clip);
  }
  static TextStyle PrivacyLinkStyle(bool focused)
  {
    return Text(24.0f, focused ? style::textTitle : style::textDesc, style::weightSemiBold,
                HAlign::Center, VAlign::Middle, Overflow::Clip);
  }

  void DrawPrivacyFooter(IDrawContext& dc)
  {
    if (!m_privacyRect.IsEmpty())
    {
      TextStyle lead = PrivacyLeadStyle();
      dc.DrawText(L"登录即表示你已阅读并同意",
                  Rect{m_privacyLeadX, kPrivacyRowTop, m_privacyLeadW, 46.0f}, lead);
    }
    const bool focused = Host().Focus().IsFocused("login-privacy");
    if (focused) dc.FillRoundedRect(m_privacyRect, 8.0f, style::fillFill3);
    dc.DrawText(L"《隐私政策》", m_privacyRect, PrivacyLinkStyle(focused));
  }

  void DrawAccount(IDrawContext& dc)
  {
    const float panelTop = 330.0f - m_accountShift;
    const float formX = (kDesignWidth - 540.0f) * 0.5f;
    TextStyle label = Text(style::fontDesc28, style::textDesc);
    dc.DrawText(L"用户名", Rect{formX, panelTop, 540.0f, 34.0f}, label);
    m_user.Render(dc, m_userRect, Host().Focus().IsFocused("login-user"), CaretVisible(), 32.0f,
                  12.0f, L"请输入用户名");

    dc.DrawText(L"密码", Rect{formX, panelTop + 170.0f, 540.0f, 34.0f}, label);
    m_pass.Render(dc, m_passRect, Host().Focus().IsFocused("login-pass"), CaretVisible(), 32.0f,
                  12.0f, L"请输入密码");

    const bool eyeFocused = Host().Focus().IsFocused("login-eye");
    dc.FillRoundedRect(m_eyeRect, 16.0f, style::fillFill2);
    dc.StrokeRoundedRect(m_eyeRect, 16.0f, eyeFocused ? 4.0f : 2.0f,
                         eyeFocused ? style::borderBorder4 : style::borderBorder0);
    IconStyle eye;
    eye.size = 36.0f;
    eye.color = style::textDesc;
    dc.DrawIcon(m_passwordVisible ? kIconEyeOpen : kIconEyeClosed, m_eyeRect, eye);

    const bool submitFocused = Host().Focus().IsFocused("login-submit");
    dc.FillRoundedRect(m_submitRect, 12.0f,
                       submitFocused ? style::bgTabFocus : style::btnDefaultDim);
    TextStyle submit = Text(32.0f, submitFocused ? style::textTitleFix : style::textDesc,
                            style::weightBold, HAlign::Center, VAlign::Middle);
    dc.DrawText(m_busy ? L"正在登录…" : L"登录", m_submitRect, submit);

    if (!m_loginStatus.empty())
    {
      TextStyle status = Text(style::fontDesc26, style::textDesc, 400.0f, HAlign::Left,
                              VAlign::Top, Overflow::Wrap);
      dc.DrawText(m_loginStatus, Rect{formX, m_submitRect.Bottom() + 16.0f, 540.0f, 80.0f},
                  status);
    }
  }

  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  unsigned m_qrSeq = 0;
  unsigned m_loginSeq = 0;
  std::string m_initialFocus;
  std::string m_host;
  std::string m_serverName;
  bool m_needServerList = false;
  Tab m_tab = Tab::Qr;
  QrState m_qrState = QrState::Idle;
  QrMatrix m_matrix;
  std::string m_ticket;
  int m_expiresInSec = 120;
  double m_age = 0.0;
  double m_pollTimer = 0.0;
  bool m_pollInFlight = false;
  std::wstring m_status;
  std::wstring m_loginStatus;
  TextEditBox m_user;
  TextEditBox m_pass;
  int m_editing = -1;
  std::string m_editingText;
  bool m_passwordVisible = false;
  bool m_busy = false;
  double m_blink = 0.0;
  float m_accountShift = 0.0f;
  float m_forcedOccludedTop = -1.0f;
  Rect m_selectRect{};
  Rect m_switchRect{};
  Rect m_tabHostRect{};
  Rect m_tabQrRect{};
  Rect m_tabAccountRect{};
  Rect m_qrRect{};
  Rect m_retryRect{};
  Rect m_userRect{};
  Rect m_passRect{};
  Rect m_eyeRect{};
  Rect m_submitRect{};
  // 隐私政策入口（LayoutPrivacy 算，DrawPrivacyFooter 画）：
  Rect m_privacyRect{};
  float m_privacyLeadX = 0.0f;
  float m_privacyLeadW = 0.0f;
};

UI_REGISTER_SCREEN("login", LoginScreen, true);

} // namespace
} // namespace ui::screens
