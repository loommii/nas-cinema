// SPDX-License-Identifier: AGPL-3.0-or-later
//
// `ui::CreatePlaybackBridge()` 的 kodi 侧实现（t82）。
//
// 设计要点见 UiPlaybackBridge.h 的文件头。这里补三条实现层面的约束：
//
// 1. 单 worker 线程 + 任务队列：CVideoPlayer 的 Open/Close/Seek/SetSpeed 都必须在同一条线程上
//    串行执行（内部状态不是多线程安全的）。队列保证顺序，也保证 UI 线程永不做阻塞调用。
// 2. Info() 用快照 + mutex：工作线程写、UI 每帧读，两者频率都高，不能共锁太久。
//    Info() 里不碰 CVideoPlayer —— 位置/时长那些字段由 worker 与渲染循环旁路刷新快照。
// 3. RenderVideo() 与 Open/Close 互斥：Open/Close 跨整个阻塞调用持锁（HLS 冷启动可达数十秒），
//    渲染端因此用 try_lock：拿不到锁就跳过本帧，绝不卡在锁上（代码评审 P0-3 ——
//    原实现用 lock_guard，恰好落在「读到 canRender=true → 取锁」窗口的帧会停摆主循环）。

#include "UiPlaybackBridge.h"

#include "PlayerEventRelay.h"

#include <windows.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Log.h"
#include "kodi/audio/ActiveAE.h"
#include "kodi/audio/AESinkXAudio.h"
#include "kodi/codec/DVDFactoryCodec.h"
#include "kodi/demux/DVDDemuxFFmpeg.h"
#include "kodi/input/FileInputStream.h"
#include "kodi/input/Authx.h"
#include "kodi/input/CachedInputStream.h"
#include "kodi/input/HttpInputStream.h"
#include "kodi/player/PlayerFactory.h"
#include "kodi/player/VideoPlayer.h"
#include "kodi/player/VideoPlayerSubtitle.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/render/AspectRatioStretch.h"
#include "kodi/render/RenderManager.h"
#include "kodi/render/WinSystem.h"

namespace FnTv::KodiBridge
{
    namespace
    {
        using ui::DisplayModeRequest;
        using ui::IPlaybackObserver;
        using ui::PlaybackInfo;
        using ui::PlaybackMediaInfo;
        using ui::PlaybackState;

        // 毫秒时间戳（单调），用于日志里的耗时统计。
        unsigned long long NowMs()
        {
            return GetTickCount64();
        }

        // ------------------------------------------------------------------
        // 播放回调：CVideoPlayer 的状态变化 → ui::IPlaybackObserver
        //
        // CVideoPlayer 的回调在播放线程里发，所以这里必须线程安全
        // （observer 只置标志）。
        //
        // Ended/Stopped 的语义分离与 OnEnded 接线在 PlayerEventRelay.h（P0-2），
        // 那里不依赖 winrt、可被桌面自测直接接线验证。
        // ------------------------------------------------------------------
        using BridgeCallback = PlayerEventRelay<PlaybackState>;

        // ------------------------------------------------------------------
        // 播放桥实现
        // ------------------------------------------------------------------
        // ==================================================================
        // Capability：复用现有 4K/HDR 闸门
        //
        // 判据与 `.claude/rules/architecture.md`「4K 播放闸门」一致：内存配额 ≥ 2 GB 才算能播 4K。
        // 这里只读 MemoryManager，不做解码器探测（那部分在渲染层的 DXVA 枚举里，
        // 且探针只在起播时跑一次；桥这一层拿不到更细的信息）。
        // ==================================================================
        class BridgeCapability final : public ui::IPlaybackCapability
        {
        public:
            bool CanPlayUhdNow() const override
            {
                // 2 GB 是 C# 版 PlaybackCapability 的阈值（AGENTS.md 规则 5 的实测结论）。
                constexpr uint64_t kUhdMinLimitMB = 2048;
                return MemoryLimitMB() >= kUhdMinLimitMB;
            }

            bool CanPlayHdrNow() const override
            {
                // HDR 需要 10bit 交换链 + 显示器支持 2084。这两条在渲染层的
                // ProbeHdrCapability 里判定（t53），桥不重复实现，只按内存门槛给保守答案。
                // 真正起播时若 HDR 不可用，渲染层会自动退 SDR + toneMap（t53 已验证）。
                return CanPlayUhdNow();
            }

            uint64_t MemoryLimitMB() const override
            {
                try
                {
                    auto cap = winrt::Windows::System::MemoryManager::AppMemoryUsageLimit();
                    return static_cast<uint64_t>(cap) / (1024ull * 1024ull);
                }
                catch (...)
                {
                    // 早期启动阶段 MemoryManager 可能还没就绪；返回 0 让上层按「不能 4K」处理。
                    return 0;
                }
            }
        };

        // ==================================================================
        // DisplayMode：复用现有 WinSystem 的 ChangeResolution
        //
        // 不重写显示模式逻辑 —— WinSystem 已经有完整的模式表（HdmiDisplayInformation）
        // 与 ChangeResolution（t6/t12/t53 验证过）。桥只做「把 ui 的请求翻译成 RESOLUTION_INFO」。
        // ==================================================================
        class BridgeDisplayMode final : public ui::IDisplayMode
        {
        public:
            void RequestAsync(DisplayModeRequest const& req, ResultCallback cb) override
            {
                // 桥没有自己的线程来跑这个（切换模式最长可能几秒），所以直接把请求
                // 转成同步调用，在调用方的线程上执行 —— 调用方（UI）应把它投到
                // 自己的工作线程。这里记录日志以便识别「谁在切模式」。
                bool ok = false;
                try
                {
                    auto* ws = CServiceBroker::GetWinSystem();
                    if (ws)
                    {
                        // IWindowSystem 契约里没有 GetResInfo（那是 CWinSystemBase 的具体接口），
                        // 所以从当前后缓冲取尺寸 —— D7 已定「输出尺寸唯一来源是显示模式」，
                        // 后缓冲就是模式尺寸（t54 的 GetDesc 实测已确认）。
                        RESOLUTION_INFO info{};
                        auto& bb = ws->GetBackBuffer();
                        info.iScreenWidth = static_cast<int>(bb.GetWidth());
                        info.iScreenHeight = static_cast<int>(bb.GetHeight());
                        info.iWidth = info.iScreenWidth;
                        info.iHeight = info.iScreenHeight;
                        if (req.width > 0 && req.height > 0)
                        {
                            info.iScreenWidth = req.width;
                            info.iScreenHeight = req.height;
                            info.iWidth = req.width;
                            info.iHeight = req.height;
                        }
                        if (req.refreshHz > 0.0)
                        {
                            info.fRefreshRate = static_cast<float>(req.refreshHz);
                        }
                        ok = ws->ChangeResolution(info, /*forceChange*/ true);
                        Log("bridge: display request %dx%d@%.3f hdr=%d -> %s",
                            req.width, req.height, req.refreshHz, req.hdr ? 1 : 0,
                            ok ? "ok" : "failed");
                    }
                    else
                    {
                        Log("bridge: display request 无 WinSystem，忽略");
                    }
                }
                catch (winrt::hresult_error const& e)
                {
                    Log("bridge: display request 抛 hresult 0x%08X", static_cast<unsigned>(e.code()));
                }
                catch (...) { Log("bridge: display request 抛未知异常"); }

                if (cb) cb(ok);
            }

            void ResetAsync(ResultCallback cb) override
            {
                // 「恢复默认」= 回到 Primary mode。WinSystem 的模式表里第 0 项就是 Primary。
                bool ok = false;
                try
                {
                    auto* ws = CServiceBroker::GetWinSystem();
                    if (ws)
                    {
                        // IWindowSystem 契约里没有「模式表列表」（那是 CWinSystemBase 的具体接口）。
                        // 「恢复默认」= 重新枚举模式表 + 让渲染层按 Primary mode 走；
                        // 真正的切模式由 ChangeResolution 在下次 RequestAsync 时做。
                        ws->UpdateResolutions();
                        ok = true;
                        Log("bridge: display reset -> UpdateResolutions（不主动切模式，与 Kodi 基线一致）");
                    }
                }
                catch (...) { Log("bridge: display reset 抛异常"); }
                if (cb) cb(ok);
            }

            DisplayModeRequest Current() const override
            {
                DisplayModeRequest req;
                try
                {
                    auto* ws = CServiceBroker::GetWinSystem();
                    if (ws)
                    {
                        auto& bb = ws->GetBackBuffer();
                        req.width = static_cast<int>(bb.GetWidth());
                        req.height = static_cast<int>(bb.GetHeight());
                        // 刷新率不在 IWindowSystem 契约里（属于 CWinSystemBase）；
                        // 调用方要刷新率请查渲染层的 render present 日志或 DeviceResources。
                        req.refreshHz = 0.0;
                        // hdr 不在 RESOLUTION_INFO 里；渲染层的 ProbeHdrCapability 才判得准。
                        // 这里保守返回 false，调用方应结合 Capability().CanPlayHdrNow() 判断。
                        req.hdr = false;
                    }
                }
                catch (...) {}
                return req;
            }
        };

        class UiPlaybackBridge final : public ui::IPlaybackBridge
        {
        public:
            UiPlaybackBridge();
            ~UiPlaybackBridge() override;

            UiPlaybackBridge(UiPlaybackBridge const&) = delete;
            UiPlaybackBridge& operator=(UiPlaybackBridge const&) = delete;

            void SetObserver(IPlaybackObserver* observer) override;

            uint64_t BeginPlaybackSession() override;
            bool OpenAsync(std::string const& url,
                           std::vector<std::pair<std::string, std::string>> const& headers,
                           int64_t startMs,
                           uint64_t playbackSession,
                           ui::SubtitleStartMode subtitleMode,
                           int subtitleStream = -1,
                           int audioStream = -1,
                           bool directLink = false) override;
            void CloseAsync() override;

            void Pause() override;
            void Resume() override;
            void SetBackgroundPaused(bool paused) override;
            void SetSpeed(float speed) override;
            void SeekTo(int64_t positionMs) override;

            PlaybackInfo Info() const override;
            std::string DebugInfo() const override;
            bool MediaInfo(PlaybackMediaInfo& out) const override;
            void RenderVideo() override;

            // ---- 字幕（样式缓存 + 统一控制面命令）----
            void SetSubtitleStyle(int fontScale, int marginV, int offsetMs) override;
            void SupersedeSubtitle(uint64_t sessionId, uint64_t opId) override;
            void ApplySubtitle(ui::SubtitleCommand const& command) override;

            // ---- 音轨：切内嵌轨（PLAYER_SET_AUDIOSTREAM），同样投 worker ----
            void SelectAudio(int index) override;

            // ---- 画面比例（官方 0/4/5/6）：只记值，几何等可渲染帧再应用 ----
            void SetAspectRatio(int officialValue) override;

            // ---- 解码方式：false = 硬解 / true = 软解；下次建视频解码器时生效 ----
            void SetDecodingMode(bool forceSoftware) override;

            // ---- 高级（issue #130 / #142）：声道 / 音频直通 / 图像显示；只记全局设置，重开播放后生效 ----
            void SetAudioChannelMode(int officialValue) override;
            void SetAudioPassthroughMode(int officialValue) override;
            void SetVideoDisplayMode(int officialValue) override;

            ui::IPlaybackCapability& Capability() override { return m_capability; }
            ui::IDisplayMode& Display() override { return m_display; }

        private:
            // ---- worker 线程 ----
            void WorkerLoop();
            void Post(std::function<void()> task);
            // 同 Post，但返回是否真的入队（停止中的桥会丢任务）。需要知道结果的入口用它。
            bool PostTracked(std::function<void()> task);
            void StopWorker();

            // ---- 在 worker 线程上执行的实际动作 ----
            void DoOpen(uint64_t sessionId, std::string url, int64_t startMs,
                        ui::SubtitleStartMode subtitleMode, int subtitleStream, int audioStream);
            void DoClose();

            // ---- 状态与回调 ----
            void SetState(PlaybackState s);
            void Notify(PlaybackState s);
            void NotifyEnded();
            void NotifyAVStarted();
            void NotifyError(int code, std::string const& message);
            void NotifySubtitleError(uint64_t sessionId, uint64_t opId, int index,
                                     std::string const& message);
            void NotifySubtitleApplied(uint64_t sessionId, uint64_t opId, int index);
            void NotifySubtitleEffectiveChanged(uint64_t sessionId, int index);
            // 观察者回调的统一出口：持 m_observerMutex 调用。
            // 这样 SetObserver(nullptr) 返回后可以保证「没有正在执行的回调、以后也不会再回调」，
            // 屏析构与回调之间的窗口因此关闭（代码评审 P0-5）。
            // 契约要求回调只置标志，持锁期间的回调必须是短操作。
            template<typename Fn>
            void CallObserver(Fn&& fn);

            // ---- 会话头（P0-1）----
            // 输入流工厂在每次创建流时读这里的最新快照，而不是把首次 Open 的 headers
            // 按值捕获进 lambda（换账号后 token 变化，捕获旧值会恒 401）。
            std::vector<std::pair<std::string, std::string>> CurrentHeaders() const;
            void SetSessionHeaders(std::vector<std::pair<std::string, std::string>> headers);
            // 当前会话是否云盘直连外链（输入层据此不发本服务端凭据）。
            bool CurrentDirectLink() const;
            // 当前会话是否强制软解（视频解码器工厂在建解码器前读取）。
            bool CurrentForceSoftwareDecode() const;

            // ---- 快照刷新（只在 worker / 渲染线程调，见文件头）----
            void RefreshInfoFromPlayer();

            // ---- 画面比例：在渲染线程（= UI 主线程）上把待应用的值换算成 zoom 下发 ----
            void ApplyPendingAspectRatio();

            // ---- 字幕样式：同样在渲染线程应用（更换档/换集后要能重放）----
            void ApplyPendingSubtitleStyle();

            // ---- 能力 / 显示模式（命名空间级类，定义在本类之前）----
            std::unique_ptr<ui::IPlaybackCapability> m_capabilityHolder;
            std::unique_ptr<ui::IDisplayMode> m_displayHolder;
            ui::IPlaybackCapability& m_capability;
            ui::IDisplayMode& m_display;

            // ---- 播放器与工厂 ----
            PlayerFactories BuildFactories();
            std::unique_ptr<IPlayerCallback> m_callback;
            std::unique_ptr<CVideoPlayer> m_player;

            // ---- worker ----
            std::thread m_worker;
            std::mutex m_queueMutex;
            std::condition_variable m_queueCv;
            std::deque<std::function<void()>> m_queue;
            bool m_stopping{false};

            // ---- 状态快照（工作线程写、UI 读）----
            mutable std::mutex m_infoMutex;
            PlaybackInfo m_info;
            // 心跳用的 A/V 诊断行（渲染线程每 5 s 刷新；只在持 m_infoMutex 时读写）。
            std::string m_avInfo;

            // ---- 观察者 ----
            mutable std::mutex m_observerMutex;
            IPlaybackObserver* m_observer{nullptr};

            // ---- 渲染互斥：RenderVideo 与 Open/Close 不能并发 ----
            // mutable：MediaInfo() 是 const 的读快照，也要用 try_lock 避开 Open/Close。
            mutable std::mutex m_renderMutex;
            std::atomic<bool> m_canRender{false};
            // 用户选择的倍速（1.0 = 原速）。只在 UI 线程写：OpenAsync 开新会话时复位、
            // SetSpeed 选档时更新；worker 的 Resume 只读它做暂停恢复：
            // CVideoPlayer::Pause() 是「暂停/1x 切换」，暂停再恢复会丢倍速。
            std::atomic<float> m_userSpeed{1.0f};
            // 系统暂停（窗口失活）是否记了这一笔。只在 worker 上读写 —— 判断「是否真的在播」
            // 必须在用户 Pause 之后：两者同一条队列，串行执行，用户暂停先跑完则这里不记账。
            std::atomic<bool> m_backgroundPaused{false};
            // 重复进入检测：RenderVideo 只允许渲染线程调，重入就跳过本帧并记一次。
            std::atomic<bool> m_inRender{false};
            std::atomic<bool> m_reenterLogged{false};
            // 位置回调节流（4–5 Hz；契约要求，见 IPlaybackBridge.h:49-51）。
            static constexpr unsigned long long kPositionIntervalMs = 200;
            unsigned long long m_lastPositionMs{0};
            // A/V 诊断行刷新间隔：心跳 10 s 一次，这里 5 s 一次足够新，又不必每帧拼字符串。
            // 只能在渲染线程刷新（要读播放器的流线程对象），见 RenderVideo。
            static constexpr unsigned long long kAvInfoIntervalMs = 5000;
            unsigned long long m_lastAvInfoMs{0};

            // ---- 会话头（P0-1）：每次建输入流时读，不随 handle 懒创建冻结 ----
            mutable std::mutex m_sessionMutex;
            std::vector<std::pair<std::string, std::string>> m_sessionHeaders;
            bool m_sessionDirectLink{false};
            // issue #103：false = 硬解（缺省）/ true = 软解；重开与换集都沿用当前片的设置。
            bool m_sessionForceSoftware{false};

            // ---- 画面比例（官方 0 默认 / 4 16:9 / 5 4:3 / 6 21:9）----
            // 只存官方取值：具体 zoom 依赖片源宽高比，必须在打开后按实际内容换算
            // （官方同样在 `STATE_PREPARED` 才应用）。每次打开都重新置 pending：
            // `CVideoSettings.m_ViewMode` 是进程级的，上一部片的 Custom zoom 不能带进新片。
            std::atomic<int> m_aspectRatio{0};
            std::atomic<bool> m_aspectPending{false};

            // ---- 字幕样式（字号% / 距底 / 偏移ms）----
            // UI 给的距离是 1080 画布像素（官方 dp 直接抄），而播放层的样式刻度按 720
            // 定义：libass 侧 `style->MarginV = margin * PlayResY/720`，PlayResY 恒 1080，
            // 直接透传会放大 1.5 倍（默认 30 变 45px、每步 10 变 15px）。换算在
            // ApplyPendingSubtitleStyle 里做。
            // 存值 + pending 而不是直接下发：样式要等渲染器就绪，且换档/换集重开播放后
            // 必须按当前设置重放（`CVideoSettings` 是进程级，重开就丢）。
            std::atomic<int> m_subtitleFontScale{100};
            std::atomic<int> m_subtitleMarginV{30};
            std::atomic<int> m_subtitleOffsetMs{0};
            std::atomic<bool> m_subtitleStylePending{false};
            // 播放会话号由桥分配：m_currentSession 在 UI 调 BeginPlaybackSession 时立即激活，
            // 旧会话命令/回执马上失效；m_playerSession 在 DoOpen 时才切到新号，供 AVStarted
            // 回执使用，避免旧播放线程的就绪事件误带新会话号。
            std::atomic<uint64_t> m_nextSession{0};
            std::atomic<uint64_t> m_currentSession{0};
            std::atomic<uint64_t> m_playerSession{0};
        };


        // ==================================================================
        // 构造 / 析构
        // ==================================================================
        UiPlaybackBridge::UiPlaybackBridge()
            : m_capabilityHolder(new BridgeCapability())
            , m_displayHolder(new BridgeDisplayMode())
            , m_capability(*m_capabilityHolder)
            , m_display(*m_displayHolder)
        {
            // 回调：把播放层的状态变化转成 ui::PlaybackState 并通知观察者。
            m_callback.reset(new BridgeCallback(PlaybackState::Playing, PlaybackState::Paused,
                                                PlaybackState::Stopped, PlaybackState::Error,
                                                [this](PlaybackState s) {
                                                    SetState(s);
                                                    Notify(s);
                                                },
                                                [this] { NotifyEnded(); },
                                                [this] { NotifyAVStarted(); },
                                                [this](uint64_t sessionId, uint64_t opId,
                                                       int index) {
                                                    NotifySubtitleApplied(sessionId, opId, index);
                                                },
                                                [this](uint64_t sessionId, uint64_t opId, int index,
                                                       std::string const& message) {
                                                    NotifySubtitleError(sessionId, opId, index,
                                                                        message);
                                                },
                                                [this](uint64_t sessionId, int index) {
                                                    NotifySubtitleEffectiveChanged(sessionId,
                                                                                   index);
                                                },
                                                [this](int code) {
                                                    // 播放层致命错误带状态码（410 = 链接失效，其它 4xx 归 404；
                                                    // -2 = 渲染器无法配置；-1 = 其它错误）：经 OnError 交给屏。
                                                    if (code == kPlaybackErrorRendererUnavailable)
                                                        NotifyError(code, "renderer");
                                                    else if (code > 0)
                                                        NotifyError(code, "http");
                                                }));

            m_worker = std::thread(&UiPlaybackBridge::WorkerLoop, this);
            Log("bridge: created（worker 线程已起）");
        }

        UiPlaybackBridge::~UiPlaybackBridge()
        {
            Log("bridge: destroying");
            StopWorker();
            // 播放器必须在 worker 停掉之后再销毁（CloseFile 要在 worker 线程上跑过）。
            {
                std::lock_guard<std::mutex> lock(m_renderMutex);
                m_canRender.store(false);
                m_player.reset();
            }
            m_callback.reset();
            Log("bridge: destroyed");
        }

        // ==================================================================
        // worker 线程
        // ==================================================================
        void UiPlaybackBridge::WorkerLoop()
        {
            for (;;)
            {
                std::function<void()> task;
                {
                    std::unique_lock<std::mutex> lock(m_queueMutex);
                    m_queueCv.wait(lock, [this] { return m_stopping || !m_queue.empty(); });
                    if (m_stopping && m_queue.empty()) return;
                    task = std::move(m_queue.front());
                    m_queue.pop_front();
                }
                try
                {
                    task();
                }
                catch (winrt::hresult_error const& e)
                {
                    Log("bridge: worker task 抛 hresult 0x%08X", static_cast<unsigned>(e.code()));
                }
                catch (std::exception const& e)
                {
                    Log("bridge: worker task 抛异常：%s", e.what());
                }
                catch (...)
                {
                    Log("bridge: worker task 抛未知异常");
                }
            }
        }

        void UiPlaybackBridge::Post(std::function<void()> task)
        {
            (void)PostTracked(std::move(task));
        }

        bool UiPlaybackBridge::PostTracked(std::function<void()> task)
        {
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                if (m_stopping) return false;
                m_queue.push_back(std::move(task));
            }
            m_queueCv.notify_one();
            return true;
        }

        void UiPlaybackBridge::StopWorker()
        {
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                m_stopping = true;
            }
            m_queueCv.notify_all();
            if (m_worker.joinable()) m_worker.join();
        }

        // ==================================================================
        // 状态与通知
        // ==================================================================
        void UiPlaybackBridge::SetState(PlaybackState s)
        {
            std::lock_guard<std::mutex> lock(m_infoMutex);
            m_info.state = s;
        }

        // 持 m_observerMutex 调用观察者（P0-5）。
        // 代价：SetObserver(nullptr) 可能等一个正在跑的回调；收益：它一返回，
        // 屏就能安全析构 —— 「拷贝指针 → 解锁 → 调用」的窗口不存在了。
        // 前提是观察者回调必须短（屏只置标志，见 IPlaybackBridge.h）。
        template<typename Fn>
        void UiPlaybackBridge::CallObserver(Fn&& fn)
        {
            std::lock_guard<std::mutex> lock(m_observerMutex);
            if (!m_observer) return;
            try { fn(*m_observer); }
            catch (...) { Log("bridge: observer 回调抛异常（忽略）"); }
        }

        void UiPlaybackBridge::Notify(PlaybackState s)
        {
            CallObserver([s](IPlaybackObserver& obs) { obs.OnStateChanged(s); });
        }

        void UiPlaybackBridge::NotifyEnded()
        {
            CallObserver([](IPlaybackObserver& obs) { obs.OnEnded(); });
        }

        void UiPlaybackBridge::NotifyAVStarted()
        {
            const uint64_t session = m_playerSession.load();
            CallObserver([session](IPlaybackObserver& obs) { obs.OnPlaybackReady(session); });
        }

        void UiPlaybackBridge::NotifyError(int code, std::string const& message)
        {
            CallObserver([code, &message](IPlaybackObserver& obs) { obs.OnError(code, message); });
        }

        void UiPlaybackBridge::NotifySubtitleError(uint64_t sessionId, uint64_t opId, int index,
                                                    std::string const& message)
        {
            // 字幕失败不能走 NotifyError：那会把整屏打进错误页，而字幕打不开不影响画面。
            if (sessionId == 0 || sessionId != m_currentSession.load())
            {
                Log("bridge: 丢弃旧会话字幕错误 sid=%llu op=%llu",
                    static_cast<unsigned long long>(sessionId),
                    static_cast<unsigned long long>(opId));
                return;
            }
            Log("bridge: subtitle error sid=%llu idx=%d op=%llu: %s",
                static_cast<unsigned long long>(sessionId), index,
                static_cast<unsigned long long>(opId), message.c_str());
            CallObserver([sessionId, opId, index, &message](IPlaybackObserver& obs) {
                obs.OnSubtitleErrorWithToken(sessionId, opId, index, message);
            });
        }

        void UiPlaybackBridge::NotifySubtitleApplied(uint64_t sessionId, uint64_t opId, int index)
        {
            if (sessionId == 0 || sessionId != m_currentSession.load())
            {
                Log("bridge: 丢弃旧会话字幕回执 sid=%llu op=%llu",
                    static_cast<unsigned long long>(sessionId),
                    static_cast<unsigned long long>(opId));
                return;
            }
            Log("bridge: subtitle applied sid=%llu idx=%d op=%llu",
                static_cast<unsigned long long>(sessionId), index,
                static_cast<unsigned long long>(opId));
            CallObserver([sessionId, opId, index](IPlaybackObserver& obs) {
                obs.OnSubtitleApplied(sessionId, opId, index);
            });
        }

        void UiPlaybackBridge::NotifySubtitleEffectiveChanged(uint64_t sessionId, int index)
        {
            if (sessionId == 0 || sessionId != m_currentSession.load())
                return;
            Log("bridge: subtitle effective sid=%llu idx=%d",
                static_cast<unsigned long long>(sessionId), index);
            CallObserver([sessionId, index](IPlaybackObserver& obs) {
                obs.OnSubtitleEffectiveChanged(sessionId, index);
            });
        }

        void UiPlaybackBridge::SetObserver(IPlaybackObserver* observer)
        {
            std::lock_guard<std::mutex> lock(m_observerMutex);
            m_observer = observer;
            Log("bridge: observer %s", observer ? "已设置" : "已清除");
        }

        // ==================================================================
        // 工厂装配：与 App.cpp 现有实现保持一致（含 HTTP 头注入）
        // ==================================================================
        // ==================================================================
        // Authx 凭据加载（t86）
        //
        // 三级顺序：DEVHOOKS 编译期常量 → 包内 Assets\authx.json → LocalState\authx.json。
        //
        // 为什么需要这三条：
        //   · 开发构建用编译期常量（-Dev 才有），不必往包里塞凭据；
        //   · 发行包没有任何编译期常量，只能靠包内的 Assets\authx.json（gitignored，
        //     每个打包者自己放一份，见 AGENTS.md 规则 8d）—— 没有它发行包就没有签名能力；
        //   · LocalState\authx.json 是主机上的覆盖口（联调时改口令不必重打包）。
        //
        // 缺凭据时：HTTP 源会被服务端 401，但本地文件播放不受影响。所以这里只告警不阻断。
        // 「发行构建必须带 Assets\authx.json」由构建脚本负责（scripts/build-player.ps1 不在本任务范围）。
        // ==================================================================
        KodiInput::AuthxCredentials LoadAuthxCredentials()
        {
            KodiInput::AuthxCredentials creds;

            // 极简 JSON 取值：只要 apiKey / apiSecret 两个字符串字段。
            // 不值得引入 JSON 解析器（且要能在任何线程、无 apartment 下跑）。
            auto pickField = [](std::string const& json, char const* key) -> std::string {
                const std::string needle = std::string("\"") + key + "\"";
                size_t pos = json.find(needle);
                if (pos == std::string::npos) return {};
                pos = json.find(':', pos + needle.size());
                if (pos == std::string::npos) return {};
                const size_t q1 = json.find('"', pos + 1);
                if (q1 == std::string::npos) return {};
                const size_t q2 = json.find('"', q1 + 1);
                if (q2 == std::string::npos) return {};
                return json.substr(q1 + 1, q2 - q1 - 1);
            };

            auto loadFrom = [&creds, &pickField](std::string const& path, char const* tag) -> bool {
                HANDLE h = CreateFile2(std::wstring(path.begin(), path.end()).c_str(),
                                       GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, nullptr);
                if (h == INVALID_HANDLE_VALUE) return false;

                char buf[2048] = {};
                DWORD read = 0;
                const BOOL ok = ReadFile(h, buf, sizeof(buf) - 1, &read, nullptr);
                CloseHandle(h);
                if (!ok || read == 0) return false;

                std::string json(buf, read);
                if (json.size() >= 3 && static_cast<unsigned char>(json[0]) == 0xEF)
                {
                    json.erase(0, 3);   // UTF-8 BOM（Windows 记事本会加）
                }
                creds.apiKey = pickField(json, "apiKey");
                creds.apiSecret = pickField(json, "apiSecret");
                if (creds.IsValid())
                {
                    Log("bridge: Authx 口令来自 %s（apiKey 长度 %zu）", tag, creds.apiKey.size());
                    return true;
                }
                Log("bridge: %s 存在但缺 apiKey/apiSecret", tag);
                return false;
            };

            // ① DEVHOOKS 编译期常量（仅 -Dev 构建）。
#ifdef DEVHOOKS
#ifdef FNTV_DEV_AUTHX_KEY
            creds.apiKey = FNTV_DEV_AUTHX_KEY;
            creds.apiSecret = FNTV_DEV_AUTHX_SECRET;
            if (creds.IsValid())
            {
                Log("bridge: Authx 口令来自 DEVHOOKS 编译期常量");
                return creds;
            }
#endif
#endif

            // ② 包内 Assets\authx.json（发行路径）。用 InstalledLocation，与 App 找 icon.ttf 同一方式。
            std::wstring installed;
            try
            {
                installed = winrt::Windows::ApplicationModel::Package::Current()
                                .InstalledLocation().Path().c_str();
            }
            catch (...) { Log("bridge: 拿不到 InstalledLocation，跳过包内 authx"); }

            // 宽字符路径 → UTF-8（CreateFile2 用宽字符，这里只需要拼 "\\Assets\\authx.json" 后缀）。
            auto toUtf8 = [](std::wstring const& w) -> std::string {
                if (w.empty()) return {};
                const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
                if (n <= 1) return {};
                std::string s(static_cast<size_t>(n - 1), '\0');
                ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
                return s;
            };

            if (!installed.empty())
            {
                const std::string path = toUtf8(installed);
                if (loadFrom(path + "\\Assets\\authx.json", "包内 Assets\\authx.json")) return creds;
            }

            // ③ LocalState\authx.json（主机覆盖口）。
            try
            {
                std::wstring local = winrt::Windows::Storage::ApplicationData::Current()
                                         .LocalFolder().Path().c_str();
                const std::string path = toUtf8(local);
                if (loadFrom(path + "\\authx.json", "LocalState\\authx.json")) return creds;
            }
            catch (...) { Log("bridge: 拿不到 LocalFolder，跳过 LocalState authx"); }

            Log("bridge: ⚠️ 没有 Authx 凭据 —— HTTP 源会被服务端 401（本地文件不受影响）");
            return creds;
        }

        // ==================================================================
        // 磁盘缓存目录（#99 方案 2）：LocalCacheFolder\player_cache
        //
        // 选 LocalCacheFolder 的依据：app data 目录官方明文（ApplicationData 文档）——
        // LocalCacheFolder 持久、不进云备份、系统不自动清（TemporaryFolder 会被系统清）。
        // 不声明任何 capability；卸载时系统清空。Xbox 本地盘实测约 3.8 GB 就 ERROR_DISK_FULL
        // （无官方配额 API），所以磁盘块缓存自带 1 GB 上限（FileCacheConfig::diskCacheMaxBytes）。
        // 拿不到目录时返回空串 → CCachedInputStream 用 0 改走内存环形缓冲（退化到 Kodi 默认）。
        std::string ResolveDiskCacheDir()
        {
            try
            {
                auto folder = winrt::Windows::Storage::ApplicationData::Current().LocalCacheFolder();
                auto sub = folder.CreateFolderAsync(
                                   L"player_cache",
                                   winrt::Windows::Storage::CreationCollisionOption::OpenIfExists)
                               .get();
                std::wstring w = sub.Path().c_str();
                if (w.empty())
                    return {};
                const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr,
                                                    nullptr);
                if (n <= 1)
                    return {};
                std::string s(static_cast<size_t>(n - 1), '\0');
                ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
                return s;
            }
            catch (winrt::hresult_error const& e)
            {
                Log("bridge: 拿不到 LocalCacheFolder（hresult 0x%08X），磁盘缓存不可用",
                    static_cast<unsigned>(e.code()));
                return {};
            }
            catch (...)
            {
                Log("bridge: 拿不到 LocalCacheFolder，磁盘缓存不可用");
                return {};
            }
        }

        // ==================================================================
        // 会话头（P0-1）
        // ==================================================================
        std::vector<std::pair<std::string, std::string>> UiPlaybackBridge::CurrentHeaders() const
        {
            std::lock_guard<std::mutex> lock(m_sessionMutex);
            return m_sessionHeaders;
        }

        void UiPlaybackBridge::SetSessionHeaders(
            std::vector<std::pair<std::string, std::string>> headers)
        {
            std::lock_guard<std::mutex> lock(m_sessionMutex);
            m_sessionHeaders = std::move(headers);
        }

        bool UiPlaybackBridge::CurrentDirectLink() const
        {
            std::lock_guard<std::mutex> lock(m_sessionMutex);
            return m_sessionDirectLink;
        }

        bool UiPlaybackBridge::CurrentForceSoftwareDecode() const
        {
            std::lock_guard<std::mutex> lock(m_sessionMutex);
            return m_sessionForceSoftware;
        }

        // 工厂只捕获 `this`：每次创建输入流时读当前会话头。
        // 之前把 headers 按值捕获进 lambda，而 CVideoPlayer 只在第一次 Open 时构造，
        // 于是换账号/重登录后的 token 永远送不进去 —— 恒 401，必须重启进程（代码评审 P0-1）。
        // 生命周期：工厂与 player 都由桥持有，桥析构时先 reset player 再销毁，`this` 恒有效。
        PlayerFactories UiPlaybackBridge::BuildFactories()
        {
            PlayerFactories factories;

            // 凭据在工厂构造时读一次：每个输入流都用同一份，避免每开一个流读一次文件。
            const KodiInput::AuthxCredentials authx = LoadAuthxCredentials();

            // #99 方案 2：磁盘缓存目录（LocalCacheFolder\player_cache）；拿不到就退回内存环形缓冲。
            const std::string diskCacheDir = ResolveDiskCacheDir();
            XFILE::FileCacheConfig cacheConfig;
            if (!diskCacheDir.empty())
            {
                cacheConfig.memorySizeMB = 0; // 0 → CBlockFileCache（磁盘块缓存，1 MB 块 + 2 下载器）
                cacheConfig.diskCacheDir = diskCacheDir;
                cacheConfig.diskCacheMaxBytes = 1024ull * 1024 * 1024; // 1 GB 上限（拍板值）
                Log("bridge: 播放缓存=磁盘块缓存（%s，上限 1 GB，%u 下载器）", diskCacheDir.c_str(),
                    cacheConfig.maxDownloaders);
            }
            else
            {
                Log("bridge: 播放缓存=内存环形缓冲（拿不到 LocalCacheFolder）");
            }

            // 输入层：把会话 headers 塞进 HttpOptions（t82 的关键：头/凭据要能进输入流）。
            factories.createInputStream =
                [this, authx, cacheConfig](std::string const& url,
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
                        if (!s->Open()) { Log("bridge: 打开本地文件失败"); return nullptr; }
                        return s;
                    }

                    KodiInput::HttpOptions opts;
                    // 云盘直连外链（issue #95/#97）：不带本服务端凭据，只发会话头里的值。
                    opts.directLink = CurrentDirectLink();
                    opts.credentials = authx;   // t86：包内/LocalState 凭据
                    for (auto const& kv : CurrentHeaders())
                    {
                        if (kv.first == "Authorization") opts.token = kv.second;
                        else opts.extraHeaders.push_back(kv);
                    }
                    auto raw = std::make_shared<KodiInput::CHttpInputStream>(url, opts);
                    if (!raw->Open())
                    {
                        // 先取状态码：raw 随失败销毁，首请求即 410（链接失效）只能从这里带出。
                        if (fatalStatusOut) *fatalStatusOut = raw->GetFatalHttpStatus();
                        Log("bridge: 打开 HTTP 流失败");
                        return nullptr;
                    }

                    // #99：Kodi CFileCache 式后台预取缓存（filecache.buffermode=NETWORK 的等价行为：
                    // http/https 输入套缓存；HLS 主清单按 Kodi 先例——它的 HLS 走 FFmpegInputStream
                    // 不缓存——这里同样跳过，避免实时/增长型播放列表被缓存层按固定长度处理）。
                    // 判定与 HlsPlaylistStrip 的 LooksLikeHlsPlaylistUrl 同口径：只看 URL 路径后缀、
                    // 忽略 query、大小写不敏感（query 里带 .m3u8 的直连外链不算清单）。
                    const bool isHls = [&url] {
                        const size_t q = url.find('?');
                        const std::string path = q == std::string::npos ? url : url.substr(0, q);
                        const size_t dot = path.find_last_of('.');
                        if (dot == std::string::npos) return false;
                        std::string ext = path.substr(dot);
                        for (char& c : ext)
                            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        return ext == ".m3u8" || ext == ".m3u";
                    }();
                    if (!isHls)
                    {
                        auto cached = std::make_shared<KodiInput::CCachedInputStream>(raw, cacheConfig);
                        if (cached->Open())
                            return cached;
                        Log("bridge: 缓存层打开失败，回退直连");
                    }
                    return raw;
                }
                catch (winrt::hresult_error const& e)
                {
                    Log("bridge: 创建输入流 hresult 0x%08X", static_cast<unsigned>(e.code()));
                    return nullptr;
                }
                catch (...) { Log("bridge: 创建输入流抛异常"); return nullptr; }
            };

            factories.createDemuxer = [](std::shared_ptr<IInputStream> const& in,
                                         const std::function<void(IDemuxer*)>& onOpening,
                                         int* fatalStatusOut) -> std::shared_ptr<IDemuxer> {
                try
                {
                    auto d = std::make_shared<CDVDDemuxFFmpeg>();
                    // Open 之前登记：HLS 会在这里同步拉子播放列表，期间 CloseFile 要能 Abort 到它。
                    if (onOpening) onOpening(d.get());
                    if (!d->Open(in, true))
                    {
                        // 先取状态码：d 随失败一起销毁，首片 410（链接失效）只能从这里带出。
                        if (fatalStatusOut) *fatalStatusOut = d->GetFatalError();
                        Log("bridge: 解封装打开失败");
                        return nullptr;
                    }
                    return d;
                }
                catch (...) { Log("bridge: 解封装抛异常"); return nullptr; }
            };

            factories.createVideoCodec = CDVDFactoryCodec::CreateVideoCodec;
            factories.createAudioCodec = CDVDFactoryCodec::CreateAudioCodec;

            factories.createRenderManager = [](IClock& clock, IRenderMsg* msg)
                -> std::unique_ptr<IRenderManager> {
                return std::make_unique<CRenderManager>(clock, msg);
            };

            // chooseResolution 留空 = 不切显示模式（复现 Kodi 基线）
            return factories;
        }

        // ==================================================================
        // Open / Close
        // ==================================================================
        uint64_t UiPlaybackBridge::BeginPlaybackSession()
        {
            uint64_t id = m_nextSession.fetch_add(1) + 1;
            if (id == 0) id = m_nextSession.fetch_add(1) + 1;
            // 一旦 UI 选择开新会话，旧会话立刻失去修改字幕的资格；不等待 worker 真正
            // 跑到 DoOpen。播放器以后才创建时在 OpenAsync 里补登记。
            m_currentSession.store(id);
            if (m_player) m_player->BeginSubtitleSession(id);
            Log("bridge: 新播放会话 sid=%llu", static_cast<unsigned long long>(id));
            return id;
        }

        bool UiPlaybackBridge::OpenAsync(std::string const& url,
                                         std::vector<std::pair<std::string, std::string>> const& headers,
                                         int64_t startMs,
                                         uint64_t playbackSession,
                                         ui::SubtitleStartMode subtitleMode,
                                         int subtitleStream,
                                         int audioStream,
                                         bool directLink)
        {
            const unsigned long long t0 = NowMs();

            if (url.empty())
            {
                Log("bridge: OpenAsync 拒绝空 URL");
                return false;
            }
            if (playbackSession == 0 || playbackSession != m_currentSession.load())
            {
                Log("bridge: OpenAsync 拒绝非当前播放会话 sid=%llu",
                    static_cast<unsigned long long>(playbackSession));
                return false;
            }

            // 会话头先落地：工厂里每次建流都读这份快照（P0-1）。
            // 必须在 player 懒创建之前 —— 第一次 Open 的流也要用这一次的 headers。
            SetSessionHeaders(headers);
            {
                // 直连标志与 headers 同一把锁：工厂在建流时读到的两者必须属于同一次 Open。
                std::lock_guard<std::mutex> lock(m_sessionMutex);
                m_sessionDirectLink = directLink;
            }

            // 懒创建播放器：第一次 Open 时才 new（此时 kodi 层已由 App 初始化完毕）。
            // 工厂不捕获 headers，所以换账号后不需要重建 player（P0-1 的修复前提）。
            if (!m_player)
            {
                try
                {
                    m_player.reset(new CVideoPlayer(*m_callback, BuildFactories()));
                }
                catch (std::exception const& e)
                {
                    Log("bridge: 创建 CVideoPlayer 失败：%s", e.what());
                    NotifyError(-1, e.what());
                    return false;
                }
                catch (...)
                {
                    Log("bridge: 创建 CVideoPlayer 失败（未知异常）");
                    NotifyError(-1, "create player failed");
                    return false;
                }
            }
            m_player->BeginSubtitleSession(playbackSession);

            SetState(PlaybackState::Opening);

            // 新会话的 m_userSpeed 复位必须在 UI 线程、投递 DoOpen 之前完成：
            // 调用方在 OpenAsync 返回后会立刻 SetSpeed 下发恢复的倍速（同一条 UI 线程写
            // m_userSpeed），若复位留在 worker 的 DoOpen 里，worker 可能晚于那次写入把它
            // 清回 1.0，随后 Resume() 读到的就是 1.0x（暂停恢复掉速）。
            m_userSpeed.store(1.0f);

            // 投到 worker：OpenFile 是阻塞的（解封装 + 探测 + 起播同步，可能几百 ms）。
            Post([this, playbackSession, url, startMs, subtitleMode, subtitleStream, audioStream] {
                DoOpen(playbackSession, url, startMs, subtitleMode, subtitleStream, audioStream);
            });

            const unsigned long long elapsed = NowMs() - t0;
            Log("bridge: open dispatch（UI 线程耗时 %llu ms，url 长度 %zu，头 %zu 条，start=%lld ms，"
                "sub=%d aud=%d direct=%d）",
                elapsed, url.size(), headers.size(), static_cast<long long>(startMs),
                subtitleStream, audioStream, directLink ? 1 : 0);

            // UI 线程只做了「入队」，必须远小于 5 ms。
            return true;
        }

        void UiPlaybackBridge::DoOpen(uint64_t sessionId, std::string url, int64_t startMs,
                                      ui::SubtitleStartMode subtitleMode, int subtitleStream,
                                      int audioStream)
        {
            const unsigned long long t0 = NowMs();
            Log("bridge: open begin（worker 线程）");
            // 先固定本次播放器代号：旧播放线程的迟到 AVStarted 仍带旧代号，UI 会丢弃。
            m_playerSession.store(sessionId);

            // 每次 Open 都是新会话：系统暂停记账清掉（上一部片的后台暂停不能算到
            // 下一部头上）。m_userSpeed 的复位不在这里 —— 它在 OpenAsync（UI 线程、
            // 投递 DoOpen 之前）完成，否则会与调用方返回后立刻下发的 SetSpeed 竞态。
            m_backgroundPaused.store(false);
            // 画面比例同理：`CVideoSettings` 是进程级的，上一部片留下的 Custom zoom
            // 不能带进新片 —— 打开后按本片宽高比与当前设定值重新应用一次。
            m_aspectPending.store(true);
            // 字幕样式也要重放：换档/换集都是重新 OpenFile，`CVideoSettings` 里的
            // m_SubtitleDelay 与渲染器的 font_scale/MarginV 都会回到默认。
            m_subtitleStylePending.store(true);

            // Open/Close 期间禁止渲染，避免渲染线程摸到半初始化的渲染管理器。
            // 锁仍然跨阻塞调用持有，但渲染端改成 try_lock：
            // 渲染端拿不到锁就跳过本帧（P0-3），永远不会卡在 lock_guard 上；
            // 互斥本身保留：FrameMove/Render 不会与 OpenFile/CloseFile 并发。
            std::lock_guard<std::mutex> renderLock(m_renderMutex);
            m_canRender.store(false);

            bool ok = false;
            try
            {
                CPlayerOptions options;
                options.fullscreen = true;
                options.starttime = static_cast<double>(startMs) / 1000.0;   // 秒
                options.subtitleStart = subtitleMode == ui::SubtitleStartMode::Disabled
                                            ? PlayerSubtitleStart::Disabled
                                        : subtitleMode == ui::SubtitleStartMode::Embedded
                                            ? PlayerSubtitleStart::Embedded
                                            : PlayerSubtitleStart::Default;
                options.subtitleStream = subtitleStream;
                options.audioStream = audioStream;
                // issue #103：解码方式作为本次会话的打开参数下发，由 Kodi 播放层在
                // OpenVideoStream 里写进 CDVDStreamInfo::codecOptions。
                options.forceSoftwareDecode = CurrentForceSoftwareDecode();
                ok = m_player && m_player->OpenFile(url, options);
            }
            catch (winrt::hresult_error const& e)
            {
                Log("bridge: OpenFile 抛 hresult 0x%08X", static_cast<unsigned>(e.code()));
                NotifyError(static_cast<int>(e.code()), "OpenFile hresult");
            }
            catch (std::exception const& e)
            {
                Log("bridge: OpenFile 抛异常：%s", e.what());
                NotifyError(-1, e.what());
            }
            catch (...)
            {
                Log("bridge: OpenFile 抛未知异常");
                NotifyError(-1, "OpenFile unknown exception");
            }

            const unsigned long long elapsed = NowMs() - t0;

            if (ok)
            {
                {
                    std::lock_guard<std::mutex> lock(m_infoMutex);
                    m_info.hasVideo = m_player->HasVideo();
                    m_info.hasAudio = m_player->HasAudio();
                    m_info.durationMs = 0;   // 时长要等 demux 报；当前由 position 回调补
                    // 开流后播放器速度就是 1.0（OpenFile 内部复位），这里读它而不是写死，
                    // 避免「桥缓存」与「播放层实际」分叉。
                    m_info.speed = m_player->GetSpeed();
                    m_info.state = PlaybackState::Playing;
                }
                m_canRender.store(true);
                Log("bridge: open done in %llu ms（video=%d audio=%d）",
                    elapsed, m_player->HasVideo() ? 1 : 0, m_player->HasAudio() ? 1 : 0);
                // 起点位置由 OpenFile → CVideoPlayer::Prepare 的 starttime 分支完成
                // （SeekTime + FlushBuffers + clock.Discontinuity），这是上游 Kodi 的
                // 原生续播/切档路径。不要在这里再补一次 seek：那会把 Prepare 已经
                // 准备好的队列再冲掉一遍，且距片尾很近时（如 88s / 90s）第二次 seek
                // 的 1 秒等待循环会把剩余包读空，直接 EOF 进结束页。
                // 状态回调走 CVideoPlayer → BridgeCallback → SetState/Notify；
                // 这里再显式通知一次，保证「OpenFile 返回但 OnPlayBackStarted 还没来」的窗口里
                // UI 也能看到 Playing。
                Notify(PlaybackState::Playing);
            }
            else
            {
                SetState(PlaybackState::Error);
                Log("bridge: open failed in %llu ms", elapsed);
                NotifyError(-1, "OpenFile failed");
            }
        }

        void UiPlaybackBridge::CloseAsync()
        {
            Log("bridge: close dispatch（UI 线程不等待）");
            const uint64_t oldSession = m_currentSession.exchange(0);
            if (m_player) m_player->EndSubtitleSession(oldSession);
            SetState(PlaybackState::Stopped);
            Post([this] { DoClose(); });
        }

        void UiPlaybackBridge::DoClose()
        {
            const unsigned long long t0 = NowMs();
            Log("bridge: close begin（worker 线程）");

            // 会话结束：系统暂停记账作废（下一次 Open 也复位，这里防 Close 后回前台误恢复）。
            m_backgroundPaused.store(false);

        // 先禁渲染，再关播放器 —— 顺序与 App::ShutdownPlaybackLayer 一致。
        // 锁覆盖整个 CloseFile：渲染端用 try_lock（见 RenderVideo），不会因此卡住。
        {
            std::lock_guard<std::mutex> lock(m_renderMutex);
            m_canRender.store(false);
            try
            {
                if (m_player) m_player->CloseFile();
            }
            catch (std::exception const& e) { Log("bridge: CloseFile 抛异常：%s", e.what()); }
            catch (...) { Log("bridge: CloseFile 抛未知异常"); }
        }

            {
                std::lock_guard<std::mutex> lock(m_infoMutex);
                m_info.hasVideo = false;
                m_info.hasAudio = false;
                m_info.positionMs = 0;
                m_info.state = PlaybackState::Stopped;
                m_avInfo.clear();
            }

            Log("bridge: close done in %llu ms", NowMs() - t0);
            Notify(PlaybackState::Stopped);
        }

        // ==================================================================
        // 传输控制
        //
        // 【全部投 worker】（P0-4）`CVideoPlayer` 的内部状态（m_playSpeed / messenger 生命周期）
        // 不是多线程安全的：Open/Close 在 worker 上跑的同时，UI 线程直接 Pause/SetSpeed
        // 属于未定义行为，且 CloseFile 的 `m_messenger.End()` 之后 Put 会静默丢消息
        // （速度请求丢失）。投递后天然与 Open/Close 串行，队列顺序也保证
        // 「Close 后到达的 SetSpeed 落在一个已关闭的播放器上」这种顺序不会反过来。
        // ==================================================================
        void UiPlaybackBridge::Pause()
        {
            // 幂等暂停：不能转发 CVideoPlayer::Pause()（对切语义：暂停中的第二次调用会恢复）。
            // SetSpeed(0) 本身幂等 —— iSpeed 与 currentSpeed 相等时不重复回调
            // （VideoPlayer.cpp 的 `iSpeed != currentSpeed*NORMAL` 判定）。
            // 已知边界：Opening 期间 CanSeek/CanPause 都是 false，SetSpeed(0) 会早退并被丢弃
            // （0 不满足 `fabs(speed) > 0.001f`、不进 m_pendingSpeed）；旧 Pause() 走同一条路，
            // 不是新问题。
            Post([this] {
                try
                {
                    if (m_player && !m_player->IsPaused()) m_player->SetSpeed(0.0f);
                }
                catch (...) { Log("bridge: Pause 抛异常"); }
                RefreshInfoFromPlayer();
            });
        }

        void UiPlaybackBridge::SetBackgroundPaused(bool paused)
        {
            // 「此刻是否真的在播」的判断必须在这个 worker 上做：UI 的 Pause() 与这里投的是
            // 同一条队列，用户先按暂停时它已经跑完，这里看到 IsPaused()==true 就不记这一笔。
            // 在 UI 线程用 Info().state 判断做不到这一点（快照可能还是 Playing）。
            //
            // 【回前台不自动恢复】故意不照抄官方 `PlayerActivity.onResume()` → `S()` 的
            // 无条件恢复：用户切走去看别的应用再回来，期望是「还在暂停、按 A 才继续」，
            // 而不是画面自己跑起来（实机验收 2026-12-10 反馈）。所以 false 只清记账，
            // 恢复统一由用户按 A（PlayerScreen::TogglePause → Resume）触发。
            Post([this, paused] {
                try
                {
                    if (!m_player) return;
                    if (paused)
                    {
                        if (m_player->IsPaused()) return;  // 用户自己暂停的，不算系统暂停
                        m_backgroundPaused.store(true);
                        m_player->SetSpeed(0.0f);
                        Log("bridge: 窗口失活 -> 记系统暂停并暂停");
                    }
                    else
                    {
                        if (!m_backgroundPaused.exchange(false)) return;  // 没记过就不用管
                        Log("bridge: 窗口激活 -> 保持暂停，等用户按 A 继续");
                    }
                }
                catch (...) { Log("bridge: SetBackgroundPaused 抛异常"); }
                RefreshInfoFromPlayer();
            });
        }

        void UiPlaybackBridge::Resume()
        {
            // 【恢复播放要回到用户选的倍速】CVideoPlayer::Pause() 是「暂停/1x 切换」语义
            // （Kodi 原本如此），恢复时只会回 1x。官方 APK 的行为是暂停再恢复仍保持倍速，
            // 所以这里显式用 m_userSpeed 恢复，而不是直接调 Pause() 或写死 1.0。
            Post([this] {
                try
                {
                    if (!m_player) return;
                    if (m_player->IsPaused())
                    {
                        const float speed = m_userSpeed.load();
                        m_player->SetSpeed(speed > 0.05f ? speed : 1.0f);
                    }
                }
                catch (...) { Log("bridge: Resume 抛异常"); }
                RefreshInfoFromPlayer();
            });
        }

        void UiPlaybackBridge::SetSpeed(float speed)
        {
            // t48 的坑：调用方把 DVD_PLAYSPEED_* 整型常量（如 NORMAL=1000）当倍率传进来，
            // CVideoPlayer::SetSpeed(float) 会照乘，结果是 1e6 倍速（时钟冻结、音频只收到 Pause）。
            // 这里夹住并用 WARN 报出来 —— 这是调用方 bug 的信号，静默夹住只会让它更难查。
            if (speed > 16.0f || speed < -16.0f)
            {
                CLog::LogF(LOGWARNING,
                           "bridge: SetSpeed({:.1f}) 超出合理倍率范围，按 1.0 处理 —— "
                           "疑似把 DVD_PLAYSPEED_* 整型常量当倍率传了（t48）",
                           static_cast<double>(speed));
                speed = 1.0f;
            }
            // m_userSpeed 可以立即更新（atomic），播放器调用必须投 worker。
            m_userSpeed = speed;
            Post([this, speed] {
                try
                {
                    if (m_player) m_player->SetSpeed(speed);
                }
                catch (...) { Log("bridge: SetSpeed 抛异常"); }
                RefreshInfoFromPlayer();
            });
        }

        void UiPlaybackBridge::SeekTo(int64_t positionMs)
        {
            // 立即返回：SeekTimeEx 在播放线程上要等渲染队列，UI 不能等。
            // UI 侧负责节流（≥300 ms 一次），桥不做合并 —— 保持语义简单、可预测。
            Post([this, positionMs] {
                try
                {
                    if (m_player)
                    {
                        // syncDemuxer=true：与 Kodi 的精确 seek 一致。
                        m_player->SeekTimeEx(positionMs, /*accurate*/ true,
                                             /*backward*/ false, /*syncDemuxer*/ true);
                    }
                }
                catch (std::exception const& e) { Log("bridge: SeekTimeEx 抛异常：%s", e.what()); }
                catch (...) { Log("bridge: SeekTimeEx 抛未知异常"); }
            });
        }

        // ==================================================================
        // 字幕（t115）：四个入口都只入队，真正调用 CVideoPlayer 在 worker 线程执行
        // ==================================================================
        void UiPlaybackBridge::SupersedeSubtitle(uint64_t sessionId, uint64_t opId)
        {
            if (!m_player || sessionId == 0 || opId == 0) return;
            if (sessionId != m_currentSession.load()) return;
            m_player->SupersedeSubtitleIntent(sessionId, opId);
            Log("bridge: 字幕意图栅栏 sid=%llu op=%llu",
                static_cast<unsigned long long>(sessionId),
                static_cast<unsigned long long>(opId));
        }

        void UiPlaybackBridge::ApplySubtitle(ui::SubtitleCommand const& command)
        {
            const char* kind = "close";
            if (command.kind == ui::SubtitleCommandKind::Embedded) kind = "embedded";
            else if (command.kind == ui::SubtitleCommandKind::External) kind = "external";
            else if (command.kind == ui::SubtitleCommandKind::Auto) kind = "auto";
            Log("bridge: 字幕命令 sid=%llu seq=%llu op=%llu kind=%s stream=%d 入队",
                static_cast<unsigned long long>(command.sessionId),
                static_cast<unsigned long long>(command.seq),
                static_cast<unsigned long long>(command.opId), kind, command.streamId);
            if (!m_player || command.sessionId == 0 || command.opId == 0)
            {
                NotifySubtitleError(command.sessionId, command.opId, command.streamId,
                                    "播放器未就绪");
                return;
            }
            // Apply 自己也要推进栅栏：调用方可以只依赖这一条消息作为新意图。
            m_player->SupersedeSubtitleIntent(command.sessionId, command.opId);

            const int errorIndex = command.kind == ui::SubtitleCommandKind::External
                                       ? -2
                                       : (command.kind == ui::SubtitleCommandKind::Close ? -1
                                                                                        : command.streamId);
            const bool queued = PostTracked([this, command, errorIndex] {
                if (!m_player ||
                    !m_player->IsSubtitleIntentCurrent(command.sessionId, command.opId))
                {
                    Log("bridge: 字幕命令 sid=%llu op=%llu 在准备前已过期",
                        static_cast<unsigned long long>(command.sessionId),
                        static_cast<unsigned long long>(command.opId));
                    return;
                }
                try
                {
                    PlayerSubtitleCommand pc;
                    pc.sessionId = command.sessionId;
                    pc.opId = command.opId;
                    pc.streamId = command.streamId;
                    pc.path = command.path;
                    switch (command.kind)
                    {
                    case ui::SubtitleCommandKind::Close:
                        pc.kind = PlayerSubtitleCommandKind::Close;
                        break;
                    case ui::SubtitleCommandKind::Embedded:
                        pc.kind = PlayerSubtitleCommandKind::Embedded;
                        break;
                    case ui::SubtitleCommandKind::Auto:
                        pc.kind = PlayerSubtitleCommandKind::Auto;
                        break;
                    case ui::SubtitleCommandKind::External:
                    {
                        pc.kind = PlayerSubtitleCommandKind::External;
                        // 解析是重活：在桥 worker 上做成独立对象，不碰正在播放的来源；
                        // 成功后把结果交给播放线程安装。失败时旧轨完全没动。
                        pc.prepared = CVideoPlayerSubtitle::PrepareFile(command.path);
                        if (!pc.prepared)
                        {
                            NotifySubtitleError(command.sessionId, command.opId, -2,
                                                "外挂字幕解析失败（格式不支持或文件不可读）");
                            return;
                        }
                        break;
                    }
                    }
                    // 外挂解析是这里唯一的重活；完成后意图可能已经被关闭/新轨作废，
                    // 即使解析成功也只能销毁结果，绝不能装进播放层。
                    if (!m_player->IsSubtitleIntentCurrent(command.sessionId, command.opId))
                    {
                        Log("bridge: 字幕命令 sid=%llu op=%llu 在准备后已过期，丢弃",
                            static_cast<unsigned long long>(command.sessionId),
                            static_cast<unsigned long long>(command.opId));
                        return;
                    }
                    if (!m_player->SubmitSubtitleCommand(std::move(pc)))
                    {
                        NotifySubtitleError(command.sessionId, command.opId, errorIndex,
                                            "播放线程未受理字幕命令");
                        return;
                    }
                    Log("bridge: 字幕命令 op=%llu 已交播放线程（sid=%llu seq=%llu）",
                        static_cast<unsigned long long>(command.opId),
                        static_cast<unsigned long long>(command.sessionId),
                        static_cast<unsigned long long>(command.seq));
                }
                catch (std::exception const& e)
                {
                    NotifySubtitleError(command.sessionId, command.opId, errorIndex,
                                        std::string("字幕命令抛异常：") + e.what());
                }
                catch (...)
                {
                    NotifySubtitleError(command.sessionId, command.opId, errorIndex,
                                        "字幕命令抛未知异常");
                }
            });
            if (!queued)
                NotifySubtitleError(command.sessionId, command.opId, errorIndex,
                                    "播放桥已停止，字幕命令未受理");
        }

        void UiPlaybackBridge::SetSubtitleStyle(int fontScale, int marginV, int offsetMs)
        {
            // 只记值 + 置 pending：样式随渲染帧下发，且每次重开播放都要重放（见 DoOpen）。
            // fontScale 是百分比（90/100/125/150/200）；marginV 是 1080 画布像素；
            // offsetMs 正 = 字幕延后（Kodi 的 m_iSubtitleDelay 语义，与 Kodi/VLC 的
            // 「字幕延迟 +」一致。官方 IJK 的 setSubtitleTimeOffset 在 native 里，
            // 符号未能在反编译产物中确认，真机比对后再定）。
            if (fontScale <= 0) fontScale = 100;
            if (marginV <= 0) marginV = 30;
            m_subtitleFontScale.store(fontScale);
            m_subtitleMarginV.store(marginV);
            m_subtitleOffsetMs.store(offsetMs);
            m_subtitleStylePending.store(true);
            Log("bridge: 字幕样式 字号=%d%% 位置=%dpx 偏移=%dms 已记录，等可渲染帧应用",
                fontScale, marginV, offsetMs);
        }

        void UiPlaybackBridge::ApplyPendingSubtitleStyle()
        {
            // 只在渲染线程（= UI 主线程）调用，且已持 m_renderMutex（RenderVideo 内）。
            if (!m_subtitleStylePending.exchange(false)) return;
            if (!m_player)
            {
                m_subtitleStylePending.store(true);   // 播放器还没建：留着下一帧再试
                return;
            }

            // 官方 `setMoveMarginV` 的 clamp：下限 mLineMargin = 20dp、上限屏高×0.9。
            int marginV = m_subtitleMarginV.load();
            if (marginV < 20) marginV = 20;
            if (marginV > 972) marginV = 972;

            // 1080 画布像素 → Kodi 的 720 样式刻度（四舍五入，至少 1）。
            int kodiMarginV = (marginV * 2 + 1) / 3;
            if (kodiMarginV < 1) kodiMarginV = 1;

            const int fontScale = m_subtitleFontScale.load();
            const int offsetMs = m_subtitleOffsetMs.load();
            try
            {
                m_player->SetSubtitleStyle(fontScale, kodiMarginV, offsetMs);
                Log("bridge: 字幕样式已下发 字号=%d%% 位置=%dpx（720 刻度 %d）偏移=%dms",
                    fontScale, marginV, kodiMarginV, offsetMs);
            }
            catch (...) { Log("bridge: 应用字幕样式抛异常"); }
        }

        void UiPlaybackBridge::SelectAudio(int index)
        {
            // 与 SelectSubtitle 同模式：投 worker（CVideoPlayer 的流状态不是多线程安全的）。
            // index 是 demux 流的 uniqueId（与服务端 stream/list 的 index 同一编号）。
            // 换轨本身的「关流 → 开流 → trickplay seek 回位」由播放层在播放线程上完成。
            Post([this, index] {
                try
                {
                    if (!m_player) return;
                    if (m_player->SelectAudioStream(index))
                        Log("bridge: SelectAudio(%d) 已受理", index);
                    else
                        Log("bridge: SelectAudio(%d) 找不到该音频流", index);
                }
                catch (...) { Log("bridge: SelectAudio 抛异常"); }
            });
        }

        void UiPlaybackBridge::SetAspectRatio(int officialValue)
        {
            // 只记值 + 置 pending：zoom 取决于片源宽高比，必须在打开后才有意义
            // （官方 `trimPlayerView.O(...)` 也在 `STATE_PREPARED` 才调 `Oh0.W`）。
            if (officialValue != 4 && officialValue != 5 && officialValue != 6)
                officialValue = 0;
            m_aspectRatio.store(officialValue);
            m_aspectPending.store(true);
            Log("bridge: SetAspectRatio(%d) 已记录，等可渲染帧应用", officialValue);
            // 播放中改（用户在设置页点了另一项）：不必等下一次 open，本帧之后就会生效。
            // 这里不能直接调播放器 —— 几何走渲染线程（与 RenderVideo 同一条路径）。
        }

        void UiPlaybackBridge::SetDecodingMode(bool forceSoftware)
        {
            {
                std::lock_guard<std::mutex> lock(m_sessionMutex);
                m_sessionForceSoftware = forceSoftware;
            }
            Log("bridge: SetDecodingMode(%s) 已记录；须重开视频流后生效",
                forceSoftware ? "软解" : "硬解");
        }

        void UiPlaybackBridge::SetAudioChannelMode(int officialValue)
        {
            // 0 = 立体声（强制 2ch）/ 1 = 环绕声（跟随设备）。写进 sink 的进程级偏好，
            // 下一次 Initialize（重开播放）建 voice 时读取。
            const int mode = officialValue == 0 ? 0 : 1;
            CAESinkXAudio::SetPreferredChannels(mode == 0 ? 2 : 0);
            Log("bridge: SetAudioChannelMode(%s) 已记录；须重开视频流后生效",
                mode == 0 ? "立体声(2ch)" : "环绕声(跟随设备)");
        }

        void UiPlaybackBridge::SetAudioPassthroughMode(int officialValue)
        {
            // #142：官方 `PlayerAudioPassSwitchModel` 三档（0 关闭 / 1 自动 / 2 强制开启，缺省关闭）。
            // 写进音频引擎的进程级全局设置（CActiveAE::SetGlobalPassthroughMode），
            // 下次 OpenStream 建码器/引擎时读取。
            const int mode = officialValue == 1 ? 1 : (officialValue == 2 ? 2 : 0);
            CActiveAE::SetGlobalPassthroughMode(mode);
            Log("bridge: SetAudioPassthroughMode(%s) 已记录；须重开视频流后生效",
                mode == 1 ? "自动" : (mode == 2 ? "强制开启" : "关闭"));
        }

        void UiPlaybackBridge::SetVideoDisplayMode(int officialValue)
        {
            // #143：官方 PlayerVideoDisplaySwitchModel 四档（0 自动 / 1 SDR / 2 HDR / 3 杜比视界）；
            // 其它值按 0。写进程级全局设置（WinSystem.cpp），同时联动 CProcessInfo 的 DV RPU
            // 导出开关（SyncDolbyVisionRpuAllowed）；渲染器在下次 Configure 读取（重开播放生效）。
            const int mode = officialValue == 1 ? 1
                             : (officialValue == 2 ? 2 : (officialValue == 3 ? 3 : 0));
            ::SetVideoDisplayMode(mode);
            Log("bridge: SetVideoDisplayMode(%s) 已记录；须重开视频流后生效",
                mode == 1 ? "SDR" : (mode == 2 ? "HDR" : (mode == 3 ? "杜比视界" : "自动")));
        }

        void UiPlaybackBridge::ApplyPendingAspectRatio()
        {
            // 只在渲染线程（= UI 主线程）调用，且已持 m_renderMutex（RenderVideo 内）。
            if (!m_aspectPending.exchange(false)) return;
            if (!m_player) return;
            try
            {
                if (!m_player->IsRenderingVideo())
                {
                    // 还没有可渲染帧：保持 pending，下一帧再试。
                    m_aspectPending.store(true);
                    return;
                }
                const int value = m_aspectRatio.load();
                const float contentAspect = m_player->GetRenderAspectRatio();

                if (value == 0)
                {
                    // 默认 = 等比 fit 屏幕（Kodi ViewModeNormal；官方 setFitParent）。
                    m_player->SetRenderViewMode(ViewModeNormal, 1.0f, 1.0f, 0.0f, false);
                    Log("bridge: aspect 应用 默认（ratio=%.4f）", static_cast<double>(contentAspect));
                    return;
                }

                const float target = value == 4 ? 16.0f / 9.0f
                                     : value == 5 ? 4.0f / 3.0f
                                                  : 21.0f / 9.0f;
                // 官方语义（`MeasureHelper` 的 4/5/6 分支）：视频视图本身被量成目标比例，
                // IJK 把解码帧拉满这个视图 —— 即强制显示宽高比（变形），不是等比 letterbox。
                // Kodi 的等价表达是 pixelRatio：`CalcDestRect` 的 outputFrameRatio =
                // inputFrameRatio × pixelRatio，传 target/content 后内容按目标比例铺满、框外留黑。
                const float pixelRatio = ComputeAspectStretchPixelRatio(contentAspect, target);
                m_player->SetRenderViewMode(ViewModeCustom, 1.0f, pixelRatio, 0.0f, false);
                Log("bridge: aspect 应用 value=%d（ratio=%.4f target=%.4f pixelRatio=%.4f）", value,
                    static_cast<double>(contentAspect), static_cast<double>(target),
                    static_cast<double>(pixelRatio));
            }
            catch (...)
            {
                Log("bridge: aspect 应用抛异常");
            }
        }

        // ==================================================================
        // Info / RenderVideo
        // ==================================================================
        // 快照刷新：只在 worker 与渲染线程调（它们各自与 Open/Close 串行或持同一把锁）。
        void UiPlaybackBridge::RefreshInfoFromPlayer()
        {
            try
            {
                if (!m_player) return;
                PlaybackInfo fresh;
                fresh.caching = m_player->IsCaching();
                fresh.durationMs = m_player->GetTotalTime();
                fresh.positionMs = m_player->GetTime();
                fresh.speed = m_player->GetSpeed();
                fresh.hasVideo = m_player->HasVideo();
                fresh.hasAudio = m_player->HasAudio();
                {
                    std::lock_guard<std::mutex> lock(m_infoMutex);
                    // state 只由 SetState（BridgeCallback / DoOpen / DoClose）维护：
                    // Playing↔Paused 由播放器的 OnPlayBackPaused/Resumed 回调带来，
                    // 这里不拿 IsPlaying() 推断（它只反映线程是否在跑）。
                    fresh.state = m_info.state;
                    m_info = fresh;
                }
            }
            catch (...)
            {
                // 查询失败保持旧快照；Info() 不能因此抛。
            }
        }

        // 【Info() 不在 UI 线程碰 CVideoPlayer】（P0-4）。
        // 之前它直接读 IsPlaying/GetTime/GetSpeed —— 这些成员由 worker 上的 Open/Close/SetSpeed
        // 并发改写，是数据竞争。现在只返回快照：状态由 SetState 维护，位置/时长/缓存态
        // 由 worker（每次任务后）与渲染循环（RenderVideo 内）刷新，频率远超 UI 的每帧读取。
        PlaybackInfo UiPlaybackBridge::Info() const
        {
            std::lock_guard<std::mutex> lock(m_infoMutex);
            return m_info;
        }

        std::string UiPlaybackBridge::DebugInfo() const
        {
            std::lock_guard<std::mutex> lock(m_infoMutex);
            return m_avInfo;
        }

        bool UiPlaybackBridge::MediaInfo(PlaybackMediaInfo& out) const
        {
            // 与 RenderVideo 同一把锁：Open/Close 会跨整个阻塞调用持它（HLS 冷启动可达数十秒），
            // 这里等锁会让 UI 主循环停摆。拿不到就是「此刻没有可用播放层」，返回 false 让屏沿用旧快照。
            std::unique_lock<std::mutex> renderLock(m_renderMutex, std::try_to_lock);
            if (!renderLock.owns_lock()) return false;
            if (!m_player || !m_canRender.load(std::memory_order_acquire)) return false;

            try
            {
                PlaybackMediaInfo info;
                info.cachedSeconds = m_player->GetCacheTime();
                if (!m_player->GetVideoDecodeInfo(info.hwDecode, info.videoDecoder,
                                                 info.pixelFormat, info.width, info.height,
                                                 info.fps))
                {
                    // 解码信息取不到（没有 CProcessInfo）：返回 false 让屏沿用旧快照，
                    // 而不是拿 hw=false、宽高 0 的「像数据」的假值刷掉面板。
                    return false;
                }
                info.bitrateBps = m_player->GetVideoBitrateBps();
                m_player->GetAudioDecodeInfo(info.audioDecoder, info.audioChannels,
                                             info.audioSampleRate);
                // issue #95/#98：STRM 元数据补全（容器格式名 / 视频编码名）。
                info.containerFormat = m_player->GetContainerFormat();
                info.videoCodec = m_player->GetVideoCodecName();
                out = std::move(info);
                return true;
            }
            catch (...)
            {
                // 播放层取数失败不影响面板：沿用上一次快照。
                return false;
            }
        }

        void UiPlaybackBridge::RenderVideo()
        {
            // 只在渲染线程（UI 主线程）调用；Open/Close 期间 no-op。
            if (!m_canRender.load(std::memory_order_acquire)) return;

            // 重复进入保护：RenderVideo 必须单线程调用。真出现重入说明有人从工作线程调了它，
            // 那是用法错误 —— 记一次就够，不要每帧刷屏。
            if (m_inRender.exchange(true, std::memory_order_acquire))
            {
                if (!m_reenterLogged.exchange(true))
                {
                    Log("bridge: ⚠️ RenderVideo 重入（非渲染线程调用？）—— 本帧跳过");
                }
                return;
            }
            struct ReenterGuard
            {
                std::atomic<bool>& flag;
                ~ReenterGuard() { flag.store(false, std::memory_order_release); }
            } guard{ m_inRender };

            // 【try_lock，不用 lock_guard】（P0-3）Open/Close 会跨整个阻塞调用持这把锁
            // （HLS 冷启动可达数十秒）。渲染线程若在这里等锁，主循环停摆、UI 无响应、
            // 看门狗误报「未推进」。拿不到锁说明 Open/Close 正在进行 —— 本帧跳过是正确行为。
            std::unique_lock<std::mutex> lock(m_renderMutex, std::try_to_lock);
            if (!lock.owns_lock()) return;
            if (!m_player || !m_canRender.load(std::memory_order_acquire)) return;

            try
            {
                // 先应用挂起的画面比例：几何要在本帧的 FrameMove/Render 之前落定
                // （ManageRenderArea 每帧按 m_videoSettings 重算 destRect）。
                ApplyPendingAspectRatio();
                ApplyPendingSubtitleStyle();
                // FrameMove 归桥做：App 只调 RenderVideo() → uiHost->Render() → Present()。
                // 顺序与 Kodi 的 CApplication::Render 一致（先推进渲染队列，再 blit）。
                m_player->FrameMove();
                // 两次 Render：Kodi 里 gui=false 画视频、gui=true 画字幕/OSD（后者由
                // CApplication::Render 的 RenderEx → CRenderManager::Render(gui=true) 完成）。
                // 我们没有 GUI 层，必须显式调两次，否则字幕分支永远不执行。
                m_player->Render(false);
                m_player->Render(false, 255, true);

                // 位置回调 4–5 Hz（契约要求）。放在这里而不是单开定时器：
                // 渲染循环本来就在跑，顺带发一次成本可忽略；且渲染线程就是 UI 线程，
                // observer 的「只置标志」约定天然满足。
                const unsigned long long now = NowMs();
                if (now - m_lastPositionMs >= kPositionIntervalMs)
                {
                    m_lastPositionMs = now;
                    const int64_t pos = m_player->GetTime();
                    const int64_t dur = m_player->GetTotalTime();
                    {
                        // 顺带刷新快照（Info() 只读它，见上）。
                        std::lock_guard<std::mutex> lockInfo(m_infoMutex);
                        m_info.positionMs = pos;
                        m_info.durationMs = dur;
                        m_info.caching = m_player->IsCaching();
                        m_info.speed = m_player->GetSpeed();
                        m_info.hasVideo = m_player->HasVideo();
                        m_info.hasAudio = m_player->HasAudio();
                    }
                    CallObserver([pos, dur](IPlaybackObserver& obs) { obs.OnPosition(pos, dur); });

                    // A/V 诊断（心跳的 DebugInfo() 从这里取）。5 s 一次：
                    // GetDebugInfo 要拼多个流线程的统计字符串，不必每帧做。
                    if (now - m_lastAvInfoMs >= kAvInfoIntervalMs)
                    {
                        m_lastAvInfoMs = now;
                        try
                        {
                            std::string audio, video, general;
                            m_player->GetDebugInfo(audio, video, general);
                            std::string line = general;
                            if (!video.empty()) line += (line.empty() ? "" : " | ") + video;
                            if (!audio.empty()) line += (line.empty() ? "" : " | ") + audio;
                            const float ar = m_player->GetRenderAspectRatio();
                            if (ar > 0.0f)
                            {
                                char buf[32];
                                snprintf(buf, sizeof(buf), " | 宽高比:%.4f", static_cast<double>(ar));
                                line += buf;
                            }
                            std::lock_guard<std::mutex> lockAv(m_infoMutex);
                            m_avInfo = std::move(line);
                        }
                        catch (...) { /* 诊断失败不影响渲染 */ }
                    }
                }
            }
            catch (std::exception const& e) { Log("bridge: Render 抛异常：%s", e.what()); }
            catch (...) { Log("bridge: Render 抛未知异常"); }
        }
    }

    std::unique_ptr<ui::IPlaybackBridge> CreatePlaybackBridge()
    {
        return std::unique_ptr<ui::IPlaybackBridge>(new UiPlaybackBridge());
    }
}

// 契约（ui/contracts/IPlaybackBridge.h:123）在 ui 命名空间里声明了 CreatePlaybackBridge()，
// 但实现只能在 kodi 侧（要 include kodi 头）。这里补转发定义，让按契约写的
// ui::CreatePlaybackBridge() 能链上，不必知道 FnTv::KodiBridge 这个内部命名空间。
//
// 为什么放在本文件：它是 kodi 侧的适配层，把 ui 契约与 kodi 实现粘在一起是它唯一的职责。
// 这不会把任何 kodi 类型带进 ui 的公开面 —— 返回值仍是 ui::IPlaybackBridge。
namespace ui
{
    std::unique_ptr<IPlaybackBridge> CreatePlaybackBridge()
    {
        return FnTv::KodiBridge::CreatePlaybackBridge();
    }
}
