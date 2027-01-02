// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/Process/ProcessInfo.cpp（GPL-2.0-or-later）。
// 22.0 对齐（#138 S5a）：补齐 22.0 新增的实时码率/队列水位/字幕解码器名/Streaming 状态接口；
// 上游这些 setter 里的 `m_dataCache->Set...` 通知在本工程不存在（无 CDataCacheCore，见头注释剪裁）。
// 未跟：`std::ranges::find`（项目是 C++17）、unique_lock CTAD（同 S2 结论）。

#include "kodi/player/ProcessInfo.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"

#include <algorithm>
#include <mutex>

namespace
{
// #143：Dolby Vision RPU 导出开关（render/WinSystem.cpp 的 SyncDolbyVisionRpuAllowed 注入）
std::atomic<bool> g_dolbyVisionRpuAllowed{false};
} // namespace

CProcessInfo* CProcessInfo::CreateInstance()
{
  return new CProcessInfo();
}

void CProcessInfo::SetDolbyVisionRpuAllowed(bool allowed)
{
  g_dolbyVisionRpuAllowed.store(allowed);
}

bool CProcessInfo::WantsDolbyVisionRpu()
{
  // 22.0rc2 ProcessInfoWin10.cpp:49-58：设置 && IsAvailable()。本仓两条件由 render/WinSystem.cpp
  // 注入（见头文件）；静态缓存与上游 `static const bool effectAvailable` 等价。
  return g_dolbyVisionRpuAllowed.load();
}

CProcessInfo::CProcessInfo() = default;

// ---------------------------------------------------------------- 视频解码信息

void CProcessInfo::ResetVideoCodecInfo()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);

  m_videoIsHWDecoder = false;
  m_videoDecoderName = "unknown";
  m_videoDeintMethod = "unknown";
  m_videoPixelFormat = "unknown";
  m_videoStereoMode.clear();
  m_videoWidth = 0;
  m_videoHeight = 0;
  m_videoFPS = 0.0f;
  m_videoDAR = 0.0f;
  m_videoLiveBitRate = 0;
  m_videoQueueLevel = 0;
  m_videoQueueDataLevel = 0;
  m_videoIsInterlaced = false;
  m_deintMethods.clear();
  m_deintMethods.push_back(EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE);
  m_deintMethodDefault = EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE;
}

void CProcessInfo::SetVideoDecoderName(const std::string& name, bool isHw)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_videoDecoderName = name;
  m_videoIsHWDecoder = isHw;
}

std::string CProcessInfo::GetVideoDecoderName()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  return m_videoDecoderName;
}

bool CProcessInfo::IsVideoHwDecoder()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  return m_videoIsHWDecoder;
}

void CProcessInfo::SetVideoDeintMethod(const std::string& method)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_videoDeintMethod = method;
}

std::string CProcessInfo::GetVideoDeintMethod()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  return m_videoDeintMethod;
}

void CProcessInfo::SetVideoPixelFormat(const std::string& pixFormat)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_videoPixelFormat = pixFormat;
}

std::string CProcessInfo::GetVideoPixelFormat()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  return m_videoPixelFormat;
}

void CProcessInfo::SetVideoStereoMode(const std::string& mode)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_videoStereoMode = mode;
}

std::string CProcessInfo::GetVideoStereoMode()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  return m_videoStereoMode;
}

void CProcessInfo::SetVideoDimensions(int width, int height)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_videoWidth = width;
  m_videoHeight = height;
}

void CProcessInfo::GetVideoDimensions(int& width, int& height)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  width = m_videoWidth;
  height = m_videoHeight;
}

void CProcessInfo::SetVideoFps(float fps)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_videoFPS = fps;
}

float CProcessInfo::GetVideoFps()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  return m_videoFPS;
}

void CProcessInfo::SetVideoDAR(float dar)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_videoDAR = dar;
}

float CProcessInfo::GetVideoDAR()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  return m_videoDAR;
}

// 22.0（上游 ProcessInfo.cpp:191-244）新增的实时指标；本工程无 dataCache，只记字段
void CProcessInfo::SetVideoLiveBitRate(int bitRate)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_videoLiveBitRate = bitRate;
}

int CProcessInfo::GetVideoLiveBitRate()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  return m_videoLiveBitRate;
}

void CProcessInfo::SetVideoQueueLevel(int level)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_videoQueueLevel = level;
}

int CProcessInfo::GetVideoQueueLevel()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  return m_videoQueueLevel;
}

void CProcessInfo::SetVideoQueueDataLevel(int level)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_videoQueueDataLevel = level;
}

int CProcessInfo::GetVideoQueueDataLevel()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  return m_videoQueueDataLevel;
}

void CProcessInfo::SetVideoInterlaced(bool interlaced)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_videoIsInterlaced = interlaced;
}

bool CProcessInfo::GetVideoInterlaced()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  return m_videoIsInterlaced;
}

EINTERLACEMETHOD CProcessInfo::GetFallbackDeintMethod()
{
  // 软件解码的滤镜路径（DVDVideoCodecFFmpeg::SetFilters）只认 DEINTERLACE / DEINTERLACE_HALF；
  // 返回 Win10 的 AUTO 会让默认设置下软解交织片源直接跳过 bwdif。取 Kodi ProcessInfo 基类
  // 默认值 DEINTERLACE（ProcessInfo.cpp:242-245）。
  return EINTERLACEMETHOD::VS_INTERLACEMETHOD_DEINTERLACE;
}

void CProcessInfo::SetSwDeinterlacingMethods()
{
  // Kodi ProcessInfo.cpp:247-256：软解滤镜可用的方法集
  std::list<EINTERLACEMETHOD> methods;
  methods.push_back(EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE);
  methods.push_back(EINTERLACEMETHOD::VS_INTERLACEMETHOD_DEINTERLACE);
  methods.push_back(EINTERLACEMETHOD::VS_INTERLACEMETHOD_DEINTERLACE_HALF);

  UpdateDeinterlacingMethods(methods);
  SetDeinterlacingMethodDefault(EINTERLACEMETHOD::VS_INTERLACEMETHOD_DEINTERLACE);
}

void CProcessInfo::UpdateDeinterlacingMethods(std::list<EINTERLACEMETHOD>& methods)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);

  m_deintMethods = methods;

  for (auto& deint : m_renderInfo.m_deintMethods)
  {
    if (!Supports(deint))
      m_deintMethods.push_back(deint);
  }

  if (!Supports(EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE))
    m_deintMethods.push_front(EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE);
}

bool CProcessInfo::Supports(EINTERLACEMETHOD method) const
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);

  auto it = std::find(m_deintMethods.begin(), m_deintMethods.end(), method);
  return it != m_deintMethods.end();
}

void CProcessInfo::SetDeinterlacingMethodDefault(EINTERLACEMETHOD method)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_deintMethodDefault = method;
}

EINTERLACEMETHOD CProcessInfo::GetDeinterlacingMethodDefault() const
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  return m_deintMethodDefault;
}

std::vector<AVPixelFormat> CProcessInfo::GetPixFormats()
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);

  // Kodi ProcessInfo.cpp:304-313：没有显式设置时回退到渲染器能吃的格式清单
  // （滤镜图的 buffersink 输出格式也靠这份清单约束）
  if (m_pixFormats.empty())
    return GetRenderFormats();
  return m_pixFormats;
}

void CProcessInfo::SetPixFormats(std::vector<AVPixelFormat>& formats)
{
  std::unique_lock<CCriticalSection> lock(m_videoCodecSection);
  m_pixFormats = formats;
}

// ---------------------------------------------------------------- 音频解码信息

void CProcessInfo::ResetAudioCodecInfo()
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  m_audioDecoderName = "unknown";
  m_audioChannels = "unknown";
  m_audioSampleRate = 0;
  m_audioBitsPerSample = 0;
  m_audioLiveBitRate = 0;
  m_audioQueueLevel = 0;
  m_audioQueueDataLevel = 0;
}

bool CProcessInfo::AllowDTSHDDecode()
{
  // 22.0 ProcessInfo.cpp:525-528
  return true;
}

unsigned int CProcessInfo::GetMaxPassthroughOffSyncDuration() const
{
  // 22.0 ProcessInfo.cpp:764-769：CAdvancedSettings::m_maxPassthroughOffSyncDuration，默认 50 ms
  return 50;
}

void CProcessInfo::SetAudioDecoderName(const std::string& name)
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  m_audioDecoderName = name;
}

std::string CProcessInfo::GetAudioDecoderName()
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  return m_audioDecoderName;
}

void CProcessInfo::SetAudioChannels(const std::string& channels)
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  m_audioChannels = channels;
}

std::string CProcessInfo::GetAudioChannels()
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  return m_audioChannels;
}

void CProcessInfo::SetAudioSampleRate(int sampleRate)
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  m_audioSampleRate = sampleRate;
}

int CProcessInfo::GetAudioSampleRate()
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  return m_audioSampleRate;
}

void CProcessInfo::SetAudioBitsPerSample(int bitsPerSample)
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  m_audioBitsPerSample = bitsPerSample;
}

int CProcessInfo::GetAudioBitsPerSample()
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  return m_audioBitsPerSample;
}

// 22.0（上游 ProcessInfo.cpp:473-553）新增的实时指标；本工程无 dataCache，只记字段
void CProcessInfo::SetAudioLiveBitRate(int bitRate)
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  m_audioLiveBitRate = bitRate;
}

int CProcessInfo::GetAudioLiveBitRate()
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  return m_audioLiveBitRate;
}

void CProcessInfo::SetAudioQueueLevel(int level)
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  m_audioQueueLevel = level;
}

int CProcessInfo::GetAudioQueueLevel()
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  return m_audioQueueLevel;
}

void CProcessInfo::SetAudioQueueDataLevel(int level)
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  m_audioQueueDataLevel = level;
}

int CProcessInfo::GetAudioQueueDataLevel()
{
  std::unique_lock<CCriticalSection> lock(m_audioCodecSection);
  return m_audioQueueDataLevel;
}

// ---------------------------------------------------------------- 字幕解码信息（22.0 新增，上游 :525-553）

void CProcessInfo::ResetSubtitleCodecInfo()
{
  std::unique_lock<CCriticalSection> lock(m_subtitleCodecSection);
  m_subtitleDecoderName.clear();
}

void CProcessInfo::SetSubtitleDecoderName(const std::string& name)
{
  std::unique_lock<CCriticalSection> lock(m_subtitleCodecSection);
  m_subtitleDecoderName = name;
}

std::string CProcessInfo::GetSubtitleDecoderName()
{
  std::unique_lock<CCriticalSection> lock(m_subtitleCodecSection);
  return m_subtitleDecoderName;
}

// ---------------------------------------------------------------- 渲染信息

void CProcessInfo::SetRenderClockSync(bool enabled)
{
  std::unique_lock<CCriticalSection> lock(m_renderSection);
  m_isClockSync = enabled;
}

bool CProcessInfo::IsRenderClockSync()
{
  std::unique_lock<CCriticalSection> lock(m_renderSection);
  return m_isClockSync;
}

void CProcessInfo::UpdateRenderInfo(CRenderInfo& info)
{
  std::unique_lock<CCriticalSection> lock(m_renderSection);
  m_renderInfo = info;
}

void CProcessInfo::UpdateRenderBuffers(int queued, int discard, int free)
{
  std::unique_lock<CCriticalSection> lock(m_renderSection);
  m_renderBufQueued = queued;
  m_renderBufDiscard = discard;
  m_renderBufFree = free;
}

void CProcessInfo::GetRenderBuffers(int& queued, int& discard, int& free)
{
  std::unique_lock<CCriticalSection> lock(m_renderSection);
  queued = m_renderBufQueued;
  discard = m_renderBufDiscard;
  free = m_renderBufFree;
}

std::vector<AVPixelFormat> CProcessInfo::GetRenderFormats()
{
  // DXVA-HD 能吃的格式清单（Kodi ProcessInfoWin10.cpp:34-46）
  return {
      AV_PIX_FMT_D3D11VA_VLD, AV_PIX_FMT_NV12,   AV_PIX_FMT_YUV420P,
      AV_PIX_FMT_P010,        AV_PIX_FMT_YUV420P10, AV_PIX_FMT_P016,
      AV_PIX_FMT_YUV420P16,
  };
}

// ---------------------------------------------------------------- 播放状态

void CProcessInfo::SeekFinished(int64_t offset)
{
  CLog::LogF(LOGDEBUG, "CProcessInfo::SeekFinished - offset: {}", offset);
  SetStateSeeking(false);
}

void CProcessInfo::SetStateSeeking(bool active)
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  m_stateSeeking = active;
}

bool CProcessInfo::IsSeeking()
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  return m_stateSeeking;
}

void CProcessInfo::SetStateRealtime(bool state)
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  m_realTimeStream = state;
}

bool CProcessInfo::IsRealtimeStream()
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  return m_realTimeStream;
}

// 22.0（上游 ProcessInfo.cpp:657-668）：EvaluateIsStreaming 的结果缓存（VideoPlayer 写、状态视图读）
void CProcessInfo::SetStateStreaming(bool isStreaming)
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  m_isStreaming = isStreaming;
}

bool CProcessInfo::IsStreaming()
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  return m_isStreaming;
}

void CProcessInfo::SetSpeed(float speed)
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  m_speed = speed;
}

void CProcessInfo::SetNewSpeed(float speed)
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  m_newSpeed = speed;
}

float CProcessInfo::GetNewSpeed()
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  return m_newSpeed;
}

void CProcessInfo::SetFrameAdvance(bool fa)
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  m_frameAdvance = fa;
}

bool CProcessInfo::IsFrameAdvance()
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  return m_frameAdvance;
}

void CProcessInfo::SetTempo(float tempo)
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  m_tempo = tempo;
}

void CProcessInfo::SetNewTempo(float tempo)
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  m_newTempo = tempo;
}

float CProcessInfo::GetNewTempo()
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  return m_newTempo;
}

float CProcessInfo::MinTempoPlatform()
{
  return 0.75f;
}

float CProcessInfo::MaxTempoPlatform()
{
  return 1.55f;
}

bool CProcessInfo::IsTempoAllowed(float tempo)
{
  // 22.0 把上限容差从 `| 0` 改成 `m_maxTempo + 0.05f`（上游 :756-759）；我们本来就按官方的
  // 固定区间 [0.5, 2.0] 放行（见下），不依赖 m_maxTempo，故不涉及该改动。
  // Kodi 的判据（ProcessInfo.cpp:593-600）：
  //   tempo > MinTempoPlatform() && (tempo < MaxTempoPlatform() || tempo < m_maxTempo)
  // 平台默认 0.75–1.55，但 AdvancedSettings 的 m_maxTempo（默认 1.55，可配到 2.1）是
  // 「用户显式允许的上限」。官方 APK 的倍速档位是 0.5/0.75/1.0/1.25/1.5/1.75/2.0
  // （`C1739m40.java:14`），要全程有声就必须按 m_maxTempo=2.0 放行。
  // 下限同理：Kodi 的 MinTempoPlatform 是 0.75，但官方 APK 有 0.5x 档。
  // 这里把区间定成官方的 [0.5, 2.0]（闭合），与 Kodi 默认值的差异即此。
  return tempo >= 0.5f && tempo <= 2.0f;
}

void CProcessInfo::SetLevelVQ(int level)
{
  m_levelVQ = level;
}

int CProcessInfo::GetLevelVQ()
{
  return m_levelVQ;
}

void CProcessInfo::SetGuiRender(bool gui)
{
  m_renderGuiLayer = gui;
}

bool CProcessInfo::GetGuiRender()
{
  return m_renderGuiLayer;
}

void CProcessInfo::SetVideoRender(bool video)
{
  m_renderVideoLayer = video;
}

bool CProcessInfo::GetVideoRender()
{
  return m_renderVideoLayer;
}

void CProcessInfo::SetPlayTimes(time_t start, int64_t current, int64_t min, int64_t max)
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  m_startTime = start;
  m_time = current;
  m_timeMin = min;
  m_timeMax = max;
}

int64_t CProcessInfo::GetMaxTime()
{
  std::unique_lock<CCriticalSection> lock(m_stateSection);
  return m_timeMax;
}

// ---------------------------------------------------------------- 设置

CVideoSettings CProcessInfo::GetVideoSettings()
{
  std::unique_lock<CCriticalSection> lock(m_settingsSection);
  return m_videoSettings;
}

void CProcessInfo::SetVideoSettings(const CVideoSettings& settings)
{
  std::unique_lock<CCriticalSection> lock(m_settingsSection);
  m_videoSettings = settings;
}
