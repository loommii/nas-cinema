// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers cores/AudioEngine/Sinks/AESinkWASAPI.{h,cpp}（GPL-2.0-or-later），#142 S4。
//
// WASAPI exclusive 直通 sink（IEC61937）。Xbox 上只用于直通（onlyPT → m_onlyPassthrough），
// PCM 仍走 XAudio2（AESinkXAudio）。
// 相对上游的适配：
//   · 基类 IAESink → 本仓契约 IAudioDeviceSink；去掉依赖全局注册表的 Register()/Create()
//   · 补 IsInitialized()（本仓接口要求）；Pause()/Resume() 用 AudioClient Stop/Start 实现
//     （上游 IAESink 无暂停接口，靠引擎停送包；本仓引擎统一调 sink Pause/Resume）
//   · GetLatency() 返回 0（上游 IAESink 默认实现，该 sink 未覆写）
#pragma once

#include "kodi/audio/AESinkFactoryWin.h"
#include "kodi/contracts/Audio.h"

#include <Audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

class CAESinkWASAPI : public IAudioDeviceSink
{
public:
  CAESinkWASAPI();
  ~CAESinkWASAPI() override;

  // 枚举设备能力（设备名/类型/声道/采样率/可接受 PCM 格式与 IEC61937 直通流类型）
  static void EnumerateDevicesEx(AEDeviceInfoList& deviceInfoList, bool force = false);

  // --- IAudioDeviceSink
  bool Initialize(AEAudioFormat& format, std::string& device) override;
  void Deinitialize() override;
  void Drain() override;
  bool IsInitialized() override;
  unsigned int AddPackets(uint8_t** data, unsigned int frames, unsigned int offset) override;
  void GetDelay(AEDelayStatus& status) override;
  double GetCacheTotal() override;
  double GetLatency() override { return 0.0; }
  void Pause() override;
  void Resume() override;

  const char* GetName() const { return "WASAPI"; }

private:
  bool InitializeExclusive(AEAudioFormat& format);
  static void BuildWaveFormatExtensibleIEC61397(AEAudioFormat& format,
                                                WAVEFORMATEXTENSIBLE_IEC61937& wfxex);
  void WriteLastBuffer();

  HANDLE m_needDataEvent{0};
  IAEWASAPIDevice* m_pDevice{nullptr};
  Microsoft::WRL::ComPtr<IAudioClient> m_pAudioClient;
  Microsoft::WRL::ComPtr<IAudioRenderClient> m_pRenderClient;
  Microsoft::WRL::ComPtr<IAudioClock> m_pAudioClock;

  AEAudioFormat m_format{};
  unsigned int m_encodedChannels{0};
  unsigned int m_encodedSampleRate{0};
  CAEChannelInfo m_channelLayout;
  std::string m_device;

  bool m_running{false};
  bool m_initialized{false};
  bool m_isSuspended{false}; // sink is in a suspended state - release audio device
  bool m_isDirty{false};     // sink output failed - needs re-init or new device

  // time between next buffer of data from SoftAE and driver call for data
  double m_avgTimeWaiting{20.0};
  // #144（评审 P1-3）：1100ms 等待拆成 ≤20ms 切片后的累计等待起点（GetTickCount64，0 = 未在等）
  uint64_t m_needDataWaitStart{0};
  double m_sinkLatency{0.0}; // time in seconds of total duration of the two WASAPI buffers

  uint64_t m_sinkFrames{0};
  uint64_t m_clockFreq{0};

  std::vector<uint8_t> m_buffer;
  int m_bufferPtr{0};

  LARGE_INTEGER m_timerFreq{}; // performance counter frequency
};
