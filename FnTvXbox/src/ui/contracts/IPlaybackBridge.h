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

  virtual void Pause() = 0;
  virtual void Resume() = 0;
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

  // 把播放层画面画到当前后缓冲（内部调 CRenderManager，不 Present）。
  // 并发规则：只在渲染线程（= UI 主线程）调用；不得与 OpenAsync/CloseAsync 并发
  // （实现内部用自己的锁保证这一点）；未开始播放/已关闭时应为 no-op。
  virtual void RenderVideo() = 0;

  // ---- 字幕（t115，additive）----
  // 三个方法都立即返回（内部投 worker 线程执行，照 Pause/SetSpeed 的模式）；
  // 未开始播放/已关闭时应为 no-op。

  // 选字幕轨（index = 播放层内嵌轨道号；-1 = 关闭字幕）。
  // 与 SetSubtitleVisible(false) 的区别：这条是「换轨」，那条是「隐藏」。
  virtual void SelectSubtitle(int index) = 0;

  // 字幕显隐（对应 Kodi 的 PLAYER_SET_SUBTITLESTREAM_VISIBLE）。
  virtual void SetSubtitleVisible(bool visible) = 0;

  // 字幕样式（全局字号 90/100/125/150/200、距底像素、时间偏移毫秒）。
  // 播放层内部按 Kodi 的 CVideoSettings 字段落（m_SubtitleOn / m_SubtitleDelay / 垂直位置），
  // 怎么映射由实现定；UI 只传这三个值。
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
