// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/AudioSinkAE.{h,cpp}（GPL-2.0-or-later）。
#pragma once

// CDVDAudio：播放控制/音频解码与音频引擎之间的桥（契约里的 IAudioSink）。
// 对应 Kodi AudioSinkAE.cpp，归类 a（原样复制），补丁只有：把 IAEStream 换成 CActiveAE 的单流接口。
//
// 这里有一个容易搞反的点：音频不从 sink 取时钟。
// GetClock()/GetClockSpeed() 是 IAEClockCallback，AE 通过它读 CDVDClock；
// sink 只提供延迟，用来算「耳朵现在听到的是哪个 pts」（GetPlayingPts）。

#include "kodi/audio/ActiveAE.h"
#include "kodi/contracts/Audio.h"
#include "kodi/contracts/Clock.h"
#include "kodi/platform/CriticalSection.h"

#include <atomic>
#include <memory>

class CAudioSinkAE : public IAudioSink
{
public:
  explicit CAudioSinkAE(IAudioEngine& engine, IClock* clock);
  ~CAudioSinkAE() override;

  // --- IAudioSink
  bool Create(const DVDAudioFrame& audioframe, AVCodecID codec, bool needresampler) override;
  void Destroy(bool finish) override;

  unsigned int AddPackets(const DVDAudioFrame& audioframe) override;
  void Drain() override;
  void SetVolume(float volume) override;
  void SetDynamicRangeCompression(long drc) override;

  void Pause() override;
  void Resume() override;

  double GetDelay() override;
  void Flush() override;
  void AbortAddPackets() override;
  bool IsValidFormat(const DVDAudioFrame& audioframe) override;

  double GetCacheTime() override;
  double GetCacheTotal() override;
  double GetMaxDelay() override;

  double GetPlayingPts() override;
  double GetSyncError() override;
  void SetSyncErrorCorrection(double correction) override;
  double GetResampleRatio() override;
  // 自测/诊断：当前 atempo 变速比（1.0 = 原速）。
  double GetAtempoTempo() override;
  void SetSpeed(float speed) override;
  void SetResampleMode(int mode) override;

  double GetClock() override;      // ms（Kodi AudioSinkAE.cpp:319-325）
  double GetClockSpeed() override; // 1.0 = 正常

  // 22.0 AudioSinkAE.cpp:344-398（#142 S3）：按编解码/采样率/profile 判定可用的直通流类型；
  // 返回 STREAM_TYPE_NULL = 不支持（引擎 SupportsRaw 判否或 DTS-HD 无能力且未开 core 兜底）。
  CAEStreamInfo::DataType GetPassthroughStreamType(AVCodecID codecId, int samplerate, int profile);
  // #142 S5：引擎 RAW sink 打开失败（取走并清零）；播放器据此回退 PCM。
  bool ConsumePassthroughFailure();

private:
  CActiveAE& m_engine;
  IClock* m_pClock{nullptr};

  bool m_bAudioStream{false}; // 引擎里是否已开流
  double m_playingPts{DVD_NOPTS_VALUE};
  double m_timeOfPts{0.0};
  double m_syncError{0.0};
  unsigned int m_syncErrorTime{0};
  double m_resampleRatio{1.0};

  CCriticalSection m_critSection;

  AEDataFormat m_dataFormat{AE_FMT_INVALID};
  unsigned int m_sampleRate{0};
  int m_iBitsPerSample{0};
  bool m_bPassthrough{false};
  CAEStreamInfo::DataType m_dataType{CAEStreamInfo::STREAM_TYPE_NULL}; // 22.0：直通流类型（IsValidFormat 用）
  CAEChannelInfo m_channelLayout;
  bool m_bPaused{true};

  std::atomic_bool m_bAbort{false};
};
