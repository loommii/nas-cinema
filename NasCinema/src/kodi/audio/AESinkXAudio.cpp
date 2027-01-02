// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/AudioEngine/Sinks/AESinkXAudio.cpp（GPL-2.0-or-later）。
//
// 保留：XAudio2 的 voice 结构、20 ms 端点缓冲（`sampleRate * 0.02`，AESinkXAudio.cpp:826）、
//       XAUDIO_BUFFERS_IN_QUEUE = 2（:43）、GetDelay = (m_sinkFrames − SamplesPlayed)/rate（:190-208）、
//       GetLatency 用 XAUDIO2_PERFORMANCE_DATA（:218-227）。
// 剪掉：设备枚举（MMDevice/X3DAudio/XAPO）、编码直通、USB 设备特判。
// 偏离：AddPackets 队列满时返回 0 而不是阻塞（见头文件说明）。
// 22.0 评估（#138 S7）：本文件是自研 UWP 精简版（固定 48k float、设备默认声道、2 个常驻
// 池化缓冲、无按包堆分配），上游 22.0 的 KXAudio2Create 动态加载 / 采样率协商 / 设备探测缓存 /
// BuildXAudio2Buffer + EOS 包等待（Drain 靠 StreamEnd 重置 SamplesPlayed）都不适用；
// 我们的 Drain 等 m_framesInBuffers 归零、Deinitialize 由 DestroyVoice 同步收尾，计数器在
// Deinitialize 清零，不存在上游要解决的 SamplesPlayed 残留与堆缓冲泄漏问题。

#include "kodi/audio/AESinkXAudio.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/platform/TimeUtils.h"

#include <windows.h>
#include <xaudio2.h>
#pragma comment(lib, "xaudio2.lib")

#include <algorithm>
#include <cstring>
#include <memory>

// windows.h 的 min/max 宏会打断 std::min/std::max
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

namespace
{
// 与 Kodi 相同的两个常量
constexpr unsigned int XAUDIO_BUFFERS_IN_QUEUE = 2;
constexpr double kBufferSeconds = 0.02; // AESinkXAudio.cpp:826

// 标准声道布局（与 av_channel_layout_default 对 1/2/6/8 声道的排布一致）。
// sink 按设备声道数建 voice，所以需要自己把布局落到 CAEChannelInfo 里交给 AE 做下混。
AEChannel ChannelForIndex(int index, int count)
{
  static const AEChannel mono[] = {AE_CH_FC};
  static const AEChannel stereo[] = {AE_CH_FL, AE_CH_FR};
  static const AEChannel surround[] = {AE_CH_FL,  AE_CH_FR, AE_CH_FC,  AE_CH_LFE,
                                       AE_CH_BL,  AE_CH_BR, AE_CH_SL,  AE_CH_SR};
  if (count <= 1)
    return mono[0];
  if (count == 2)
    return stereo[index & 1];
  return surround[index % 8];
}

int BytesPerSample(AEDataFormat format)
{
  switch (format)
  {
    case AE_FMT_U8:
      return 1;
    case AE_FMT_S16LE:
    case AE_FMT_S16BE:
    case AE_FMT_S16NE:
      return 2;
    case AE_FMT_S32LE:
    case AE_FMT_S32BE:
    case AE_FMT_S32NE:
    case AE_FMT_FLOAT:
      return 4;
    case AE_FMT_DOUBLE:
      return 8;
    default:
      return 0;
  }
}
} // namespace

// 每个提交给 voice 的缓冲：数据 + XAUDIO2_BUFFER 描述
struct CAESinkXAudio::DeviceBuffer
{
  std::vector<uint8_t> data;
  XAUDIO2_BUFFER xbuffer{};
  std::atomic<bool> inUse{false};
};

// XAudio2 的 voice 回调线程：只标记空闲 + SetEvent，不碰缓冲内容（任务要求）
struct CAESinkXAudio::VoiceCallback : public IXAudio2VoiceCallback
{
  explicit VoiceCallback(CAESinkXAudio* sink) : m_sink(sink) {}

  void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) override {}
  void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {}
  void STDMETHODCALLTYPE OnStreamEnd() override {}
  void STDMETHODCALLTYPE OnBufferStart(void*) override {}
  void STDMETHODCALLTYPE OnBufferEnd(void* context) override { m_sink->OnBufferEnd(context); }
  void STDMETHODCALLTYPE OnLoopEnd(void*) override {}
  void STDMETHODCALLTYPE OnVoiceError(void*, HRESULT) override {}

private:
  CAESinkXAudio* m_sink;
};

std::atomic<int> CAESinkXAudio::s_preferredChannels{0};

void CAESinkXAudio::SetPreferredChannels(int channels)
{
  s_preferredChannels.store(channels == 2 ? 2 : 0);
}

CAESinkXAudio::CAESinkXAudio() = default;

CAESinkXAudio::~CAESinkXAudio()
{
  Deinitialize();

  if (m_bufferEndEvent)
  {
    CloseHandle(static_cast<HANDLE>(m_bufferEndEvent));
    m_bufferEndEvent = nullptr;
  }

  if (m_xAudio2)
  {
    m_xAudio2->Release();
    m_xAudio2 = nullptr;
  }
}

bool CAESinkXAudio::Initialize(AEAudioFormat& format, std::string& /*device*/)
{
  if (m_initialized)
    return true;

  // XAudio2 需要 COM。UWP 的主线程由框架预先初始化，但音频引擎线程是我们自己起的
  // std::thread —— Kodi 的 AESinkXAudio 假定已在 COM 线程里，这里必须自己补一次，
  // 否则 CreateMasteringVoice 返回 0x800401f0 CO_E_NOTINITIALIZED（桌面自测实测）。
  if (!m_comInitialized)
  {
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hrCom))
      m_comInitialized = true;
    else if (hrCom != RPC_E_CHANGED_MODE)
    {
      CLog::LogF(LOGERROR, "AESinkXAudio: CoInitializeEx failed (0x{:x})", static_cast<unsigned>(hrCom));
      return false;
    }
  }

  if (!m_xAudio2)
  {
    const HRESULT hrX = XAudio2Create(&m_xAudio2, 0, XAUDIO2_DEFAULT_PROCESSOR);
    if (FAILED(hrX))
    {
      CLog::LogF(LOGERROR, "AESinkXAudio: XAudio2Create failed (0x{:x})", static_cast<unsigned>(hrX));
      m_xAudio2 = nullptr;
      return false;
    }
  }

  // 只做 PCM float（B 方案），采样率固定 48 kHz。
  format.m_dataFormat = AE_FMT_FLOAT;
  format.m_sampleRate = 48000;

  // 声道数由设备决定，不是由片源决定：Kodi 里也是 sink 报设备格式、AE 再把流重采样/下混过去。
  // 原来直接把片源的 6ch 当 sink 格式，立体声设备上 XAudio2 不会自动下混（要么建 voice 失败，
  // 要么 6ch 数据按 2ch 播 → 时间轴按 1/3 走，正好是「线性漂移」那种比例）。
  // issue #130：「立体声」档在全局偏好里存 2，强制 master voice 建 2ch，AE 负责下混。
  const int preferred = m_overrideDeviceChannels > 0 ? m_overrideDeviceChannels
                                                      : s_preferredChannels.load();
  const UINT32 requestedChannels = preferred > 0 ? static_cast<UINT32>(preferred) : 0; // 0 = 设备默认

  HRESULT hr = m_xAudio2->CreateMasteringVoice(&m_masterVoice, requestedChannels,
                                               format.m_sampleRate, 0, nullptr, nullptr,
                                               AudioCategory_Media);
  if (FAILED(hr))
  {
    CLog::LogF(LOGERROR, "AESinkXAudio: CreateMasteringVoice failed (0x{:x})",
               static_cast<unsigned>(hr));
    DestroyVoices();
    return false;
  }

  XAUDIO2_VOICE_DETAILS voiceDetails = {};
  m_masterVoice->GetVoiceDetails(&voiceDetails);
  int channels = static_cast<int>(voiceDetails.InputChannels);
  if (channels < 1)
    channels = 2;
  if (channels > AE_CH_MAX)
    channels = AE_CH_MAX;

  format.m_channelLayout.Reset();
  format.m_channelLayout.m_channelCount = static_cast<unsigned int>(channels);
  for (int i = 0; i < channels; i++)
    format.m_channelLayout.m_channels[i] = ChannelForIndex(i, channels);

  const int bytesPerSample = BytesPerSample(format.m_dataFormat);
  format.m_frameSize = static_cast<unsigned int>(channels * bytesPerSample);
  format.m_frames = static_cast<unsigned int>(format.m_sampleRate * kBufferSeconds);

  CLog::LogF(LOGINFO, "AESinkXAudio: device format {} ch @ {} Hz (requested {} ch)", channels,
             format.m_sampleRate, preferred > 0 ? preferred : -1);

  WAVEFORMATEX wfx = {};
  wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
  wfx.nChannels = static_cast<WORD>(channels);
  wfx.nSamplesPerSec = format.m_sampleRate;
  wfx.wBitsPerSample = static_cast<WORD>(bytesPerSample * 8);
  wfx.nBlockAlign = static_cast<WORD>(format.m_frameSize);
  wfx.nAvgBytesPerSec = format.m_sampleRate * format.m_frameSize;
  wfx.cbSize = 0;

  m_callback = new VoiceCallback(this);

  hr = m_xAudio2->CreateSourceVoice(&m_sourceVoice, &wfx, 0, XAUDIO2_DEFAULT_FREQ_RATIO, m_callback,
                                    nullptr, nullptr);
  if (FAILED(hr))
  {
    CLog::LogF(LOGERROR, "AESinkXAudio: CreateSourceVoice failed (0x{:x})", static_cast<unsigned>(hr));
    DestroyVoices();
    return false;
  }

  if (!m_bufferEndEvent)
    m_bufferEndEvent = CreateEventEx(nullptr, nullptr, 0, EVENT_MODIFY_STATE | SYNCHRONIZE);

  m_buffers.clear();
  for (unsigned int i = 0; i < XAUDIO_BUFFERS_IN_QUEUE; i++)
  {
    auto* buffer = new DeviceBuffer();
    buffer->data.resize(format.m_frames * format.m_frameSize);
    m_buffers.push_back(buffer);
  }
  m_freeBuffers = static_cast<int>(m_buffers.size());

  m_format = format;
  m_sinkFrames = 0;
  m_framesInBuffers = 0;
  m_abort = false;
  m_running = false;
  m_initialized = true;

  CLog::LogF(LOGINFO, "AESinkXAudio: initialized {} ch / {} Hz / {} frames per buffer", channels,
             format.m_sampleRate, format.m_frames);
  return true;
}

void CAESinkXAudio::DestroyVoices()
{
  if (m_sourceVoice)
  {
    m_sourceVoice->Stop(0);
    m_sourceVoice->FlushSourceBuffers();
    m_sourceVoice->DestroyVoice();
    m_sourceVoice = nullptr;
  }
  if (m_masterVoice)
  {
    m_masterVoice->DestroyVoice();
    m_masterVoice = nullptr;
  }
  if (m_callback)
  {
    delete m_callback;
    m_callback = nullptr;
  }
}

void CAESinkXAudio::Deinitialize()
{
  if (!m_initialized)
    return;

  m_abort = true;
  m_running = false;

  DestroyVoices();

  for (auto* buffer : m_buffers)
    delete buffer;
  m_buffers.clear();

  m_initialized = false;
  m_framesInBuffers = 0;
  m_sinkFrames = 0;

  if (m_comInitialized)
  {
    CoUninitialize();
    m_comInitialized = false;
  }
}

bool CAESinkXAudio::IsInitialized()
{
  return m_initialized;
}

void CAESinkXAudio::OnBufferEnd(void* context)
{
  auto* buffer = static_cast<DeviceBuffer*>(context);
  if (buffer)
  {
    buffer->inUse = false;
    m_framesInBuffers -= static_cast<int64_t>(buffer->xbuffer.AudioBytes / m_format.m_frameSize);
    m_freeBuffers++;
  }

  if (m_bufferEndEvent)
    SetEvent(static_cast<HANDLE>(m_bufferEndEvent));
}

unsigned int CAESinkXAudio::AddPackets(uint8_t** data, unsigned int frames, unsigned int offset)
{
  if (!m_initialized || !m_sourceVoice || !data || !data[0])
    return 0;

  DeviceBuffer* buffer = nullptr;
  for (auto* candidate : m_buffers)
  {
    if (!candidate->inUse)
    {
      buffer = candidate;
      break;
    }
  }

  if (!buffer)
    return 0; // 队列满：由引擎线程稍后重试（不阻塞）

  const unsigned int capacity = m_format.m_frames;
  const unsigned int toCopy = std::min(frames, capacity);
  const size_t bytes = static_cast<size_t>(toCopy) * m_format.m_frameSize;

  std::memcpy(buffer->data.data(), data[0] + static_cast<size_t>(offset) * m_format.m_frameSize,
              bytes);

  buffer->xbuffer = {};
  buffer->xbuffer.AudioBytes = static_cast<UINT32>(bytes);
  buffer->xbuffer.pAudioData = buffer->data.data();
  buffer->xbuffer.pContext = buffer;
  buffer->xbuffer.Flags = 0;

  if (FAILED(m_sourceVoice->SubmitSourceBuffer(&buffer->xbuffer)))
  {
    CLog::LogF(LOGERROR, "AESinkXAudio::AddPackets - SubmitSourceBuffer failed");
    return 0;
  }

  buffer->inUse = true;
  m_freeBuffers--;
  m_sinkFrames += toCopy;
  m_framesInBuffers += toCopy;

  if (!m_running)
  {
    if (FAILED(m_sourceVoice->Start(0, XAUDIO2_COMMIT_NOW)))
    {
      CLog::LogF(LOGERROR, "AESinkXAudio::AddPackets - Start failed");
      return 0;
    }
    m_running = true;
  }

  return toCopy;
}

void CAESinkXAudio::GetDelay(AEDelayStatus& status)
{
  if (!m_initialized || !m_sourceVoice)
  {
    status.SetDelay(0.0);
    return;
  }

  XAUDIO2_VOICE_STATE state = {};
  m_sourceVoice->GetState(&state, 0);

  // 与 Kodi 相同：已提交帧数 − 硬件已播帧数（AESinkXAudio.cpp:190-208）
  const double delay =
      static_cast<double>(m_sinkFrames.load() - state.SamplesPlayed) / m_format.m_sampleRate;
  status.SetDelay(std::max(0.0, delay));
}

double CAESinkXAudio::GetCacheTotal()
{
  if (!m_initialized)
    return 0.0;
  return XAUDIO_BUFFERS_IN_QUEUE * m_format.m_frames / static_cast<double>(m_format.m_sampleRate);
}

double CAESinkXAudio::GetLatency()
{
  if (!m_initialized || !m_xAudio2)
    return 0.0;

  XAUDIO2_PERFORMANCE_DATA perfData = {};
  m_xAudio2->GetPerformanceData(&perfData);
  return perfData.CurrentLatencyInSamples / static_cast<double>(m_format.m_sampleRate);
}

void CAESinkXAudio::Drain()
{
  if (!m_initialized || !m_sourceVoice)
    return;

  XbmcThreads::EndTime<> timeout(std::chrono::milliseconds(2000));
  while (m_framesInBuffers > 0 && !timeout.IsTimePast() && !m_abort)
  {
    if (m_bufferEndEvent)
      WaitForSingleObject(static_cast<HANDLE>(m_bufferEndEvent), 20);
    else
      KODI::TIME::Sleep(std::chrono::milliseconds(5));
  }
}

int64_t CAESinkXAudio::GetPlayedFrames()
{
  if (!m_initialized || !m_sourceVoice)
    return 0;

  XAUDIO2_VOICE_STATE state = {};
  m_sourceVoice->GetState(&state, 0);
  return static_cast<int64_t>(state.SamplesPlayed);
}

void CAESinkXAudio::Pause()
{
  if (m_sourceVoice && m_running)
    m_sourceVoice->Stop(0);
  m_running = false;
}

void CAESinkXAudio::Resume()
{
  if (m_sourceVoice && !m_running)
  {
    m_sourceVoice->Start(0, XAUDIO2_COMMIT_NOW);
    m_running = true;
  }
}
