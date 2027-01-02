// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/VideoPlayerAudio.{h,cpp}（GPL-2.0-or-later）。
// 22.0 对齐（#138 S5b）：构造增 messageQueueTimeSize（队列数据/时间窗按它算）、UpdatePlayerInfo 上报 ProcessInfo。
#pragma once

// 音频流线程：收包 → 解码 → 交给 CDVDAudio（音频引擎）→ 起播/同步状态推进。
// 对应 Kodi VideoPlayerAudio.h（144 行的头），归类 b。
//
// #142 S3：直通（passthrough）已接回——GetPassthroughStreamType / SwitchCodecIfNeeded /
// NeedPassthrough / SetSyncType(bool) / info.passthrough 按上游 22.0 恢复。
// #142 S5：直通 sink 打开失败回退 PCM（官方 1206 fallback 等价）；倍速 ≠ 1.0 强制关闭直通
// （官方 TrimPlayerView case 22），回 1.0 恢复；均通过 SwitchCodecIfNeeded 原地换码器。
// 剪裁（同表）：
//   · ID3/遥测、CProcessInfo 的 CDataCacheCore 统计项
//   · downmix 的矩阵与音量计算（没有混音路径，单流直出）
// 保留：包队列（22.0：按 messageQueueTimeSize 算，默认 8 s → 18 MB）、Process/ProcessDecoderOutput、SetSyncType、SYNC_DISCON/SYNC_RESAMPLE 两条纠偏路径

#include "kodi/audio/ActiveAE.h"
#include "kodi/audio/AudioSinkAE.h"
#include "kodi/contracts/Audio.h"
#include "kodi/contracts/Clock.h"
#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Platform.h"
#include "kodi/contracts/VideoCodec.h"
#include "kodi/platform/DVDMessageQueue.h"
#include "kodi/platform/Thread.h"
#include "kodi/player/BitstreamStats.h"
#include "kodi/player/IVideoPlayer.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

class CProcessInfo;

class CVideoPlayerAudio : public CThread, public IDVDStreamPlayerAudio
{
public:
  // 22.0 工厂参数（CDVDFactoryCodec::CreateAudioCodec）：hints / processInfo /
  // allowpassthrough / allowdtshddecode / ptStreamType（#142 S3）
  using AudioCodecFactory =
      std::function<std::unique_ptr<IAudioCodec>(CDVDStreamInfo&, CProcessInfo&, bool,
                                                 bool, CAEStreamInfo::DataType)>;

  CVideoPlayerAudio(IClock* pClock,
                    CDVDMessageQueue& parent,
                    CProcessInfo& processInfo,
                    double messageQueueTimeSize,
                    AudioCodecFactory codecFactory);
  ~CVideoPlayerAudio() override;

  bool OpenStream(CDVDStreamInfo hints) override;
  void CloseStream(bool bWaitForBuffers) override;
  void SetSpeed(int speed) override;
  void Flush(bool sync) override;
  bool AcceptsData() const override;
  bool HasData() const override;
  int GetLevel() const override;
  bool IsInited() const override;
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override;
  void FlushMessages() override;
  void SetDynamicRangeCompression(long drc) override;
  std::string GetPlayerInfo() override;
  int GetAudioChannels() override;
  double GetCurrentPts() override;
  bool IsStalled() const override { return m_stalled; }
  bool IsPassthrough() const override;
  float GetDynamicRangeAmplification() const override { return 0.0f; }

protected:
  void OnStartup() override;
  void OnExit() override;
  void Process() override;

  bool ProcessDecoderOutput(DVDAudioFrame& audioframe);
  void SetSyncType(bool passthrough);
  void OpenStream(CDVDStreamInfo& hints, std::unique_ptr<IAudioCodec> codec);
  void UpdatePlayerInfo();
  // 22.0 VideoPlayerAudio.cpp:650-680：流属性/采样率/显示重置后重新决定直通并换码器
  bool SwitchCodecIfNeeded();

private:
  IClock* m_pClock{nullptr};

  CDVDMessageQueue m_messageQueue;
  CDVDMessageQueue& m_messageParent;

  std::unique_ptr<IAudioCodec> m_pAudioCodec;
  AudioCodecFactory m_codecFactory;

  std::unique_ptr<CActiveAE> m_engine;
  std::unique_ptr<CAudioSinkAE> m_audioSink;

  CDVDStreamInfo m_streaminfo;
  double m_audioClock{0};
  int m_speed{DVD_PLAYSPEED_NORMAL};
  bool m_stalled{true};
  bool m_paused{false};
  IDVDStreamPlayer::ESyncState m_syncState{SYNC_STARTING};
  int m_synctype{0};    // 0 = SYNC_DISCON，1 = SYNC_RESAMPLE（与 Kodi 同值）
  // 开流时的原始 synctype：倍速期间临时切到 RESAMPLE（SyncStream 的 rr 只在
  // resampleMode 下计算），回 1.0 时按它恢复。
  int m_baseSynctype{0};
  int m_prevsynctype{-1};
  bool m_prevskipped{false};
  bool m_displayReset{false};
  // #142 S5：本次流直通 sink 打开失败（官方 audioPassthroughFallback）：本流后续一律 PCM，
  // 新开流（OpenStream）时清零重试。
  bool m_passthroughFallback{false};
  bool m_formatInvalid{false}; // 解码器上报过非法格式：只记一次 ERROR，音频丢弃、视频继续
  double m_maxspeedadjust{0.0};
  int m_disconAdjustTimeMs{50}; // Kodi 默认 videoplayer.maxpassthroughoffsyncduration = 50 ms
  int m_disconAdjustCounter{0};

  XbmcThreads::EndTime<> m_syncTimer;
  mutable CCriticalSection m_info_section;

  struct SInfo
  {
    std::string info;
    double pts{0.0};
    bool passthrough{false};
  } m_info;

  BitstreamStats m_audioStats;
};
