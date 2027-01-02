// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/AudioSinkAE.cpp（GPL-2.0-or-later）。
//
// 补丁（相对 Kodi）：
//   1. IAEStream → CActiveAE 的单流接口（B 方案没有多流）。
//   2. GetPassthroughStreamType 已按 22.0 恢复（#142 S3），引擎查询从 CServiceBroker::GetActiveAE()
//      改为成员 m_engine；RAW 直通数据路径本身随 S4（引擎）落地。
//   3. 重采样由引擎统一承担（AESinkXAudio 侧固定 48 kHz float），所以 needresampler 只记录不分支。
// 22.0rc2 对齐（#138 S7）：AddPackets 的送完超时改用与播放速度无关的 steady_clock 截止时间
// （修掉「绝对时钟 × ClockSpeed」量纲错误，见 .cpp）。未跟：Create 日志 codec 名（本地无
// avcodec_get_name 依赖，保持打印 codec id）与 DTS-HD MA X/IMAX 直通 profile（不做直通）。

#include "kodi/audio/AudioSinkAE.h"

#include "kodi/audio/AudioFormatCheck.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/TimeUtils.h"

#include <chrono>
#include <cmath>
#include <mutex>

using namespace std::chrono_literals;

CAudioSinkAE::CAudioSinkAE(IAudioEngine& engine, IClock* clock) : m_engine(*static_cast<CActiveAE*>(&engine)), m_pClock(clock)
{
  m_bPassthrough = false;
  m_iBitsPerSample = 0;
  m_sampleRate = 0;
  m_bPaused = true;
  m_playingPts = DVD_NOPTS_VALUE;
  m_timeOfPts = 0.0;
  m_syncError = 0.0;
  m_syncErrorTime = 0;
}

CAudioSinkAE::~CAudioSinkAE() = default;

bool CAudioSinkAE::Create(const DVDAudioFrame& audioframe, AVCodecID codec, bool /*needresampler*/)
{
  // 解码器上报的格式可能非法（AE_FMT_INVALID，见 t20）：此时不开流、不建 sink，
  // 直接让播放控制走「无音频继续播视频」（Kodi 的 CDVDAudio::Create 失败语义）。
  if (!KodiAudio::IsValidAudioFormat(audioframe.format))
  {
    CLog::LogF(LOGERROR,
               "CDVDAudio::Create - invalid audio format (codec {}: dataFormat={}, {} Hz, {} ch) — "
               "no audio, video continues",
               static_cast<int>(codec), static_cast<int>(audioframe.format.m_dataFormat),
               audioframe.format.m_sampleRate, audioframe.format.m_channelLayout.Count());
    m_bAudioStream = false;
    return false;
  }

  CLog::LogF(LOGINFO, "Creating audio stream (codec id: {}, channels: {}, sample rate: {}, {})",
             static_cast<int>(codec), audioframe.format.m_channelLayout.Count(),
             audioframe.format.m_sampleRate,
             audioframe.passthrough ? "pass-through" : "no pass-through");

  std::unique_lock<CCriticalSection> lock(m_critSection);

  if (!m_engine.OpenStream(audioframe.format))
    return false;

  m_bAudioStream = true;

  m_dataFormat = audioframe.format.m_dataFormat;
  m_sampleRate = audioframe.format.m_sampleRate;
  m_iBitsPerSample = audioframe.bits_per_sample;
  m_bPassthrough = audioframe.passthrough;
  m_dataType = audioframe.format.m_streamInfo.m_type;
  m_channelLayout = audioframe.format.m_channelLayout;
  m_bPaused = true;

  return true;
}

void CAudioSinkAE::Destroy(bool finish)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  if (m_bAudioStream)
  {
    if (finish)
      m_engine.DrainStream();
    m_engine.CloseStream();
    m_bAudioStream = false;
  }

  m_sampleRate = 0;
  m_iBitsPerSample = 0;
  m_bPassthrough = false;
  m_bPaused = true;
  m_playingPts = DVD_NOPTS_VALUE;
}

unsigned int CAudioSinkAE::AddPackets(const DVDAudioFrame& audioframe)
{
  m_bAbort = false;

  std::unique_lock<CCriticalSection> lock(m_critSection);

  if (!m_bAudioStream)
    return 0;

  const CAESyncStatus info = m_engine.GetStreamSyncStatus();
  if (info.state == CAESyncInfo::SYNC_INSYNC)
  {
    const unsigned int newTime = info.errorTime;
    if (newTime != m_syncErrorTime)
    {
      m_syncErrorTime = info.errorTime;
      m_syncError = info.error / 1000 * DVD_TIME_BASE;
      m_resampleRatio = info.rr;
    }
  }
  else
  {
    m_syncErrorTime = 0;
    m_syncError = 0.0;
  }

  // 22.0：用与播放速度无关的墙钟截止时间（修掉「绝对时钟 × ClockSpeed」的量纲错误：
  // 变速/纠偏把 speed 压到 1.0 以下时，截止时间会瞬间过期、误报超时）。
  // 安全余量覆盖 I/O 延迟与慢硬件上的引擎处理。
  constexpr double SAFETY_MARGIN_SECS = 2.0;
  const auto deadline =
      std::chrono::steady_clock::now() +
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::duration<double>(
          m_engine.GetStreamDelay() + audioframe.duration / DVD_TIME_BASE + SAFETY_MARGIN_SECS));

  const unsigned int total = audioframe.nb_frames - audioframe.framesOut;
  unsigned int frames = total;
  unsigned int offset = audioframe.framesOut;

  do
  {
    const unsigned int copied =
        m_engine.AddData(audioframe.data, offset, frames, offset == 0 ? audioframe.pts : 0);
    offset += copied;
    frames -= copied;
    if (frames == 0)
      break;

    if (copied == 0 && std::chrono::steady_clock::now() >= deadline)
    {
      CLog::LogF(LOGERROR, "CDVDAudio::AddPackets - timeout adding data to renderer");
      break;
    }

    lock.unlock();
    KODI::TIME::Sleep(1ms);
    lock.lock();
  } while (!m_bAbort);

  m_playingPts = audioframe.pts + audioframe.duration - GetDelay();
  m_timeOfPts = m_pClock ? m_pClock->GetAbsoluteClock() : 0.0;

  return total - frames;
}

void CAudioSinkAE::Drain()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (m_bAudioStream)
    m_engine.DrainStream();
}

void CAudioSinkAE::SetVolume(float volume)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  m_engine.SetStreamVolume(volume);
}

void CAudioSinkAE::SetDynamicRangeCompression(long drc)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  // Kodi AudioSinkAE.cpp:174-179
  m_engine.SetStreamAmplification(std::pow(10.0f, static_cast<float>(drc) / 2000.0f));
}

void CAudioSinkAE::Pause()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (m_bAudioStream)
    m_engine.SetStreamPaused(true);
  CLog::LogF(LOGDEBUG, "CDVDAudio::Pause - pausing audio stream");
  m_playingPts = DVD_NOPTS_VALUE;
}

void CAudioSinkAE::Resume()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (m_bAudioStream)
    m_engine.SetStreamPaused(false);
  CLog::LogF(LOGDEBUG, "CDVDAudio::Resume - resume audio stream");
}

double CAudioSinkAE::GetDelay()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  return m_engine.GetStreamDelay() * DVD_TIME_BASE;
}

void CAudioSinkAE::Flush()
{
  m_bAbort = true;

  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (m_bAudioStream)
  {
    m_engine.FlushStream();
    CLog::LogF(LOGDEBUG, "CDVDAudio::Flush - flush audio stream");
  }
  m_playingPts = DVD_NOPTS_VALUE;
  m_syncError = 0.0;
  m_syncErrorTime = 0;
}

void CAudioSinkAE::AbortAddPackets()
{
  m_bAbort = true;
}

bool CAudioSinkAE::IsValidFormat(const DVDAudioFrame& audioframe)
{
  if (!m_bAudioStream)
    return false;

  if (audioframe.passthrough != m_bPassthrough)
    return false;

  if (m_dataFormat != audioframe.format.m_dataFormat ||
      m_sampleRate != audioframe.format.m_sampleRate ||
      m_iBitsPerSample != audioframe.bits_per_sample ||
      m_channelLayout != audioframe.format.m_channelLayout)
    return false;

  // 22.0 AudioSinkAE.cpp:229-232：直通流类型变化也要重建
  if (m_bPassthrough && m_dataType != audioframe.format.m_streamInfo.m_type)
    return false;

  return true;
}

double CAudioSinkAE::GetCacheTime()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (!m_bAudioStream)
    return 0.0;
  return m_engine.GetStreamCacheTime();
}

double CAudioSinkAE::GetCacheTotal()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (!m_bAudioStream)
    return 0.0;
  return m_engine.GetStreamCacheTotal();
}

double CAudioSinkAE::GetMaxDelay()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (!m_bAudioStream)
    return 0.0;
  return m_engine.GetStreamMaxDelay();
}

double CAudioSinkAE::GetPlayingPts()
{
  if (m_playingPts == DVD_NOPTS_VALUE)
    return 0.0;

  // Kodi AudioSinkAE.cpp:275-293：按绝对时钟推进，推进量不超过缓存量
  const double now = m_pClock ? m_pClock->GetAbsoluteClock() : 0.0;
  const double diff = now - m_timeOfPts;
  const double cache = GetCacheTime();
  const double played = diff < cache ? diff : cache;

  m_timeOfPts = now;
  m_playingPts += played;
  return m_playingPts;
}

double CAudioSinkAE::GetSyncError()
{
  return m_syncError;
}

void CAudioSinkAE::SetSyncErrorCorrection(double correction)
{
  m_syncError += correction;
  m_engine.SetStreamSyncAdjust(correction / DVD_TIME_BASE * 1000.0);
}

double CAudioSinkAE::GetResampleRatio()
{
  return m_resampleRatio;
}

double CAudioSinkAE::GetAtempoTempo()
{
  return m_engine.GetStreamSyncStatus().tempo;
}

void CAudioSinkAE::SetSpeed(float speed)
{
  m_engine.SetStreamSpeed(speed);
}

void CAudioSinkAE::SetResampleMode(int mode)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (m_bAudioStream)
    m_engine.SetResampleMode(mode);
}

double CAudioSinkAE::GetClock()
{
  if (m_pClock)
    return (m_pClock->GetClock() + m_pClock->GetVsyncAdjust()) / DVD_TIME_BASE * 1000;
  return 0.0;
}

double CAudioSinkAE::GetClockSpeed()
{
  if (m_pClock)
    return m_pClock->GetClockSpeed();
  return 1.0;
}

bool CAudioSinkAE::ConsumePassthroughFailure()
{
  return m_engine.ConsumePassthroughFailure();
}

// 上游 cores/VideoPlayer/AudioSinkAE.cpp:344-398（#142 S3）。上游通过
// CServiceBroker::GetActiveAE()->SupportsRaw/UsesDtsCoreFallback 查询引擎；本仓引擎是成员 m_engine。
CAEStreamInfo::DataType CAudioSinkAE::GetPassthroughStreamType(AVCodecID codecId,
                                                               int samplerate,
                                                               int profile)
{
  AEAudioFormat format;
  format.m_dataFormat = AE_FMT_RAW;
  format.m_sampleRate = samplerate;
  format.m_streamInfo.m_type = CAEStreamInfo::DataType::STREAM_TYPE_NULL;
  switch (codecId)
  {
    case AV_CODEC_ID_AC3:
      format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_AC3;
      format.m_streamInfo.m_sampleRate = samplerate;
      break;

    case AV_CODEC_ID_EAC3:
      format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_EAC3;
      format.m_streamInfo.m_sampleRate = samplerate;
      break;

    case AV_CODEC_ID_DTS:
      if (profile == AV_PROFILE_DTS_HD_HRA)
        format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_DTSHD;
      else if (profile == AV_PROFILE_DTS_HD_MA || profile == AV_PROFILE_DTS_HD_MA_X ||
               profile == AV_PROFILE_DTS_HD_MA_X_IMAX)
        format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_DTSHD_MA;
      else
        format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_DTSHD_CORE;
      format.m_streamInfo.m_sampleRate = samplerate;
      break;

    case AV_CODEC_ID_TRUEHD:
      format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_TRUEHD;
      format.m_streamInfo.m_sampleRate = samplerate;
      break;

    default:
      format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_NULL;
  }

  bool supports = m_engine.SupportsRaw(format);

  if (!supports && codecId == AV_CODEC_ID_DTS &&
      format.m_streamInfo.m_type != CAEStreamInfo::STREAM_TYPE_DTSHD_CORE &&
      m_engine.UsesDtsCoreFallback())
  {
    format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_DTSHD_CORE;
    supports = m_engine.SupportsRaw(format);
  }

  if (supports)
    return format.m_streamInfo.m_type;
  else
    return CAEStreamInfo::DataType::STREAM_TYPE_NULL;
}
