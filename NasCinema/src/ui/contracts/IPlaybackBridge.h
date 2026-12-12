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
// `cachedSeconds` 是「播放器队列里排队的播放时长」，不是网络已下载时长：输入流没有
// 缓存状态接口（播放层移植时砍掉了 XFILE::SCacheStatus），所以它比官方
// `getFormattedDisplayCachedDuration()` 偏小（上限约 8 秒）。含义一致，数值不同。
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
};

// 播放事件（工作线程回调；屏只置标志）
class IPlaybackObserver
{
public:
  virtual ~IPlaybackObserver() = default;

  virtual void OnStateChanged(PlaybackState state) = 0;
  // 位置回调：4–5 Hz（不是 1 Hz —— HUD 进度条要平滑）。UI 仍须按本地时钟插值
  // （每次回调只做校准，dtSeconds 推进显示值），否则进度条会一格一格跳。
  virtual void OnPosition(int64_t positionMs, int64_t durationMs) = 0;
  virtual void OnError(int code, std::string const& message) = 0;
  virtual void OnEnded() = 0;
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
  // 对齐 C# 版：只看解码器不够，还要看内存配额（AGENTS.md「4K 播放闸门」）。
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

  // 打开播放（异步；内部在工作线程调 CVideoPlayer::OpenFile，结果经 OnStateChanged 回投）
  virtual bool OpenAsync(std::string const& url,
                         std::vector<std::pair<std::string, std::string>> const& headers,
                         int64_t startMs) = 0;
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

  // ---- 字幕（t115，additive）----
  // 三个方法都立即返回（照 Pause/SetSpeed 的模式）。`SelectSubtitle` / `SetSubtitleVisible`
  // 未开始播放时是 no-op；`SetSubtitleStyle` 会记值缓存，起播后随渲染帧生效。
  // 2026-12-09 起：样式不再直接下发（见下），所以「先设样式、后起播」也能生效。

  // 选字幕轨（index = 播放层内嵌轨道号；-1 = 关闭字幕）。
  // 与 SetSubtitleVisible(false) 的区别：这条是「换轨」，那条是「隐藏」。
  virtual void SelectSubtitle(int index) = 0;

  // 字幕显隐（对应 Kodi 的 PLAYER_SET_SUBTITLESTREAM_VISIBLE）。
  virtual void SetSubtitleVisible(bool visible) = 0;

  // 字幕样式（UI 只管取值与展示，不关心播放层怎么落地）：
  //   fontScale —— 字号百分比（90/100/125/150/200，官方 FontScale 枚举）；
  //   marginV   —— 距底距离，单位是 **1080 画布像素**（官方 dp 直接抄，1dp = 1px）；
  //   offsetMs  —— 时间偏移毫秒，正 = 字幕延后（Kodi 的 m_iSubtitleDelay 语义）。
  // 实现约定：播放层的样式刻度是 720（libass 侧 `MarginV = margin * PlayResY/720`），
  // 1080→720 的换算由实现负责，调用方不要自己换。
  // 值会被缓存：重开播放（换档 / 换集）后自动重放，UI 不必重新下发；可重复调用、幂等。
  virtual void SetSubtitleStyle(int fontScale, int marginV, int offsetMs) = 0;

  // 加载外挂字幕文件（绝对路径；UI 已落盘到 LocalState/sub-<guid>.<format>）。
  // 异步：返回 true = 已受理（worker 线程解析），真正的加载结果经日志/状态体现。
  // 轨道编号约定：内嵌轨 >= 0（demux uniqueId）、关闭 = -1、外挂轨从 -2 起（用于列表展示）。
  virtual bool LoadSubtitleFile(std::string const& path) = 0;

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

  virtual IPlaybackCapability& Capability() = 0;
  virtual IDisplayMode& Display() = 0;
};

// host 注入实现（由 playback 桥接成员/既有 kodi 层实现；屏只认本接口）
std::unique_ptr<IPlaybackBridge> CreatePlaybackBridge();

} // namespace ui
