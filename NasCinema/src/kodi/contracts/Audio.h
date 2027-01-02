// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。仅声明，无实现。
#pragma once

// 音频侧边界。对应 Kodi：
//   • AEAudioFormat / CAEChannelInfo / CAEStreamInfo  cores/AudioEngine/Utils/{AEAudioFormat,AEStreamInfo}.*
//   • CAEStreamParser                                 cores/AudioEngine/Utils/AEStreamInfo.{h,cpp} → audio/AEStreamInfo.*
//   • DVDAudioFrame                                   DVDCodecs/Audio/DVDAudioCodec.h:27-46
//   • CAudioSinkAE（CDVDAudio）                       cores/VideoPlayer/AudioSinkAE.h
//   • CActiveAE                                       cores/AudioEngine/Engines/ActiveAE/ActiveAE.h
//   • IAEClockCallback                                ActiveAE.cpp:3346-3372 的入参
//
// 【UWP 事实】Kodi 的 windowsstore（UWP/Xbox）构建同时编入 AESinkXAudio 与 AESinkWASAPI
// （AudioEngine/CMakeLists.txt:107-121）。PCM 走 XAudio；Xbox 上 WASAPI 只做直通
// （AESinkWASAPI.cpp onlyPT = Xbox → m_onlyPassthrough），设备的 m_onlyPCM / m_onlyPassthrough
// 由 ActiveAESink 过滤。时钟不从 sink 取：CDVDClock 是主时钟，ActiveAE 通过
// IAEClockCallback 读它，sink 只提供 GetDelay。

#include <cstdint>
#include <string>
#include <vector>

#include "Clock.h"

extern "C" {
#include <libavcodec/avcodec.h>
}

// 采样格式：与上游 AEChannelData.h 的 AEDataFormat 完全同序同值（#142 S4：WASAPI sink 枚举
// 从 AE_FMT_FLOAT 向下遍历格式、按区间判断 S24 容器，顺序必须与上游一致）。
enum AEDataFormat
{
  AE_FMT_INVALID = -1,

  AE_FMT_U8,

  AE_FMT_S16BE,
  AE_FMT_S16LE,
  AE_FMT_S16NE,

  AE_FMT_S32BE,
  AE_FMT_S32LE,
  AE_FMT_S32NE,

  AE_FMT_S24BE4,
  AE_FMT_S24LE4,
  AE_FMT_S24NE4,    // 24 bits in lower 3 bytes
  AE_FMT_S24NE4MSB, // S32 with bits_per_sample < 32

  AE_FMT_S24BE3,
  AE_FMT_S24LE3,
  AE_FMT_S24NE3, /* S24 in 3 bytes */

  AE_FMT_DOUBLE,
  AE_FMT_FLOAT,

  // Bitstream
  AE_FMT_RAW,

  /* planar formats */
  AE_FMT_U8P,
  AE_FMT_S16NEP,
  AE_FMT_S32NEP,
  AE_FMT_S24NE4P,
  AE_FMT_S24NE4MSBP,
  AE_FMT_S24NE3P,
  AE_FMT_DOUBLEP,
  AE_FMT_FLOATP,

  AE_FMT_MAX
};

// 声道标识（对齐上游 AEChannelData.h 全集；Downmix/编码器声道布局映射用得到全部通道名）
enum AEChannel
{
  AE_CH_NULL = -1,
  AE_CH_RAW,
  AE_CH_FL, AE_CH_FR, AE_CH_FC, AE_CH_LFE, AE_CH_BL, AE_CH_BR, AE_CH_FLOC,
  AE_CH_FROC, AE_CH_BC, AE_CH_SL, AE_CH_SR, AE_CH_TFL, AE_CH_TFR, AE_CH_TFC,
  AE_CH_TC, AE_CH_TBL, AE_CH_TBR, AE_CH_TBC, AE_CH_BLOC, AE_CH_BROC,

  /* p16v devices */
  AE_CH_UNKNOWN1, AE_CH_UNKNOWN2, AE_CH_UNKNOWN3, AE_CH_UNKNOWN4,
  AE_CH_UNKNOWN5, AE_CH_UNKNOWN6, AE_CH_UNKNOWN7, AE_CH_UNKNOWN8,
  AE_CH_UNKNOWN9, AE_CH_UNKNOWN10, AE_CH_UNKNOWN11, AE_CH_UNKNOWN12,
  AE_CH_UNKNOWN13, AE_CH_UNKNOWN14, AE_CH_UNKNOWN15, AE_CH_UNKNOWN16,
  AE_CH_UNKNOWN17, AE_CH_UNKNOWN18, AE_CH_UNKNOWN19, AE_CH_UNKNOWN20,
  AE_CH_UNKNOWN21, AE_CH_UNKNOWN22, AE_CH_UNKNOWN23, AE_CH_UNKNOWN24,
  AE_CH_UNKNOWN25, AE_CH_UNKNOWN26, AE_CH_UNKNOWN27, AE_CH_UNKNOWN28,
  AE_CH_UNKNOWN29, AE_CH_UNKNOWN30, AE_CH_UNKNOWN31, AE_CH_UNKNOWN32,
  AE_CH_UNKNOWN33, AE_CH_UNKNOWN34, AE_CH_UNKNOWN35, AE_CH_UNKNOWN36,
  AE_CH_UNKNOWN37, AE_CH_UNKNOWN38, AE_CH_UNKNOWN39, AE_CH_UNKNOWN40,
  AE_CH_UNKNOWN41, AE_CH_UNKNOWN42, AE_CH_UNKNOWN43, AE_CH_UNKNOWN44,
  AE_CH_UNKNOWN45, AE_CH_UNKNOWN46, AE_CH_UNKNOWN47, AE_CH_UNKNOWN48,
  AE_CH_UNKNOWN49, AE_CH_UNKNOWN50, AE_CH_UNKNOWN51, AE_CH_UNKNOWN52,
  AE_CH_UNKNOWN53, AE_CH_UNKNOWN54, AE_CH_UNKNOWN55, AE_CH_UNKNOWN56,
  AE_CH_UNKNOWN57, AE_CH_UNKNOWN58, AE_CH_UNKNOWN59, AE_CH_UNKNOWN60,
  AE_CH_UNKNOWN61, AE_CH_UNKNOWN62, AE_CH_UNKNOWN63, AE_CH_UNKNOWN64,

  AE_CH_MAX
};

class CAEChannelInfo
{
public:
  CAEChannelInfo();
  explicit CAEChannelInfo(AEChannel channel);
  explicit CAEChannelInfo(const AEChannel* rhs); // 上游 AEChannelInfo.h：null 结尾列表
  unsigned int Count() const;
  void Reset();
  AEChannel operator[](unsigned int index) const;
  bool operator==(const CAEChannelInfo& rhs) const;
  bool operator!=(const CAEChannelInfo& rhs) const;
  operator std::string() const; // 上游 AEChannelInfo.h：日志/WASAPI 调试输出用

  // #142：直通/编码器路径需要的上游方法（AEChannelInfo.cpp 逐条移植）
  CAEChannelInfo& operator+=(const AEChannel& rhs);
  CAEChannelInfo& operator-=(const AEChannel& rhs);
  bool HasChannel(AEChannel ch) const;
  bool IsChannelValid(unsigned int pos) const;
  bool IsLayoutValid() const;
  int BestMatch(const std::vector<CAEChannelInfo>& dsts, int* score = nullptr) const;
  void ResolveChannels(const CAEChannelInfo& rhs);
  void AddMissingChannels(const CAEChannelInfo& rhs);
  static const char* GetChName(AEChannel ch);

  // 成员内联在对象里：CAEChannelInfo 按值存在于 AEAudioFormat / DVDAudioFrame 中并被反复拷贝，
  // 「按对象地址索引的外部状态表」在拷贝后就会失效（Count() 变 0）。与 CCriticalSection/EndTime 同类。
  unsigned int m_channelCount{0};
  AEChannel m_channels[AE_CH_MAX]{AE_CH_NULL};
};

// 直通流参数。对齐上游 AudioEngine/Utils/AEStreamInfo.h（#142）：枚举与字段全量，
// GetDuration 单位是毫秒（上游同）。实现见 audio/AudioFormat.cpp。
class CAEStreamInfo
{
public:
  double GetDuration() const;
  bool operator==(const CAEStreamInfo& info) const;

  enum DataType
  {
    STREAM_TYPE_NULL,
    STREAM_TYPE_AC3,
    STREAM_TYPE_DTS_512,
    STREAM_TYPE_DTS_1024,
    STREAM_TYPE_DTS_2048,
    STREAM_TYPE_DTSHD,
    STREAM_TYPE_DTSHD_CORE,
    STREAM_TYPE_EAC3,
    STREAM_TYPE_MLP,
    STREAM_TYPE_TRUEHD,
    STREAM_TYPE_DTSHD_MA
  };
  DataType m_type = STREAM_TYPE_NULL;
  unsigned int m_sampleRate{0};
  unsigned int m_channels{0};
  bool m_dataIsLE{true};
  unsigned int m_dtsPeriod{0};
  unsigned int m_repeat{0};
  unsigned int m_frameSize{0};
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
