// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// NAS 影院 播放器（全 C++ CoreWindow 版）。
//
// 架构对照 Kodi 21.1-Omega：
//   App（本类）          ≈ CApplication + CWinSystemWin10DX 的事件循环
//   DX::DeviceResources  ≈ DX::DeviceResources（kodi/render/dx/DeviceResources）
//   CWinSystemUWP        ≈ CWinSystemWin10DX（kodi/render/WinSystem）
//   CWinRenderer         ≈ CWinRenderer（kodi/render/WinRenderer，几何来自 CBaseRenderer）
//   CRenderManager       ≈ CRenderManager（kodi/render/RenderManager）
//   CVideoPlayer         ≈ CVideoPlayer（kodi/player，下游四模块由 PlayerFactories 注入）
//
// 装配在 InitPlaybackLayer()：CSysInfo → WinSystem+UpdateResolutions → ServiceBroker
// → 渲染器工厂 → CVideoPlayer + PlayerFactories。只有 App 知道「用哪套实现」。
//
// 不用 XAML：EntryPoint 是进程级的，XAML 应用拿不到
// CreateSwapChainForCoreWindow，因此只能渲染 1080p。

#include <windows.h>

#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Core.h>

#include <memory>
#include <string>

#ifdef FNTV_DISPLAY_PROBE
// 探针要用到异步操作的同步等待，这里提前引入投影头（只在开发构建里）。
// Collections 必须显式引入：GetSupportedDisplayModes 返回 IVectorView，
// 它的 GetAt 在 collections 头里才定义完，缺了会报 C3779「要使用将会返回 auto 的函数」。
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.Display.Core.h>
#endif

#include "kodi/render/dx/DeviceResources.h"

#include <memory>
#include <string>

class CWinSystemUWP;
class CVideoPlayer;
class IPlayerCallback;

namespace ui
{
class IUiHost;
class UiHostImpl;
class IInputSource;
class IUiServices;
class IDrawContextFactory;
class IPlaybackBridge;
class SystemTextInput;
namespace d2d
{
class CDrawContext;
}
}

namespace FnTv
{
    class App : public winrt::implements<App,
        winrt::Windows::ApplicationModel::Core::IFrameworkView,
        winrt::Windows::ApplicationModel::Core::IFrameworkViewSource>
    {
    public:
        App();
        ~App();

        // IFrameworkViewSource
        winrt::Windows::ApplicationModel::Core::IFrameworkView CreateView();

        // IFrameworkView
        void Initialize(winrt::Windows::ApplicationModel::Core::CoreApplicationView const& view);
        void SetWindow(winrt::Windows::UI::Core::CoreWindow const& window);
        void Load(winrt::hstring const& entryPoint);
        void Run();
        void Uninitialize();

    private:
        void OnKeyDown(winrt::Windows::UI::Core::CoreWindow const& sender,
                       winrt::Windows::UI::Core::KeyEventArgs const& args);
        void OnWindowSizeChanged(winrt::Windows::UI::Core::CoreWindow const& sender,
                                 winrt::Windows::UI::Core::WindowSizeChangedEventArgs const& args);
        // 窗口激活态：进/出后台要暂停/恢复播放（官方 `PlayerActivity.onStop/onResume`）。
        // 三条来源同时订阅 —— 主机上到底哪条会来没有定论，`UpdateWindowActive` 做去重，
        // 日志记来源字符串，真机一次就能定论。
        void OnWindowActivated(winrt::Windows::UI::Core::CoreWindow const& sender,
                               winrt::Windows::UI::Core::WindowActivatedEventArgs const& args);
        void OnWindowVisibilityChanged(
            winrt::Windows::UI::Core::CoreWindow const& sender,
            winrt::Windows::UI::Core::VisibilityChangedEventArgs const& args);
        // CoreApplication 的两个事件是 EventHandler<T>（sender 是 IInspectable）。
        void OnAppSuspending(winrt::Windows::Foundation::IInspectable const& sender,
                             winrt::Windows::ApplicationModel::SuspendingEventArgs const& args);
        void OnAppResuming(winrt::Windows::Foundation::IInspectable const& sender,
                           winrt::Windows::Foundation::IInspectable const& args);
        void UpdateWindowActive(char const* source);
        // 上次进程被系统终止（Terminated）时，把用户带回离开时的播放页（issue #30）。
        // 依赖 Host 的 TryRestorePendingPlay；记录由 PlayerScreen 在 OnEnter/OnLeave 维护。
        void MaybeRestoreAfterPlaybackTermination();

        // ---- Phase 2 UI（src/ui）----
        // 输入只做「事件 → ui::InputEvent」的翻译；语义（A/方向/B/文本输入）在 UiHost 里，
        // 这样 PC 键盘与主机手柄走同一条路径（t78：自动化注入只能走键盘通道）。
        void OnKeyUp(winrt::Windows::UI::Core::CoreWindow const& sender,
                     winrt::Windows::UI::Core::KeyEventArgs const& args);
        void OnCharacterReceived(
            winrt::Windows::UI::Core::CoreWindow const& sender,
            winrt::Windows::UI::Core::CharacterReceivedEventArgs const& args);
        bool InitUiLayer();
        void ShutdownUiLayer();
        void PushUiKey(winrt::Windows::System::VirtualKey key, bool down);
        bool RenderUiFrame();
        void UpdateUiPlaybackMode();
        // 播放会话（Opening/Playing/Paused）：出图与呈现模式的唯一判据。
        // 照 Kodi 的 CApplication::IsFullScreenVideo() —— 它不看 hasVideo，暂停也算在会话内。
        bool PlaybackSessionActive() const;

        // 每 10 秒一行心跳：主机上挂不了调试器，判断「进程还活着 / 没被配额杀掉」只能看
        // 日志里的帧数与内存曲线（与旧架构 MemoryWatch 同节奏，便于对照）。
        // 播放时追加 CVideoPlayer::GetGeneralInfo 的音画信息（Kodi 的 a/v 行）。
        void EmitHeartbeat();

        // 启动装配：设备 → 窗口系统 → 服务注册 → 工厂登记 → 播放器构造。
        // 顺序不能乱：CServiceBroker 必须先注册，移植代码里的 DX::Windowing() 才有落点；
        // CSysInfo 必须在创建任何解码器之前注入（DXVA surface 策略按平台分叉）。
        bool InitPlaybackLayer();
        void ShutdownPlaybackLayer();

#ifdef DEVHOOKS
        // 开发播放入口：LocalState\dev-url.txt（第一行 URL，后续行 "Key: Value" 请求头）。
        // 发行构建不含这段。
        void StartDevPlayback();
        // 从 LocalState\dev-authx.json 载入 Authx 口令（两条入口共用）。
        void LoadDevAuthx();
        // 统一启动：dev-url.txt 与启动参数（fnurl:）都走这里。
        void StartPlayback(std::string const& url);
#endif
#ifdef FNTV_DISPLAY_PROBE
        // 显示模式探针：只在 /p:FnTvDisplayProbe=true 时编入，发行构建不含。
        // 回答「纯 CoreWindow 切到 4K/HDR 后是 3840x2160 还是 1920x1080」，
        // 并打出主机+显示器回报的完整模式表（有没有 1440p 决定 2K 验收能否成立）。
        void ProbeDisplayModes();
        void ProbeStep();
        void LogDisplayQuad(char const* tag);
        void LogModeTable();
        bool ApplyDisplayMode(uint32_t width, uint32_t height, bool hdr);
        // 切模式不触发 CoreWindow.SizeChanged，
        // 必须主动重读 Bounds 再 Resize 交换链；不重建交换链（Xbox 上重建会丢真 4K）。
        void ResyncAfterModeChange(char const* tag);
        bool WaitOp(winrt::Windows::Foundation::IAsyncOperation<bool> const& op, DWORD timeoutMs);
        // SetDefaultDisplayModeAsync 返回 IAsyncAction（无返回值），与切模式的重载不同，
        // 得单独等一个版本。
        bool WaitAction(winrt::Windows::Foundation::IAsyncAction const& action, DWORD timeoutMs);

        int m_probeStep = -1;
        ULONGLONG m_probeStart = 0;
        uint32_t m_probeTargetW = 0;
        uint32_t m_probeTargetH = 0;
#endif

        winrt::Windows::UI::Core::CoreWindow m_window{ nullptr };
        winrt::event_token m_keyDownToken{};
        winrt::event_token m_sizeChangedToken{};
        // 窗口激活态（见 UpdateWindowActive）。m_windowActiveCached 只在变化时下发给 UI 宿主。
        winrt::event_token m_activatedToken{};
        winrt::event_token m_visibilityToken{};
        winrt::event_token m_suspendingToken{};
        winrt::event_token m_resumingToken{};
        bool m_windowVisible = true;
        bool m_windowActivated = true;
        bool m_windowActiveCached = true;
        // 上次进程的执行状态（IActivatedEventArgs::PreviousExecutionState，-1 = 还没收到）。
        // 3 = Terminated：进程在后台被系统回收，冷启动时应恢复播放页（issue #30）。
        int m_previousExecutionState = -1;
        bool m_restoreAttempted = false;

        // 单一设备入口（kodi/render/dx/DeviceResources.h）。输出尺寸的取法：
        // Xbox 取 HdmiDisplayInformation 当前模式的原始像素，PC 退回 Bounds × dpi/96。
        std::unique_ptr<DX::DeviceResources> m_resources;
        // 窗口系统（契约 IWindowSystem）：view 矩形、HDR 色空间、切显示模式。
        // 注册进 CServiceBroker 后，移植代码里的 DX::Windowing()->xxx 就能直接用。
        std::unique_ptr<CWinSystemUWP> m_winSystem;

        // 播放器（player/）。构造依赖 PlayerFactories 注入，见 InitPlaybackLayer()。
        std::unique_ptr<CVideoPlayer> m_player;
        std::unique_ptr<IPlayerCallback> m_playerCallback;

        bool m_running = false;
        int m_frames = 0;
        ULONGLONG m_lastHeartbeat = 0;
#ifdef DEVHOOKS
        // 启动参数（Device Portal 远启可带 args）。开发构建用它传播放 URL，
        // 因为 Device Portal 拒收上传到主机 LocalState 的文件（500 File move failed）。
        std::string m_launchArguments;
#endif
        // seek / 暂停钩子（-DevSeekSec / -DevSeekRepeat / -DevPauseSec）。
        // 与起停循环独立，各有计时；用于自动化验证 seek 响应与暂停恢复。
        void StepDevSeekPause();
        bool m_devSeeking = false;
        bool m_devSeekDone = false;
        int m_devSeekRemaining = 0;
        int64_t m_devSeekPosMs = 0;
        ULONGLONG m_devSeekNext = 0;
        bool m_devPaused = false;
        bool m_devPauseDone = false;
        ULONGLONG m_devPauseAt = 0;
        bool m_devCrashDone = false;
        // 倍速钩子（-DevSpeed / -DevSpeedSec）：起播后第 N 秒切到倍率，用来在主机上
        // 自动化复现「2.0x 无声 / 起播闸门 / seek 后恢复」。0 = 不启用。
        bool m_devSpeedDone = false;
        // 起播时刻：起停 / seek / 暂停 / 崩溃四类钩子共用（所以放在宏外面）。
        ULONGLONG m_devPlayStart = 0;

#ifdef FNTV_DEV_STOP_SEC
        // 起停循环状态（-DevStopSec / -DevRepeats）。验 CloseStream 竞争修复。
        void StepDevStopRepeat();
        std::string m_devUrl;
        int m_devPlayCount = 0;
        bool m_devStopping = false;
#endif
        // Present 语义（Kodi WinSystemWin10DX::PresentRenderImpl）：本帧有内容才 Present，
        // 否则 Sleep 40ms 让出 CPU。空闲时不再按 60fps 空转。
        // m_idleCleared：当前这段空闲态是否已经清过一次底。
        // 不能用「上一帧是否渲染」代替 —— 启动时那个值是 false，
        // 会导致窗口一次都不清、直接显示交换链里的垃圾内容。
        bool m_idleCleared = false;
        ULONGLONG m_lastPresent = 0;

        // ---- Phase 2 UI（src/ui）----
        // 声明顺序 = 析构逆序：m_uiHost 最先销毁（它引用下面所有服务），绘制后端最后。
        std::unique_ptr<ui::IDrawContextFactory> m_uiDrawFactory;
        std::unique_ptr<ui::d2d::CDrawContext> m_uiDrawContext;
        std::unique_ptr<ui::IUiServices> m_uiServices;
        std::unique_ptr<ui::IPlaybackBridge> m_uiPlayback;
        std::unique_ptr<ui::IInputSource> m_uiInput;
        // 文本输入（系统虚拟键盘）：host 只拿指针，所以它必须比 host 活得久。
        std::unique_ptr<ui::SystemTextInput> m_uiTextInput;
        std::unique_ptr<ui::IUiHost> m_uiHost;
        ui::UiHostImpl* m_uiHostRaw = nullptr;
        winrt::event_token m_keyUpToken{};
        winrt::event_token m_charToken{};
        LARGE_INTEGER m_uiClockFreq{};
        LARGE_INTEGER m_uiClockPrev{};
        bool m_uiModePlayback = false;
    };
}
