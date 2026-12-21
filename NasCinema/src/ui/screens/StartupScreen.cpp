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
//
// 布局（issue #77 方案 A，全屏以 x=960 为轴）：
//   logo 可见内容(414×96, y=225) → 图标位 160×160(y=377) → 标题 34sp(y=569)
//   → 说明 26sp(y=633) → 服务器地址 chip(y=683) → 横排两枚 80 高胶囊按钮(y=775)。
//   加载态与错误态共用同一组 y 坐标：图标位换成转圈、按钮区留空，切换时已有元素不位移。
//   整列上下边距相等（225/225；加载态按钮位留空，视觉重心略偏上）。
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

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>

namespace ui::screens
{
namespace
{

// 屏幕居中轴线：画布 1920 的一半，布局里所有居中计算都引用它。
constexpr float kCenterX = kDesignWidth * 0.5f;

// logo.png 是 1024×170，但 x=733..1023 全是透明留白（可见内容 733×170）。
// 按整图盒居中会让可见内容整体偏左：旧版 DrawAssetFit(560×96) 按整图居中，
// 可见部分只占左侧 401px、中心落在 x≈880，比下方内容偏左 80px（issue #77 根因）。
// 因此按可见内容比例摆 414×96 的盒子（中心 960），绘制时只取左侧 733px 的源矩形。
constexpr int kLogoPixelW = 1024;
constexpr int kLogoPixelH = 170;
constexpr int kLogoVisibleW = 733;
constexpr float kLogoW = 414.0f;
constexpr float kLogoH = 96.0f;
constexpr float kLogoTops = 225.0f;

// 图标位：错误态画官方 ic_net_unavailable（160×160），加载态在同一个 160 槽位中心
// 画 96×96 的 ic_loading 并旋转（1.05 s 一圈）。
constexpr float kIconSlot = 160.0f;
constexpr float kIconTops = 377.0f;
constexpr float kSpinnerSize = 96.0f;
constexpr double kSpinnerPeriodSec = 1.05;

constexpr float kTitleTops = 569.0f;
constexpr float kTitleH = 52.0f;
constexpr float kDetailTops = 633.0f;
constexpr float kDetailH = 36.0f;
constexpr float kHostTops = 683.0f;
constexpr float kHostH = 40.0f;
constexpr float kHostChipMaxW = 900.0f;
constexpr float kHostChipPadX = 22.0f;
constexpr float kHostChipRadius = 20.0f;

// 按钮统一规格：80 高、圆角 40、32sp SemiBold、间距 24；宽度按文字动态算，
// 整组按总宽重新居中（服务器复用模式的「返回上一页」会收窄并重新居中）。
constexpr float kButtonMinW = 240.0f;
constexpr float kButtonH = 80.0f;
constexpr float kButtonGap = 24.0f;
constexpr float kButtonPadX = 112.0f;
constexpr float kButtonTop = 775.0f;
constexpr float kButtonFont = 32.0f;

// 横排两个按钮同属一行：LEFT/RIGHT 在行内互相移动（FocusManager 的行内导航）。
constexpr char const* kButtonRow = "startup-buttons";

TextStyle ButtonTextStyle(Color color)
{
  return Text(kButtonFont, color, style::weightSemiBold, HAlign::Center, VAlign::Middle);
}

float ButtonWidth(TextMetrics& tm, std::wstring_view caption)
{
  const float textW = tm.MeasureText(caption, ButtonTextStyle(style::textTitle)).w;
  return std::max(kButtonMinW, std::ceil(textW + kButtonPadX));
}

// 主按钮走 DrawPill（常态 bgTabDefault / 聚焦白底黑字）；次按钮常态透明 + 2px 描边、
// 聚焦同样切白底黑字。两者都自绘焦点态（ringRadius=-1），不叠 FocusManager 外环双框。
void DrawStartupButton(IDrawContext& dc, Rect const& r, std::wstring_view caption, bool focused,
                       bool primary)
{
  if (primary)
  {
    DrawPill(dc, r, caption, focused, false, kButtonFont);
    return;
  }
  if (focused)
  {
    dc.FillRoundedRect(r, style::radiusPill, style::bgTabFocus);
    dc.DrawText(caption, r, ButtonTextStyle(style::textTitleFix));
    return;
  }
  dc.StrokeRoundedRect(r, style::radiusPill, 2.0f, style::borderBorder1);
  dc.DrawText(caption, r, ButtonTextStyle(style::textDesc));
}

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

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    m_logoRect = Rect{kCenterX - kLogoW * 0.5f, kLogoTops, kLogoW, kLogoH};
    m_iconRect = Rect{kCenterX - kIconSlot * 0.5f, kIconTops, kIconSlot, kIconSlot};
    m_spinnerRect = Rect{kCenterX - kSpinnerSize * 0.5f, kIconTops + (kIconSlot - kSpinnerSize) * 0.5f,
                         kSpinnerSize, kSpinnerSize};
    m_titleRect = Rect{320.0f, kTitleTops, kDesignWidth - 640.0f, kTitleH};
    m_detailRect = Rect{320.0f, kDetailTops, kDesignWidth - 640.0f, kDetailH};
    m_hostLabel = Wide(NormalizeScreenHost(m_host));
    m_hostChipRect = Rect{};
    if (!m_hostLabel.empty())
    {
      const TextStyle chipStyle = Text(24.0f, style::textDesc, style::weightRegular,
                                       HAlign::Center, VAlign::Middle);
      const float chipW =
          std::min(kHostChipMaxW, std::ceil(tm.MeasureText(m_hostLabel, chipStyle).w +
                                            kHostChipPadX * 2.0f));
      m_hostChipRect = Rect{kCenterX - chipW * 0.5f, kHostTops, chipW, kHostH};
    }

    if (m_state == State::Error)
    {
      const std::wstring exitLabel = ExitLabel();
      const float retryW = ButtonWidth(tm, L"重试");
      const float exitW = ButtonWidth(tm, exitLabel);
      const float total = retryW + kButtonGap + exitW;
      m_retryRect = Rect{std::round((kDesignWidth - total) * 0.5f), kButtonTop, retryW, kButtonH};
      m_exitRect = Rect{m_retryRect.Right() + kButtonGap, kButtonTop, exitW, kButtonH};

      // 先注册重试：错误态首焦点落在主操作（自测也断言 startup-retry）。
      // 两枚按钮同属一行，焦点方向由旧的上下改为左右（DPadRight 从重试到出口）。
      Host().Focus().Add("startup-retry", m_retryRect, true, [this]() { Retry(); }, {}, -1.0f,
                         kButtonRow);
      Host().Focus().Add("startup-exit", m_exitRect, true, [this]() { ExitWithoutClearing(); }, {},
                         -1.0f, kButtonRow);
    }
    else
    {
      // 校验中没有可激活操作；注册一个 disabled 条目占住焦点列表，避免 host 每帧报
      // 「本屏没有可聚焦元素」的 WARN（真实网络往返期间本屏可能停留数秒）。
      Host().Focus().Add("startup-busy", m_titleRect, false, []() {}, {}, -1.0f);
    }
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight}, style::bgContent1);

    auto logo = Asset(Host().Context(), kAssetLogo);
    if (logo && logo->Width() > 0 && logo->Height() > 0)
    {
      // 只取可见内容区（见文件头 kLogoVisibleW 说明）；资源尺寸对不上时退回整图 letterbox。
      Rect src{};
      if (logo->Width() == kLogoPixelW && logo->Height() == kLogoPixelH)
        src = Rect{0.0f, 0.0f, static_cast<float>(kLogoVisibleW), static_cast<float>(kLogoPixelH)};
      dc.DrawBitmap(logo, m_logoRect, src);
    }
    else
    {
      TextStyle brand = Text(52.0f, style::textTitle, style::weightBold, HAlign::Center,
                             VAlign::Middle);
      dc.DrawText(L"NAS 影院", m_logoRect, brand);
    }

    if (m_state == State::Checking)
    {
      auto loading = Asset(Host().Context(), kAssetLoading);
      if (loading && loading->Width() > 0 && loading->Height() > 0)
      {
        const double turns = m_blink / kSpinnerPeriodSec;
        const float radians = static_cast<float>((turns - std::floor(turns)) * 6.283185307179586);
        const Point center{m_spinnerRect.x + m_spinnerRect.w * 0.5f,
                           m_spinnerRect.y + m_spinnerRect.h * 0.5f};
        dc.PushRotate(radians, center);
        dc.DrawBitmap(loading, m_spinnerRect, Rect{});
        dc.PopRotate();
      }
    }
    else
    {
      auto icon = Asset(Host().Context(), kAssetNetUnavailable);
      if (icon && icon->Width() > 0 && icon->Height() > 0)
        dc.DrawBitmap(icon, m_iconRect, Rect{});
    }

    TextStyle title = Text(34.0f, style::textTitle, style::weightBold, HAlign::Center,
                           VAlign::Middle);
    TextStyle detail = Text(26.0f, style::textDesc, style::weightRegular, HAlign::Center,
                            VAlign::Middle);
    if (m_state == State::Checking)
    {
      const int dots = static_cast<int>(m_blink * 2.0) % 4;
      std::wstring text = m_serverMode ? L"正在连接服务器" : L"正在校验登录状态";
      text.append(static_cast<size_t>(dots), L'.');
      dc.DrawText(text, m_titleRect, title);
      dc.DrawText(m_serverMode ? L"正在连接所选服务器，请稍候" : L"正在与服务器建立连接，请稍候",
                  m_detailRect, detail);
    }
    else
    {
      dc.DrawText(L"无法连接服务器", m_titleRect, title);
      dc.DrawText(L"请检查网络或服务器状态后重试", m_detailRect, detail);

      DrawStartupButton(dc, m_retryRect, L"重试", Host().Focus().IsFocused("startup-retry"),
                        true);
      DrawStartupButton(dc, m_exitRect, ExitLabel(),
                        Host().Focus().IsFocused("startup-exit"), false);
    }

    // 服务器地址 chip：加载与错误同位置（显示会话 host；空 host 不画）。
    if (!m_hostLabel.empty() && !m_hostChipRect.IsEmpty())
    {
      const TextStyle chipStyle = Text(24.0f, style::textDesc, style::weightRegular,
                                       HAlign::Center, VAlign::Middle);
      dc.FillRoundedRect(m_hostChipRect, kHostChipRadius, style::fillFill2);
      dc.DrawText(m_hostLabel, m_hostChipRect, chipStyle);
    }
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

  std::wstring ExitLabel() const
  {
    return m_serverMode ? L"返回上一页" : L"返回登录 / 切换服务器";
  }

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
  Rect m_iconRect{};
  Rect m_spinnerRect{};
  Rect m_titleRect{};
  Rect m_detailRect{};
  Rect m_hostChipRect{};
  std::wstring m_hostLabel;
  Rect m_retryRect{};
  Rect m_exitRect{};
};

} // namespace

UI_REGISTER_SCREEN("startup", StartupScreen, false);

} // namespace ui::screens
