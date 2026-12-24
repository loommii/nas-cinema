// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/host/UiHostImpl.h"

#include "Log.h"

#include "ui/contracts/IDrawContext.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/Style.h"
#include "ui/host/WatchedState.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <utility>

namespace ui
{
namespace
{
constexpr float kCanvasW = kDesignWidth;
constexpr float kCanvasH = kDesignHeight;
constexpr float kThumbDeadzone = 0.55f;
constexpr int kThumbRepeatMs = 180;

#ifdef DEVHOOKS
// 联调 Apifox 本地 Mock（issue #76）：Mock 路径固定在 /mock/<项目 ID> 下，而 4523 是 Apifox 桌面端
// 本地 Mock 的默认端口。这里只认端口 4523，写 host 时不必手写路径前缀。
bool IsApifoxMockHost(std::string const& host)
{
  const size_t colon = host.rfind(':');
  if (colon == std::string::npos) return false;
  return host.compare(colon + 1, std::string::npos, "4523") == 0;
}

// 维护者联调：LocalState\dev-session.txt 三行（host / user / token）直接填进会话，
// 主机走查就不必每次扫码 —— 与 C# 侧同名文件的约定一致。只在 DEVHOOKS 构建里编入，
// 两个发行版都不含这段（`.claude/rules/toolchain.md`「调试钩子只存在于维护者构建」）。
// 文件里的 host 可能带 scheme（C# SessionStore 的写法），会话里统一存不带 scheme 的主机。
// 存在 dev-session.txt 时覆盖已有会话（联调 Mock / 换服务器时不必删 LocalSettings）。
void ApplyDevSession(IStorage& storage, ISession& session)
{
  std::string text;
  if (!storage.ReadFile("dev-session.txt", text)) return;

  std::string lines[3];
  size_t count = 0;
  size_t start = 0;
  while (count < 3 && start <= text.size())
  {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) end = text.size();
    std::string line = text.substr(start, end - start);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines[count++] = line;
    if (end == text.size()) break;
    start = end + 1;
  }
  if (count < 3 || lines[0].empty() || lines[1].empty() || lines[2].empty()) return;

  std::string host = lines[0];
  if (host.rfind("https://", 0) == 0) host = host.substr(8);
  else if (host.rfind("http://", 0) == 0) host = host.substr(7);
  while (!host.empty() && host.back() == '/') host.pop_back();
  if (host.empty()) return;
  if (IsApifoxMockHost(host) && host.find('/') == std::string::npos)
    host += "/mock/9082842";

  session.Set(host, lines[1], lines[2]);
  FnTv::Log("UI 开发入口：dev-session.txt 载入会话（host=%s user=%s）", host.c_str(),
            lines[1].c_str());
}
#endif

bool IsDirectionKey(Key key)
{
  switch (key)
  {
  case Key::DPadUp:
  case Key::DPadDown:
  case Key::DPadLeft:
  case Key::DPadRight:
  case Key::LeftThumbUp:
  case Key::LeftThumbDown:
  case Key::LeftThumbLeft:
  case Key::LeftThumbRight:
  case Key::Up:
  case Key::Down:
  case Key::Left:
  case Key::Right:
    return true;
  default:
    return false;
  }
}

// 没注册屏时的占位屏：证明「host + 后端 + 输入」链路活着，并给出可聚焦元素（杜绝「按 A 无反应」）。
class PlaceholderScreen final : public Screen
{
public:
  std::string_view Id() const override { return "placeholder"; }
  char const* DebugName() const override { return "placeholder"; }

  void OnEnter(ScreenContext&, ScreenParams const&) override {}
  void OnLeave(ScreenContext&) override {}

  void Layout(ScreenContext&, TextMetrics&, Size canvas) override
  {
    m_ok = Rect{(canvas.w - 420.0f) * 0.5f, 620.0f, 420.0f, 88.0f};
    Host().Focus().Add("placeholder-ok", m_ok, true, []() {}, {}, style::radiusPill);
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0.0f, 0.0f, kCanvasW, kCanvasH}, style::bgContent1);

    TextStyle title;
    title.size = 48.0f;
    title.color = style::textTitle;
    title.hAlign = HAlign::Center;
    title.vAlign = VAlign::Middle;
    dc.DrawText(L"UI 框架已就绪", Rect{0.0f, 360.0f, kCanvasW, 80.0f}, title);

    TextStyle hint;
    hint.size = 28.0f;
    hint.color = style::textDesc;
    hint.hAlign = HAlign::Center;
    hint.vAlign = VAlign::Middle;
    dc.DrawText(L"尚未注册屏幕（src/ui/screens，t73）；方向键可移动焦点，B 在根屏退出",
                Rect{0.0f, 452.0f, kCanvasW, 60.0f}, hint);

    dc.FillRoundedRect(m_ok, style::radiusPill, style::bgTabDefault);
    TextStyle button;
    button.size = 32.0f;
    button.color = style::textDesc;
    button.hAlign = HAlign::Center;
    button.vAlign = VAlign::Middle;
    dc.DrawText(L"知道了", m_ok, button);
  }

  std::string_view InitialFocusId() const override { return "placeholder-ok"; }

private:
  Rect m_ok{};
};
} // namespace

// IDrawContext 转发代理：ScreenContext 持有 IDrawContext&，但真正的绘制目标只在 Render 期间有效。
// 屏若在 OnEnter/Frame 里画，代理会静默丢弃（契约要求），不会崩。
class UiHostImpl::DrawProxy final : public IDrawContext
{
public:
  void SetTarget(IDrawContext* target) { m_target = target; }

  void PushClip(Rect const& r) override { if (m_target) m_target->PushClip(r); }
  void PushClipRounded(Rect const& r, float radius) override { if (m_target) m_target->PushClipRounded(r, radius); }
  void PopClip() override { if (m_target) m_target->PopClip(); }
  void PushTransform(float tx, float ty, float scale, Point const& origin) override
  {
    if (m_target) m_target->PushTransform(tx, ty, scale, origin);
  }
  void PopTransform() override { if (m_target) m_target->PopTransform(); }
  void PushRotate(float radians, Point const& origin) override
  {
    if (m_target) m_target->PushRotate(radians, origin);
  }
  void PopRotate() override { if (m_target) m_target->PopRotate(); }
  void PushOpacity(float opacity) override { if (m_target) m_target->PushOpacity(opacity); }
  void PopOpacity() override { if (m_target) m_target->PopOpacity(); }

  void FillRect(Rect const& r, Color const& c) override { if (m_target) m_target->FillRect(r, c); }
  void FillRoundedRect(Rect const& r, float radius, Color const& c) override
  {
    if (m_target) m_target->FillRoundedRect(r, radius, c);
  }
  void StrokeRect(Rect const& r, float width, Color const& c) override
  {
    if (m_target) m_target->StrokeRect(r, width, c);
  }
  void StrokeRoundedRect(Rect const& r, float radius, float width, Color const& c) override
  {
    if (m_target) m_target->StrokeRoundedRect(r, radius, width, c);
  }
  void FillGradientRect(Rect const& r, Color const& from, Color const& to, Gradient dir) override
  {
    if (m_target) m_target->FillGradientRect(r, from, to, dir);
  }
  void FillGradientRect3(Rect const& r, Color const& start, Color const& center, Color const& end,
                         Gradient dir) override
  {
    if (m_target) m_target->FillGradientRect3(r, start, center, end, dir);
  }
  void DrawLine(Point const& a, Point const& b, float width, Color const& c) override
  {
    if (m_target) m_target->DrawLine(a, b, width, c);
  }
  void DrawFocusRing(Rect const& r, float radius, float width, Color const& c) override
  {
    if (m_target) m_target->DrawFocusRing(r, radius, width, c);
  }

  void DrawText(std::wstring_view text, Rect const& box, TextStyle const& style) override
  {
    if (m_target) m_target->DrawText(text, box, style);
  }
  void DrawIcon(std::wstring_view glyph, Rect const& box, IconStyle const& style) override
  {
    if (m_target) m_target->DrawIcon(glyph, box, style);
  }
  Size MeasureText(std::wstring_view text, TextStyle const& style) override
  {
    return m_target ? m_target->MeasureText(text, style) : Size{};
  }
  void Ellipsize(std::wstring_view text, TextStyle const& style, float width,
                 std::wstring& out) override
  {
    if (m_target) m_target->Ellipsize(text, style, width, out);
    else out.clear();
  }

  void DrawBitmap(std::shared_ptr<IBitmap> const& bmp, Rect const& dst, Rect const& src,
                  float opacity) override
  {
    if (m_target) m_target->DrawBitmap(bmp, dst, src, opacity);
  }
  void DrawNineSlice(std::shared_ptr<IBitmap> const& bmp, Rect const& dst,
                     Thickness const& srcSlices, float opacity) override
  {
    if (m_target) m_target->DrawNineSlice(bmp, dst, srcSlices, opacity);
  }

  bool IsTextRasterizedAtTarget() const override
  {
    return m_target ? m_target->IsTextRasterizedAtTarget() : false;
  }

private:
  IDrawContext* m_target = nullptr;
};

UiHostImpl::UiHostImpl() = default;

UiHostImpl::~UiHostImpl()
{
  Shutdown();
}

bool UiHostImpl::Init(DX::DeviceResources& resources, IDrawContextFactory& drawContexts,
                      IUiServices& services, IPlaybackBridge& playback, IInputSource& input,
                      ITextInput& textInput)
{
  return InitInternal(&resources, drawContexts, services, playback, input, textInput);
}

bool UiHostImpl::InitForTest(IDrawContextFactory& drawContexts, IUiServices& services,
                             IPlaybackBridge& playback, IInputSource& input, ITextInput& textInput)
{
  return InitInternal(nullptr, drawContexts, services, playback, input, textInput);
}

bool UiHostImpl::InitInternal(DX::DeviceResources* resources, IDrawContextFactory& drawContexts,
                              IUiServices& services, IPlaybackBridge& playback, IInputSource& input,
                              ITextInput& textInput)
{
  if (m_initialized) return true;

  m_resources = resources;
  m_factory = &drawContexts;
  m_services = &services;
  m_playback = &playback;
  m_input = &input;
  m_textInput = &textInput;

  // 领域门面由 services 实现（见 contracts/IVodApi.h 的工厂声明）；host 只负责装配。
  m_session = CreateSession(services);
  m_servers = CreateServerBook(services);
  m_accounts = CreateAccountBook(services);
  m_search = CreateSearchHistory(services);
  if (!m_session || !m_servers || !m_accounts || !m_search)
  {
    FnTv::Log("UI：服务门面创建失败（Session/ServerBook/AccountBook/SearchHistory）");
    return false;
  }
  m_vod = CreateVodApi(services, *m_session);
  if (!m_vod)
  {
    FnTv::Log("UI：CreateVodApi 失败");
    return false;
  }
  m_watched = std::make_unique<WatchedState>();

  // token 失效的统一出口：services 每个登录周期只报一次，回调可能在工作线程。
  // 不接这条的话，token 过期后首页会永久停在「读取媒体库失败（code=-2）」，用户既进不去也退不出。
  m_vod->SetAuthFailedHandler([this]() {
    m_messages.Post(0, [this]() {
      FnTv::Log("UI：token 失效（code=-2），清会话并回登录页");
      if (m_watched) m_watched->Clear();
      if (m_session) m_session->ClearToken();
      // 重建整个栈：Replace 会把已无 token 的旧首页垫在登录页下面，
      // 用户按 B 退回后所有请求空 token 失败、又不会再触发 -2 清理，只能杀进程。
      if (m_nav) m_nav->ResetRoot("login", ScreenParams{});
    });
  });

#ifdef DEVHOOKS
  ApplyDevSession(services.Storage(), *m_session);
#endif

  m_proxy = std::make_unique<DrawProxy>();
  m_context = std::make_unique<ScreenContext>(ScreenContext{
      *m_vod, *m_watched, *m_session, *m_servers, *m_accounts, *m_search, *m_playback,
      *m_textInput, services, *m_proxy});

  m_nav = std::make_unique<Navigation>(ScreenRegistry::Instance(), *this, m_focus);
  m_nav->SetBeforeScreenChange([this]() {
    // 屏切换前必须收键盘：否则键盘还会把按键喂给已经离开的屏（sink 悬空/串屏）。
    if (m_textInput && m_textInput->Editing()) m_textInput->EndEdit(false);
  });

  ScreenRegistry& registry = ScreenRegistry::Instance();
  bool pushed = false;
  // 有本地 token 时先进 startup 校验屏（issue #61）：校验通过由它 ResetRoot("home")，
  // 失效清 token 回 login，网络失败留屏重试。不再未校验直接建首页（旧行为靠首页请求 -2 兜底）。
  // login 仍是注册的根屏（isRoot=true）：无 token 时 RootId() 仍返回它。
  std::string rootId = registry.RootId();
  if (m_session->HasToken() && registry.Has("startup")) rootId = "startup";
  if (!rootId.empty())
  {
    std::unique_ptr<Screen> root = registry.Create(rootId);
    if (root) pushed = m_nav->PushRoot(std::move(root));
    else FnTv::Log("UI：根屏 %s 创建失败（factory 返回空）", rootId.c_str());
  }
  if (!pushed)
  {
    FnTv::Log("UI：没有已注册的根屏，使用占位屏（src/ui/screens 交付后自动切换）");
    pushed = m_nav->PushRoot(std::make_unique<PlaceholderScreen>());
  }

  m_initialized = pushed;
  if (m_initialized)
  {
    FnTv::Log("UI：初始化完成（注册屏 %zu 个，根屏 %s；设计画布 1920x1080，letterbox 由后端设置）",
              registry.Count(), m_nav->TopId().c_str());
  }
  return m_initialized;
}

void UiHostImpl::Shutdown()
{
  if (!m_initialized && !m_nav && !m_context) return;

  if (m_textInput && m_textInput->Editing()) m_textInput->EndEdit(false);
  if (m_nav) m_nav->Shutdown();
  m_focus.Clear();
  m_messages.Clear();

  m_nav.reset();
  m_context.reset();
  m_toast.Clear();
  m_watched.reset();
  m_textInput = nullptr;
  m_proxy.reset();
  m_vod.reset();
  m_search.reset();
  m_accounts.reset();
  m_servers.reset();
  m_session.reset();
  m_initialized = false;
  FnTv::Log("UI：已关闭");
}

char const* UiHostImpl::CurrentScreenName() const
{
  static const char* kNone = "";
  if (!m_nav) return kNone;
  return m_nav->TopId().c_str();
}

Navigation& UiHostImpl::Nav()
{
  return *m_nav;
}

FocusManager& UiHostImpl::Focus()
{
  return m_focus;
}

MessageQueue& UiHostImpl::Messages()
{
  return m_messages;
}

Animator& UiHostImpl::Anim()
{
  return m_animator;
}

ScreenContext& UiHostImpl::Context()
{
  return *m_context;
}

void UiHostImpl::ShowToast(std::wstring text)
{
  m_toast.Show(std::move(text));
  FnTv::LogW(L"UI：Toast「" + m_toast.Text() + L"」");
}

void UiHostImpl::RequestExit()
{
  if (m_exitRequested) return;
  m_exitRequested = true;
  FnTv::Log("UI：根屏请求退出（App 主循环下一轮结束）");
}

void UiHostImpl::SetPresentationMode(PresentationMode mode)
{
  if (m_presentation == mode) return;
  m_presentation = mode;
  // 状态日志由 App::UpdateUiPlaybackMode 统一打（含 bridge state，t90/t71 靠它判播放态），
  // 这里保持静默，避免同一变化两行 INFO。
}

bool UiHostImpl::NavigateTo(std::string_view id, ScreenParams params)
{
  if (!m_initialized || !m_nav) return false;
  return m_nav->Push(id, std::move(params));
}

// 记录格式（单键单串，行式；LocalSettings 多键写入不原子，被系统杀掉时可能只写了一半）：
//   guid / title / series / index / host / user / media / video / audio / subtitle
// 尾部缺失按空处理；title/series 写方已把换行替换成空格。
bool UiHostImpl::TryRestorePendingPlay()
{
  if (!m_initialized || !m_nav || !m_services || !m_session) return false;
  // 启动校验（startup 屏）还没结束：不能把 player 压在校验屏上 —— 校验失败会 ResetRoot 到
  // login，连同 player 一起销毁，且可能用过期 token 起播。挂起，由 Frame 在校验结束后补一次。
  if (std::string_view(CurrentScreenName()) == "startup")
  {
    m_restorePendingAfterStartup = true;
    FnTv::Log("UI：恢复播放等待启动校验结束");
    return false;
  }
  if (!m_session->HasToken())
  {
    FnTv::Log("UI：有未完成的播放记录，但当前没有登录会话，不恢复");
    return false;
  }
  // 字符串比较：`CurrentScreenName()` 返回的是 `TopId().c_str()` 的指针，
  // 与字面量用 `==` 比的是地址，恒不相等（判据会永远放行）。
  if (std::string_view(CurrentScreenName()) == "player") return false;   // 已在播放页（幂等）

  std::string raw;
  if (!m_services->Storage().GetString("pending_play", raw) || raw.empty()) return false;

  std::string lines[10];
  size_t count = 0;
  size_t start = 0;
  while (count < 10 && start <= raw.size())
  {
    size_t end = raw.find('\n', start);
    if (end == std::string::npos) end = raw.size();
    std::string line = raw.substr(start, end - start);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines[count++] = std::move(line);
    if (end == raw.size()) break;
    start = end + 1;
  }
  if (count == 0 || lines[0].empty()) return false;

  // 跨账号保护：记录来自别的账号时直接放弃（否则会拿旧 guid 在当前账号下打开而落错误页）。
  // 记录缺 host/user 行（旧版本写的、文件截断）一律按不匹配处理 —— 放行等于用未知账号
  // 的 guid 去打开，结果只会是错误页。
  const std::string host = m_session->Host();
  const std::string user = m_session->User();
  if (count <= 5 || lines[4].empty() || lines[5].empty() || lines[4] != host ||
      !SameUser(lines[5], user))
  {
    FnTv::Log("UI：跳过未完成的播放记录（账号不匹配：记录 %s@%s，当前 %s@%s）",
              count > 5 ? lines[5].c_str() : "(缺)", count > 4 ? lines[4].c_str() : "(缺)",
              user.c_str(), host.c_str());
    return false;
  }

  ScreenParams params;
  params.guid = lines[0];
  if (count > 1) params.title = lines[1];
  if (count > 2 && !lines[2].empty()) params.extra.push_back({"series", lines[2]});
  if (count > 3 && !lines[3].empty()) params.index = std::atoi(lines[3].c_str());
  static const char* const kTrackKeys[] = {"media", "video", "audio", "subtitle"};
  for (int i = 0; i < 4; ++i)
  {
    if (count > static_cast<size_t>(6 + i) && !lines[6 + i].empty())
      params.extra.push_back({kTrackKeys[i], lines[6 + i]});
  }
  params.extra.push_back({"restore", "1"});

  const bool ok = NavigateTo("player", std::move(params));
  if (ok) FnTv::Log("UI：恢复上次播放 %s（用户 %s）", lines[0].c_str(), user.c_str());
  else FnTv::Log("UI：恢复上次播放失败（导航被拒）");
  return ok;
}

void UiHostImpl::TryRestoreAfterStartupIfNeeded()
{
  if (!m_restorePendingAfterStartup || !m_nav) return;
  const std::string_view top = CurrentScreenName();
  // startup 仍在栈顶（网络失败留屏重试）时继续等。
  if (top == "startup") return;
  m_restorePendingAfterStartup = false;
  // 只有校验成功落到 home 才补恢复。落到 login 有两种：校验 invalid（token 已清）或
  // 网络失败后用户走「返回登录/切换服务器」逃生出口（token 仍在）——后者是用户主动改道，
  // 不能再把 player 压到 login 上；两种情况都取消本次自动恢复。
  if (top != "home")
  {
    FnTv::Log("UI：启动校验未进入首页（当前 %.*s），取消本次播放恢复",
              static_cast<int>(top.size()), top.data());
    return;
  }
  FnTv::Log("UI：启动校验通过进入首页，补做播放恢复");
  TryRestorePendingPlay();
}

void UiHostImpl::SetWindowActive(bool active)
{
  if (m_windowActive == active) return;
  m_windowActive = active;
  if (!m_playback) return;

  // 系统暂停的语义：
  //   · 失活只在「此刻确实在播」时暂停；回前台**不自动恢复**，由用户按 A 继续
  //     （切走再回来画面自己跑起来不是期望行为，2026-12-10 实机反馈）。
  //   · 「是否真的在播」由桥的工作线程判断 —— 这里读 Info() 是陈旧快照，会把用户刚按下的
  //     暂停误判成在播。
  //   · 放在宿主而不是屏里，是因为失活到挂起之间可能一帧都跑不到，屏的轮询会漏掉这次暂停。
  m_playback->SetBackgroundPaused(!active);
}

bool UiHostImpl::HandleThumb(InputEvent const& ev, InputEvent& out)
{
  if (std::abs(ev.dx) < kThumbDeadzone && std::abs(ev.dy) < kThumbDeadzone) return false;

  const auto now = std::chrono::steady_clock::now();
  if (m_lastThumbStep.time_since_epoch().count() != 0 &&
      now - m_lastThumbStep < std::chrono::milliseconds(kThumbRepeatMs))
    return false;
  m_lastThumbStep = now;

  out = InputEvent{};
  out.kind = InputKind::KeyDown;
  if (std::abs(ev.dx) >= std::abs(ev.dy))
    out.key = (ev.dx > 0.0f) ? Key::LeftThumbRight : Key::LeftThumbLeft;
  else
    out.key = (ev.dy > 0.0f) ? Key::LeftThumbDown : Key::LeftThumbUp;
  return true;
}

void UiHostImpl::ActivateFocus()
{
  if (m_focus.Activate()) return;
  Screen* top = m_nav ? m_nav->Top() : nullptr;
  if (!top) return;
  const std::string name(top->Id());
  if (m_noFocusScreen == name) return;
  m_noFocusScreen = name;
  FnTv::Log("WARN UI：屏 %s 没有可聚焦元素（A/Enter 不会激活任何控件）", name.c_str());
}

void UiHostImpl::Back()
{
  Screen* top = m_nav ? m_nav->Top() : nullptr;
  if (!top || !m_context) return;
  if (top->OnBack(*m_context)) return;
  if (!m_nav->Pop()) RequestExit();
}

void UiHostImpl::Dispatch(InputEvent const& ev)
{
  if (!m_context) return;

  // 1) 文本输入优先：编辑期间先给输入后端（系统键盘路径下它会把「系统键盘已收起」判掉，
  //    随后把事件交回下面照常分发；见 SystemTextInput::OnKey）。
  if (m_textInput && m_textInput->Editing())
  {
    if (m_textInput->OnKey(ev)) return;
  }

  Screen* top = m_nav ? m_nav->Top() : nullptr;
  if (!top) return;

  // 2) 键盘语义键 → 手柄等价（PC 键盘与自动化注入的键盘 VK 走同一套分发）。
  const bool firstPress = (ev.kind == InputKind::KeyDown);
  if (ev.kind == InputKind::Char)
  {
    if (ev.codepoint == 0x20)
    {
      // 空格 = A：只接 Char 通道，App 不额外发 KeyDown，保证「按一次只激活一次」。
      // 按住空格的 typematic 重复由 App 拦掉（非编辑态循环会误触破坏性对话框，issue #68）。
      // 注：已确认的 Char 不是手势键——长按用 A/Enter（LongPressGesture 只认它们）。
      ActivateFocus();
      return;
    }
    top->OnInput(*m_context, ev);
    return;
  }

  if (ev.key == Key::A || ev.key == Key::Enter)
  {
    // 屏先有机会：需要区分短按/长按的屏（账号页、播放页字幕行）用 framework/LongPressGesture
    // 在 KeyDown 就消费事件并在 KeyUp 返回 Tap 时自行补发激活，避免这里在 KeyDown 当帧
    // ActivateFocus 把长按吞掉；不消费则走默认焦点激活。
    if (top->OnInput(*m_context, ev)) return;
    if (firstPress) ActivateFocus();
    return;
  }
  if (IsDirectionKey(ev.key))
  {
    // 先给屏一次机会：播放屏要按方向键唤出 HUD（Kodi 同行为），列表要接方向键做自己的
    // 滚动/边缘判定。屏不消费（默认返回 false）才交给焦点管理器 —— 绝大多数屏走这条。
    if (top->OnInput(*m_context, ev)) return;
    if (ev.kind != InputKind::KeyUp) m_focus.Move(ev.key);
    return;
  }
  if (ev.key == Key::Tab)
  {
    if (ev.kind != InputKind::KeyUp) m_focus.MoveTab(true);
    return;
  }
  if (ev.key == Key::B || ev.key == Key::Escape || ev.key == Key::Backspace)
  {
    if (!firstPress) return;
    // 屏先有机会处理（关弹层/取消输入）；未消费才层级返回。
    if (top->OnInput(*m_context, ev)) return;
    Back();
    return;
  }

  // 3) 其余（X/Y/Menu/View/肩键/Char/KeyUp）交给屏；屏不消费就当无操作。
  top->OnInput(*m_context, ev);
}

void UiHostImpl::Input()
{
  if (!m_initialized || !m_input) return;

  InputEvent ev;
  int guard = 0;
  while (m_input->Poll(ev) && guard++ < 512)
  {
    if (ev.kind == InputKind::Thumb)
    {
      InputEvent synthetic;
      if (HandleThumb(ev, synthetic)) Dispatch(synthetic);
      continue;
    }
    Dispatch(ev);
  }
}

void UiHostImpl::Frame(double dtSeconds)
{
  if (!m_initialized) return;
  m_messages.Drain(MessageQueue::kDefaultDrainBudget);
  // 文本输入在最前：TSF 回调攒下的文本/布局/遮挡/收尾要赶在布局与绘制之前落地，
  // 否则这一帧画的是上一帧的文本（见 ITextInput.h 的重入约束）。
  if (m_textInput) m_textInput->Frame(dtSeconds);
  if (m_nav) m_nav->Frame(dtSeconds);
  // 启动校验结束（离开 startup 屏）后补上被门控的播放恢复（见 TryRestorePendingPlay）。
  TryRestoreAfterStartupIfNeeded();
  m_toast.Tick(dtSeconds);
  m_animator.Update(dtSeconds);
  m_focus.Frame(dtSeconds);
  // 帧末排空延迟析构：此刻栈上没有任何屏的方法在执行，Pop/Replace 里挪出来的屏才安全释放。
  // 放在最后一行只为「尽可能晚」：本帧所有可能让屏跑代码的调用（Drain 里的消息闭包、
  // 文本输入、nav.Frame）都已经过去。
  if (m_nav) m_nav->DrainRetired();
}

void UiHostImpl::Render()
{
  if (!m_initialized || !m_factory || !m_nav || !m_context || !m_proxy) return;

  const auto start = std::chrono::steady_clock::now();
  // 阶段标记只喂看门狗（App 侧 ProcessEvents / 视频 / Present 已各自标记）：
  // 取绘制目标、布局、绘制三段都在这一帧里，卡住时必须能分辨是哪一段。
  FnTv::SetLoopPhase(FnTv::LoopPhase::UiAcquire);
  IDrawContext* dc = m_factory->Acquire();
  if (!dc) return;

  m_proxy->SetTarget(dc);
  RenderFrame rf(*dc);
  rf.ResetCache();

  // 布局 → 焦点解析 → 绘制 → 焦点框：这样聚焦态不会慢一帧。
  FnTv::SetLoopPhase(FnTv::LoopPhase::UiLayout);
  m_focus.BeginFrame();
  m_nav->Layout(rf, Size{kCanvasW, kCanvasH});
  m_focus.EndFrame();

  FnTv::SetLoopPhase(FnTv::LoopPhase::UiDraw);
  const Rect canvas{0.0f, 0.0f, kCanvasW, kCanvasH};
  dc->PushClip(canvas);
  m_nav->Render(rf, Size{kCanvasW, kCanvasH});
  if (!m_nav->InTransition()) m_focus.DrawRing(rf);
  dc->PopClip();

  // Toast 在屏与焦点框之后画：它是窗口级反馈，不能被列表/弹层或焦点框盖住。
  m_toast.Draw(*dc);

  // 没焦点时给一次 WARN（每屏一次）：这是 C# 版「Xbox 首启按 A 无反应」的根因，必须可见。
  if (m_focus.Count() == 0)
  {
    Screen* top = m_nav->Top();
    const std::string name = top ? std::string(top->Id()) : std::string();
    if (!name.empty() && m_noFocusScreen != name)
    {
      m_noFocusScreen = name;
      FnTv::Log("WARN UI：屏 %s 本帧没有注册任何可聚焦元素", name.c_str());
    }
  }

  m_proxy->SetTarget(nullptr);
  m_factory->Release();

  const double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - start)
                        .count();
  m_sumRenderMs += ms;
  m_maxRenderMs = std::max(m_maxRenderMs, ms);
  ++m_renderSamples;
  ++m_frameIndex;
  if (m_frameIndex % 600 == 0 && m_renderSamples > 0)
  {
    FnTv::Log("UI 帧：avg=%.2f ms max=%.2f ms（%d 帧采样，屏 %s）",
              m_sumRenderMs / static_cast<double>(m_renderSamples), m_maxRenderMs, m_renderSamples,
              m_nav->TopId().c_str());
    m_sumRenderMs = 0.0;
    m_maxRenderMs = 0.0;
    m_renderSamples = 0;
  }
}

std::unique_ptr<IUiHost> CreateUiHost()
{
  return std::make_unique<UiHostImpl>();
}

} // namespace ui
