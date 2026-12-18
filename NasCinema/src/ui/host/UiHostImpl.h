// SPDX-License-Identifier: AGPL-3.0-or-later
// IUiHost 实现：装配绘制后端、服务层、输入、播放桥与屏；App.cpp 只调这一层。
//
// App 侧约定：
//   uiHost->Input();          // 每帧一次，消费 CoreWindow 事件（App 负责 Push）
//   uiHost->Frame(dtSeconds); // 状态机/动画（不 I/O）
//   uiHost->Render();         // 画到当前后缓冲（内部 Acquire/Release，不 Present）
// 顺序必须与 App 的「FrameMove → Render(video) → Render(ui) → Present」一致；UI 不能自己 Present。
#pragma once

#include "ui/contracts/UiHost.h"
#include "ui/framework/Animator.h"
#include "ui/framework/Focus.h"
#include "ui/framework/MessageQueue.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/Screen.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/host/ToastHost.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace ui
{

class IDrawContext;
class IDrawContextFactory;
class IWatchedState;

class UiHostImpl final : public IUiHost, public ScreenHost
{
public:
  UiHostImpl();
  ~UiHostImpl() override;

  // ---- IUiHost ----
  bool Init(DX::DeviceResources& resources, IDrawContextFactory& drawContexts, IUiServices& services,
            IPlaybackBridge& playback, IInputSource& input, ITextInput& textInput) override;
  // 自检/桌面用：不传 DeviceResources（host 只把它转交 backend，自己不解引用）。
  bool InitForTest(IDrawContextFactory& drawContexts, IUiServices& services,
                   IPlaybackBridge& playback, IInputSource& input, ITextInput& textInput);
  void Input() override;
  void Frame(double dtSeconds) override;
  void Render() override;
  void Shutdown() override;
  char const* CurrentScreenName() const override;

  // ---- ScreenHost ----
  Navigation& Nav() override;
  FocusManager& Focus() override;
  MessageQueue& Messages() override;
  Animator& Anim() override;
  ScreenContext& Context() override;
  PresentationMode Presentation() const override { return m_presentation; }
  void ShowToast(std::wstring text) override;
  void RequestExit() override;

  // ---- 宿主扩展（App.cpp / 自检用；屏不 include 本头） ----
  bool ExitRequested() const { return m_exitRequested; }
  void ClearExitRequest() { m_exitRequested = false; }
  void SetPresentationMode(PresentationMode mode);
  // 窗口激活态（App 用 CoreWindow.Activated / VisibilityChanged / CoreApplication.Suspending
  // 三条来源推）。失活时暂停正在播的视频，回前台只恢复自己暂停的那一笔。
  void SetWindowActive(bool active);
  ITextInput& TextInput() { return *m_textInput; }
  bool Initialized() const { return m_initialized; }
  // 自检用：窗口级 Toast 的当前文本 / 是否可见。
  std::wstring const& CurrentToast() const { return m_toast.Text(); }
  bool ToastVisible() const { return m_toast.Visible(); }
  // 调试/DEVHOOKS：直接跳到某个已注册屏
  bool NavigateTo(std::string_view id, ScreenParams params = {});
  // 进程上次被系统终止（Terminated）时回到离开时的播放页（issue #30）。
  // 读单键记录 `pending_play`（行式：guid/title/series/index/host/user/media/video/audio/subtitle），
  // 由 PlayerScreen 在 OnEnter 写、会话变化时刷新、OnLeave 删；被系统杀掉时 OnLeave 不会执行，
  // 记录因此留存。这里只导航、**不删记录** —— 记录在下一次干净退出时由播放屏自己清掉。
  // 未登录、当前已在播放页、记录缺失、账号不匹配（含缺 host/user 行）时返回 false。
  bool TryRestorePendingPlay();
  // 启动校验（startup 屏）结束前 App 就可能尝试恢复播放：先挂起，等 startup 离开后补一次。
  // App 侧 m_restoreAttempted 只调一次，重试责任在 host 内部。
  void TryRestoreAfterStartupIfNeeded();

private:
  class DrawProxy;

  bool InitInternal(DX::DeviceResources* resources, IDrawContextFactory& drawContexts,
                    IUiServices& services, IPlaybackBridge& playback, IInputSource& input,
                    ITextInput& textInput);
  void Dispatch(InputEvent const& ev);
  bool HandleThumb(InputEvent const& ev, InputEvent& out);
  void ActivateFocus();
  void Back();

  // 只存指针：契约要求 host 不 include DeviceResources 实现头。
  DX::DeviceResources* m_resources = nullptr;
  IDrawContextFactory* m_factory = nullptr;
  IUiServices* m_services = nullptr;
  IPlaybackBridge* m_playback = nullptr;
  IInputSource* m_input = nullptr;

  std::unique_ptr<ISession> m_session;
  std::unique_ptr<IServerBook> m_servers;
  std::unique_ptr<IAccountBook> m_accounts;
  std::unique_ptr<ISearchHistory> m_search;
  std::unique_ptr<IVodApi> m_vod;
  std::unique_ptr<IWatchedState> m_watched;

  // 只存指针：文本输入由上层持有（UWP 传 SystemTextInput，自检传测试替身）。
  ITextInput* m_textInput = nullptr;
  std::unique_ptr<DrawProxy> m_proxy;
  std::unique_ptr<ScreenContext> m_context;
  std::unique_ptr<Navigation> m_nav;

  FocusManager m_focus;
  MessageQueue m_messages;
  Animator m_animator;
  ToastHost m_toast;

  PresentationMode m_presentation = PresentationMode::Desktop;
  bool m_initialized = false;
  bool m_exitRequested = false;
  // 窗口激活态（去重用；系统暂停的记账在播放桥的工作线程上，见 SetWindowActive）。
  bool m_windowActive = true;

  // 诊断：UI 单帧耗时（布局+绘制，不含 Present）
  uint64_t m_frameIndex = 0;
  double m_sumRenderMs = 0.0;
  double m_maxRenderMs = 0.0;
  int m_renderSamples = 0;
  std::string m_noFocusScreen;
  std::chrono::steady_clock::time_point m_lastThumbStep{};
  // 启动校验期间到达的播放恢复请求挂起，校验结束后在 Frame 里补一次（issue #61）。
  bool m_restorePendingAfterStartup = false;
};

} // namespace ui
