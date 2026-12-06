// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。仅声明，无实现。
#pragma once

// 音频侧边界。对应 Kodi：
//   • AEAudioFormat / CAEChannelInfo / CAEStreamInfo  cores/AudioEngine/Utils/AEAudioFormat.h 等
//   • DVDAudioFrame                                   DVDCodecs/Audio/DVDAudioCodec.h:27-46
//   • CAudioSinkAE（CDVDAudio）                       cores/VideoPlayer/AudioSinkAE.h
//   • CActiveAE                                       cores/AudioEngine/Engines/ActiveAE/ActiveAE.h
//   • IAEClockCallback                                ActiveAE.cpp:3346-3372 的入参
//
// 【UWP 事实】Kodi 的 UWP 构建只编 AESinkXAudio（XAudio2）：
// cores/AudioEngine/CMakeLists.txt:106-120。时钟不从 sink 取：
// CDVDClock 是主时钟，ActiveAE 通过 IAEClockCallback 读它，sink 只提供 GetDelay。

#include <cstdint>
#include <string>

#include "Clock.h"

extern "C" {
#include <libavcodec/avcodec.h>
}

// 采样格式（AEAudioFormat.h 的 AEDataFormat 子集）
enum AEDataFormat
{
  AE_FMT_INVALID = -1,
  AE_FMT_U8 = 0,
  AE_FMT_S16LE,
  AE_FMT_S16BE,
  AE_FMT_S16NE,
  AE_FMT_S32LE,
  AE_FMT_S32BE,
  AE_FMT_S32NE,
  AE_FMT_FLOAT,
  AE_FMT_DOUBLE,
};

// 声道标识（AEChannelInfo）子集：只保留 2.0/5.1/7.1 需要的
enum AEChannel
{
  AE_CH_NULL = -1,
  AE_CH_RAW,
  AE_CH_FL,
  AE_CH_FR,
  AE_CH_FC,
  AE_CH_LFE,
  AE_CH_BL,
  AE_CH_BR,
  AE_CH_SL,
  AE_CH_SR,
  AE_CH_MAX
};

class CAEChannelInfo
{
public:
  CAEChannelInfo();
  explicit CAEChannelInfo(AEChannel channel);
  unsigned int Count() const;
  void Reset();
  AEChannel operator[](unsigned int index) const;
  bool operator==(const CAEChannelInfo& rhs) const;
  bool operator!=(const CAEChannelInfo& rhs) const;

  // 成员内联在对象里：CAEChannelInfo 按值存在于 AEAudioFormat / DVDAudioFrame 中并被反复拷贝，
  // 「按对象地址索引的外部状态表」在拷贝后就会失效（Count() 变 0）。与 CCriticalSection/EndTime 同类。
  unsigned int m_channelCount{0};
  AEChannel m_channels[AE_CH_MAX]{AE_CH_NULL};
};

// 直通参数（不做直通，字段保留以免 AudioSink 接口返工）
class CAEStreamInfo
{
public:
  enum DataType
  {
    TYPE_INVALID = 0,
    TYPE_RAW,
    TYPE_AC3,
    TYPE_EAC3,
    TYPE_TRUEHD,
    TYPE_DTS,
    TYPE_DTSHD,
  };
  DataType m_type{TYPE_INVALID};
  double GetDuration() const;
};

// AEAudioFormat.h（字段名与 Kodi 一致）
class AEAudioFormat
{
public:
  AEDataFormat m_dataFormat{AE_FMT_INVALID};
  unsigned int m_sampleRate{0};
  CAEChannelInfo m_channelLayout;
  unsigned int m_frames{0};    // 每个 sink 周期的帧数
  unsigned int m_frameSize{0}; // 每帧字节数
  CAEStreamInfo m_streamInfo;

  bool operator==(const AEAudioFormat& fmt) const;
};

// DVDAudioCodec.h:27-46
struct DVDAudioFrame
{
  uint8_t* data[16];
  double pts;
  bool hasTimestamp;
  double duration;
  unsigned int nb_frames;
  unsigned int framesOut;
  unsigned int framesize;
  unsigned int planes;

  AEAudioFormat format;
  int bits_per_sample;
  bool passthrough;
  int audio_service_type;
  int matrix_encoding;
  int profile;
  bool hasDownmix;
  double centerMixLevel;
};

// core/AudioEngine 的延迟状态（ActiveAE 内部 AEDelayStatus 的最小子集）
class AEDelayStatus
{
public:
  void SetDelay(double delay);
  double GetDelay() const;

private:
  double m_delay{0.0};
};

// 音频流同步状态（AESyncInfo）：起播/静音/纠偏/已同步
class CAESyncInfo
{
public:
  enum AESyncState
  {
    SYNC_OFF = 0,
    SYNC_START,
    SYNC_MUTE,
    SYNC_ADJUST,
    SYNC_INSYNC,
  };
};

// 对应 AudioSinkAE.h 的 CDVDAudio（player 与 AE 之间的桥）
class IAudioSink
{
public:
  virtual ~IAudioSink() = default;

  virtual bool Create(const DVDAudioFrame& audioframe, AVCodecID codec, bool needresampler) = 0;
  virtual void Destroy(bool finish) = 0;

  virtual unsigned int AddPackets(const DVDAudioFrame& audioframe) = 0;
  virtual void Drain() = 0;
  virtual void SetVolume(float volume) = 0;
  virtual void SetDynamicRangeCompression(long drc) = 0;

  virtual void Pause() = 0;
  virtual void Resume() = 0;

  virtual double GetDelay() = 0;
  virtual void Flush() = 0;
  virtual void AbortAddPackets() = 0;
  virtual bool IsValidFormat(const DVDAudioFrame& audioframe) = 0;

  virtual double GetCacheTime() = 0;
  virtual double GetCacheTotal() = 0;
  virtual double GetMaxDelay() = 0;

  virtual double GetPlayingPts() = 0;   // 耳朵正在听的那个 pts
  virtual double GetSyncError() = 0;
  virtual void SetSyncErrorCorrection(double correction) = 0;
  virtual double GetResampleRatio() = 0;
  // 当前 atempo 变速比（1.0 = 原速）。倍速播放时等于用户选的倍速；自测/诊断用。
  virtual double GetAtempoTempo() { return 1.0; }
  // 用户选择的倍速（1.0 = 原速）。与 rr 的纠偏职责分开：
  //   倍速 → atempo（保持音调）；纠偏 → swr（swr_set_compensation）。
  // Kodi 把两者混在 CalcResampleRatio 的 rr 里再按阈值分流；本工程显式拆开，
  // 因为混在一起时 seek 后的纠偏会被当成倍速（2.0x 变 2.5x、0.47x 这类）。
  virtual void SetSpeed(float speed) {}
  virtual void SetResampleMode(int mode) = 0;

  virtual double GetClock() = 0;      // ms
  virtual double GetClockSpeed() = 0; // 1.0 = 正常
};

// 对应 ActiveAE 的对外接口（只列播放需要的）
class IAudioEngine
{
public:
  virtual ~IAudioEngine() = default;

  virtual bool Initialize() = 0;
  virtual void Shutdown() = 0;
  virtual bool IsSuspended() = 0;

  // clock 非空时 AE 会读它做 A/V 同步（ActiveAE.cpp:3346-3372）
  virtual IAudioSink* MakeSink(IClock* clock) = 0;

  virtual void KeepConfiguration(unsigned int millis) = 0;
};

// sink（XAudio2）只承担「把 PCM 送进硬件 + 报延迟」。
// 对应 cores/AudioEngine/Interfaces/AESink.h
class IAudioDeviceSink
{
public:
  virtual ~IAudioDeviceSink() = default;

  virtual bool Initialize(AEAudioFormat& format, std::string& device) = 0;
  virtual void Deinitialize() = 0;
  virtual void Drain() = 0;
  virtual bool IsInitialized() = 0;

  virtual unsigned int AddPackets(uint8_t** data, unsigned int frames, unsigned int offset) = 0;
  virtual void GetDelay(AEDelayStatus& status) = 0;
  virtual double GetCacheTotal() = 0;
  virtual double GetLatency() = 0;
  virtual void Pause() = 0;
  virtual void Resume() = 0;
};
