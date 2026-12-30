// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/AudioEngine/Sinks/AESinkXAudio.{h,cpp}（GPL-2.0-or-later）。
#pragma once

// UWP/Xbox 上唯一的音频设备 sink（Kodi 的 cores/AudioEngine/CMakeLists.txt 里，
// windowsstore 分支只编这个）。它只负责把 PCM 送进 XAudio2 并报延迟，不参与同步：
// 时钟是 CDVDClock，延迟只用来算「耳朵现在听到的 pts」。
//
// 与 Kodi 的偏离（一处）：Kodi 的 AddPackets 在队列满时阻塞等 OnBufferEnd 事件；
// 这里队列满返回 0，由引擎线程 1ms 后重试 —— voice 回调里只做 SetEvent，
// 不参与等待（任务要求「回调里只 memcpy」）。

#include "kodi/contracts/Audio.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

struct IXAudio2;
struct IXAudio2MasteringVoice;
struct IXAudio2SourceVoice;

class CAESinkXAudio : public IAudioDeviceSink
{
public:
  CAESinkXAudio();
  ~CAESinkXAudio() override;

  bool Initialize(AEAudioFormat& format, std::string& device) override;
  void Deinitialize() override;
  void Drain() override;
  bool IsInitialized() override;

  unsigned int AddPackets(uint8_t** data, unsigned int frames, unsigned int offset) override;
  void GetDelay(AEDelayStatus& status) override;
  double GetCacheTotal() override;
  double GetLatency() override;
  void Pause() override;
  void Resume() override;

  // 自测/诊断用：设备已经播出去的帧数（XAUDIO2_VOICE_STATE.SamplesPlayed）
  int64_t GetPlayedFrames();

  // 自测用：把「设备声道数」强行改成指定值，用来在 6ch 设备上模拟立体声输出。
  // 0 = 跟随设备默认。优先级高于全局声道设置。
  void SetDeviceChannelsForTest(int channels) { m_overrideDeviceChannels = channels; }

  // issue #130：全局声道设置（官方「高级 → 声道」两档）。
  // 0 = 环绕声（跟随设备声道数）/ 2 = 立体声（强制 2ch，由 AE 把片源下混）。
  // 只在 Initialize 时读取，改值后须重开播放让 voice 按新声道数重建。
  static void SetPreferredChannels(int channels);

private:
  struct DeviceBuffer;
  struct VoiceCallback;

  void OnBufferEnd(void* context);
  void DestroyVoices();

  IXAudio2* m_xAudio2{nullptr};
  IXAudio2MasteringVoice* m_masterVoice{nullptr};
  IXAudio2SourceVoice* m_sourceVoice{nullptr};
  VoiceCallback* m_callback{nullptr};

  AEAudioFormat m_format;
  std::atomic<bool> m_initialized{false};
  std::atomic<bool> m_running{false};
  std::atomic<bool> m_abort{false};
  std::atomic<int64_t> m_sinkFrames{0};      // 已提交给 voice 的帧数（累计）
  std::atomic<int64_t> m_framesInBuffers{0}; // 还在 voice 队列里的帧数
  std::vector<DeviceBuffer*> m_buffers;      // 固定 2 个（与 Kodi 的 XAUDIO_BUFFERS_IN_QUEUE 一致）
  std::atomic<int> m_freeBuffers{0};
  int m_overrideDeviceChannels{0};
  static std::atomic<int> s_preferredChannels;
  bool m_comInitialized{false}; // 本线程是否由我们做了 CoInitializeEx（见 .cpp）
  void* m_bufferEndEvent{nullptr};
};
