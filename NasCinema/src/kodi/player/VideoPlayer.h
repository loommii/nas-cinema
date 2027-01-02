// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/VideoPlayer.h（GPL-2.0-or-later）。
// 22.0 对齐（#138 S5c）：流式状态（SetStateStreaming/EvaluateIsStreaming/IsStreaming/IsLiveStream）、
// StartMsg::timestampPending 的延迟同步（ShouldDeferSync/m_syncStartPtsWait）、GetCaughtUpClock/m_stateClock、
// UpdateHasVideoAudio、PGS 字幕继承视频色彩信息、队列时间窗接入等；EDL 跳过/章节/书签/语言标签选流/
// SeekToNearestTarget 重构/RenderCapture/GUI 通告等依赖未移植功能的部分不引入（见 .cpp 顶部补丁 12）。
#pragma once

// 播放控制。对应 Kodi VideoPlayer.h:35-592、VideoPlayer.cpp:5391 行，归类 b。
//
// 保留：主循环（Prepare→Process，VideoPlayer.cpp:1354-1470）、HandleMessages、
// HandlePlaySpeed、FlushBuffers、起播三态同步状态机（:1993-2116）、seek/暂停/变速/EOF、
// 连续性校正（CheckContinuity）、每帧 FrameMove/Render。
//
// 剪裁（只列大的，逐条见 .cpp 顶部）：
//   EDL/章节/菜单/DVD 导航/Teletext/RDS/ID3/PVR/CC 字幕复用/CDataCacheCore/CJobQueue/
//   CFileItem+CBookmark/GUI 回调。音轨与字幕切换已实现：音轨走 PLAYER_SET_AUDIOSTREAM
//   （`SelectAudioStream`），字幕走 `SelectSubtitleStream`/`SetSubtitleVisible`/`SetSubtitleStyle`。
//
// 与 Kodi 的接口差异（都是为了去掉 GUI 与文件库）：
//   · 不继承 IPlayer：用 OpenFile(url, options) 而不是 OpenFile(CFileItem&)，没有 GetSubtitleCount 之类 GUI 接口；
//   · 回调走 IPlayerCallback（player/IVideoPlayer.h），不带 CFileItem/CBookmark；
//   · 下游四个模块由 PlayerFactories 注入（player/PlayerFactory.h）；
//   · CDVDMsgPlayerSeek::CMode 只有 time/backward/accurate/sync（契约），
//     relative/restore/trickplay 由调用点自己算（见 SeekTimeRelative）。

#include "kodi/clock/DVDClock.h"
#include "kodi/contracts/Clock.h"
#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Demuxer.h"
#include "kodi/contracts/Platform.h"
#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/contracts/VideoRenderer.h"
#include "kodi/platform/DVDMessageQueue.h"
#include "kodi/platform/Thread.h"
#include "kodi/player/overlay/DVDOverlayContainer.h"
#include "kodi/platform/TimeUtils.h"
#include "kodi/player/IVideoPlayer.h"
#include "kodi/player/PlayerFactory.h"
#include "kodi/player/ProcessInfo.h"
#include "kodi/player/SubtitleIntentGate.h"
#include "kodi/player/VideoPlayerVideo.h"

#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <optional>
#include <string>

class CDemuxStream;
class CVideoPlayerSubtitle;
struct PreparedSubtitleFile;

// 对应 Kodi VideoPlayer.h:239-245（#99：输入流缓存状态，GetCachingTimes 用）
struct CacheInfo
{
  double level;  // current cache level
  double offset; // percentage of file ahead of current position
  double time;   // estimated playback time of current cached bytes
  bool valid;
};

// 播放线程字幕命令。外挂解析器已在桥 worker 上准备好，播放线程只做提交。
enum class PlayerSubtitleCommandKind
{
  Close = 0,
  Embedded,
  External,
  Auto,
};

struct PlayerSubtitleCommand
{
  uint64_t sessionId = 0;
  uint64_t opId = 0;
  PlayerSubtitleCommandKind kind = PlayerSubtitleCommandKind::Close;
  int streamId = -1;
  std::shared_ptr<PreparedSubtitleFile> prepared;
  std::string path;
};

// 对应 Kodi VideoPlayer.h:35-72（只留播放逻辑真正读的字段）
struct SPlayerState
{
  SPlayerState() { Clear(); }
  void Clear()
  {
    timestamp = 0;
    time = 0;
    timeMin = 0;
    timeMax = 0;
    time_offset = 0;
    dts = DVD_NOPTS_VALUE;
    chapter = 0;
    canpause = false;
    canseek = false;
    cantempo = false;
    caching = false;
    cache_level = 0.0;
    cache_offset = 0.0;
    cache_time = 0.0;
    cache_bytes = 0;
    lastSeek = 0;
    streamsReady = false;
  }

  double timestamp;    // 上次更新的时间
  double lastSeek;     // 上次 seek 的时间
  double time_offset;  // time 与 pts 的差

  double time;         // 当前播放时间（ms）
  double timeMax;
  double timeMin;
  double dts;          // 最后一个已知 dts
  bool streamsReady;

  int chapter;

  bool canpause;
  bool canseek;
  bool cantempo;
  bool caching;

  double cache_level;
  double cache_offset;
  double cache_time;
  int64_t cache_bytes; // number of bytes current's cached
};

// 对应 Kodi VideoPlayer.h:106-172
class CCurrentStream
{
public:
  CCurrentStream(StreamType t, int i) : type(t), player(i) { Clear(); }

  void Clear()
  {
    id = -1;
    demuxerId = -1;
    source = STREAM_SOURCE_NONE;
    dts = DVD_NOPTS_VALUE;
    dur = DVD_NOPTS_VALUE;
    hint.Clear();
    stream = nullptr;
    changes = 0;
    inited = false;
    packets = 0;
    syncState = IDVDStreamPlayer::SYNC_STARTING;
    starttime = DVD_NOPTS_VALUE;
    starttimePending = false;
    startpts = DVD_NOPTS_VALUE;
    lastdts = DVD_NOPTS_VALUE;
    avsync = AV_SYNC_FORCE;
  }

  double dts_end()
  {
    if (dts == DVD_NOPTS_VALUE)
      return DVD_NOPTS_VALUE;
    if (dur == DVD_NOPTS_VALUE)
      return dts;
    return dts + dur;
  }

  int64_t demuxerId{-1}; // demuxer 给当前流的 id
  int id{-1};            // 当前流的 id
  int source{STREAM_SOURCE_NONE};
  double dts{DVD_NOPTS_VALUE};  // 来自 demux 的最后一个 dts，用来找不连续
  double dur{DVD_NOPTS_VALUE};  // 上一帧的预期时长
  int dispTime{0};
  CDVDStreamInfo hint; // 流提示，用来发现流变化
  void* stream{nullptr}; // 标识流身份，变了就是流变了
  int changes{0};
  bool inited{false};
  unsigned int packets{0};
  IDVDStreamPlayer::ESyncState syncState{IDVDStreamPlayer::SYNC_STARTING};
  double starttime{DVD_NOPTS_VALUE};
  // 22.0：视频 worker 仍在起步、稍后会再报一次正确时间戳（SStartMsg::timestampPending）
  bool starttimePending{false};
  double cachetime{DVD_NOPTS_VALUE};
  double cachetotal{DVD_NOPTS_VALUE};
  const StreamType type;
  const int player;
  double startpts{DVD_NOPTS_VALUE}; // seek 之后要跳过的起点
  double lastdts{DVD_NOPTS_VALUE};

  enum
  {
    AV_SYNC_NONE,
    AV_SYNC_CHECK,
    AV_SYNC_CONT,
    AV_SYNC_FORCE
  } avsync{AV_SYNC_FORCE};
};

class CVideoPlayer : public CThread, public IRenderMsg
{
public:
  CVideoPlayer(IPlayerCallback& callback, PlayerFactories factories);
  ~CVideoPlayer() override;

  // --- 打开/关闭
  bool OpenFile(const std::string& url, const CPlayerOptions& options = CPlayerOptions());
  bool CloseFile(bool reopen = false);
  bool IsPlaying() const;
  // 22.0（VideoPlayer.h:392-394）：直播/实时流与流式源状态（状态视图/后续 UI 用）
  bool IsLiveStream() const;
  bool IsStreaming() const;

  // --- 播放控制
  void Pause();
  bool IsPaused() const;
  // 当前播放倍率（1.0 = 原速）。对应 Kodi `IPlayer::GetSpeed()`（移植时漏了这个查询），
  // 是 UI 判断「实际速度」的唯一真相来源：seek/flush 后播放层可能自行改速度，
  // 桥不能再拿「上次 SetSpeed 的值」当现状。
  float GetSpeed() const;
  void SetSpeed(float speed);
  void SetTempo(float tempo);
  bool SupportsTempo() const;
  void SeekTime(int64_t iTime);         // ms
  bool SeekTimeRelative(int64_t iTime); // ms
  // 两个字幕 seek 入口的公共实现（Kodi VideoPlayer.cpp:3413-3458 的差异只有三处）：
  // accurate（是否精确）、backward（往哪个方向找关键帧）、syncDemuxer（是否等 demuxer 走到位）。
  // 绝对 seek 三者全开；相对 seek（连按快进/快退）不精确、按方向、且不同步 demuxer。
  bool SeekTimeEx(int64_t iTime, bool accurate, bool backward, bool syncDemuxer);
  void SeekPercentage(float percent);
  bool CanSeek() const;
  bool CanPause() const;
  bool HasVideo() const;
  bool HasAudio() const;
  // 22.0 VideoPlayer.cpp:3783-3786：当前音频解码是否处于直通
  bool IsPassthrough() const;
  int64_t GetTime();        // ms
  int64_t GetTotalTime();   // ms
  float GetPercentage();
  bool IsCaching() const;
  int GetCacheLevel() const;

  // --- 每帧（App 的渲染循环调）
  void FrameMove();
  void Render(bool clear, uint32_t alpha = 255, bool gui = false);
  void FlushRenderer();

  // --- 视频设置与几何
  CVideoSettings GetVideoSettings() const override; // IRenderMsg
  void SetVideoSettings(CVideoSettings& settings);

  // --- 字幕
  // 字幕显隐（Kodi 的 PLAYER_SET_SUBTITLESTREAM_VISIBLE）。等价于改 CVideoSettings.m_SubtitleOn。
  void SetSubtitleVisible(bool visible);
  bool IsSubtitleVisible() const;
  // 切内嵌字幕轨（index = demux 流的 uniqueId；-1 = 关）。
  // 返回 false = 没有这条流（调用方应保持原状态）。
  bool SelectSubtitleStream(int index, int token = 0);
  // 当前选中的内嵌字幕轨 uniqueId（-1 = 无）。
  int GetSubtitleStream() const;
  // 字幕样式：字号百分比（90/100/125/150/200）、距底刻度（Kodi 720 样式刻度，
  // 调用方负责从 1080 画布像素换算）、时间偏移毫秒。
  // 落到 m_renderManager 的 overlay 渲染器（字体缩放/垂直位置）和播放层的字幕延迟。
  void SetSubtitleStyle(int fontScale, int marginV, int offsetMs);
  // 字幕时间偏移（秒，正 = 字幕延后）。Kodi 的 m_iSubtitleDelay。
  void SetSubtitleDelay(double delaySeconds);
  // 加载外挂字幕文件（绝对路径）。返回 true = 已受理并解析完。
  // 必须在播放线程执行（桥投 worker）：CVideoPlayer 的流状态不是多线程安全的。
  bool LoadSubtitleFile(const std::string& path);
  // 统一字幕命令入口：只把请求投到播放线程消息队列，不在调用线程改流状态。
  // 成功受理返回 true；真正生效/失败由回调回报（会话号与意图号原样带回）。
  bool SubmitSubtitleCommand(PlayerSubtitleCommand command);
  // 播放会话归属与意图栅栏。桥在 UI 线程分配会话、在每次用户意图变化时立刻推进
  // opId；旧会话/旧于栅栏的命令即使还在队列或异步准备中，也不得再修改播放层。
  void BeginSubtitleSession(uint64_t sessionId);
  void EndSubtitleSession(uint64_t sessionId);
  void SupersedeSubtitleIntent(uint64_t sessionId, uint64_t opId);
  bool IsSubtitleIntentCurrent(uint64_t sessionId, uint64_t opId) const;

  // --- 音轨切换（Kodi 的 SetAudioStream，VideoPlayer.cpp:5320-5325）
  // 切内嵌音轨（index = demux 流的 uniqueId）。返回 false = 没有这条流（调用方保持原状态）。
  // 真正的切换投给播放线程的消息队列（HandleMessages 的 PLAYER_SET_AUDIOSTREAM 分支：
  // 关流 → 开流 → trickplay seek 回当前位置），与 Kodi 的语义一致。
  bool SelectAudioStream(int index);
  // 当前选中的内嵌音轨 uniqueId（-1 = 无）。
  int GetAudioStream() const;
  void SetRenderViewMode(int mode, float zoom, float par, float shift, bool stretch);
  float GetRenderAspectRatio() const;
  bool IsRenderingVideo() const;
  bool Supports(EINTERLACEMETHOD method) const;
  EINTERLACEMETHOD GetDeinterlacingMethodDefault() const;
  bool Supports(ESCALINGMETHOD method) const;
  bool Supports(ERENDERFEATURE feature) const;
  void TriggerUpdateResolution();
  void GetDebugInfo(std::string& audio, std::string& video, std::string& general);

  // --- 播放信息面板的只读快照（UI 侧 IPlaybackBridge::MediaInfo 的唯一来源）
  // 全部 const、可在 UI 线程调：底层 CProcessInfo 自带锁，m_State 由 m_StateSection 保护。
  // 只读，不改变任何播放行为。
  // 限制：调用方必须与 OpenFile/CloseFile 互斥（桥用 m_renderMutex 保证），
  // 因为 m_VideoPlayerVideo 在关流时会被销毁。
  double GetCacheTime() const;
  CacheInfo GetCachingTimes(); // #99：对应 Kodi VideoPlayer.cpp:1802-1854
  bool GetVideoDecodeInfo(bool& hw, std::string& decoder, std::string& pixelFormat, int& width,
                          int& height, float& fps) const;
  int GetVideoBitrateBps() const;
  void GetAudioDecodeInfo(std::string& decoder, std::string& channels, int& sampleRate) const;
  // issue #95/#98（additive）：播放信息面板的 STRM 元数据补全（官方 ijk `format` / 视频流 `codec_name`）。
  // 容器名取 demuxer 的 `iformat->name`（可能逗号分隔）；视频编码名取 avcodec 名（如 hevc）。
  std::string GetContainerFormat() const;
  std::string GetVideoCodecName() const;

  // --- 时钟/显示
  IClock& GetClock() { return m_clock; }
  // 显示模式变化后由 App 调用：注入刷新率与「用显示时钟」开关（原因见 clock/VideoReferenceClock.h）
  void SetRefreshRate(double refreshRate, bool useDisplayAsClock);

  // --- IRenderMsg
  void VideoParamsChange() override;
  void UpdateClockSync(bool enabled) override;
  void UpdateRenderInfo(CRenderInfo& info) override;
  void UpdateRenderBuffers(int queued, int discard, int free) override;
  void UpdateGuiRender(bool gui) override;
  void UpdateVideoRender(bool video) override;

protected:
  enum ECacheState
  {
    CACHESTATE_DONE = 0,
    CACHESTATE_FULL, // 正在填满 demux 队列
    CACHESTATE_INIT, // 等各流出第一个包
    CACHESTATE_PLAY, // 等各流不再 stalled
    CACHESTATE_FLUSH, // 临时态：由 FlushBuffers 决定进 INIT 还是 FULL
  };

  void OnStartup() override;
  void OnExit() override;
  void Process() override;

  void CreatePlayers();
  void DestroyPlayers();

  void Prepare();
  bool ShouldDeferSync(bool ready, std::chrono::steady_clock::time_point now);
  bool OpenInputStream();
  bool OpenDemuxStream();
  void CloseDemuxer();
  void OpenDefaultStreams(bool reset = true);
  void UpdateHasVideoAudio();

  bool ReadPacket(DemuxPacket*& packet, CDemuxStream*& stream);
  bool IsValidStream(const CCurrentStream& stream);
  bool IsBetterStream(const CCurrentStream& current, CDemuxStream* stream);
  void CheckBetterStream(CCurrentStream& current, CDemuxStream* stream);
  void CheckStreamChanges(CCurrentStream& current, CDemuxStream* stream);

  bool CheckIsCurrent(const CCurrentStream& current, CDemuxStream* stream, DemuxPacket* pkg);
  void ProcessPacket(CDemuxStream* pStream, DemuxPacket* pPacket);
  void ProcessAudioData(CDemuxStream* pStream, DemuxPacket* pPacket);
  void ProcessVideoData(CDemuxStream* pStream, DemuxPacket* pPacket);
  void ProcessSubData(CDemuxStream* pStream, DemuxPacket* pPacket);

  bool CheckPlayerInit(CCurrentStream& current);
  void UpdateCorrection(DemuxPacket* pkt, double correction);
  void UpdateTimestamps(CCurrentStream& current, DemuxPacket* pPacket);
  bool CheckContinuity(CCurrentStream& current, DemuxPacket* pPacket);

  void HandlePlaySpeed();
  void HandleMessages();
  void ProcessPendingSubtitleCommands();
  void ExecuteSubtitleCommand(PlayerSubtitleCommand const& command);
  void PollPendingHlsSubtitle();
  void SetEffectiveSubtitleIndex(uint64_t sessionId, int index, bool notify);
  uint64_t CurrentSubtitleSession() const;
  void SynchronizeDemuxer();
  IDVDStreamPlayer* GetStreamPlayer(unsigned int player);
  void SendPlayerMessage(std::shared_ptr<CDVDMsg> pMsg, unsigned int target);

  void SetCaching(ECacheState state);
  void SetPlaySpeed(int iSpeed);


  void FlushBuffers(double pts, bool accurate, bool sync);

  bool OpenStream(CCurrentStream& current, int64_t demuxerId, int iStream, int source, bool reset = true);
  bool OpenAudioStream(CDVDStreamInfo& hint, bool reset = true);
  bool OpenVideoStream(CDVDStreamInfo& hint, bool reset = true);
  bool OpenSubtitleStream(CDVDStreamInfo& hint, bool reset = true);
  // HLS 字幕旁路：合成字幕流（uniqueId >= 9000）对应的 subtitle.m3u8 绝对地址；
  // 不是合成流 / demuxer 不是 CDVDDemuxFFmpeg 返回空。
  std::string HlsSubtitlePlaylistForStream(int uniqueId) const;
  bool CloseStream(CCurrentStream& current, bool bWaitForBuffers);

  void UpdatePlayState(double timeout);
  double GetCaughtUpClock();
  void GetGeneralInfo(std::string& strVideoInfo);
  int64_t GetUpdatedTime();
  double GetQueueTime();
  bool EvaluateIsStreaming() const;

  bool m_players_created{false};

  std::string m_item; // 当前 URL
  CPlayerOptions m_playerOptions;
  // 本次播放的字幕来源策略。OpenDefaultStreams 在解码器重开等内部路径也会再次执行，
  // 所以它不能只是一次性的起播参数；运行中明确关闭/选轨会更新这里。
  std::atomic<PlayerSubtitleStart> m_subtitleStart{PlayerSubtitleStart::Default};
  // 切字幕请求可能早于 demuxer 就绪；等 OpenDefaultStreams 真正打开目标流后把 token 回执出去。
  std::atomic<int> m_pendingSubtitleToken{0};
  // 字幕控制面的归属：只允许当前播放会话、且 opId 等于最新栅栏的命令落地。
  CSubtitleIntentGate m_subtitleIntent;
  // 播放层实际生效的字幕：-1 无 / -2 外挂 / >=0 内嵌（HLS 存服务端请求号）。
  std::atomic<int> m_effectiveSubtitleIndex{-1};
  // HLS 源要等后台清单解析成功才能回执；只允许播放线程读写这些字段。
  bool m_hasPendingHlsSubtitle{false};
  uint64_t m_hlsSubtitleSession{0};
  uint64_t m_hlsSubtitleOp{0};
  int m_hlsSubtitleIndex{-1};
  // 诊断：每次命令成功后只记一次「首个字幕包进入播放线程」。
  bool m_subtitlePacketLogged{false};
  // 最新意图最多保留一条：后到的当前意图直接替换旧 pending；不能再让旧外挂绕过新关闭。
  std::deque<PlayerSubtitleCommand> m_pendingSubtitleCommands;
  // 主线程（CloseFile）写、播放线程（Process）读：必须是原子量，否则播放线程可能一直看不到
  // abort 标志（t30 的死锁里这条只是嫌疑之一，但没理由留一个数据竞争）。
  std::atomic<bool> m_bAbortRequest{false};
  bool m_error{false};
  // issue #111：渲染器等子线程上报的扩展错误码（如 kPlaybackErrorRendererUnavailable）。
  int m_playbackErrorCode{0};
  bool m_bCloseRequest{false};

  ECacheState m_caching{CACHESTATE_DONE};
  XbmcThreads::EndTime<> m_cachingTimer;

  // GetVideoSettings() 是 IRenderMsg 的 const 成员，而要读非 const 的 m_processInfo
  mutable std::unique_ptr<CProcessInfo> m_processInfo;

  CCurrentStream m_CurrentAudio;
  CCurrentStream m_CurrentVideo;
  CCurrentStream m_CurrentSubtitle;

  // atomic：SetSpeed/GetSpeed/IsPaused 由桥在 worker 线程调，GetSpeed 还会被 Info() 从 UI 线程读。
  // 之前它是普通 int，UI 读 + worker 写是未定义行为（代码评审 P0-4）。
  std::atomic<int> m_playSpeed{DVD_PLAYSPEED_NORMAL};
  int m_streamPlayerSpeed{DVD_PLAYSPEED_NORMAL};
  // SetSpeed 在流就绪（CanSeek）之前收到的倍率请求：不丢弃，UpdatePlayState 打开 canseek 后补发。
  // UI 只在重开/起播时发一次倍速（PlayerScreen 的 m_speedPending），丢掉就再没人补。
  // atomic：SetSpeed 在 UI/控制线程调，UpdatePlayState 在播放线程读。
  std::atomic<float> m_pendingSpeed{0.0f};
  int m_demuxerSpeed{DVD_PLAYSPEED_NORMAL};
  struct SSpeedState
  {
    double lastpts{0.0};
    int64_t lasttime{0};
    double lastseekpts{0.0};
    double lastabstime{0.0};

    void Reset(double pts)
    {
      *this = {};
      if (pts != DVD_NOPTS_VALUE)
        lastseekpts = pts;
    }
  } m_SpeedState;

  double m_offset_pts{0.0};

  CDVDMessageQueue m_messenger;

  // 22.0：队列时间窗（设置项 videoplayer.queuetimesize，单位 1/10 秒；默认 80 → 8.0 s）。
  // 传给 CVideoPlayerVideo/CVideoPlayerAudio 定队列数据上限与时间窗，并用于缓存水位/同步等待。
  // 本工程没有设置服务（SettingsComponent 在播放路径被裁掉），固定取默认值 8.0 s。
  double m_messageQueueTimeSize{8.0};

  std::unique_ptr<CVideoPlayerVideo> m_VideoPlayerVideo;
  std::unique_ptr<IDVDStreamPlayerAudio> m_VideoPlayerAudio;
  std::unique_ptr<CVideoPlayerSubtitle> m_VideoPlayerSubtitle;

  // 字幕 overlay 容器：由 video 与字幕线程共用（Kodi 的 VideoPlayer.h:545 是成员）。
  // 放在这里而不是 VideoPlayerVideo 里，因为字幕线程（CVideoPlayerSubtitle）也要往里写。
  CDVDOverlayContainer m_overlayContainer;

  CDVDClock m_clock;

  std::shared_ptr<IInputStream> m_pInputStream;
  std::shared_ptr<IDemuxer> m_pDemuxer;
  // 正在工厂里 Open、还没挂到 m_pDemuxer 的解封装器。
  // HLS 的 Open() 会同步去拉子播放列表（NestedIoOpen → HTTP），可能卡几十秒；
  // 这期间 CloseFile 只看 m_pDemuxer 会拿到空指针，abort 传不到这条正在打开的 demuxer，
  // 它的嵌套子流就没人打断 —— 播放线程卡在 Open 里永远收不到下一次 Open（t109 实机复现）。
  // 由工厂在 Open 之前回调登记（见 createDemuxer 的第二参数），Open 返回后立即清空。
  std::atomic<IDemuxer*> m_openingDemuxer{nullptr};
  // 输入流/解封装工厂失败时带出的致命 HTTP 状态码（首请求即 410 / 首片 HLS 410 在工厂
  // Open 里失败、对象随即析构）。仅播放线程读写：OpenInputStream/OpenDemuxStream 之前清零，
  // 成功后清掉；OnExit 在工厂失败的路径上（没有 demuxer / 输入流已析构）从这里补取。
  int m_openFatalHttpStatus{0};

  std::unique_ptr<IRenderManager> m_renderManager;

  SPlayerState m_State;
  double m_stateClock{0.0}; // 22.0：写 m_State.time 时的 GetCaughtUpClock() 值
  mutable CCriticalSection m_StateSection;
  XbmcThreads::EndTime<> m_syncTimer;
  // 22.0：视频起播时间戳待定（SStartMsg::timestampPending）时的等待起点（ShouldDeferSync）
  std::optional<std::chrono::steady_clock::time_point> m_syncStartPtsWait;

  bool m_HasVideo{false};
  bool m_HasAudio{false};

  std::atomic<bool> m_displayLost{false};

  IPlayerCallback& m_callback;
  PlayerFactories m_factories;
};
