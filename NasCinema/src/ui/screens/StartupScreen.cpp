// SPDX-License-Identifier: AGPL-3.0-or-later
// 启动校验屏（issue #61，官方 SplashActivity / ConnectDeviceActivity 校验段的等价物）。
// 两种模式共用一屏：
//   · 启动模式（无屏参数）：冷启动有本地 token 时，进首页前先调 status/check 校验当前会话；
//   · 服务器复用模式（extra: mode=server/host/user/token）：选服务器后校验该 host 簿记里
//     第一个带 token 的账号，通过则用它建会话进首页。
// 三态处理（与 issue 确认口径一致）：
//   Valid       → 进首页（服务器模式先写会话）；
//   Invalid     → 启动模式清当前 token 回登录；服务器模式删该簿记账号，还有其它账号则开账号页；
//   Unavailable → 留屏显示重试，不清任何 token（网络失败不当业务失效）。
#include "ui/framework/Focus.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AssetView.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"

#include "Log.h"

#include <memory>
#include <string>

namespace ui::screens
{
namespace
{

class StartupScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "startup"; }
  char const* DebugName() const override { return "启动校验"; }

  void OnEnter(ScreenContext& ctx, ScreenParams const& params) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_blink = 0.0;
    m_state = State::Checking;

    m_serverMode = params.Get("mode") == "server";
    if (m_serverMode)
    {
      m_host = params.Get("host");
      m_user = params.Get("user");
      m_candidate = params.Get("token");
      m_name = params.Get("name");
    }
    else
    {
      m_host = ctx.session.Host();
      m_user = ctx.session.User();
      m_candidate = ctx.session.Token();
    }
    FnTv::Log("UI 启动校验：mode=%s host=%s user=%s", m_serverMode ? "server" : "startup",
              m_host.c_str(), m_user.c_str());
    StartCheck(ctx);
  }

  void OnLeave(ScreenContext&) override
  {
    if (m_token) m_token->alive = false;
    ++m_epoch;
  }

  void Frame(ScreenContext&, double dtSeconds) override { m_blink += dtSeconds; }

  void Layout(ScreenContext&, TextMetrics&, Size) override
  {
    // logo.png 为 1024×170 横版字标，按 560 宽等比摆放，视觉中心略高于屏幕中点。
    m_logoRect = Rect{(kDesignWidth - 560.0f) * 0.5f, 300.0f, 560.0f, 96.0f};
    m_statusRect = Rect{160.0f, 452.0f, kDesignWidth - 320.0f, 48.0f};
    m_detailRect = Rect{260.0f, 506.0f, kDesignWidth - 520.0f, 40.0f};
    m_retryRect = Rect{(kDesignWidth - 360.0f) * 0.5f, 596.0f, 360.0f, 84.0f};
    // 网络失败且保留 token 时不能把用户锁在根启动屏：给一个不清 token 的逃生出口
    //（冷启动→登录页可改服务器；服务器复用→Pop 回来源页）。
    m_exitRect = Rect{(kDesignWidth - 420.0f) * 0.5f, 696.0f, 420.0f, 72.0f};

    if (m_state == State::Error)
    {
      // 先注册重试：错误态首焦点落在主操作（自测也断言 startup-retry）。
      Host().Focus().Add("startup-retry", m_retryRect, true, [this]() { Retry(); }, {}, 40.0f);
      Host().Focus().Add("startup-exit", m_exitRect, true, [this]() { ExitWithoutClearing(); }, {},
                         36.0f);
    }
    else
    {
      // 校验中没有可激活操作；注册一个 disabled 条目占住焦点列表，避免 host 每帧报
      // 「本屏没有可聚焦元素」的 WARN（真实网络往返期间本屏可能停留数秒）。
      Host().Focus().Add("startup-busy", m_statusRect, false, []() {}, {}, -1.0f);
    }
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight}, style::bgContent1);

    auto logo = Asset(Host().Context(), kAssetLogo);
    if (!DrawAssetFit(dc, logo, m_logoRect))
    {
      TextStyle brand = Text(52.0f, style::textTitle, style::weightBold, HAlign::Center,
                             VAlign::Middle);
      dc.DrawText(L"NAS 影院", m_logoRect, brand);
    }

    if (m_state == State::Checking)
    {
      const int dots = static_cast<int>(m_blink * 2.0) % 4;
      std::wstring text = m_serverMode ? L"正在连接服务器" : L"正在校验登录状态";
      text.append(static_cast<size_t>(dots), L'.');
      TextStyle status = Text(32.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(text, m_statusRect, status);
      return;
    }

    TextStyle title = Text(40.0f, style::textTitle, style::weightBold, HAlign::Center,
                           VAlign::Middle);
    dc.DrawText(L"无法连接服务器", m_statusRect, title);
    TextStyle detail = Text(28.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
    dc.DrawText(L"请检查网络或服务器状态后重试", m_detailRect, detail);
    DrawPill(dc, m_retryRect, L"重试", Host().Focus().IsFocused("startup-retry"), false, 32.0f);
    // 次级出口用描边/弱底区分于主操作，文案随入口模式变化。
    const bool exitFocused = Host().Focus().IsFocused("startup-exit");
    dc.FillRoundedRect(m_exitRect, style::radiusPill,
                       exitFocused ? style::white20 : Color::FromBytes(0, 0, 0, 0));
    dc.StrokeRoundedRect(m_exitRect, style::radiusPill, 2.0f,
                         exitFocused ? style::borderBorder4 : style::borderBorder1);
    TextStyle exitText = Text(30.0f, exitFocused ? style::textTitle : style::textDesc, 400.0f,
                              HAlign::Center, VAlign::Middle);
    dc.DrawText(m_serverMode ? L"返回上一页" : L"返回登录 / 切换服务器", m_exitRect, exitText);
  }

  // 错误态按 B 等价于逃生出口（根启动屏默认 B 会退出应用；这里改为去登录/来源页）。
  bool OnBack(ScreenContext&) override
  {
    if (m_state != State::Error) return false;
    ExitWithoutClearing();
    return true;
  }

  std::string DebugState() const override
  {
    return std::string("mode=") + (m_serverMode ? "server" : "startup") +
           " state=" + (m_state == State::Checking ? "checking" : "error") + " host=" + m_host;
  }

private:
  enum class State
  {
    Checking,
    Error,
  };

  void StartCheck(ScreenContext& ctx)
  {
    // 无候选 token 不该进到这一屏（host 只在 HasToken 时选它，服务器复用只在有凭据时 Push）。
    // 不能在 OnEnter（Navigation::Push 调用栈内）直接 ResetRoot：会让 Push 持有的 current
    // 引用悬空。投到消息队列，下一帧 UiHostImpl::Frame 开头（nav.Frame 之前）再跳。
    if (m_host.empty() || m_candidate.empty())
    {
      FnTv::Log("UI 启动校验：缺少 host/token，下一帧退出本屏");
      auto alive = m_token;
      const bool serverMode = m_serverMode;
      MessageQueue* queue = &Host().Messages();
      queue->Post(0, [this, alive, serverMode]() {
        if (!alive->alive) return;
        // 服务器模式是 Push 在来源页（Login/Account）上的：退回来源页，别 ResetRoot 把
        // 用户当前服务器会话所在的栈清掉。冷启动模式才是根屏，回登录页。
        if (serverMode)
        {
          if (!Host().Nav().Pop()) ResetToLogin();
          return;
        }
        ResetToLogin();
      });
      return;
    }
    m_state = State::Checking;
    auto alive = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string host = m_host;
    const std::string candidate = m_candidate;
    ctx.vod.CheckTokenAsync(host, candidate,
                           [this, queue, alive, epoch](ApiResult result) {
                             queue->Post(0, [this, alive, epoch, result]() {
                               if (!alive->alive || epoch != m_epoch) return;
                               OnResult(result);
                             });
                           });
  }

  void Retry()
  {
    if (m_state == State::Checking) return;
    FnTv::Log("UI 启动校验：用户重试 host=%s", m_host.c_str());
    StartCheck(Host().Context());
  }

  void OnResult(ApiResult const& result)
  {
    switch (ClassifyTokenCheck(result))
    {
    case TokenCheck::Valid:
      OnValid();
      break;
    case TokenCheck::Invalid:
      OnInvalid();
      break;
    case TokenCheck::Unavailable:
      // 网络/协议层失败：保留 token 与当前会话，留屏给重试（issue #61 确认口径）。
      m_state = State::Error;
      FnTv::Log("UI 启动校验：服务器不可用（transport=%d code=%d），保留登录态",
                result.transportOk ? 1 : 0, result.code);
      break;
    }
  }

  void OnValid()
  {
    FnTv::Log("UI 启动校验：通过 host=%s user=%s", m_host.c_str(), m_user.c_str());
    if (m_serverMode)
    {
      // 服务器复用：候选是簿记里另一账号的 token，校验期间未动会话，现在才正式切换。
      // 重插簿记把它置为最近登录（FirstCredential 取 get(0)，对齐登录路径的写法）。
      Host().Context().session.Set(m_host, m_user, m_candidate);
      Host().Context().accounts.Add(m_host, m_user, m_candidate);
      Host().Context().watched.Clear();
    }
    Host().Nav().ResetRoot("home", ScreenParams{});
  }

  void OnInvalid()
  {
    FnTv::Log("UI 启动校验：token 无效 host=%s user=%s serverMode=%d", m_host.c_str(),
              m_user.c_str(), m_serverMode ? 1 : 0);
    auto& ctx = Host().Context();
    if (m_serverMode)
    {
      // 服务器模式是 Push 在来源页（Login/Account）上的：Replace 替换 startup 本身，
      // 来源栈保留，B 能退回来源页（ResetRoot 会把当前服务器会话所在的栈整条清掉）。
      // 选服务器路径照官方 ConnectDeviceActivity：失效账号整卡删除（区别于切账号的留卡清 token）。
      // 不动全局会话：用户可能是从「账号管理 → 切换服务器」进来的，当前服务器会话仍有效，
      // 不能被这次目标服务器的失败清空。剩余账号经 account 屏的 host 视图参数展示。
      ctx.accounts.Remove(m_host, m_user);
      if (!ctx.accounts.List(m_host).empty())
      {
        ScreenParams params;
        params.extra.emplace_back("host", m_host);
        Host().Nav().Replace("account", std::move(params));
      }
      else if (std::string_view(Host().Nav().BelowId()) == "login")
      {
        // 来源就是登录页：退回它并按原流程把 host 换到目标服务器（同 SelectServer 语义）。
        SetPendingServer(m_host, m_name);
        Host().Nav().Pop();
      }
      else
      {
        // 来源是账号页：走原「切换服务器 → 目标服务器登录页」流程，保留账号页在栈里可 B 返回。
        ScreenParams params;
        params.extra.emplace_back("host", m_host);
        Host().Nav().Replace("login", std::move(params));
      }
      return;
    }
    // 冷启动路径：只清 token、保留 host/user（N2），登录页仍显示原服务器。
    ctx.session.ClearToken();
    ResetToLogin();
  }

  void ResetToLogin()
  {
    ScreenParams params;
    if (!m_host.empty()) params.extra.emplace_back("host", m_host);
    Host().Nav().ResetRoot("login", std::move(params));
  }

  // 网络失败的逃生出口：不清任何 token（与 Invalid 分支不同）。
  // 冷启动模式：startup 是根屏，ResetRoot 到 login（登录页可再进服务器列表切换）；
  // 服务器复用模式：startup 是 Push 在来源页（Login/Account）之上的，Pop 回去即可。
  void ExitWithoutClearing()
  {
    FnTv::Log("UI 启动校验：网络失败，用户走逃生出口（serverMode=%d），保留登录态",
              m_serverMode ? 1 : 0);
    if (m_serverMode)
    {
      // Pop 返回值必须看：来源页若已不在栈里（栈底），静默 return 会让 B 被 OnBack 吞掉、
      // 画面停在错误态。兜底回登录页（不清 token）。
      if (!Host().Nav().Pop()) ResetToLogin();
      return;
    }
    ResetToLogin();
  }

  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  double m_blink = 0.0;
  State m_state = State::Checking;
  bool m_serverMode = false;
  std::string m_host;
  std::string m_name;
  std::string m_user;
  std::string m_candidate;
  Rect m_logoRect{};
  Rect m_statusRect{};
  Rect m_detailRect{};
  Rect m_retryRect{};
  Rect m_exitRect{};
};

} // namespace

UI_REGISTER_SCREEN("startup", StartupScreen, false);

} // namespace ui::screens
