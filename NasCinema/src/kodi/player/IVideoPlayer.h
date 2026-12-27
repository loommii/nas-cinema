// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/IVideoPlayer.h（GPL-2.0-or-later）。
#pragma once

// 播放控制线程 ↔ 流线程之间的契约。对应 Kodi IVideoPlayer.h:17-126，归类 a（原样复制 + 剪裁）。
//
// 剪裁：Kodi 的 IVideoPlayer（OnDiscNavResult/GetVideoResolution）与 SStartMsg/SStateMsg 的
// 重复定义。SStartMsg 已在 contracts/Platform.h:332-338 定义（同名字段集），SStateMsg 留在这里。
// VideoPlayer_AUDIO/VIDEO 等 id 与 Kodi 同值：它们会进日志、也会被比较（contracts/README 规则 5）。

#include "kodi/contracts/DemuxPacket.h"   // CDVDStreamInfo（OpenStream 的参数，按值传）
#include "kodi/contracts/Platform.h"

#include <memory>
#include <string>

#define VideoPlayer_AUDIO 1
#define VideoPlayer_VIDEO 2
#define VideoPlayer_SUBTITLE 3

// OnPlayBackError(code) 的扩展错误码（issue #111）：渲染器无法选择/配置持续失败。
// 与 ui/contracts/IPlaybackBridge.h 的 kPlaybackErrorRendererUnavailable 保持一致。
inline constexpr int kPlaybackErrorRendererUnavailable = -2;

class CProcessInfo;
class IDVDStreamPlayer;


struct SStateMsg
{
  int syncState; // IDVDStreamPlayer::ESyncState
  int player;
};

class IDVDStreamPlayer
{
public:
  enum ESyncState
  {
    SYNC_STARTING,
    SYNC_WAITSYNC,
    SYNC_INSYNC
  };

  explicit IDVDStreamPlayer(CProcessInfo& processInfo) : m_processInfo(processInfo) {}
  virtual ~IDVDStreamPlayer() = default;

  virtual bool OpenStream(CDVDStreamInfo hint) = 0;
  virtual void CloseStream(bool bWaitForBuffers) = 0;
  virtual void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) = 0;
  virtual void FlushMessages() = 0;
  virtual bool IsInited() const = 0;
  virtual bool AcceptsData() const = 0;
  virtual bool IsStalled() const = 0;

protected:
  CProcessInfo& m_processInfo;
};

class IDVDStreamPlayerVideo : public IDVDStreamPlayer
{
public:
  explicit IDVDStreamPlayerVideo(CProcessInfo& processInfo) : IDVDStreamPlayer(processInfo) {}
  ~IDVDStreamPlayerVideo() override = default;

  bool OpenStream(CDVDStreamInfo hint) override = 0;
  void CloseStream(bool bWaitForBuffers) override = 0;
  virtual void Flush(bool sync) = 0;
  bool AcceptsData() const override = 0;
  virtual bool HasData() const = 0;
  bool IsInited() const override = 0;
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override = 0;
  // 字幕开关（Kodi 的 EnableSubtitle 族）：流线程按 m_bRenderSubs 决定本帧画不画字幕。
  virtual void EnableSubtitle(bool bEnable) = 0;
  virtual bool IsSubtitleEnabled() = 0;
  virtual double GetSubtitleDelay() = 0;
  virtual void SetSubtitleDelay(double delay) = 0;
  bool IsStalled() const override = 0;
  virtual bool IsRewindStalled() const { return false; }
  virtual double GetCurrentPts() = 0;
  virtual double GetOutputDelay() = 0;
  virtual std::string GetPlayerInfo() = 0;
  virtual int GetVideoBitrate() = 0;
  virtual void SetSpeed(int iSpeed) = 0;
  virtual bool IsEOS() { return false; }
};

class IDVDStreamPlayerAudio : public IDVDStreamPlayer
{
public:
  explicit IDVDStreamPlayerAudio(CProcessInfo& processInfo) : IDVDStreamPlayer(processInfo) {}
  ~IDVDStreamPlayerAudio() override = default;

  bool OpenStream(CDVDStreamInfo hints) override = 0;
  void CloseStream(bool bWaitForBuffers) override = 0;
  virtual void SetSpeed(int speed) = 0;
  virtual void Flush(bool sync) = 0;
  bool AcceptsData() const override = 0;
  virtual bool HasData() const = 0;
  virtual int GetLevel() const = 0;
  bool IsInited() const override = 0;
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override = 0;
  virtual void SetVolume(float fVolume) {}
  virtual void SetMute(bool bOnOff) {}
  virtual void SetDynamicRangeCompression(long drc) = 0;
  virtual std::string GetPlayerInfo() = 0;
  virtual int GetAudioChannels() = 0;
  virtual double GetCurrentPts() = 0;
  bool IsStalled() const override = 0;
  virtual bool IsPassthrough() const = 0;
  virtual float GetDynamicRangeAmplification() const = 0;
  virtual bool IsEOS() { return false; }
};

// 播放控制 → App 的回调。对应 Kodi cores/IPlayerCallback.h（只留 App 需要的）。
// 与 Kodi 的差别：不带 CFileItem/CBookmark（播放器只收 URL 与起始时间）。
class IPlayerCallback
{
public:
  virtual ~IPlayerCallback() = default;

  virtual void OnPlayBackStarted() {}
  virtual void OnPlayBackEnded() {}
  virtual void OnPlayBackStopped() {}
  virtual void OnPlayBackError() {}
  virtual void OnPlayBackPaused() {}
  virtual void OnPlayBackResumed() {}
  virtual void OnPlayBackSpeedChanged(int iSpeed) {}
  virtual void OnPlayBackSeek(int64_t iTime, int64_t seekOffset) {}
  virtual void OnAVStarted() {}
  virtual void OnAVChange() {}
  // 带致命原因码的播放错误（additive、带默认实现转发旧回调）：`CVideoPlayer::OnExit` 统一走
  // `OnPlayBackError(code)`——HTTP 4xx 时 code = 状态码（410 = 链接失效、其它 4xx 归 404，见
  // contracts/Demuxer.h）；渲染器无法配置时 code = kPlaybackErrorRendererUnavailable（-2）；
  // 其它非 HTTP 错误 code = 0，只覆盖无参版本时由默认实现转发到 `OnPlayBackError()`。
  virtual void OnPlayBackError(int code)
  {
    (void)code;
    OnPlayBackError();
  }
  // 字幕控制面的结果。sessionId/opId 原样带回，桥和屏幕都据此拒绝旧会话/旧意图。
  virtual void OnSubtitleApplied(uint64_t sessionId, uint64_t opId, int index)
  {
    (void)sessionId;
    (void)opId;
    (void)index;
  }
  virtual void OnSubtitleError(uint64_t sessionId, uint64_t opId, int index,
                               std::string const& message)
  {
    (void)sessionId;
    (void)opId;
    (void)index;
    (void)message;
  }
  // 实际来源变化但操作尚未完成（重建 HLS 源时先撤下旧源）。-1 = 当前无字幕。
  virtual void OnSubtitleEffectiveChanged(uint64_t sessionId, int index)
  {
    (void)sessionId;
    (void)index;
  }
};

// 本应用对 Kodi CPlayerOptions 的扩展。字幕不是“轨号 + 是否显示”两个独立值：
// 选外挂时既不能打开内置流，也不能靠 hide 挡住强制字幕。
enum class PlayerSubtitleStart : unsigned char
{
  Default = 0,
  Disabled,
  Embedded,
};

// 起播参数。对应 Kodi CPlayerOptions（cores/IPlayer.h），只留播放需要的字段。
struct CPlayerOptions
{
  bool fullscreen{true};
  double starttime{0.0};   // 秒
  double startpercent{0.0};
  bool videoOnly{false};
  bool preferStereo{false};
  // 字幕起播策略；Embedded 时 subtitleStream 是唯一的字幕目标。UI 必须在知道类型和
  // 轨号之后才调用 OpenFile，播放层仍可异步打开流。音轨沿用 Kodi 的目标轨参数。
  PlayerSubtitleStart subtitleStart{PlayerSubtitleStart::Default};
  int subtitleStream{-1};
  int audioStream{-1};
  // 解码方式（issue #103）：true = 强制软解；false = 默认（先试硬解，不可用时按既有链路
  // 自动回落软解）。由 CVideoPlayer::OpenVideoStream 在创建视频解码器前写进
  // CDVDStreamInfo::codecOptions，不在桥里另造平行开关。
  bool forceSoftwareDecode{false};
};
