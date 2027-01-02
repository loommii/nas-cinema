// SPDX-License-Identifier: AGPL-3.0-or-later
// 播放桥契约：ui/ 与 kodi/ 之间唯一的缝。
//
// UI 可以调 CVideoPlayer 的公开方法，但那意味着屏要 include `kodi/player/VideoPlayer.h`，
// ui/ 立刻依赖 kodi/ 的内部头。本接口把用到的能力包一层：
//   · kodi 的类型不出现在 ui/ 的公开面上（只有本文件的枚举/结构体）；
//   · 阻塞语义在桥内处理（OpenFile/Seek 走工作线程，回调投回 UI 线程）；
//   · 播放状态经 IPlaybackObserver 回调（回调在工作线程，屏只置标志）。
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ui
{

enum class PlaybackState
{
  Idle = 0,
  Opening,
  Playing,
  Paused,
  Stopped,
  Error,
};

// OnError(code) 的扩展错误码（issue #111）：播放层渲染器无法选择/配置持续失败。
// 与 kodi/player/IVideoPlayer.h 的 kPlaybackErrorRendererUnavailable 保持一致。
inline constexpr int kPlaybackErrorRendererUnavailable = -2;

// 起播字幕的三种合法状态。不要把“显示与否”和“是否允许内置字幕”压成一个 bool：
// 外挂和关闭都要求内置字幕完全不参与本次起播，连强制轨也不能因可见标志而漏出。
enum class SubtitleStartMode
{
  Default = 0, // 没有明确选择，采用播放器默认规则
  Disabled,    // 不启用任何内置字幕（关闭，或选中的是外挂）
  Embedded,    // 只打开 subtitleStream 指定的那一条，找不到也不退回默认
};

// 字幕控制面交给播放层的一次完整意图。播放层只在播放线程执行并回报，
// 不再由 UI 分拆「先 SelectSubtitle(-1) 再 LoadSubtitleFile」这类可被重排的动作。
enum class SubtitleCommandKind
{
  Close = 0,
  Embedded,
  External,
  Auto,
};

struct SubtitleCommand
{
  uint64_t sessionId = 0;
  uint64_t seq = 0;
  // 本次播放会话内的单调意图号。新意图会立刻让旧于它的命令失去修改播放层的资格；
  // 回执带回会话号与意图号，旧屏幕/旧会话的结果不能提交到新会话。
  uint64_t opId = 0;
  SubtitleCommandKind kind = SubtitleCommandKind::Close;
  int streamId = -1;     // Embedded：服务端内嵌轨号
  std::string path;      // External：已落盘的绝对路径
};

struct PlaybackInfo
{
  PlaybackState state = PlaybackState::Idle;
  int64_t positionMs = 0;
  int64_t durationMs = 0;
  float speed = 1.0f;          // 倍率（1.0 = 正常），不是 DVD_PLAYSPEED_* 常量
  bool hasVideo = false;
  bool hasAudio = false;
  bool caching = false;
};

// 播放层实际解码参数的只读快照（播放信息面板的本地部分）。
// 与 PlaybackInfo 分开：面板只在可见时按 1 Hz 取，且要拷字符串，不该进每帧热路径。
//
// `cachedSeconds`：#99 起非 HLS 的 HTTP 输入套了 `CCachedInputStream`（CFileCache），
// 值是 `GetCachingTimes().time`（已缓存字节 / 实测速率 + 队列时长，可到几十秒 = 预读窗口）；
// 无缓存状态的输入（本地文件 / HLS / 未接缓存）仍回落「播放器队列里排队的播放时长」
// （上限约 8 秒）。与官方 `getFormattedDisplayCachedDuration()` 同义。
struct PlaybackMediaInfo
{
  double cachedSeconds = 0.0;
  bool hwDecode = false;      // 客户端硬解 / 软解（官方 isVideoDecoder 的对应物）
  std::string videoDecoder;   // 解码器名（如 ff-hevc / d3d11va）
  std::string pixelFormat;    // 解码输出像素格式（如 yuv420p10le）
  int width = 0;
  int height = 0;
  float fps = 0.0f;
  int bitrateBps = 0;
  std::string audioDecoder;
  std::string audioChannels;  // 声道布局串（stereo / 5.1(side)…）
  int audioSampleRate = 0;
  // issue #95/#98：播放层实际解封装/解码到的容器与视频编码（官方 ijk 的 `format` / `codec_name`）。
  // STRM 直连时 `stream/list` 没有媒体信息（宽高/编码全是 0），面板改用这里的实测值补全；
  // 容器名是 ffmpeg `iformat->name`（如 "hls,applehttp" / "matroska,webm"），可能带逗号别名。
  std::string containerFormat;
  std::string videoCodec;
};

// 播放事件（工作线程回调；屏只置标志）
class IPlaybackObserver
{
public:
  virtual ~IPlaybackObserver() = default;

  virtual void OnStateChanged(PlaybackState state) = 0;
  // 播放线程已解封装/打开首组流并完成起播同步。第一次 Playing 早于这个时点，
  // 此时往字幕线程加载外挂文件会被随后的 OpenDefaultStreams 复位清掉。
  virtual void OnAVStarted() {}
  // 带播放会话代号的就绪事件。真实桥实现此回调；兼容实现默认转发旧回调。
  virtual void OnPlaybackReady(uint64_t sessionId)
  {
    (void)sessionId;
    OnAVStarted();
  }
  // 位置回调：4–5 Hz（不是 1 Hz —— HUD 进度条要平滑）。UI 仍须按本地时钟插值
  // （每次回调只做校准，dtSeconds 推进显示值），否则进度条会一格一格跳。
  virtual void OnPosition(int64_t positionMs, int64_t durationMs) = 0;
  // 播放错误。code 约定（additive）：>0 = 播放层收到的 HTTP 致命状态码（410 = 链接失效、
  // 其它 4xx 归 404，见 kodi/contracts/Demuxer.h）；-2 = 渲染器无法配置（引导切转码档）；
  // -1 = 其它错误。屏据 code 给错误页文案（官方 `VideoErrorType`：410 →「链接失效」）。
  virtual void OnError(int code, std::string const& message) = 0;
  virtual void OnEnded() = 0;
  // 旧版无会话号的字幕失败回执，默认实现保留给只关心旧接口的桩。
  virtual void OnSubtitleError(int index, std::string const& message) { (void)index; (void)message; }
  // 字幕失败回执。sessionId/opId 标明归属；index 是底层轨道号（内嵌轨为 demux uniqueId、
  // 外挂轨固定 -2）。同一会话里已过期的失败不改变实际来源，由调用方决定是否忽略。
  virtual void OnSubtitleErrorWithToken(uint64_t sessionId, uint64_t opId, int index,
                                        std::string const& message)
  {
    (void)sessionId;
    (void)opId;
    OnSubtitleError(index, message);
  }
  // 字幕真正生效的回执。与 Error 不同，这只在播放层已经打开内嵌流、或已成功解析并
  // 切换外挂文件之后发出；仅“命令已入队”不算。调用方收到它才提交 applied 与播放记录；
  // 界面勾选/显隐可按 pending 意图先行显示，失败再回滚到 applied。
  virtual void OnSubtitleApplied(uint64_t sessionId, uint64_t opId, int index)
  {
    (void)sessionId;
    (void)opId;
    (void)index;
  }
  // 播放层实际来源发生改变、但这次改变还不是某条意图的最终成功（例如重建 HLS 字幕源时
  // 先撤下旧源）。index 约定同 OnSubtitleApplied：-1 = 无字幕，-2 = 外挂。
  virtual void OnSubtitleEffectiveChanged(uint64_t sessionId, int index)
  {
    (void)sessionId;
    (void)index;
  }
};

// 显示模式与能力（对齐 C# 版 DisplayModeService / PlaybackCapability 的职责）
struct DisplayModeRequest
{
  int width = 0;          // 0 = 保持当前
  int height = 0;
  double refreshHz = 0;   // 0 = 保持当前
  bool hdr = false;       // 请求 HDR10（EOTF2084）输出
};

class IPlaybackCapability
{
public:
  virtual ~IPlaybackCapability() = default;
  // 对齐 C# 版：只看解码器不够，还要看内存配额（`.claude/rules/architecture.md`「4K 播放闸门」）。
  // 线程安全：可在任意线程调用（内部只读快照）。
  virtual bool CanPlayUhdNow() const = 0;
  virtual bool CanPlayHdrNow() const = 0;
  virtual uint64_t MemoryLimitMB() const = 0;
};

class IDisplayMode
{
public:
  virtual ~IDisplayMode() = default;
  using ResultCallback = std::function<void(bool ok)>;
  virtual void RequestAsync(DisplayModeRequest const& req, ResultCallback cb) = 0;
  virtual void ResetAsync(ResultCallback cb) = 0;
  // 线程安全：返回快照（值语义），可在 UI 线程任意调用
  virtual DisplayModeRequest Current() const = 0;
};

// 播放桥本体
class IPlaybackBridge
{
public:
  virtual ~IPlaybackBridge() = default;

  virtual void SetObserver(IPlaybackObserver* observer) = 0;

  // 分配并激活一个新的播放会话号（非 0，全进程只增）。一旦返回，旧会话的字幕命令与
  // 回执立即失效；屏幕必须在 OpenAsync 前调用它并告知自己的 Coordinator。
  virtual uint64_t BeginPlaybackSession() = 0;
  // 打开播放（异步；内部在工作线程调 CVideoPlayer::OpenFile，结果经 OnStateChanged 回投）
  // subtitleMode 决定是否允许内置字幕参与起播；Embedded 时 subtitleStream 是唯一目标。
  // 旧接口用轨号加 subtitleVisible 无法表达外挂必须禁用内置流（强制轨还会绕过显隐），
  // 所以不再保留那条无类型入口。
  // directLink（issue #95/#97）：URL 是云盘直连外链，输入层只发 headers 里的头，
  // 不发本服务端的 Cookie / Authx / Authorization（凭据不能泄给外链域名）。
  virtual bool OpenAsync(std::string const& url,
                         std::vector<std::pair<std::string, std::string>> const& headers,
                         int64_t startMs,
                         uint64_t playbackSession,
                         SubtitleStartMode subtitleMode = SubtitleStartMode::Default,
                         int subtitleStream = -1,
                         int audioStream = -1,
                         bool directLink = false) = 0;
  // 关闭（异步；正常 < 100 ms，UI 不得同步等待）
  virtual void CloseAsync() = 0;

  // 暂停（幂等：已在暂停则 no-op；恢复走 Resume()）。不是「暂停/继续切换」——
  // 桥实现必须避开 CVideoPlayer::Pause() 的对切语义。
  virtual void Pause() = 0;
  virtual void Resume() = 0;
  // 窗口失活/激活带来的系统暂停。true 只在「此刻确实在播」时记一笔并暂停；
  // false **只清记账、不恢复播放** —— 回前台后由用户按 A（Resume）继续，
  // 切走再回来画面不该自己跑起来。判断在播放桥的工作线程上做，与 UI 的 Pause() 串行。
  // 默认空实现：不关心窗口状态的实现（自测桩）不用改。
  virtual void SetBackgroundPaused(bool paused) { (void)paused; }
  // speed = 倍率（1.0 / 2.0 / 0.5），不要传 DVD_PLAYSPEED_* 常量（单位是千分之一）
  virtual void SetSpeed(float speed) = 0;
  // 精确 seek：立即返回（桥内部投到播放线程执行 `SeekTimeEx(syncDemuxer=true)`，UI 永不阻塞）。
  // UI 只负责节流（连按 seek 时合并/丢弃，建议 ≥300 ms 一次），不得在这里等待结果。
  virtual void SeekTo(int64_t positionMs) = 0;

  // 线程安全：返回快照（值语义）。工作线程写、UI 线程每帧读，实现必须无数据竞争。
  virtual PlaybackInfo Info() const = 0;

  // 诊断行（音画偏差、队列、丢帧；对应 Kodi `GetDebugInfo` 的 audio/video/general 拼接）。
  // 线程安全、可在 UI 线程调；未播放/无数据时返回空串。
  // 心跳日志必须从生产桥取这一行：App 的 DEVHOOKS 播放器是另一台实例，正式播放时它永远
  // 不播放，从它取会让心跳缺 A/V 字段（代码评审 P1-4）。
  // 默认实现返回空串：现有实现者（含自测桩）不改也能编译。
  virtual std::string DebugInfo() const { return std::string(); }

  // 解码参数快照（播放信息面板用）。返回 false = 当前没有可用的播放层（未起播 /
  // Open/Close 正在进行 / 实现者不支持），调用方应沿用上一次快照。
  // 线程安全：可在 UI 线程调；实现内部 try_lock，与 Open/Close 并发时直接返回 false，
  // 不得阻塞渲染线程。
  // 默认实现返回 false：现有实现者（含各处自测桩）不改也能编译。
  virtual bool MediaInfo(PlaybackMediaInfo& out) const
  {
    (void)out;
    return false;
  }

  // 把播放层画面画到当前后缓冲（内部调 CRenderManager，不 Present）。
  // 并发规则：只在渲染线程（= UI 主线程）调用；不得与 OpenAsync/CloseAsync 并发
  // （实现内部用自己的锁保证这一点）；未开始播放/已关闭时应为 no-op。
  virtual void RenderVideo() = 0;

  // ---- 字幕样式 ----
  // 立即返回；只记值缓存，起播后随渲染帧生效（先设样式、后起播也能生效）。

  // 字幕样式（UI 只管取值与展示，不关心播放层怎么落地）：
  //   fontScale —— 字号百分比（90/100/125/150/200，官方 FontScale 枚举）；
  //   marginV   —— 距底距离，单位是 **1080 画布像素**（官方 dp 直接抄，1dp = 1px）；
  //   offsetMs  —— 时间偏移毫秒，正 = 字幕延后（Kodi 的 m_iSubtitleDelay 语义）。
  // 实现约定：播放层的样式刻度是 720（libass 侧 `MarginV = margin * PlayResY/720`），
  // 1080→720 的换算由实现负责，调用方不要自己换。
  // 值会被缓存：重开播放（换档 / 换集）后自动重放，UI 不必重新下发；可重复调用、幂等。
  virtual void SetSubtitleStyle(int fontScale, int marginV, int offsetMs) = 0;

  // ---- 字幕命令（控制面统一入口）----
  // 新意图先调用 SupersedeSubtitle：哪怕实际执行命令（下载/解析/转码 reset）还没准备好，
  // 旧于 opId 的工作也立即失去落地资格。随后 ApplySubtitle 只提交新意图的真实动作。
  virtual void SupersedeSubtitle(uint64_t sessionId, uint64_t opId) = 0;
  // 播放层把一次命令当成一个整体：内嵌失败保持旧轨；外挂先准备解析器，成功才替换
  // 旧来源；完成经 OnSubtitleApplied / OnSubtitleErrorWithToken 汇报。
  // 纯虚：所有桥（包括假桥）都必须实现真实的新契约，不能退回旧的单选接口。
  virtual void ApplySubtitle(SubtitleCommand const& cmd) = 0;

  // ---- 音轨（Kodi 的 PLAYER_SET_AUDIOSTREAM）----
  // 选内嵌音轨（index = 播放层内嵌轨道号 / demux uniqueId，与服务端 `stream/list`
  // 的 `index` 同一编号）。立即返回（内部投 worker 线程执行，照 SelectSubtitle 的模式）；
  // 播放层负责「关流 → 开新流 → trickplay seek 回当前位置」，不重开整个会话。
  // 服务端侧不需要任何请求（直连播放的切轨是纯客户端行为，官方 `selectTrack` 同语义）。
  virtual void SelectAudio(int index) = 0;

  // ---- 画面比例（官方 `PlayerAspectRatioModel` 的取值：0 默认 / 4 16:9 / 5 4:3 / 6 21:9）----
  // 立即返回，只记录设定值；真正的几何在每次打开后的首个可渲染帧按片源宽高比换算下发
  // （官方也是在 `STATE_PREPARED` 时应用）。
  // 语义与官方 `MeasureHelper` 一致：把显示宽高比强制成目标比例（内容变形铺满目标比例框、
  // 框外留黑），不是等比 letterbox，也不是裁切。非 0/4/5/6 的值按 0（默认）处理。
  virtual void SetAspectRatio(int officialValue) = 0;

  // ---- 解码方式（硬解 / 软解，issue #103）----
  // 立即返回，只记录播放层设置：false = 硬解（默认），true = 软解。
  // `CODEC_FORCE_SOFTWARE` 只在视频流 Open() 时读取，因此调用方须随后按原进度重开播放。
  // 软解下 HDR 可能出现颜色异常；本接口不负责强制 SDR 映射。
  virtual void SetDecodingMode(bool forceSoftware) = 0;

  // ---- 声道（「高级 → 声道」，issue #130；对齐官方 `PlayerAudioChannelMode`）----
  // officialValue: 0 = 立体声（强制 2ch 输出，多声道片源由重采样下混）/ 1 = 环绕声（跟随设备声道）。
  // 立即返回，只记录并覆盖音频 sink 的全局声道偏好；sink 的 voice 声道数在 Initialize 读取，
  // 调用方须随后按原进度重开播放才会生效。其它值按 1（环绕声）处理。
  virtual void SetAudioChannelMode(int officialValue) = 0;

  // ---- 音频直通（「高级 → 音频直通」，issue #142；对齐官方 `PlayerAudioPassSwitchModel`）----
  // officialValue: 0 = 关闭（默认）/ 1 = 自动（按音频设备能力探测）/ 2 = 强制开启（跳过设备能力
  // 探测直接尝试直通，打开失败由播放层回退 PCM）。本地全局偏好；调用方须随后按原进度重开
  // 播放才生效（官方 `setAudioPassthrough` 后 `rePlay()`）。其它值按 0（关闭）处理。
  // 播放层另有官方同款规则：倍速 ≠ 1.0 时强制按关闭处理，回到 1.0 恢复。
  virtual void SetAudioPassthroughMode(int officialValue) = 0;

  // ---- 图像显示（「高级 → 图像显示」，issue #130 / #143；对齐官方 `PlayerVideoDisplaySwitchModel`）----
  // officialValue: 0 = 自动 / 1 = SDR / 2 = HDR / 3 = 杜比视界；其它值按 0 处理。
  // 自动与杜比视界档允许 Dolby Vision 输出（还需系统 DV 渲染 effect 与显示设备 DV 低延迟支持，
  // 见 #143；不满足时 DV 片源按 HDR10 基底层处理）；SDR 档不向 HDR 切换；HDR 档只走 HDR10。
  // 本地全局偏好；渲染器在 Configure 读取，须重开播放生效（同声道/音频直通）。
  virtual void SetVideoDisplayMode(int officialValue) = 0;

  virtual IPlaybackCapability& Capability() = 0;
  virtual IDisplayMode& Display() = 0;
};

// host 注入实现（由 playback 桥接成员/既有 kodi 层实现；屏只认本接口）
std::unique_ptr<IPlaybackBridge> CreatePlaybackBridge();

} // namespace ui
