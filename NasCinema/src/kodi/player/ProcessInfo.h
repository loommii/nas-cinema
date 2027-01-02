// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/Process/ProcessInfo.{h,cpp}（GPL-2.0-or-later）。
// 22.0 对齐（#138 S5a）：实时码率/队列水位/WebVTT 数据字幕（SubtitleDecoderName）/Streaming 状态；
// 上游这些 setter 会通知 CDataCacheCore，本工程未移植该 GUI 数据缓存（见下剪裁），只存字段。
#pragma once

// 播放统计/设置视图。对应 Kodi ProcessInfo.h:26-180，归类 b（复制 + 大剪裁）。
//
// 放在 player/ 的原因：contracts/VideoCodec.h:27 只前向声明 `class CProcessInfo`，
// 而它同时被 codec（写解码器名称/像素格式）、render（UpdateRenderInfo/UpdateRenderBuffers）、
// player（读视频参数、播放状态）使用。生命周期跟着 CVideoPlayer，所以归 player。
//
// 剪裁掉的部分（用不到 / 依赖 GUI）：
//   · CProcessInfo::CreateInstance 的「进程控制」注册表（Kodi 按平台 id 注册
//     ProcessInfoWin10 等）；这里直接创建唯一实现。
//   · CDataCacheCore（GUI 数据缓存）、CVideoSettingsLocked（GUI 侧带锁视图）。
//   · CVideoBufferManager：buffer 池的回收归 codec/buffer 模块，不放在播放统计对象里 ——
//     这是与 Kodi 的一处有意偏离，避免 player 依赖 buffer 模块。

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/platform/CriticalSection.h"

#include <atomic>
#include <ctime>
#include <list>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/pixfmt.h>
}

namespace VIDEOPLAYER
{
class CProcessInfo;
}

class CProcessInfo
{
public:
  static CProcessInfo* CreateInstance();
  virtual ~CProcessInfo() = default;

  // --- 视频解码信息（codec 模块写、player/render 读）
  void ResetVideoCodecInfo();
  void SetVideoDecoderName(const std::string& name, bool isHw);
  std::string GetVideoDecoderName();
  bool IsVideoHwDecoder();
  void SetVideoDeintMethod(const std::string& method);
  std::string GetVideoDeintMethod();
  void SetVideoPixelFormat(const std::string& pixFormat);
  std::string GetVideoPixelFormat();
  void SetVideoStereoMode(const std::string& mode);
  std::string GetVideoStereoMode();
  void SetVideoDimensions(int width, int height);
  void GetVideoDimensions(int& width, int& height);
  void SetVideoFps(float fps);
  float GetVideoFps();
  void SetVideoDAR(float dar);
  float GetVideoDAR();
  void SetVideoLiveBitRate(int bitRate); // 22.0：直播/实时流视频码率（HLS 统计用）
  int GetVideoLiveBitRate();
  void SetVideoQueueLevel(int level); // 22.0：视频队列水位（百分比）
  int GetVideoQueueLevel();
  void SetVideoQueueDataLevel(int level); // 22.0：视频队列数据水位（百分比，按数据量）
  int GetVideoQueueDataLevel();
  void SetVideoInterlaced(bool interlaced);
  bool GetVideoInterlaced();

  // 反交织方法的可选集：NONE 恒可用，其余由渲染器上报（Kodi ProcessInfo.cpp:247-291）
  virtual EINTERLACEMETHOD GetFallbackDeintMethod();
  virtual void SetSwDeinterlacingMethods();
  void UpdateDeinterlacingMethods(std::list<EINTERLACEMETHOD>& methods);
  bool Supports(EINTERLACEMETHOD method) const;
  void SetDeinterlacingMethodDefault(EINTERLACEMETHOD method);
  EINTERLACEMETHOD GetDeinterlacingMethodDefault() const;

  std::vector<AVPixelFormat> GetPixFormats();
  void SetPixFormats(std::vector<AVPixelFormat>& formats);

  // --- Dolby Vision RPU 导出（#143；对齐 22.0rc2 ProcessInfoWin10.cpp:49-58）---
  // 上游：设置 videoplayer.usemfdolbyvision 开 && CDolbyVisionEffect::IsAvailable()。
  // 本仓无 Kodi 设置框架，且 player 层不直接链接 render/dx/DolbyVisionEffect.cpp（多个桌面自测
  // 只链 player 层）：两个条件合并后的结论由 render/WinSystem.cpp 的 SyncDolbyVisionRpuAllowed()
  // 注入（同 CSysInfo::SetXbox 的跨层注入模式）—— 图像显示档位为 自动(0)/杜比视界(3) 且系统
  // DV 渲染 effect 可用时为 true（CDVDVideoCodecFFmpeg 据此导出 doviRpu）。
  virtual bool WantsDolbyVisionRpu();
  static void SetDolbyVisionRpuAllowed(bool allowed);

  // --- 音频直通（#142；对齐 22.0 ProcessInfo.h:86 / ProcessInfo.cpp:525,764）
  // WantsRawPassthrough：Windows/默认 false（上游只有 Android 覆写为 RAW 直通）
  virtual bool WantsRawPassthrough() { return false; }
  // AllowDTSHDDecode：上游恒 true（DTS-HD 允许解码；选项键 allowdtshddecode 只影响硬解音频）
  bool AllowDTSHDDecode();
  // GetMaxPassthroughOffSyncDuration：上游读 advancedsettings 的默认值 50 ms（本仓无 advancedsettings）
  unsigned int GetMaxPassthroughOffSyncDuration() const;

  // --- 音频解码信息
  void ResetAudioCodecInfo();
  void SetAudioDecoderName(const std::string& name);
  std::string GetAudioDecoderName();
  void SetAudioChannels(const std::string& channels);
  std::string GetAudioChannels();
  void SetAudioSampleRate(int sampleRate);
  int GetAudioSampleRate();
  void SetAudioBitsPerSample(int bitsPerSample);
  int GetAudioBitsPerSample();
  void SetAudioLiveBitRate(int bitRate); // 22.0
  int GetAudioLiveBitRate();
  void SetAudioQueueLevel(int level); // 22.0
  int GetAudioQueueLevel();
  void SetAudioQueueDataLevel(int level); // 22.0
  int GetAudioQueueDataLevel();

  // --- 字幕解码信息（22.0 新增；字幕 codec 名称上报）
  void ResetSubtitleCodecInfo();
  void SetSubtitleDecoderName(const std::string& name);
  std::string GetSubtitleDecoderName();

  // --- 渲染信息
  void SetRenderClockSync(bool enabled);
  bool IsRenderClockSync();
  void UpdateRenderInfo(CRenderInfo& info);
  void UpdateRenderBuffers(int queued, int discard, int free);
  void GetRenderBuffers(int& queued, int& discard, int& free);
  virtual std::vector<AVPixelFormat> GetRenderFormats();

  // --- 播放状态
  void SeekFinished(int64_t offset);
  void SetStateSeeking(bool active);
  bool IsSeeking();
  void SetStateRealtime(bool state);
  bool IsRealtimeStream();
  void SetStateStreaming(bool isStreaming); // 22.0：流式源状态（VideoPlayer::EvaluateIsStreaming 的结果）
  bool IsStreaming();
  void SetSpeed(float speed);
  void SetNewSpeed(float speed);
  float GetNewSpeed();
  void SetFrameAdvance(bool fa);
  bool IsFrameAdvance();
  void SetTempo(float tempo);
  void SetNewTempo(float tempo);
  float GetNewTempo();
  bool IsTempoAllowed(float tempo);
  void SetLevelVQ(int level);
  int GetLevelVQ();
  void SetGuiRender(bool gui);
  bool GetGuiRender();
  void SetVideoRender(bool video);
  bool GetVideoRender();

  void SetPlayTimes(time_t start, int64_t current, int64_t min, int64_t max);
  int64_t GetMaxTime();

  // --- 设置（CVideoSettings 只保留播放逻辑真正读的字段，见 contracts/PlaybackTypes.h）
  CVideoSettings GetVideoSettings();
  void SetVideoSettings(const CVideoSettings& settings);

protected:
  CProcessInfo();

  // 22.0 把这两个平台默认值挪到 protected（只由 IsTempoAllowed 用）
  virtual float MinTempoPlatform();
  virtual float MaxTempoPlatform();

  bool m_videoIsHWDecoder{false};
  std::string m_videoDecoderName;
  std::string m_videoDeintMethod;
  std::string m_videoPixelFormat;
  std::string m_videoStereoMode;
  int m_videoWidth{0};
  int m_videoHeight{0};
  float m_videoFPS{0.0f};
  float m_videoDAR{0.0f};
  int m_videoLiveBitRate{0};
  int m_videoQueueLevel{0};
  int m_videoQueueDataLevel{0};
  bool m_videoIsInterlaced{false};
  std::list<EINTERLACEMETHOD> m_deintMethods;
  EINTERLACEMETHOD m_deintMethodDefault{EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE};
  mutable CCriticalSection m_videoCodecSection;
  std::vector<AVPixelFormat> m_pixFormats;

  std::string m_audioDecoderName;
  std::string m_audioChannels;
  int m_audioSampleRate{0};
  int m_audioBitsPerSample{0};
  int m_audioLiveBitRate{0};
  int m_audioQueueLevel{0};
  int m_audioQueueDataLevel{0};
  CCriticalSection m_audioCodecSection;

  std::string m_subtitleDecoderName;
  CCriticalSection m_subtitleCodecSection;

  CCriticalSection m_renderSection;
  bool m_isClockSync{false};
  CRenderInfo m_renderInfo;
  int m_renderBufQueued{0};
  int m_renderBufFree{0};
  int m_renderBufDiscard{0};

  CCriticalSection m_stateSection;
  bool m_stateSeeking{false};
  std::atomic_int m_levelVQ{0};
  std::atomic_bool m_renderGuiLayer{false};
  std::atomic_bool m_renderVideoLayer{false};
  float m_tempo{1.0f};
  float m_newTempo{1.0f};
  float m_speed{1.0f};
  float m_newSpeed{1.0f};
  bool m_frameAdvance{false};
  time_t m_startTime{0};
  int64_t m_time{0};
  int64_t m_timeMax{0};
  int64_t m_timeMin{0};
  bool m_realTimeStream{false};
  bool m_isStreaming{false};

  CCriticalSection m_settingsSection;
  CVideoSettings m_videoSettings;
};
