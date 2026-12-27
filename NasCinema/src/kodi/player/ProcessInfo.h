// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/Process/ProcessInfo.{h,cpp}（GPL-2.0-or-later）。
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
  void SetSpeed(float speed);
  void SetNewSpeed(float speed);
  float GetNewSpeed();
  void SetFrameAdvance(bool fa);
  bool IsFrameAdvance();
  void SetTempo(float tempo);
  void SetNewTempo(float tempo);
  float GetNewTempo();
  bool IsTempoAllowed(float tempo);
  virtual float MinTempoPlatform();
  virtual float MaxTempoPlatform();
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

  bool m_videoIsHWDecoder{false};
  std::string m_videoDecoderName;
  std::string m_videoDeintMethod;
  std::string m_videoPixelFormat;
  std::string m_videoStereoMode;
  int m_videoWidth{0};
  int m_videoHeight{0};
  float m_videoFPS{0.0f};
  float m_videoDAR{0.0f};
  bool m_videoIsInterlaced{false};
  std::list<EINTERLACEMETHOD> m_deintMethods;
  EINTERLACEMETHOD m_deintMethodDefault{EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE};
  mutable CCriticalSection m_videoCodecSection;
  std::vector<AVPixelFormat> m_pixFormats;

  std::string m_audioDecoderName;
  std::string m_audioChannels;
  int m_audioSampleRate{0};
  int m_audioBitsPerSample{0};
  CCriticalSection m_audioCodecSection;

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

  CCriticalSection m_settingsSection;
  CVideoSettings m_videoSettings;
};
