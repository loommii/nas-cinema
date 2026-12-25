// SPDX-License-Identifier: AGPL-3.0-or-later
#include "App.h"
#include "Log.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/platform/FFmpegLog.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/platform/SysInfo.h"
#include "kodi/render/RenderFactory.h"
#include "kodi/render/WinSystem.h"
#include "kodi/player/PlayerFactory.h"
#include "kodi/player/VideoPlayer.h"
#include "kodi/codec/DVDFactoryCodec.h"
#include "kodi/demux/DVDDemuxFFmpeg.h"
#include "kodi/input/FileInputStream.h"
#include "kodi/input/HttpInputStream.h"
#include "kodi/render/RenderManager.h"

#include "ui/backend/d2d/D2DDrawContext.h"
#include "ui/contracts/UiHost.h"
#include "ui/framework/InputSource.h"
#include "ui/framework/SystemTextInput.h"
#include "ui/host/UiHostImpl.h"

#if defined(DEVHOOKS) && defined(FNTV_DEV_OSK)
#include "devprobe/OskSpike.h"
#endif

#include <winrt/Windows.ApplicationModel.Activation.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Graphics.Display.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.System.Profile.h>
#include <winrt/Windows.Storage.h>

#ifdef FNTV_DISPLAY_PROBE
#include <winrt/Windows.Graphics.Display.Core.h>
#include <Gamingdeviceinformation.h>
#endif

#include <algorithm>
#include <mutex>
#include <cstdio>
#include <sstream>

using namespace winrt;
using namespace winrt::Windows::ApplicationModel::Core;
using namespace winrt::Windows::UI::Core;

namespace FnTv
{
    namespace
    {
        // 播放控制 → App 的回调。App 自建播放器（DEVHOOKS 的 dev-url 直达）用它，
        // 状态变化只落日志；UI 播放的回报走 UiPlaybackBridge。
        // 与 Kodi 的差别：Kodi 走 CJobQueue 投递到 GUI 线程，本工程没有 GUI 线程，
        // 直接在播放线程里同步打日志（偏离项见 player/README 第 8 条）。
        class PlayerCallback : public IPlayerCallback
        {
        public:
            void OnPlayBackStarted() override { Log("播放：已开始"); }
            void OnPlayBackEnded() override { Log("播放：已结束（EOF）"); }
            void OnPlayBackStopped() override { Log("播放：已停止"); }
            void OnPlayBackError() override { Log("播放：出错"); }
            void OnPlayBackPaused() override { Log("播放：暂停"); }
            void OnPlayBackResumed() override { Log("播放：恢复"); }
            void OnPlayBackSpeedChanged(int speed) override { Log("播放：变速 %dx", speed); }
            void OnPlayBackSeek(int64_t time, int64_t offset) override
            {
                Log("播放：seek 到 %lld ms（偏移 %lld）",
                    static_cast<long long>(time), static_cast<long long>(offset));
            }
            void OnAVStarted() override { Log("播放：音画已就绪"); }
            void OnAVChange() override { Log("播放：音画变化"); }
        };

        // CoreWindow 的 VirtualKey → ui::Key（框架语义键）。
        // 主机手柄（Gamepad*）与键盘语义键走同一张映射：Enter=确认、Escape/Backspace=返回、
        // 方向键=DPad、Tab=焦点序（PC 键盘与 Xbox 远程注入的键盘 VK 因此与手柄等价）。
        // Space 不在这里映射：它走 CharacterReceived → InputKind::Char（编辑态插入空格，
        // 非编辑态由 host 当成 A），避免与 KeyDown 双触发。
        char const* PlaybackStateName(ui::PlaybackState state)
        {
            switch (state)
            {
            case ui::PlaybackState::Idle: return "Idle";
            case ui::PlaybackState::Opening: return "Opening";
            case ui::PlaybackState::Playing: return "Playing";
            case ui::PlaybackState::Paused: return "Paused";
            case ui::PlaybackState::Stopped: return "Stopped";
            case ui::PlaybackState::Error: return "Error";
            }
            return "Unknown";
        }

        ui::Key MapUiKey(winrt::Windows::System::VirtualKey key)
        {
            using winrt::Windows::System::VirtualKey;
            switch (key)
            {
            case VirtualKey::GamepadA: return ui::Key::A;
            case VirtualKey::GamepadB: return ui::Key::B;
            case VirtualKey::GamepadX: return ui::Key::X;
            case VirtualKey::GamepadY: return ui::Key::Y;
            case VirtualKey::GamepadLeftShoulder: return ui::Key::LeftShoulder;
            case VirtualKey::GamepadRightShoulder: return ui::Key::RightShoulder;
            case VirtualKey::GamepadMenu: return ui::Key::Menu;
            case VirtualKey::GamepadView: return ui::Key::View;
            case VirtualKey::GamepadDPadUp: return ui::Key::DPadUp;
            case VirtualKey::GamepadDPadDown: return ui::Key::DPadDown;
            case VirtualKey::GamepadDPadLeft: return ui::Key::DPadLeft;
            case VirtualKey::GamepadDPadRight: return ui::Key::DPadRight;
            case VirtualKey::GamepadLeftThumbstickUp: return ui::Key::LeftThumbUp;
            case VirtualKey::GamepadLeftThumbstickDown: return ui::Key::LeftThumbDown;
            case VirtualKey::GamepadLeftThumbstickLeft: return ui::Key::LeftThumbLeft;
            case VirtualKey::GamepadLeftThumbstickRight: return ui::Key::LeftThumbRight;
            case VirtualKey::Enter: return ui::Key::Enter;
            case VirtualKey::Escape: return ui::Key::Escape;
            case VirtualKey::Back: return ui::Key::Backspace;
            case VirtualKey::Up: return ui::Key::Up;
            case VirtualKey::Down: return ui::Key::Down;
            case VirtualKey::Left: return ui::Key::Left;
            case VirtualKey::Right: return ui::Key::Right;
            case VirtualKey::Tab: return ui::Key::Tab;
            default: return ui::Key::None;
            }
        }

#ifdef DEVHOOKS
        // 开发构建的 HTTP 选项（dev-url.txt 的请求头 + dev-authx.json 的口令）。
        // 发行构建不定义这个变量，引用它的代码也都在 #ifdef DEVHOOKS 里。
        KodiInput::HttpOptions g_devHttpOptions;
#endif
    }

    App::App() = default;

    App::~App()
    {
        // 正常路径 Uninitialize 已收过；这里兜底（异常/提前返回）。Shutdown 是幂等的。
        ShutdownUiLayer();
    }

    IFrameworkView App::CreateView()
    {
        // IFrameworkViewSource 返回同一实例即可（Kodi 也是这样）。
        return *this;
    }

    void App::Initialize(CoreApplicationView const& view)
    {
        // 让应用真正拿到焦点，否则收不到 KeyDown（AGENTS.md 规则 3：Xbox 上按键可达性的坑）。
        view.Activated([this](CoreApplicationView const&,
                              winrt::Windows::ApplicationModel::Activation::IActivatedEventArgs const& args) {
            // 上次进程是否被系统回收：这是 issue #30「切后台被终止、切回冷启动」的唯一触发信号。
            // 值：0 NotRunning / 1 Running / 2 Suspended / 3 Terminated / 4 ClosedByUser。
            // 这行日志同时是实机验证「Xbox 到底报哪个值」的判据，不要删。
            m_previousExecutionState = static_cast<int>(args.PreviousExecutionState());
            {
                char const* name = "未知";
                switch (m_previousExecutionState)
                {
                    case 0: name = "NotRunning"; break;
                    case 1: name = "Running"; break;
                    case 2: name = "Suspended"; break;
                    case 3: name = "Terminated"; break;
                    case 4: name = "ClosedByUser"; break;
                    default: break;
                }
                Log("激活：PreviousExecutionState=%d（%s）", m_previousExecutionState, name);
            }
#ifdef DEVHOOKS
            // 捕获启动参数：Device Portal 远启可以带 args（AGENTS.md 规则 7）。
            // 这是往主机传播放 URL 的唯一可靠通道 —— Device Portal 拒收上传到
            // LocalState 的文件（500 File move failed）。
            try
            {
                if (auto launch = args.as<winrt::Windows::ApplicationModel::Activation::ILaunchActivatedEventArgs>())
                {
                    std::wstring wide(launch.Arguments().c_str());
                    m_launchArguments.assign(wide.begin(), wide.end());
                }
            }
            catch (...) {}
#endif
            if (m_window) m_window.Activate();
            // Activated 可能早于 Run()/InitUiLayer：宿主未就绪时那次调用会 no-op，
            // 由 InitUiLayer 末尾的第二次调用补上（m_restoreAttempted 保证只做一次）。
            MaybeRestoreAfterPlaybackTermination();
        });
        Log("Initialize");
    }

    void App::SetWindow(CoreWindow const& window)
    {
        m_window = window;
        m_keyDownToken = m_window.KeyDown({ this, &App::OnKeyDown });
        m_keyUpToken = m_window.KeyUp({ this, &App::OnKeyUp });
        m_charToken = m_window.CharacterReceived({ this, &App::OnCharacterReceived });
        m_sizeChangedToken = m_window.SizeChanged({ this, &App::OnWindowSizeChanged });
        // 窗口激活态三源（主机上哪条会来未知，去重在 UpdateWindowActive 里）。
        m_activatedToken = m_window.Activated({ this, &App::OnWindowActivated });
        m_visibilityToken = m_window.VisibilityChanged({ this, &App::OnWindowVisibilityChanged });
        m_suspendingToken = CoreApplication::Suspending({ this, &App::OnAppSuspending });
        m_resumingToken = CoreApplication::Resuming({ this, &App::OnAppResuming });
        Log("SetWindow");
    }

    void App::Load(hstring const& entryPoint)
    {
        Log("Load entryPoint=%ls", entryPoint.c_str());
    }

    // 事件泵 + 渲染循环。
    //
    // 照 MinUwpD3D 实机验证过的写法（也是 Kodi 在 UWP 上的做法）：
    //   · ProcessEvents(ProcessAllIfPresent) 只处理已排队事件，不阻塞
    //   · 每轮渲染一帧，然后 Sleep 到下一帧时刻
    // ProcessOneAndAllPending 会阻塞（没有事件时出不来）；把渲染挪到定时器、
    // 让 Run() 返回也不行（框架立刻 Uninitialize）。
    void App::Run()
    {
        Log("Run 进入渲染循环");

        // 崩溃现场保护要赶在任何可能崩的事之前装上：
        // 两次实测崩溃都只留下「倒数第二行」，真正的那一步缺失。
        InstallCrashHandlers();

        // 日志级别由 KodiLogLevel() 统一决定（dev-loglevel.txt → FnDevLogLevel → INFO），
        // 这里只把它应用到 KodiCompat，并记一行方便核对。
        {
            const int lvl = KodiLogLevel();
            if (lvl >= 0)
            {
                KodiCompat::SetLevel(lvl);
                Log("日志级别：%d（来自 dev-loglevel.txt 或 FnDevLogLevel）", lvl);
            }
        }
        // 看门狗：主线程超过 5 秒没推进就由后台线程写一行。
        // 用来区分「崩溃」（有 WER）与「卡死后被系统终止」（无 WER、日志戛然而止）。
        StartWatchdog(5000);

        m_resources.reset(new DX::DeviceResources());
        if (!m_resources->Initialize(m_window))
        {
            LogW(L"D3D 初始化失败：" + m_resources->LastError());
            m_resources.reset();
            return;
        }
        LogW(L"D3D 就绪：" + m_resources->Diagnostics());

        if (!InitPlaybackLayer())
        {
            Log("播放层初始化失败，只保留清屏循环");
        }
        else
        {
            // UI 依赖：绘制后端（D2D 复用 DeviceResources）、服务层、播放桥（CServiceBroker 已注册）。
            if (!InitUiLayer())
            {
                Log("UI 初始化失败：保留播放层与清屏循环（不影响播放）");
            }
        }

        m_running = true;
        m_lastHeartbeat = GetTickCount64();

#ifdef FNTV_DISPLAY_PROBE
        m_probeStart = GetTickCount64();
        ProbeDisplayModes();
#endif

#ifdef DEVHOOKS
        // 系统虚拟键盘探针（-DevOsk）：状态机在渲染循环里跑，不阻塞 Present。
        // 同步跑会让「键盘弹不弹」与「渲染循环是否运行」混在一起，分不清原因（见 OskSpike.h）。
#ifdef FNTV_DEV_OSK
        DevProbe::StartOskSpike();
#endif
        StartDevPlayback();
#endif

        // 事件泵 + 渲染循环。
        //
        // 语义照 Kodi CWinSystemWin10DX::PresentRenderImpl：
        //   · 本帧有内容上屏 → Present
        //   · 没内容 → Sleep(40ms) 让出 CPU，而不是按 60fps 空转
        // 空闲时不再每 16ms 清屏 Present：旧写法在播放时白烧 GPU，还会干扰 vsync 追随。
        while (m_running)
        {
            // 先踢狗再进事件泵：卡在 ProcessEvents 里同样会被计时到。
            // 只踢狗不打阶段的话，卡在事件泵与卡在渲染/呈现长得一模一样，而两者的排查方向正好相反；
            // 阶段名由 SetLoopPhase 在每段边界写入，看门狗告警行会带出来。
            KickWatchdog();
            SetLoopPhase(LoopPhase::ProcessEvents);
            m_window.Dispatcher().ProcessEvents(CoreProcessEventsOption::ProcessAllIfPresent);

#ifdef FNTV_DEV_OSK
            DevProbe::TickOskSpike();
#endif

            // 帧间隔：动画/转场只吃 dt，不在 UI 线程 sleep。
            double dtSeconds = 0.0;
            if (m_uiClockFreq.QuadPart > 0)
            {
                LARGE_INTEGER nowTick{};
                QueryPerformanceCounter(&nowTick);
                if (m_uiClockPrev.QuadPart != 0)
                {
                    dtSeconds = static_cast<double>(nowTick.QuadPart - m_uiClockPrev.QuadPart) /
                                static_cast<double>(m_uiClockFreq.QuadPart);
                }
                m_uiClockPrev = nowTick;
                dtSeconds = std::clamp(dtSeconds, 0.0, 0.25);
            }

            // UI：先消费输入，再推进状态（输入里可能触发 Push/Pop，状态推进只针对新栈顶）。
            if (m_uiHost)
            {
                SetLoopPhase(LoopPhase::UiInput);
                m_uiHost->Input();
                SetLoopPhase(LoopPhase::UiFrame);
                m_uiHost->Frame(dtSeconds);
            }

            bool rendered = false;

            // 【D3D 立即上下文的独占区】（代码评审 P0-3）
            // 这一段里的每个调用都走 DeviceResources 的同一个 ID3D11DeviceContext
            // （immediate context）：清后缓冲、DXVA-HD 视频 blit、字幕合成、D2D UI 帧、Present。
            // 它不是线程安全的，而工作线程此刻可能正在 CDrawContext::CreateFromBgra 上传海报纹理，
            // D2D 位图创建底层同样要用这个 device/context。只锁 Present 不够：播放中拉海报
            // （结束页封面、详情页滚动加载）会与位图创建共用 device，裸调用偶发 0xC0000005。
            // 所以整段纳入同一把锁（递归锁，UI 帧内部还会再取一次）；
            // 工作线程的纹理上传也拿这把锁，两边彻底串行。
            // 锁只在这一段持有：输入/状态推进（m_uiHost->Input/Frame）不在锁内，
            // 工作线程不会被我们每帧的长活饿死。
            // 这把锁要和工作线程（海报纹理上传）抢，等锁本身也可能是停摆点，所以单列一个阶段。
            SetLoopPhase(LoopPhase::D3DLock);
            auto exclusiveFrame = m_uiDrawContext
                                      ? m_uiDrawContext->AcquireExclusive()
                                      : std::unique_lock<std::recursive_mutex>();

            SetLoopPhase(LoopPhase::Video);

            // 出图职责照 Kodi：CApplication::Render（GUI 帧）与 CGUIWindowFullScreen::RenderEx（视频帧）。
            // 播放会话内每帧都是「清黑 → 画视频 → 叠 OSD」，clear 由这一层显式给。
            // 播放态不清屏不行：视频一旦没上来，上一张桌面帧会永远留在屏上（t104 主机实测 32 分钟不变）。
            const bool playbackSession = PlaybackSessionActive();
            if (playbackSession && m_resources)
            {
                // 等价 Kodi 的 clear=true：视频画上来就盖住黑底，画不上来就是黑屏，绝不把残影当背景。
                const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                m_resources->ClearBackBuffer(black);
                rendered = true;
            }

            if (m_player && m_player->IsPlaying())
            {
                // FrameMove 推进渲染队列（vsync 追随/丢帧判定），Render 把当前帧 blit 上屏。
                // 顺序照 Kodi CApplication::Render：先 FrameMove 后 Render。
                m_player->FrameMove();
                if (m_player->IsRenderingVideo())
                {
                    m_player->Render(false);
                    rendered = true;
                }
            }

            // 视频帧：Kodi 的 RenderEx 分支。暂停也画当前帧 —— 暂停时画面不该消失。
            if (playbackSession && m_uiPlayback)
            {
                try
                {
                    m_uiPlayback->RenderVideo();
                    rendered = true;
                }
                catch (...) { Log("UI：RenderVideo 抛异常"); }
            }
            UpdateUiPlaybackMode();

            SetLoopPhase(LoopPhase::UiDraw);
            if (m_uiHost && RenderUiFrame()) rendered = true;

            if (rendered)
            {
                // Present 也走 D3D 立即上下文（已在上面那把锁内）。
                SetLoopPhase(LoopPhase::Present);
                m_resources->Present();
                ++m_frames;
                // 有新内容上屏：下次转入空闲时要重新清一次底。
                m_idleCleared = false;
            }
            else
            {
                // 空闲态：进入空闲的第一帧清一次深蓝底（与 Kodi 启动画面同色系），
                // 之后只让出 CPU，不再每帧重画。
                //
                // 不能按「上一帧是否渲染」判断 —— 启动时它就是 false，会导致窗口一次都不清、
                // 直接显示交换链里的垃圾内容（实测黑屏/花屏）。正确语义是「当前空闲态是否已清过」，
                // 故用 m_idleCleared。
                if (!m_idleCleared)
                {
                    auto ctx = m_resources->Context();
                    auto rtv = m_resources->RenderTarget();
                    if (ctx && rtv)
                    {
                        const float color[4] = { 0.05f, 0.08f, 0.16f, 1.0f };
                        ctx->ClearRenderTargetView(rtv, color);
                        m_resources->Present();
                        m_idleCleared = true;
                    }
                }
            }

            // 帧的 D3D 部分到此结束：先放锁再 sleep，否则空闲时每 40 ms 的睡眠会一直
            // 攥着独占锁，工作线程（海报上传）被饿到龟速。
            // 【先判 owns_lock】m_uiDrawContext 为空时（InitUiLayer 失败的降级路径）
            // 上面取的是未持有的默认 unique_lock，直接 unlock() 会抛
            // system_error(operation_not_permitted)，而主循环没有 try/catch → 进程终止。
            if (exclusiveFrame.owns_lock()) exclusiveFrame.unlock();
            if (!rendered)
            {
                SetLoopPhase(LoopPhase::Idle);
                Sleep(40);
            }

#ifdef FNTV_DISPLAY_PROBE
            ProbeStep();
#endif

#if defined(FNTV_DEV_SEEK_SEC) || defined(FNTV_DEV_PAUSE_SEC) || defined(FNTV_DEV_CRASH) || \
    defined(FNTV_DEV_SPEED)
            StepDevSeekPause();
#endif

#ifdef FNTV_DEV_STOP_SEC
            // 起停循环：到点就停、等 3 秒重开（验 CloseStream 竞争修复）。
            StepDevStopRepeat();
#endif

            // 根屏 B（Escape/Backspace）只「请求退出」，由这里结束主循环；
            // 不能由 UI 自己 Close CoreWindow，否则 App 的收尾顺序不可控。
            if (m_uiHostRaw && m_uiHostRaw->ExitRequested())
            {
                Log("UI：根屏请求退出，主循环结束");
                m_running = false;
            }

            // 心跳放在循环里而不是定时器线程：帧数只有这里能准确读到，
            // 而且主循环一卡死心跳自然停 —— 这正是要观察的信号。
            if (GetTickCount64() - m_lastHeartbeat >= 10000)
            {
                m_lastHeartbeat = GetTickCount64();
                EmitHeartbeat();
            }
        }
    }

    // 启动装配，顺序照集成要点（t10）：
    //   1. CSysInfo::SetXbox —— 必须在创建任何解码器之前（DXVA surface 策略按平台分叉）
    //   2. CWinSystemUWP 初始化 + UpdateResolutions —— view 尺寸/刷新率由此而来
    //   3. CServiceBroker::Register —— 移植代码里 DX::Windowing() 的落点
    //   4. CRendererFactory::RegisterBuiltinRenderers —— 渲染器注册表
    //   5. CVideoPlayer + PlayerFactories —— 唯一知道「用哪套实现」的地方
    bool App::InitPlaybackLayer()
    {
        // 0. 先把 ffmpeg 的 av_log 接到 playback.log（幂等）。
        //    HLS 的失败几乎都在 libavformat 内部（parse_playlist / open_input / 探测分片），
        //    不接这条线就只能看到我们自己的回调，hls 说了什么完全丢失。
        KodiCompat::InstallFFmpegLogBridge();

        // 1. 平台判定。AnalyticsInfo 的 DeviceFamily 是官方口径，不需要额外库。
        bool isXbox = false;
        try
        {
            auto family = winrt::Windows::System::Profile::AnalyticsInfo::VersionInfo().DeviceFamily();
            isXbox = (family == L"Windows.Xbox");
            LogW(L"设备族：" + std::wstring(family.c_str()) + L"（Xbox=" + (isXbox ? L"是" : L"否") + L"）");
        }
        catch (winrt::hresult_error const& e)
        {
            Log("设备族查询失败 0x%08X，按非 Xbox 处理", static_cast<unsigned>(e.code()));
        }
        catch (...) { Log("设备族查询失败，按非 Xbox 处理"); }
        CSysInfo::SetXbox(isXbox);

        // 2. 窗口系统。UpdateResolutions 必须调一次，否则 view 尺寸/刷新率是空的，
        //    CDVDClock::SetRefreshRate 拿不到显示模式的刷新率。
        m_winSystem.reset(new CWinSystemUWP());
        if (!m_winSystem->Initialize(m_resources.get(), m_window))
        {
            Log("CWinSystemUWP 初始化失败");
            return false;
        }
        m_winSystem->UpdateResolutions();

        // 3. 服务注册：移植代码里的 DX::Windowing() / CServiceBroker::GetWinSystem()。
        CServiceBroker::Register(m_winSystem.get());

        // 4. 渲染器注册表（只有 CWinRenderer，内部再按 DXVA/PS/SW 选）。
        VIDEOPLAYER::CRendererFactory::RegisterBuiltinRenderers();

        // 5. 播放器 + 工厂注入。
        //    chooseResolution 故意留空 = 不切显示模式，复现 Kodi 基线：
        //    用户当前设置下 24fps 在 1440p@120Hz 原地播放，从不调用 ChooseBestResolution。
        PlayerFactories factories;

        // 输入层：本地文件走 CFileInputStream，其余走 CHttpInputStream（每请求重新签 Authx）。
        //
        // 【整段 try/catch】输入流创建会碰 winrt::Uri / HttpClient，非法 URL（例如带 BOM 的
        // "\uFEFFhttp://…"）会抛 hresult_error；这个工厂跑在播放线程里，异常一旦逃出去就是
        // std::terminate（实测 0xC0000409 / ucrtbase.dll）。这里吞掉并返回 nullptr，
        // 让播放器走正常的「播放：出错」分支。
        factories.createInputStream = [](const std::string& url,
                                         int* fatalStatusOut) -> std::shared_ptr<IInputStream> {
            try
            {
                const bool isLocalFile =
                    url.rfind("file://", 0) == 0 ||
                    (url.size() > 1 && url[1] == ':' && url.find("://") == std::string::npos);
                if (isLocalFile)
                {
                    std::string path = url;
                    if (path.rfind("file://", 0) == 0) path = path.substr(7);
                    auto s = std::make_shared<KodiInput::CFileInputStream>(path);
                    if (!s->Open()) { Log("打开本地文件失败"); return nullptr; }
                    Log("输入：本地文件");
                    return s;
                }
                KodiInput::HttpOptions opts;
#ifdef DEVHOOKS
                // 开发构建：请求头与 Authx 口令来自 dev-url.txt / dev-authx.json。
                // 发行构建不含这段。
                opts = g_devHttpOptions;
#ifdef FNTV_DEV_FAULT_AT
                // 故障注入（t24 验证用）：在指定偏移上合成 N 次 HTTP 500，验退避重试。
                // 偏移必须是 chunkSize（256 KB）的整数倍，否则永远不命中 ——
                // 每个 Range 请求的起始偏移就是 chunkSize 的整数倍。
                opts.faultInjection.offset = static_cast<int64_t>(FNTV_DEV_FAULT_AT);
                opts.faultInjection.syntheticFailureCount = 3;   // 复现「44 ms 内 3 次 500」
                opts.faultInjection.syntheticStatus = 500;
                Log("dev 故障注入：offset=%lld，合成 %d 次 HTTP %d",
                    static_cast<long long>(opts.faultInjection.offset),
                    opts.faultInjection.syntheticFailureCount,
                    opts.faultInjection.syntheticStatus);
#endif
#endif
                auto s = std::make_shared<KodiInput::CHttpInputStream>(url, opts);
                if (!s->Open())
                {
                    // 先取状态码：s 随失败销毁，首请求即 410（链接失效）只能从这里带出。
                    if (fatalStatusOut) *fatalStatusOut = s->GetFatalHttpStatus();
                    Log("打开 HTTP 流失败");
                    return nullptr;
                }
                Log("输入：HTTP（每请求签 Authx）");
                return s;
            }
            catch (winrt::hresult_error const& e)
            {
                Log("创建输入流失败（hresult 0x%08X）——URL 可能非法", static_cast<unsigned>(e.code()));
                return nullptr;
            }
            catch (std::exception const& e)
            {
                Log("创建输入流失败：%s", e.what());
                return nullptr;
            }
            catch (...)
            {
                Log("创建输入流失败（未知异常）");
                return nullptr;
            }
        };

        factories.createDemuxer = [](const std::shared_ptr<IInputStream>& in,
                                     const std::function<void(IDemuxer*)>& onOpening,
                                     int* fatalStatusOut) -> std::shared_ptr<IDemuxer> {
            try
            {
                auto d = std::make_shared<CDVDDemuxFFmpeg>();
                // Open 之前登记：HLS 会在这里同步拉子播放列表，期间 CloseFile 要能 Abort 到它。
                if (onOpening) onOpening(d.get());
                if (!d->Open(in, true))
                {
                    if (fatalStatusOut) *fatalStatusOut = d->GetFatalError();
                    Log("解封装打开失败");
                    return nullptr;
                }
                return d;
            }
            catch (std::exception const& e)
            {
                Log("解封装异常：%s", e.what());
                return nullptr;
            }
            catch (...)
            {
                Log("解封装异常（未知）");
                return nullptr;
            }
        };

        factories.createVideoCodec = CDVDFactoryCodec::CreateVideoCodec;
        factories.createAudioCodec = CDVDFactoryCodec::CreateAudioCodec;

        // 渲染管理器：CVideoPlayer 自己作为 IRenderMsg 传进来（Kodi: CRenderManager(clock, this)）。
        factories.createRenderManager = [](IClock& clock, IRenderMsg* msg) -> std::unique_ptr<IRenderManager> {
            return std::make_unique<CRenderManager>(clock, msg);
        };

        // 逐句打点（t11）：这类「无崩溃记录、无看门狗、无 Uninitialize」的静默消失，
        // 很可能是日志写路径自己卡住（看门狗到点也要 Log，同样在等那把锁，连报警都写不出）。
        // 每句前后各一条，一次构建就能定位到具体哪一句。
        // 用 FnTv::Log（自己的写入口）而不是 CLog，避免和 Kodi 日志路径互相牵连。
        Log("[装配] 进入 playerCallback 创建");
        m_playerCallback.reset(new PlayerCallback());
        Log("[装配] playerCallback 已创建");

        Log("[装配] 进入 CVideoPlayer 构造");
        m_player.reset(new CVideoPlayer(*m_playerCallback, std::move(factories)));
        Log("[装配] CVideoPlayer 构造完成");

        // 构建标记：排查「改了但主机跑的是旧二进制」时，这一行是唯一可靠的判据
        // （包号可以重复装、日志跨进程累计，只有 __DATE__/__TIME__ 跟着二进制走）。
        Log("构建标记：%s %s", __DATE__, __TIME__);
        Log("播放层就绪（player + 工厂已装配）");
        return true;
    }

    void App::ShutdownPlaybackLayer()
    {
        if (m_player)
        {
            m_player->CloseFile();
            m_player.reset();
        }
        m_playerCallback.reset();
        CServiceBroker::Unregister();
        m_winSystem.reset();
    }

    void App::EmitHeartbeat()
    {
        // AppMemoryUsage 是当前进程的工作集；配额上限用 AppMemoryUsageLimit。
        // 超配额时进程被系统直接终止、日志什么都不留，只能靠这两个数提前看趋势。
        unsigned long long usage = 0, limit = 0;
        try
        {
            auto mem = winrt::Windows::System::MemoryManager::AppMemoryUsage();
            auto cap = winrt::Windows::System::MemoryManager::AppMemoryUsageLimit();
            usage = static_cast<unsigned long long>(mem);
            limit = static_cast<unsigned long long>(cap);
        }
        catch (...)
        {
            // 早期启动阶段 MemoryManager 可能还没就绪，心跳不能因此中断。
        }

        // 播放时追加 Kodi 的 a/v 行（音画偏差、队列、丢帧）。
        //
        // 取数来源是生产桥，不是 m_player（代码评审 P1-4）：m_player 是 App 为 DEVHOOKS
        // 自建的那台，正式 UI 播放走 m_uiPlayback 里的另一台 CVideoPlayer —— 从 m_player 取
        // 会让正常播放时心跳永远缺 A/V 字段。桥在渲染循环里每 5 s 刷新一行诊断（DebugInfo()）。
        std::string playerInfo;
        if (m_uiPlayback)
        {
            try { playerInfo = m_uiPlayback->DebugInfo(); } catch (...) {}
        }

        // DEVHOOKS 自建播放器（-Dev 的 dev-url 直达）仍然单独取：它的 A/V 不在桥里。
        if (playerInfo.empty() && m_player && m_player->IsPlaying())
        {
            std::string audioInfo, videoInfo, generalInfo;
            try { m_player->GetDebugInfo(audioInfo, videoInfo, generalInfo); } catch (...) {}
            playerInfo = generalInfo;
            if (!videoInfo.empty()) playerInfo += (playerInfo.empty() ? "" : " | ") + videoInfo;
            if (!audioInfo.empty()) playerInfo += (playerInfo.empty() ? "" : " | ") + audioInfo;
            const float ar = m_player->GetRenderAspectRatio();
            if (ar > 0.0f)
            {
                char buf[32];
                snprintf(buf, sizeof(buf), " | 宽高比:%.4f", static_cast<double>(ar));
                playerInfo += buf;
            }
        }

        Log("心跳 frames=%d 内存=%.1f/%.1f MB%s%s%s%s",
            m_frames,
            static_cast<double>(usage) / (1024.0 * 1024.0),
            static_cast<double>(limit) / (1024.0 * 1024.0),
            m_uiHost ? " | UI:" : "",
            m_uiHost ? m_uiHost->CurrentScreenName() : "",
            playerInfo.empty() ? "" : " | ",
            playerInfo.c_str());
    }

    void App::OnKeyDown(CoreWindow const&, KeyEventArgs const& args)
    {
        const auto key = args.VirtualKey();

        // Phase 2 UI 接管全部语义键：B/Escape/Backspace 是层级返回/根屏退出，由 UiHost 决定
        // （AGENTS 规则 4：返回栈空了才退应用），App 不再直接退。
        if (m_uiInput)
        {
            if (MapUiKey(key) != ui::Key::None)
            {
                PushUiKey(key, true);
                args.Handled(true);
                return;
            }
            // 空格不按 Key 映射：字符走 CharacterReceived（编辑态插入空格；非编辑态 host 当 A）。
            if (key == winrt::Windows::System::VirtualKey::Space) return;
        }

        // 只有「没有 UI」（纯播放层联调）时才保留 B/Escape 直接退出。
        // UI 在跑时这里必须什么都不做：键盘字母 B（VirtualKey::B）不在 MapUiKey 的映射里，
        // 会掉进这条分支把应用退掉（在搜索页敲一个 B 就退出应用）。
        if (!m_uiInput &&
            (key == winrt::Windows::System::VirtualKey::B ||
             key == winrt::Windows::System::VirtualKey::Escape))
        {
            Log("收到退出键，frames=%d", m_frames);
            m_running = false;
            args.Handled(true);
        }
    }

    void App::OnKeyUp(CoreWindow const&, KeyEventArgs const& args)
    {
        const auto key = args.VirtualKey();
        if (m_uiInput && MapUiKey(key) != ui::Key::None)
        {
            PushUiKey(key, false);
            args.Handled(true);
        }
    }

    void App::OnCharacterReceived(CoreWindow const&, CharacterReceivedEventArgs const& args)
    {
        if (!m_uiInput) return;
        // 非编辑态的空格 = 确认（host 当 A 激活焦点）。CoreWindow 会把按住空格的 typematic
        // 重复逐条送成 Char：若不拦截，按住约 500ms 后会重复激活，把刚弹出的确认框主按钮
        // 再次按下（issue #68）。编辑态的空格是文本，照常放行。
        if (args.KeyCode() == 0x20 && m_uiTextInput && !m_uiTextInput->Editing())
        {
            const auto status = args.KeyStatus();
            if (status.RepeatCount > 1 || status.WasKeyDown) return;
        }
        ui::InputEvent event;
        event.kind = ui::InputKind::Char;
        event.codepoint = args.KeyCode();
        m_uiInput->Push(event);
    }

    void App::PushUiKey(winrt::Windows::System::VirtualKey key, bool down)
    {
        if (!m_uiInput) return;
        const ui::Key mapped = MapUiKey(key);
        if (mapped == ui::Key::None) return;
        ui::InputEvent event;
        event.kind = down ? ui::InputKind::KeyDown : ui::InputKind::KeyUp;
        event.key = mapped;
        m_uiInput->Push(event);
    }

#if defined(FNTV_DEV_SESSION_HOST) && defined(FNTV_DEV_SESSION_USER) && defined(FNTV_DEV_SESSION_TOKEN)
// 会话兜底：主机上 LocalState 写不进去（Device Portal 上传失败，见 StartDevPlayback 的说明），
// 所以把 host/user/token 在构建时编进来，启动时落成 dev-session.txt 交给 UI host 读。
// 文件已存在就不覆盖：手工放的会话优先于构建常量。
void WriteBuildSessionIfAbsent()
{
    std::wstring dir;
    try
    {
        dir = std::wstring(winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path().c_str());
    }
    catch (...)
    {
        Log("dev 入口：拿不到 LocalState 路径，dev-session.txt 未写入");
        return;
    }
    const std::wstring file = dir + L"\\dev-session.txt";

    CREATEFILE2_EXTENDED_PARAMETERS probe = {};
    probe.dwSize = sizeof(probe);
    HANDLE exist = CreateFile2(file.c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, &probe);
    if (exist != INVALID_HANDLE_VALUE)
    {
        CloseHandle(exist);
        return;
    }

    std::string session = winrt::to_string(FNTV_DEV_SESSION_HOST);
    session += "\n" + winrt::to_string(FNTV_DEV_SESSION_USER);
    session += "\n" + winrt::to_string(FNTV_DEV_SESSION_TOKEN);
    session += "\n";

    CREATEFILE2_EXTENDED_PARAMETERS write = {};
    write.dwSize = sizeof(write);
    HANDLE h = CreateFile2(file.c_str(), GENERIC_WRITE, 0, CREATE_ALWAYS, &write);
    if (h == INVALID_HANDLE_VALUE)
    {
        Log("dev 入口：写 dev-session.txt 失败");
        return;
    }
    DWORD written = 0;
    WriteFile(h, session.data(), static_cast<DWORD>(session.size()), &written, nullptr);
    CloseHandle(h);
    Log("dev 入口：已按编译期常量写入 dev-session.txt（%zu 字节）", session.size());
}
#endif

    bool App::InitUiLayer()
    {
        if (m_uiHost) return true;
        if (!m_resources)
        {
            Log("UI：没有 DeviceResources，跳过初始化");
            return false;
        }

        try
        {
            m_uiDrawContext.reset(new ui::d2d::CDrawContext());

            // 字体：UI 正文用系统字体（UWP 不能按 C:\Windows\Fonts 路径读文件；后端空路径回落 Segoe UI）。
            // 图标字体从包内 Assets/fn/icon.ttf 读；加载失败后端回落 Segoe MDL2，UI 仍能画出来。
            // 包里目前还没有这个字体文件（只读引用），需要工程侧补 Content。
            std::wstring iconFont;
            try
            {
                const std::wstring installed =
                    winrt::Windows::ApplicationModel::Package::Current().InstalledLocation().Path().c_str();
                iconFont = installed + L"\\Assets\\fn\\icon.ttf";
            }
            catch (...) {}

            m_uiDrawContext->SetFontFiles(std::wstring{}, iconFont);
            if (!m_uiDrawContext->Initialize(m_resources->GetD3DDevice(),
                                             m_resources->GetD3DContext()))
            {
                Log("UI：CDrawContext::Initialize 失败");
                ShutdownUiLayer();
                return false;
            }
            m_uiDrawFactory.reset(new ui::d2d::CDrawContextFactory(m_uiDrawContext.get()));

            m_uiServices = ui::CreateUiServices(static_cast<ui::IBitmapFactory&>(*m_uiDrawContext));
            if (!m_uiServices)
            {
                Log("UI：CreateUiServices 失败");
                ShutdownUiLayer();
                return false;
            }

            m_uiPlayback = ui::CreatePlaybackBridge();
            if (!m_uiPlayback)
            {
                Log("UI：CreatePlaybackBridge 失败");
                ShutdownUiLayer();
                return false;
            }

            m_uiInput = ui::CreateInputSource();
            if (!m_uiInput)
            {
                Log("UI：CreateInputSource 失败");
                ShutdownUiLayer();
                return false;
            }

#if defined(FNTV_DEV_SESSION_HOST) && defined(FNTV_DEV_SESSION_USER) && defined(FNTV_DEV_SESSION_TOKEN)
            // 必须在 host 初始化之前：host 在 Init 里读 dev-session.txt 决定根屏（有会话直接进首页）。
            WriteBuildSessionIfAbsent();
#endif
            m_uiTextInput = std::make_unique<ui::SystemTextInput>();
            m_uiHost = ui::CreateUiHost();
            if (!m_uiHost)
            {
                Log("UI：CreateUiHost 失败");
                ShutdownUiLayer();
                return false;
            }
            m_uiHostRaw = dynamic_cast<ui::UiHostImpl*>(m_uiHost.get());
            if (!m_uiHost->Init(*m_resources, *m_uiDrawFactory, *m_uiServices, *m_uiPlayback,
                                *m_uiInput, *m_uiTextInput))
            {
                Log("UI：IUiHost::Init 失败");
                ShutdownUiLayer();
                return false;
            }

            // 窗口可能在建 UI 之前就已经失活（冷启动极少见，但别让宿主带着默认「前台」跑）。
            if (m_uiHostRaw) m_uiHostRaw->SetWindowActive(m_windowActiveCached);

            // 上次进程被系统回收（Terminated）时回到播放页：复用 Terminated 时留下的记录。
            // Activated 早于这里时状态已记好；正常启动这里直接 no-op。
            MaybeRestoreAfterPlaybackTermination();

            QueryPerformanceFrequency(&m_uiClockFreq);
            QueryPerformanceCounter(&m_uiClockPrev);
            Log("UI：Phase 2 已接上（设计画布 1920x1080，交换链 %ux%u，格式 %d）",
                m_resources->Width(), m_resources->Height(),
                static_cast<int>(m_resources->GetBackBufferFormat()));
            return true;
        }
        catch (winrt::hresult_error const& e)
        {
            Log("UI：初始化异常（hresult 0x%08X）", static_cast<unsigned>(e.code()));
        }
        catch (std::exception const& e)
        {
            Log("UI：初始化异常：%s", e.what());
        }
        catch (...)
        {
            Log("UI：初始化异常（未知）");
        }
        ShutdownUiLayer();
        return false;
    }

    void App::ShutdownUiLayer()
    {
        if (m_uiHost)
        {
            m_uiHost->Shutdown();
            m_uiHost.reset();
        }
        m_uiHostRaw = nullptr;
        m_uiInput.reset();
        m_uiTextInput.reset();
        if (m_uiPlayback)
        {
            // t82 的关闭约定：先让 worker 在播放线程上跑完 CloseFile，再销毁桥；
            // 反过来 reset 会让 CVideoPlayer 在 UI 线程析构。CloseFile 正常 <100 ms，这里给 800 ms 上限。
            m_uiPlayback->CloseAsync();
            const ULONGLONG deadline = GetTickCount64() + 800;
            while (GetTickCount64() < deadline)
            {
                const ui::PlaybackInfo info = m_uiPlayback->Info();
                if (info.state == ui::PlaybackState::Idle ||
                    info.state == ui::PlaybackState::Stopped)
                    break;
                Sleep(10);
            }
            m_uiPlayback.reset();
        }
        m_uiServices.reset();
        m_uiDrawFactory.reset();
        m_uiDrawContext.reset();
        m_uiModePlayback = false;
        m_uiClockPrev.QuadPart = 0;
    }

    bool App::RenderUiFrame()
    {
        if (!m_uiHost || !m_uiDrawContext || !m_resources) return false;
        const uint32_t width = m_resources->Width();
        const uint32_t height = m_resources->Height();
        if (width == 0 || height == 0 || !m_resources->GetBackBufferTexture() ||
            !m_resources->RenderTarget())
            return false;

        // letterbox：设计画布等比缩放 + 居中（与 ITextInput.h 顶部遮挡换算公式同一套）。
        const float scale =
            std::min(static_cast<float>(width) / ui::kDesignWidth,
                     static_cast<float>(height) / ui::kDesignHeight);
        const float offsetX = (static_cast<float>(width) - ui::kDesignWidth * scale) * 0.5f;
        const float offsetY = (static_cast<float>(height) - ui::kDesignHeight * scale) * 0.5f;

        // 播放态不清后缓冲：视频层这一帧已经先画到同一张后缓冲上，D2D 再 Clear 就把它擦成黑。
        // 这个标志只对「直画后缓冲」（8bit/PC）有意义；10bit 主机走独立的 UI 中间层，
        // 那一层的清屏由 D2DDrawContext::BeginFrame 无条件负责，跟这里无关。
        const bool playbackMode = m_uiModePlayback;
        ui::d2d::FrameTarget target{m_resources->GetBackBufferTexture(),
                                    m_resources->RenderTarget(),
                                    width,
                                    height,
                                    m_resources->GetBackBufferFormat(),
                                    !playbackMode};
        if (!m_uiDrawContext->BeginFrame(target, scale, offsetX, offsetY)) return false;
        m_uiHost->Render();
        return m_uiDrawContext->EndFrame();
    }

    bool App::PlaybackSessionActive() const
    {
        if (!m_uiPlayback) return false;
        const ui::PlaybackInfo info = m_uiPlayback->Info();
        return info.state == ui::PlaybackState::Opening || info.state == ui::PlaybackState::Playing ||
               info.state == ui::PlaybackState::Paused;
    }

    void App::UpdateUiPlaybackMode()
    {
        if (!m_uiHostRaw || !m_uiPlayback) return;
        const ui::PlaybackInfo info = m_uiPlayback->Info();
        const bool playback = PlaybackSessionActive();
        if (playback == m_uiModePlayback) return;

        const bool wasPlayback = m_uiModePlayback;
        m_uiModePlayback = playback;
        m_uiHostRaw->SetPresentationMode(playback ? ui::PresentationMode::Playback
                                                  : ui::PresentationMode::Desktop);
        // 只在变化时打一行 INFO：t90/t71 验收靠它判断屏是在播放态还是桌面态。
        Log("UI：呈现模式 %s → %s（bridge state=%s）", wasPlayback ? "Playback" : "Desktop",
            playback ? "Playback" : "Desktop", PlaybackStateName(info.state));
    }

    void App::OnWindowSizeChanged(CoreWindow const&, WindowSizeChangedEventArgs const& args)
    {
        if (!m_resources) return;

        // 窗口尺寸变化只在 PC 上有意义；Xbox 上这个事件根本不来。
        // 先把逻辑尺寸/DPI 交给 DeviceResources，再由它决定真实输出尺寸
        // （能拿到 HDMI 模式就用 HDMI 模式，否则用 Bounds × dpi/96）。
        float dpi = 96.0f;
        try
        {
            dpi = winrt::Windows::Graphics::Display::DisplayInformation::GetForCurrentView().LogicalDpi();
        }
        catch (...) {}

        m_resources->SetLogicalSize(args.Size().Width, args.Size().Height);
        m_resources->SetDpi(dpi);
        m_resources->UpdateRenderTargetSize();

        if (m_resources->ApplyOutputSize())
        {
            LogW(L"窗口尺寸变化 -> 交换链 " + std::to_wstring(m_resources->Width()) + L"x" +
                 std::to_wstring(m_resources->Height()));
        }
        else
        {
            LogW(L"窗口尺寸变化 -> Resize 失败：" + m_resources->LastError());
        }

        // 同时让窗口系统重算 view 矩形（CGraphicContext 的 view 跟着交换链变）。
        // 两个参数按 D7 故意传 0：输出尺寸的唯一来源是 HdmiDisplayInformation / DeviceResources，
        // 不从 Bounds 猜像素。
        if (m_winSystem) m_winSystem->OnResize(0, 0);
    }

    // ---- 窗口激活态 ----
    //
    // 官方 APK 在 Activity 失活/激活时暂停/恢复播放（`PlayerActivity.onStop/onResume` →
    // `F()/S()`）。UWP 没有 Activity，能拿到的信号有三条：`CoreWindow.Activated`（焦点）、
    // `VisibilityChanged`（可见性）、`CoreApplication.Suspending/Resuming`（挂起）。
    // 主机上究竟哪条会来没有定论 —— 三条都订阅、在 UpdateWindowActive 里去重，
    // 日志记来源字符串，真机跑一次就能定论。
    void App::OnWindowActivated(CoreWindow const&, WindowActivatedEventArgs const& args)
    {
        m_windowActivated = args.WindowActivationState() != CoreWindowActivationState::Deactivated;
        UpdateWindowActive("activated");
    }

    void App::OnWindowVisibilityChanged(CoreWindow const&, VisibilityChangedEventArgs const& args)
    {
        m_windowVisible = args.Visible();
        UpdateWindowActive("visibility");
    }

    void App::OnAppSuspending(IInspectable const&,
                              winrt::Windows::ApplicationModel::SuspendingEventArgs const&)
    {
        // 挂起必然已进后台。只置失活，恢复播放等 Activated/Resuming 再说。
        m_windowActivated = false;
        UpdateWindowActive("suspending");
    }

    void App::OnAppResuming(IInspectable const&, IInspectable const&)
    {
        m_windowActivated = true;
        m_windowVisible = true;
        UpdateWindowActive("resuming");
    }

    // 三条来源会重复报同一个状态，这里只处理变化。暂停/恢复交给 UI 宿主：
    // 它拿得到播放桥，而且是在事件里直接动手 —— 失活到挂起之间可能一帧都跑不到。
    void App::UpdateWindowActive(char const* source)
    {
        const bool active = m_windowVisible && m_windowActivated;
        if (active == m_windowActiveCached) return;
        m_windowActiveCached = active;
        Log("App：窗口激活态 -> %s（%s）", active ? "前台" : "后台", source);
        if (m_uiHostRaw) m_uiHostRaw->SetWindowActive(active);
    }

    // 上次进程被系统终止（Xbox 后台上限 128 MB，切走即可能被回收）时，回到离开时的播放页。
    // 两个调用点（Activated 回调与 InitUiLayer 末尾）覆盖事件两种先后顺序；
    // m_restoreAttempted 保证只尝试一次。触发判据只认 Terminated：
    // 正常启动（NotRunning/ClosedByUser）与挂起恢复（Suspended，进程还活着）都不该重开播放页。
    void App::MaybeRestoreAfterPlaybackTermination()
    {
        if (m_previousExecutionState != 3) return;   // 3 = ApplicationExecutionState::Terminated
        if (!m_uiHostRaw || m_restoreAttempted) return;
        m_restoreAttempted = true;
        Log("App：上次被系统终止，尝试恢复播放");
        m_uiHostRaw->TryRestorePendingPlay();
    }

#ifdef DEVHOOKS
    // 开发播放入口：LocalState\dev-url.txt
    //   第 1 行：URL（file:// 或 http(s)://）
    //   后续行：可选的 "Header-Name: Value" 请求头（含 Authorization）
    // 另有 LocalState\dev-authx.json（格式同 Assets/authx.example.json）提供 Authx 口令。
    // 两个文件都不入库、只在 DEVHOOKS 构建里读取。
    // 从 LocalState\dev-authx.json 载入 Authx 口令。
    // 单独成函数：启动参数入口（fnurl:）也要用它，而那条路不走 dev-url.txt 的解析流程。
    void App::LoadDevAuthx()
    {
        std::wstring dir;
        try
        {
            dir = std::wstring(winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path().c_str());
        }
        catch (...)
        {
            Log("dev 入口：拿不到 LocalState 路径，Authx 口令未载入");
            return;
        }

        const std::wstring authxFile = dir + L"\\dev-authx.json";
        CREATEFILE2_EXTENDED_PARAMETERS ext = {};
        ext.dwSize = sizeof(ext);
        HANDLE h = CreateFile2(authxFile.c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, &ext);
        if (h == INVALID_HANDLE_VALUE)
        {
            Log("dev 入口：没有 dev-authx.json（HTTP 源会因缺签名被拒；本地文件不受影响）");
            return;
        }
        char buf[2048] = {};
        DWORD read = 0;
        ReadFile(h, buf, sizeof(buf) - 1, &read, nullptr);
        CloseHandle(h);

        // 极简 JSON 取值：只需 apiKey / apiSecret 两个字符串字段，
        // 不值得引入 JSON 解析器（这里还要能在任何线程/无 apartment 下跑）。
        std::string json(buf, read);
        if (json.size() >= 3 && static_cast<unsigned char>(json[0]) == 0xEF) json.erase(0, 3);  // BOM
        auto pick = [&json](const char* key) -> std::string {
            std::string pat = std::string("\"") + key + "\"";
            auto pos = json.find(pat);
            if (pos == std::string::npos) return {};
            pos = json.find(':', pos + pat.size());
            if (pos == std::string::npos) return {};
            auto q1 = json.find('"', pos + 1);
            if (q1 == std::string::npos) return {};
            auto q2 = json.find('"', q1 + 1);
            if (q2 == std::string::npos) return {};
            return json.substr(q1 + 1, q2 - q1 - 1);
        };
        g_devHttpOptions.credentials.apiKey = pick("apiKey");
        g_devHttpOptions.credentials.apiSecret = pick("apiSecret");
        Log("dev 入口：Authx 口令已载入（apiKey 长度 %zu）",
            g_devHttpOptions.credentials.apiKey.size());
    }

    // 统一的播放启动：dev-url.txt 与启动参数两条入口都走这里。
    void App::StartPlayback(std::string const& url)
    {
        if (!m_player || url.empty()) return;

        Log("dev 入口：开始播放（URL 长度 %zu，请求头 %zu 条）",
            url.size(), g_devHttpOptions.extraHeaders.size());

        // 起停循环（-DevStopSec/-DevRepeats）：记住 URL，由主循环定时停止并重开。
        // 这是验 CloseStream 竞争修复（起停最容易复现 0xC0000005）的唯一自动化手段。
        // 起停 / seek / 暂停三类钩子共用起播时刻。
        m_devPlayStart = GetTickCount64();
#ifdef FNTV_DEV_STOP_SEC
        m_devUrl = url;
        m_devPlayCount = 0;
#endif

        CPlayerOptions options;
        options.fullscreen = true;
        // OpenFile 内部会创建输入流/解封装（跑在播放线程），异常都在这里拦住：
        // 逃到线程入口就是 std::terminate，外部只看到「进程没了」。
        bool opened = false;
        try
        {
            opened = m_player->OpenFile(url, options);
        }
        catch (winrt::hresult_error const& e)
        {
            Log("dev 入口：OpenFile 抛 hresult 0x%08X", static_cast<unsigned>(e.code()));
        }
        catch (std::exception const& e)
        {
            Log("dev 入口：OpenFile 抛异常：%s", e.what());
        }
        catch (...)
        {
            Log("dev 入口：OpenFile 抛未知异常");
        }
        if (!opened)
        {
            Log("dev 入口：OpenFile 失败");
            return;
        }
        Log("dev 入口：OpenFile 已受理");
    }

    // 起停循环状态机（只在 DEVHOOKS 且传了 -DevStopSec 时编入）。
    //
    // 节奏：播放 STOP_SEC 秒 → 停止 → 等 3 秒 → 重开同一 URL，重复 REPEATS 次 → 回空闲。
    // 每次起止都打日志（含第几次），这样 CloseStream 若与引擎线程竞争崩溃，
    // 日志会停在「第 N 次停止」上，配合崩溃钩子直接定位。
    // seek / 暂停钩子（t11）：与起停循环独立，各有计时。
    // 目的：把「seek 响应」「暂停恢复」这类用户高频操作也纳入自动化验证，
    // 否则每次都要人工点手柄。
    void App::StepDevSeekPause()
    {
        if (!m_player) return;
        const unsigned long long now = GetTickCount64();

        // --- 崩溃钩子（t46 验证）---
        // 到点主动抛一个 SEH 异常，验证崩溃钩子走不加锁旁路后仍能留下记录。
        // 判据：日志里必须有 `!!! 崩溃 未处理异常（SEH） code=0xE0000001 !!!`，
        // 不允许「什么都没有」。单独一轮跑，因为它会把进程打死。
#ifdef FNTV_DEV_CRASH
        if (m_devPlayStart != 0 && !m_devCrashDone)
        {
            if (now - m_devPlayStart >= static_cast<unsigned long long>(FNTV_DEV_CRASH))
            {
                m_devCrashDone = true;
                Log("dev 崩溃：即将主动触发 SEH 0xE0000001（验证崩溃旁路）");
                // 下一行理论上不返回；若日志里「即将」之后没有「!!! 崩溃」那行，
                // 就说明崩溃钩子的旁路没生效（这正是要验的）。
                RaiseException(0xE0000001u, 0, 0, nullptr);
                Log("dev 崩溃：RaiseException 返回了（不应发生）");
            }
        }
#endif

        // --- seek ---
        // 起播后第 20 秒触发；FnDevSeekRepeat>1 时连跳（每次 +10 秒、间隔 300 ms）。
#ifdef FNTV_DEV_SEEK_SEC
        if (m_devPlayStart != 0 && !m_devSeekDone)
        {
            const unsigned long long elapsed = now - m_devPlayStart;
            if (elapsed >= 20000ULL)
            {
                if (!m_devSeeking)
                {
                    m_devSeeking = true;
                    m_devSeekNext = GetTickCount64();
                    m_devSeekRemaining = FNTV_DEV_SEEK_REPEAT;
                    Log("dev seek：目标 %d 秒（连跳 %d 次）",
                        static_cast<int>(FNTV_DEV_SEEK_SEC), m_devSeekRemaining);
                }
            }
        }
        if (m_devSeeking && m_devSeekRemaining > 0 && now >= m_devSeekNext)
        {
            // 第一次：绝对 seek 到目标（accurate=true，精确落点，用于验「seek 后首帧 <2s」）。
            // 后续连跳用相对 seek（SeekTimeRelative）。
            //
            // 不能拿「绝对 seek 到 pos+10000」代替：只有相对 seek 才走
            // CVideoPlayer::SeekTimeRelative 的 accurate=false / backward=(iTime<0) /
            // 不同步 demuxer 那条「快」路径，也只有它会被 Kodi 的
            // `lastSeek<2000ms && !accurate` 守卫丢掉中间几次。
            // 用绝对 seek 连跳等于每次都走精确路径，既测不到 Pa（e90190e）的修复，
            // 又会显得「很慢」而误判成没修好。
            const bool isFirst = (m_devSeekRemaining == FNTV_DEV_SEEK_REPEAT);
            const int64_t absTarget = static_cast<int64_t>(FNTV_DEV_SEEK_SEC) * 1000;
            --m_devSeekRemaining;
            m_devSeekNext = now + 300;      // 间隔 300 ms
            try
            {
                if (isFirst)
                {
                    m_devSeekPosMs = absTarget;
                    Log("dev seek：第 %d/%d 次 绝对 -> %lld ms（accurate=true）",
                        FNTV_DEV_SEEK_REPEAT - m_devSeekRemaining, FNTV_DEV_SEEK_REPEAT,
                        static_cast<long long>(absTarget));
                    m_player->SeekTimeEx(absTarget, /*accurate*/true, /*backward*/false, /*syncDemuxer*/true);
                }
                else
                {
                    m_devSeekPosMs += 10000;
                    Log("dev seek：第 %d/%d 次 相对 +10000 ms",
                        FNTV_DEV_SEEK_REPEAT - m_devSeekRemaining, FNTV_DEV_SEEK_REPEAT);
                    m_player->SeekTimeRelative(10000);
                }
            }
            catch (std::exception const& e) { Log("dev seek：抛异常 %s", e.what()); }
            catch (...) { Log("dev seek：抛未知异常"); }
            if (m_devSeekRemaining == 0) m_devSeekDone = true;
        }
#endif

        // --- 倍速 ---
        // 起播后第 FNTV_DEV_SPEED_SEC 秒切到 FNTV_DEV_SPEED 倍率，之后不再动；
        // 与 seek 钩子组合即可复现「2.0x 下 seek」（121 日志的卡死现场）。
#ifdef FNTV_DEV_SPEED
        if (m_devPlayStart != 0 && !m_devSpeedDone)
        {
            const unsigned long long elapsed = now - m_devPlayStart;
            if (elapsed >= static_cast<unsigned long long>(FNTV_DEV_SPEED_SEC) * 1000ULL)
            {
                m_devSpeedDone = true;
                Log("dev 倍速：第 %llu 秒切到 %.2fx", elapsed / 1000ULL,
                    static_cast<double>(FNTV_DEV_SPEED));
                try { m_player->SetSpeed(static_cast<float>(FNTV_DEV_SPEED)); }
                catch (...) { Log("dev 倍速：抛异常"); }
            }
        }
#endif

        // --- 暂停 / 恢复 ---
        // 起播后第 40 秒暂停，3 秒后恢复；只做一次。
#ifdef FNTV_DEV_PAUSE_SEC
        if (m_devPlayStart != 0 && !m_devPauseDone)
        {
            const unsigned long long elapsed = now - m_devPlayStart;
            if (!m_devPaused && elapsed >= static_cast<unsigned long long>(FNTV_DEV_PAUSE_SEC) * 1000ULL)
            {
                m_devPaused = true;
                m_devPauseAt = now;
                Log("dev 暂停：第 %llu 秒暂停", elapsed / 1000ULL);
                try { m_player->SetSpeed(0.0f); }   // CVideoPlayer::SetSpeed 收 float 倍率，不是 DVD_PLAYSPEED_* 整型常量
                catch (...) { Log("dev 暂停：抛异常"); }
            }
            else if (m_devPaused && now - m_devPauseAt >= 3000)
            {
                m_devPauseDone = true;
                m_devPaused = false;
                Log("dev 暂停：3 秒后恢复");
                try { m_player->SetSpeed(1.0f); }   // 同上：1.0f = 正常速；传 1000 会被乘成 1000000 倍
                catch (...) { Log("dev 暂停：恢复抛异常"); }
            }
        }
#endif
    }

#ifdef FNTV_DEV_STOP_SEC
    void App::StepDevStopRepeat()
    {
        constexpr unsigned long long stopMs = static_cast<unsigned long long>(FNTV_DEV_STOP_SEC) * 1000ULL;
        constexpr int repeats = FNTV_DEV_REPEATS;

        if (!m_player || m_devUrl.empty()) return;

        const unsigned long long elapsed = GetTickCount64() - m_devPlayStart;

        if (!m_devStopping)
        {
            // 播放中：到点就停
            if (elapsed >= stopMs)
            {
                Log("dev 起停：第 %d/%d 次停止（已播 %llu 秒）",
                    m_devPlayCount + 1, repeats, elapsed / 1000ULL);
                m_devStopping = true;
                m_devPlayStart = GetTickCount64();
                try
                {
                    m_player->CloseFile();
                }
                catch (std::exception const& e) { Log("dev 起停：CloseFile 抛异常：%s", e.what()); }
                catch (...) { Log("dev 起停：CloseFile 抛未知异常"); }
                Log("dev 起停：已停止");
            }
        }
        else
        {
            // 停止中：等 3 秒重开
            if (elapsed >= 3000)
            {
                ++m_devPlayCount;
                if (m_devPlayCount >= repeats)
                {
                    Log("dev 起停：已完成 %d 次起停循环，回空闲", m_devPlayCount);
                    m_devUrl.clear();
                    return;
                }
                Log("dev 起停：第 %d/%d 次重开", m_devPlayCount + 1, repeats);
                m_devStopping = false;
                m_devPlayStart = GetTickCount64();
                // 钩子状态清零：否则同一轮里第 2 段起播后 seek/暂停/崩溃钩子不再触发。
                m_devSeeking = false;
                m_devSeekDone = false;
                m_devSeekRemaining = 0;
                m_devSeekPosMs = 0;
                m_devPaused = false;
                m_devPauseDone = false;
                m_devCrashDone = false;
                CPlayerOptions options;
                options.fullscreen = true;
                try
                {
                    if (!m_player->OpenFile(m_devUrl, options))
                        Log("dev 起停：重开失败");
                }
                catch (std::exception const& e) { Log("dev 起停：重开抛异常：%s", e.what()); }
                catch (...) { Log("dev 起停：重开抛未知异常"); }
            }
        }
    }
#endif

    void App::StartDevPlayback()
    {
        if (!m_player) return;

        // 启动参数优先：Device Portal 远启可以带 args（AGENTS.md 规则 7）：
        //   POST /api/taskmanager/app?appid=<b64>&args=<b64("fnurl:<url>")>
        // 为什么需要这条：走 Device Portal 的 /api/filesystem/apps/file 往主机
        // LocalState 上传文件会返回 500「File move failed / 拒绝访问」（实测，2026-11-30），
        // 远启参数是唯一不依赖文件系统的入口。只在 DEVHOOKS 构建里存在。
        {
            std::string arg = m_launchArguments;
            if (arg.rfind("fnurl:", 0) == 0)
            {
                std::string url = arg.substr(6);
                // 支持在同一条参数里带请求头：fnurl:<url>\nAuthorization: xxx\nCookie: yyy
                std::istringstream stream(url);
                std::string line;
                bool first = true;
                std::string parsedUrl;
                while (std::getline(stream, line))
                {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (line.empty()) continue;
                    if (first) { parsedUrl = line; first = false; continue; }
                    auto colon = line.find(':');
                    if (colon != std::string::npos)
                    {
                        std::string name = line.substr(0, colon);
                        std::string value = line.substr(colon + 1);
                        while (!value.empty() && value.front() == ' ') value.erase(0, 1);
                        if (name == "Authorization") g_devHttpOptions.token = value;
                        else g_devHttpOptions.extraHeaders.emplace_back(name, value);
                    }
                }
                if (!parsedUrl.empty())
                {
                    Log("dev 入口：从启动参数取到 URL（长度 %zu，请求头 %zu 条）",
                        parsedUrl.size(), g_devHttpOptions.extraHeaders.size());
                    // Authx 口令仍从 dev-authx.json 读（它是本机凭据，不该塞进启动参数）。
                    LoadDevAuthx();
                    StartPlayback(parsedUrl);
                    return;
                }
            }
        }

        std::wstring dir;
        try
        {
            dir = std::wstring(winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path().c_str());
        }
        catch (...)
        {
            Log("dev 入口：拿不到 LocalState 路径");
            return;
        }

        const std::wstring urlFile = dir + L"\\dev-url.txt";
        std::string url;
        {
            CREATEFILE2_EXTENDED_PARAMETERS ext = {};
            ext.dwSize = sizeof(ext);
            HANDLE h = CreateFile2(urlFile.c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, &ext);
            if (h == INVALID_HANDLE_VALUE)
            {
                // 编译期兜底（方案 B）：主机上 LocalState 只能读不能写，
                // Device Portal 上传返回 500 File move failed，远启 args 也传不进
                // CoreApplication，只能把 URL 与凭据在构建时编进来。
                // 常量只由 build-player.ps1 -Dev 通过 /p:FnDev* 传入，不入库。
#ifdef FNTV_DEV_URL
                {
                    std::string compileUrl = winrt::to_string(FNTV_DEV_URL);
                    Log("dev 入口：没有 dev-url.txt，用编译期兜底 URL（长度 %zu）", compileUrl.size());
#ifdef FNTV_DEV_AUTH
                    g_devHttpOptions.token = winrt::to_string(FNTV_DEV_AUTH);
#endif
#ifdef FNTV_DEV_APIKEY
                    g_devHttpOptions.credentials.apiKey = winrt::to_string(FNTV_DEV_APIKEY);
#endif
#ifdef FNTV_DEV_APISECRET
                    g_devHttpOptions.credentials.apiSecret = winrt::to_string(FNTV_DEV_APISECRET);
#endif
                    g_devHttpOptions.extraHeaders.emplace_back("Cookie", "mode=relay");
                    StartPlayback(compileUrl);
                    return;
                }
#else
                Log("dev 入口：没有 dev-url.txt，跳过播放");
                return;
#endif
            }
            char buf[4096] = {};
            DWORD read = 0;
            ReadFile(h, buf, sizeof(buf) - 1, &read, nullptr);
            CloseHandle(h);

            std::istringstream stream(std::string(buf, read));
            std::string line;
            bool first = true;
            while (std::getline(stream, line))
            {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                if (first)
                {
                    // 剥 UTF-8 BOM：PowerShell 的 Set-Content -Encoding UTF8 会写 BOM，
                    // 不剥的话 URL 变成 "\uFEFFhttp://…"，winrt::Uri 解析失败后
                    // 异常一路逃到 wWinMain → terminate（实测 0xC0000409）。
                    // 日志里那一行会显示成 "BOMhttp://…"，肉眼极难发现。
                    if (line.size() >= 3 &&
                        static_cast<unsigned char>(line[0]) == 0xEF &&
                        static_cast<unsigned char>(line[1]) == 0xBB &&
                        static_cast<unsigned char>(line[2]) == 0xBF)
                    {
                        line.erase(0, 3);
                        Log("dev 入口：dev-url.txt 带 UTF-8 BOM，已剥离");
                    }
                    url = line;
                    first = false;
                    continue;
                }
                // 后续行是请求头
                auto colon = line.find(':');
                if (colon != std::string::npos)
                {
                    std::string name = line.substr(0, colon);
                    std::string value = line.substr(colon + 1);
                    while (!value.empty() && value.front() == ' ') value.erase(0, 1);
                    if (name == "Authorization") g_devHttpOptions.token = value;
                    else g_devHttpOptions.extraHeaders.emplace_back(name, value);
                }
            }
        }

        if (url.empty())
        {
            Log("dev 入口：dev-url.txt 第一行为空，跳过");
            return;
        }

        LoadDevAuthx();

        StartPlayback(url);
    }

#endif

    void App::Uninitialize()
    {
        Log("Uninitialize frames=%d", m_frames);
        m_running = false;

        // 窗口激活态的回调会解引用 m_uiHostRaw，必须在收 UI 之前撤掉（下面还会撤其余窗口事件）。
        if (m_window)
        {
            m_window.Activated(m_activatedToken);
            m_window.VisibilityChanged(m_visibilityToken);
        }
        // CoreApplication 这两个的取消订阅返回 void（不是 event_token），不能写成赋值。
        CoreApplication::Suspending(m_suspendingToken);
        CoreApplication::Resuming(m_resumingToken);

        // 顺序要紧：先收 UI（它引用播放桥/服务），再停播放器（它持有渲染管理器与解码器线程），
        // 最后释放设备。
        ShutdownUiLayer();
        ShutdownPlaybackLayer();
        m_resources.reset();

        if (m_window)
        {
            m_window.KeyDown(m_keyDownToken);
            m_window.KeyUp(m_keyUpToken);
            m_window.CharacterReceived(m_charToken);
            m_window.SizeChanged(m_sizeChangedToken);
        }
        m_window = nullptr;
    }

#ifdef FNTV_DISPLAY_PROBE
    // ===================================================================
    // 显示模式探针
    //
    // 要回答三件事：
    //   1. 纯 CoreWindow 应用在 4K 显示模式下，Bounds/交换链到底是 3840x2160 还是 1920x1080；
    //   2. 这台主机+显示器回报的模式表里有没有 1440p（决定「4K 片源在 2K 显示器」能否成立）；
    //   3. RequestSetCurrentDisplayModeAsync(Eotf2084) 切 HDR 是否真的生效。
    //
    // 全部走 Run() 的循环（ProbeStep 状态机），不在别的线程跑：HdmiDisplayInformation
    // 的异步操作要在 UI 线程的套间里推进，而 ProcessEvents 只在主循环里调。
    // ===================================================================
    namespace
    {
        // 异步操作在 UI 线程上的同步等待：不能直接 .get()（会把套间锁死，回调进不来），
        // 要一边 ProcessEvents 一边轮询状态。
        bool WaitOpOnDispatcher(winrt::Windows::UI::Core::CoreWindow const& window,
                                winrt::Windows::Foundation::IAsyncOperation<bool> const& op,
                                DWORD timeoutMs)
        {
            if (!op) return false;
            auto deadline = GetTickCount64() + timeoutMs;
            while (op.Status() == winrt::Windows::Foundation::AsyncStatus::Started)
            {
                window.Dispatcher().ProcessEvents(winrt::Windows::UI::Core::CoreProcessEventsOption::ProcessAllIfPresent);
                if (GetTickCount64() > deadline) return false;
                Sleep(10);
            }
            if (op.Status() != winrt::Windows::Foundation::AsyncStatus::Completed) return false;
            try { return op.GetResults(); } catch (...) { return false; }
        }

        // IAsyncAction 没有返回值，成功与否只看状态。
        bool WaitActionOnDispatcher(winrt::Windows::UI::Core::CoreWindow const& window,
                                    winrt::Windows::Foundation::IAsyncAction const& action,
                                    DWORD timeoutMs)
        {
            if (!action) return false;
            auto deadline = GetTickCount64() + timeoutMs;
            while (action.Status() == winrt::Windows::Foundation::AsyncStatus::Started)
            {
                window.Dispatcher().ProcessEvents(winrt::Windows::UI::Core::CoreProcessEventsOption::ProcessAllIfPresent);
                if (GetTickCount64() > deadline) return false;
                Sleep(10);
            }
            return action.Status() == winrt::Windows::Foundation::AsyncStatus::Completed;
        }

        winrt::hstring DescribeHdrOption(winrt::Windows::Graphics::Display::Core::HdmiDisplayHdrOption opt)
        {
            using winrt::Windows::Graphics::Display::Core::HdmiDisplayHdrOption;
            switch (opt)
            {
            case HdmiDisplayHdrOption::None: return L"None(SDR)";
            case HdmiDisplayHdrOption::Eotf2084: return L"Eotf2084(HDR10)";
            default: return L"其它";
            }
        }

        std::wstring DescribeMode(winrt::Windows::Graphics::Display::Core::HdmiDisplayMode const& m)
        {
            if (!m) return L"（空）";
            std::wostringstream os;
            os << m.ResolutionWidthInRawPixels() << L"x" << m.ResolutionHeightInRawPixels()
               << L"@" << static_cast<int>(m.RefreshRate() + 0.5f) << L"Hz"
               << L" 2084=" << (m.IsSmpte2084Supported() ? L"是" : L"否");
            try
            {
                os << L" 色空间=" << static_cast<int>(m.ColorSpace())
                   << L" 立体=" << (m.StereoEnabled() ? L"是" : L"否");
            }
            catch (...) {}
            return os.str();
        }
    }

    bool App::WaitOp(winrt::Windows::Foundation::IAsyncOperation<bool> const& op, DWORD timeoutMs)
    {
        return WaitOpOnDispatcher(m_window, op, timeoutMs);
    }

    bool App::WaitAction(winrt::Windows::Foundation::IAsyncAction const& action, DWORD timeoutMs)
    {
        return WaitActionOnDispatcher(m_window, action, timeoutMs);
    }

    // 一次「四元组」：CoreWindow.Bounds、LogicalDpi、HdmiDisplayInformation 当前模式、交换链实际尺寸/格式。
    // 四项要一起看：Bounds 是逻辑尺寸，乘 dpi/96 才是交换链该有的像素；
    // HdmiDisplayInformation 报的是 HDMI 链路模式，三者可能互相不一致（正是要抓的现象）。
    void App::LogDisplayQuad(char const* tag)
    {
        using namespace winrt::Windows::Graphics::Display;
        using namespace winrt::Windows::Graphics::Display::Core;

        std::wostringstream os;
        os << L"四元组[" << winrt::to_hstring(tag).c_str() << L"] ";

        auto bounds = m_window ? m_window.Bounds() : winrt::Windows::Foundation::Rect{};
        float dpi = 0.0f;
        try { dpi = DisplayInformation::GetForCurrentView().LogicalDpi(); } catch (...) {}
        float scale = (dpi > 0.0f) ? (dpi / 96.0f) : 1.0f;

        os << L"Bounds=" << bounds.Width << L"x" << bounds.Height
           << L"，dpi=" << dpi << L"（×" << scale << L" → 期望 "
           << static_cast<uint32_t>(bounds.Width * scale + 0.5f) << L"x"
           << static_cast<uint32_t>(bounds.Height * scale + 0.5f) << L"）";

        try
        {
            auto hdmi = HdmiDisplayInformation::GetForCurrentView();
            if (hdmi)
            {
                auto cur = hdmi.GetCurrentDisplayMode();
                os << L"，HDMI=" << DescribeMode(cur);
            }
            else
            {
                os << L"，HDMI=（当前视图没有 HdmiDisplayInformation）";
            }
        }
        catch (winrt::hresult_error const& e)
        {
            os << L"，HDMI=异常 0x" << std::hex << static_cast<unsigned>(e.code()) << std::dec;
        }
        catch (...) { os << L"，HDMI=异常"; }

        if (m_resources)
        {
            os << L"，交换链=" << m_resources->Width() << L"x" << m_resources->Height()
               << L" 格式=" << (m_resources->IsTenBit() ? L"R10G10B10A2_UNORM" : L"B8G8R8A8_UNORM")
               << L" 后缓冲=";
            // 后缓冲的真实尺寸才是「输出像素」的最终证据：交换链描述里的宽高可以撒谎，
            // GetBuffer 拿到的纹理不会。
            auto* back = m_resources->GetBackBuffer().Get();
            if (back)
            {
                D3D11_TEXTURE2D_DESC d = {};
                back->GetDesc(&d);
                os << d.Width << L"x" << d.Height << L" fmt=" << static_cast<int>(d.Format);
            }
            else { os << L"（空）"; }
        }
        else { os << L"，交换链=（未初始化）"; }

        LogW(os.str());
    }

    void App::LogModeTable()
    {
        using namespace winrt::Windows::Graphics::Display::Core;
        try
        {
            auto hdmi = HdmiDisplayInformation::GetForCurrentView();
            if (!hdmi)
            {
                Log("模式表：当前视图没有 HdmiDisplayInformation（非 Xbox / 无 HDMI 输出）");
                return;
            }

            auto modes = hdmi.GetSupportedDisplayModes();
            std::wostringstream os;
            os << L"模式表：共 " << modes.Size() << L" 种";

            bool has4k = false, has1440p = false, has1080p = false, hasHdr = false;
            uint32_t maxW = 0, maxH = 0;
            for (uint32_t i = 0; i < modes.Size(); ++i)
            {
                auto m = modes.GetAt(i);
                if (!m) continue;
                uint32_t w = m.ResolutionWidthInRawPixels();
                uint32_t h = m.ResolutionHeightInRawPixels();
                if (w >= 3840 && h >= 2160) has4k = true;
                if (w == 2560 && h == 1440) has1440p = true;
                if (w == 1920 && h == 1080) has1080p = true;
                if (m.IsSmpte2084Supported()) hasHdr = true;
                if (static_cast<uint64_t>(w) * h > static_cast<uint64_t>(maxW) * maxH) { maxW = w; maxH = h; }
            }
            os << L"，最大=" << maxW << L"x" << maxH
               << L"，含4K=" << (has4k ? L"是" : L"否")
               << L"，含1440p=" << (has1440p ? L"是" : L"否")
               << L"，含1080p=" << (has1080p ? L"是" : L"否")
               << L"，含HDR(2084)=" << (hasHdr ? L"是" : L"否");
            LogW(os.str());

            // 逐条打印（主机回报的模式通常只有个位数到几十条，全打便于人工核对）。
            for (uint32_t i = 0; i < modes.Size(); ++i)
            {
                auto m = modes.GetAt(i);
                if (!m) continue;
                LogW(L"  模式[" + std::to_wstring(i) + L"] " + DescribeMode(m));
            }
        }
        catch (winrt::hresult_error const& e)
        {
            Log("模式表：枚举异常 0x%08X", static_cast<unsigned>(e.code()));
        }
        catch (...) { Log("模式表：枚举异常"); }
    }

    // 选模式逻辑（与官方 APK 的 DisplayMode 选择一致）：
    // 只要 ≥ 目标分辨率、≤60Hz（媒体播放不支持 120Hz），同面积取刷新率高的；
    // HDR 时只考虑 IsSmpte2084Supported 的模式。
    bool App::ApplyDisplayMode(uint32_t width, uint32_t height, bool hdr)
    {
        using namespace winrt::Windows::Graphics::Display::Core;
        try
        {
            auto hdmi = HdmiDisplayInformation::GetForCurrentView();
            if (!hdmi) { Log("切模式：没有 HdmiDisplayInformation"); return false; }

            auto modes = hdmi.GetSupportedDisplayModes();
            HdmiDisplayMode best{ nullptr };
            for (uint32_t i = 0; i < modes.Size(); ++i)
            {
                auto m = modes.GetAt(i);
                if (!m) continue;
                uint32_t mw = m.ResolutionWidthInRawPixels();
                uint32_t mh = m.ResolutionHeightInRawPixels();
                if (mw < width || mh < height) continue;
                if (m.RefreshRate() > 60.5f) continue;              // 120Hz 不用于媒体播放
                if (hdr && !m.IsSmpte2084Supported()) continue;     // 只要 HDR 模式

                if (!best) { best = m; continue; }
                uint64_t areaM = static_cast<uint64_t>(mw) * mh;
                uint64_t areaB = static_cast<uint64_t>(best.ResolutionWidthInRawPixels()) * best.ResolutionHeightInRawPixels();
                if (areaM < areaB || (areaM == areaB && m.RefreshRate() > best.RefreshRate())) best = m;
            }

            if (!best)
            {
                Log("切模式：没有 ≥ %ux%u%s 的模式，保持当前", width, height, hdr ? " 且支持 2084" : "");
                return false;
            }

            LogW(L"切模式：请求 " + DescribeMode(best) + (hdr ? L"（Eotf2084）" : L"（SDR）"));

            auto op = hdr
                ? hdmi.RequestSetCurrentDisplayModeAsync(best, HdmiDisplayHdrOption::Eotf2084)
                : hdmi.RequestSetCurrentDisplayModeAsync(best, HdmiDisplayHdrOption::None);
            bool ok = WaitOp(op, 15000);
            Log("切模式：结果=%s", ok ? "成功" : "失败");

            if (ok) { m_probeTargetW = best.ResolutionWidthInRawPixels(); m_probeTargetH = best.ResolutionHeightInRawPixels(); }
            return ok;
        }
        catch (winrt::hresult_error const& e)
        {
            Log("切模式：异常 0x%08X", static_cast<unsigned>(e.code()));
            return false;
        }
        catch (...) { Log("切模式：异常"); return false; }
    }

    // 切显示模式不会触发 CoreWindow.SizeChanged，所以要主动补一次 resize。
    // 尺寸来源不是 Bounds（Xbox 上恒为 1920x1080），而是窗口系统重读
    // HdmiDisplayInformation 当前模式后的输出尺寸。
    // 不销毁重建交换链 —— Kodi 明确写了 Xbox 上重建会丢真 4K
    // （DeviceResources.cpp:1366-1368），重建出来的画面等价于 1080p 放大。
    void App::ResyncAfterModeChange(char const* tag)
    {
        if (!m_resources || !m_window) return;

        uint32_t prevW = m_resources->Width();
        uint32_t prevH = m_resources->Height();

        if (!m_winSystem)
        {
            Log("重同步[%s]：窗口系统未初始化，跳过", tag);
            return;
        }
        m_winSystem->OnResize(0, 0);

        // Resize 在尺寸没变时也返回 true，所以结论要按前后尺寸判。
        std::wstring verdict;
        if (prevW == m_resources->Width() && prevH == m_resources->Height())
        {
            verdict = L"，尺寸未变（交换链保持 " + std::to_wstring(prevW) + L"x" + std::to_wstring(prevH) + L"）";
        }
        else
        {
            verdict = L"，ResizeBuffers " + std::to_wstring(prevW) + L"x" + std::to_wstring(prevH)
                    + L" → " + std::to_wstring(m_resources->Width()) + L"x" + std::to_wstring(m_resources->Height());
        }

        const std::wstring tagW(winrt::to_hstring(tag).c_str());
        LogW(L"重同步[" + tagW + L"]：输出 " + std::to_wstring(m_resources->GetOutputSize().Width)
             + L"x" + std::to_wstring(m_resources->GetOutputSize().Height)
             + L"（Bounds " + std::to_wstring(static_cast<uint32_t>(m_window.Bounds().Width)) + L"x"
             + std::to_wstring(static_cast<uint32_t>(m_window.Bounds().Height)) + L"）"
             + verdict);
    }

    void App::ProbeDisplayModes()
    {
        Log("===== 显示模式探针开始（FNTV_DISPLAY_PROBE）=====");

        // 主机型号：决定「能不能开真 4K 交换链」的是机型，不是电视模式。
        // 微软文档：Xbox 上 UWP 应用的系统窗口尺寸永远报 1920x1080，
        // 真 4K 需要自己把交换链建成 3840x2160，且只建议在 One X / Series X 上这么做。
        try
        {
            GAMING_DEVICE_MODEL_INFORMATION info = {};
            if (SUCCEEDED(GetGamingDeviceModelInformation(&info)))
            {
                char const* name = "未知";
                switch (info.deviceId)
                {
                case GAMING_DEVICE_DEVICE_ID_XBOX_ONE: name = "Xbox One"; break;
                case GAMING_DEVICE_DEVICE_ID_XBOX_ONE_S: name = "Xbox One S"; break;
                case GAMING_DEVICE_DEVICE_ID_XBOX_ONE_X: name = "Xbox One X"; break;
                case GAMING_DEVICE_DEVICE_ID_XBOX_ONE_X_DEVKIT: name = "Xbox One X (devkit)"; break;
                case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_S: name = "Xbox Series S"; break;
                case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X: name = "Xbox Series X"; break;
                case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X_DEVKIT: name = "Xbox Series X (devkit)"; break;
                default: break;
                }
                Log("主机型号：%s（deviceId=0x%08X）", name, static_cast<unsigned>(info.deviceId));
            }
            else { Log("主机型号：GetGamingDeviceModelInformation 调用失败"); }
        }
        catch (...) { Log("主机型号：查询异常"); }

        LogDisplayQuad("启动");
        LogModeTable();
    }

    // 状态机：起播 10 秒 → 切最高分辨率 SDR → 等 3 秒 → 切同分辨率 HDR → 等 3 秒
    // → 恢复默认 → 等 3 秒 → 结束。每个阶段都打四元组，切换后还要重同步交换链。
    void App::ProbeStep()
    {
        const ULONGLONG elapsed = GetTickCount64() - m_probeStart;

        // 阶段 0：10 秒后开始（留出首帧与心跳稳定时间）
        if (m_probeStep < 0 && elapsed >= 10000)
        {
            m_probeStep = 0;
            Log("===== 探针阶段 1：切到「分辨率最高、≤60Hz、SDR」 =====");
            // 目标取模式表里的最大分辨率，避免写死 4K（这台主机可能只到 1440p）。
            uint32_t wantW = 3840, wantH = 2160;
            try
            {
                auto hdmi = winrt::Windows::Graphics::Display::Core::HdmiDisplayInformation::GetForCurrentView();
                if (hdmi)
                {
                    auto modes = hdmi.GetSupportedDisplayModes();
                    uint32_t maxW = 0, maxH = 0;
                    for (uint32_t i = 0; i < modes.Size(); ++i)
                    {
                        auto m = modes.GetAt(i);
                        if (!m) continue;
                        uint32_t w = m.ResolutionWidthInRawPixels(), h = m.ResolutionHeightInRawPixels();
                        if (m.RefreshRate() > 60.5f) continue;
                        if (static_cast<uint64_t>(w) * h > static_cast<uint64_t>(maxW) * maxH) { maxW = w; maxH = h; }
                    }
                    if (maxW) { wantW = maxW; wantH = maxH; }
                }
            }
            catch (...) {}
            ApplyDisplayMode(wantW, wantH, false);
            ResyncAfterModeChange("SDR");
            LogDisplayQuad("SDR后");
            m_probeStep = 1;
            m_probeStart = GetTickCount64();
            return;
        }

        // 阶段 1 → 2：等 3 秒后切 HDR（同分辨率，若存在 2084 模式）
        if (m_probeStep == 1 && elapsed >= 3000)
        {
            m_probeStep = 2;
            Log("===== 探针阶段 2：切到同分辨率的 HDR10（Eotf2084）=====");
            uint32_t w = m_probeTargetW ? m_probeTargetW : 3840;
            uint32_t h = m_probeTargetH ? m_probeTargetH : 2160;
            bool ok = ApplyDisplayMode(w, h, true);
            if (!ok) Log("探针阶段 2：没有可用的 HDR 模式（显示器/线材不支持 HDR10）");
            ResyncAfterModeChange("HDR");
            LogDisplayQuad("HDR后");
            m_probeStep = 3;
            m_probeStart = GetTickCount64();
            return;
        }

        // 阶段 3：恢复默认模式
        if (m_probeStep == 3 && elapsed >= 3000)
        {
            m_probeStep = 4;
            Log("===== 探针阶段 3：SetDefaultDisplayModeAsync 恢复默认 =====");
            try
            {
                auto hdmi = winrt::Windows::Graphics::Display::Core::HdmiDisplayInformation::GetForCurrentView();
                if (hdmi)
                {
                    bool ok = WaitAction(hdmi.SetDefaultDisplayModeAsync(), 15000);
                    Log("恢复默认：结果=%s", ok ? "成功" : "失败");
                }
            }
            catch (winrt::hresult_error const& e) { Log("恢复默认：异常 0x%08X", static_cast<unsigned>(e.code())); }
            catch (...) { Log("恢复默认：异常"); }
            ResyncAfterModeChange("恢复");
            LogDisplayQuad("恢复后");
            m_probeStep = 5;
            m_probeStart = GetTickCount64();
            return;
        }

        if (m_probeStep == 5 && elapsed >= 3000)
        {
            m_probeStep = 6;
            Log("===== 显示模式探针结束（进程继续运行，供截图）=====");
        }

        // 阶段 4（关键实验）：把交换链显式 Resize 到「显示模式尺寸」，不管 Bounds。
        // 微软文档说 Xbox 上 UWP 的系统窗口尺寸永远是 1920x1080，真 4K 必须自己把
        // 交换链建成 3840x2160。这里验证「交换链大于 Bounds」是否被接受 —— 若成立，
        // DeviceResources 的尺寸来源就该从 Bounds 改成 HdmiDisplayInformation 当前模式。
        if (m_probeStep == 6 && elapsed >= 2000)
        {
            m_probeStep = 7;
            uint32_t w = 0, h = 0;
            try
            {
                auto hdmi = winrt::Windows::Graphics::Display::Core::HdmiDisplayInformation::GetForCurrentView();
                if (hdmi)
                {
                    auto cur = hdmi.GetCurrentDisplayMode();
                    w = cur.ResolutionWidthInRawPixels();
                    h = cur.ResolutionHeightInRawPixels();
                }
            }
            catch (...) {}

            if (w && h && m_resources)
            {
                Log("===== 探针阶段 4：交换链显式 Resize 到显示模式 %ux%u（大于 Bounds）=====", w, h);
                uint32_t prevW = m_resources->Width(), prevH = m_resources->Height();
                bool ok = m_resources->Resize(w, h);
                Log("超 Bounds Resize：结果=%s，交换链 %ux%u → %ux%u",
                    ok ? "成功" : "失败", prevW, prevH, m_resources->Width(), m_resources->Height());
                LogDisplayQuad("超Bounds后");
            }
            else
            {
                Log("===== 探针阶段 4：跳过（拿不到显示模式尺寸）=====");
            }
        }
    }
#endif

}

// UWP 入口：EntryPoint=Windows.UI.Core.CoreApplication 时由框架调这里。
//
// 必须用 winrt::make 把 App 分配在堆上：winrt::implements 在引用计数归零时会
// delete this（base.h 里 implements::Release 的默认实现）。栈对象的引用计数一旦
// 归零，销毁的就是栈地址 —— 启动即崩，外部只看到 0x8027025B「应用没起来」。
//
// 不能在这里调 winrt::init_apartment：CoreWindow 应用的主线程由框架预先放进
// 单线程套间，再初始化一次会返回 RPC_E_CHANGED_MODE，winrt:: 抛出异常穿过
// wWinMain → 进程直接终止，连一行日志都写不出来（表现同样是 0x8027025B）。
int __stdcall wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    auto app = winrt::make<FnTv::App>();
    winrt::Windows::ApplicationModel::Core::CoreApplication::Run(
        app.as<winrt::Windows::ApplicationModel::Core::IFrameworkViewSource>());
    return 0;
}
