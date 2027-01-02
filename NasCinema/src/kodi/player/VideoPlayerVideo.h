// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/VideoPlayerVideo.h（GPL-2.0-or-later）。
// 22.0 对齐（#138 S5b）：构造增 messageQueueTimeSize、UpdatePlayerInfo()/ResetSeekDrop() 与精确 seek
// 丢包状态（m_awaitingFirstKeptPacket/m_seekDropping/m_seekDropBeforePts/m_seekDroppedPictures）。
#pragma once

// 视频流线程：收包 → 解码 → 等待/丢帧判定 → 交给渲染队列。
// 对应 Kodi VideoPlayerVideo.h:30-144，归类 b（复制 + 剪裁，补丁逐条见 .cpp 顶部）。
//
// 剪裁：字幕 overlay 容器（CDVDOverlayContainer）、DVDOverlay 类型、BitstreamStats 之外的统计项。
// 「等待/丢帧」的两级判定缺一不可：
//   一级 = 解码器侧 CalcDropRequirement（DROP_VERYLATE/DROP_DROPPED/DROP_BUFFER_LEVEL）；
//   二级 = 渲染侧 PrepareNextRender 的跳帧（render 模块，不在本文件）。

#include "kodi/contracts/Clock.h"
#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Platform.h"
#include "kodi/contracts/VideoCodec.h"
#include "kodi/contracts/VideoPicture.h"
#include "kodi/contracts/VideoRenderer.h"
#include "kodi/player/BitstreamStats.h"
#include "kodi/player/IVideoPlayer.h"
#include "kodi/player/PTSTracker.h"
#include "kodi/platform/DVDMessageQueue.h"
#include "kodi/platform/Thread.h"

#include <atomic>
#include <functional>
#include <deque>
#include <list>
#include <memory>
#include <string>

// 对应 Kodi VideoPlayerVideo.h:24-43
#define DROP_DROPPED 1
#define DROP_VERYLATE 2
#define DROP_BUFFER_LEVEL 4

class CProcessInfo;
class CDVDOverlayContainer;

class CDroppingStats
{
public:
  void Reset();
  void AddOutputDropGain(double pts, int frames);
  struct CGain
  {
    int frames;
    double pts;
  };
  std::deque<CGain> m_gain;
  int m_totalGain{0};
  double m_lastPts{0.0};
};

class CVideoPlayerVideo : public CThread, public IDVDStreamPlayerVideo
{
public:
  // 最后一个参数是 codec 模块的注入点（替代 Kodi 的 CDVDFactoryCodec::CreateVideoCodec）
  CVideoPlayerVideo(IClock* pClock,
                    CDVDMessageQueue& parent,
                    IRenderManager& renderManager,
                    CProcessInfo& processInfo,
                    double messageQueueTimeSize,
                    std::function<std::unique_ptr<IVideoCodec>(CDVDStreamInfo&, CProcessInfo&)>
                        codecFactory,
                    CDVDOverlayContainer* pOverlayContainer = nullptr);
  ~CVideoPlayerVideo() override;

  bool OpenStream(CDVDStreamInfo hint) override;
  void CloseStream(bool bWaitForBuffers) override;
  void Flush(bool sync) override;
  bool AcceptsData() const override;
  bool HasData() const override;
  bool IsInited() const override;
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override;
  void FlushMessages() override;

  // atomic：桥的 worker 线程写（SetSubtitleVisible），视频线程的 ProcessOverlays 读。
  void EnableSubtitle(bool bEnable) override { m_bRenderSubs = bEnable; }
  bool IsSubtitleEnabled() override { return m_bRenderSubs; }
  double GetSubtitleDelay() override { return m_iSubtitleDelay; }
  void SetSubtitleDelay(double delay) override { m_iSubtitleDelay = delay; }
  bool IsStalled() const override { return m_stalled; }
  bool IsRewindStalled() const override { return m_rewindStalled; }
  // 视频线程遇到不可恢复的渲染器配置失败时写入错误码（issue #111）；
  // 0 = 正常，kPlaybackErrorRendererUnavailable = 无可用渲染器/持续配置失败。
  int GetFatalErrorCode() const { return m_fatalErrorCode.load(std::memory_order_acquire); }
  // 新会话开始时由 CVideoPlayer::OpenFile 调用（此时视频线程未运行）：
  // 清掉上一会话残留的致命错误码，避免 OnExit 把无关失败误报成渲染器不可用。
  void ResetFatalError()
  {
    m_fatalErrorCode.store(0, std::memory_order_release);
    m_renderFailCount = 0;
  }
  double GetCurrentPts() override;
  double GetOutputDelay() override; // 从「包进队列」到「上屏」的预期延迟
  std::string GetPlayerInfo() override;
  int GetVideoBitrate() override;
  void SetSpeed(int iSpeed) override;

  IClock* m_pClock;

protected:
  enum EOutputState
  {
    OUTPUT_NORMAL,
    OUTPUT_ABORT,
    OUTPUT_DROPPED,
    OUTPUT_AGAIN
  };

  void OnExit() override;
  void Process() override;

  bool ProcessDecoderOutput(double& frametime, double& pts);
  void UpdatePlayerInfo();
  void SendMessageBack(const std::shared_ptr<CDVDMsg>& pMsg, int priority = 0);
  MsgQueueReturnCode GetMessage(std::shared_ptr<CDVDMsg>& pMsg,
                                std::chrono::milliseconds timeout,
                                int& priority);

  EOutputState OutputPicture(const VideoPicture* src);
  void ProcessOverlays(const VideoPicture* pSource, double pts);
  void OpenStream(CDVDStreamInfo& hint, std::unique_ptr<IVideoCodec> codec);
  std::unique_ptr<IVideoCodec> CreateCodec(CDVDStreamInfo& hint);

  void ResetFrameRateCalc();
  void CalcFrameRate();
  int CalcDropRequirement(double pts);
  void ResetSeekDrop();

  double m_iSubtitleDelay{0.0};
  int m_iLateFrames{0};
  int m_iDroppedFrames{0};
  int m_iDroppedRequest{0};

  double m_fFrameRate{25.0};     // 当前播放的帧率
  double m_fStableFrameRate{0.0}; // 算出的帧率累积
  int m_iFrameRateCount{0};
  bool m_bAllowDrop{false}; // 算出帧率之前不允许丢帧
  int m_iFrameRateErr{0};
  int m_iFrameRateLength{0};

  bool m_bFpsInvalid{false};
  std::atomic_bool m_bRenderSubs{false};
  // 字幕 overlay 容器（Kodi VideoPlayerVideo.h:77）。由 VideoPlayer 持有并注入，本类只读。
  CDVDOverlayContainer* m_pOverlayContainer{nullptr};
  float m_fForcedAspectRatio{0.0f};
  int m_speed{DVD_PLAYSPEED_NORMAL};
  std::atomic_bool m_stalled{false};
  std::atomic_bool m_rewindStalled{false};
  bool m_paused{false};
  IDVDStreamPlayer::ESyncState m_syncState{SYNC_STARTING};
  std::atomic_bool m_bAbortOutput{false};

  // 22.0：精确 seek 被丢掉的包解出的画面（见 ProcessDecoderOutput/Process）
  bool m_awaitingFirstKeptPacket{true};
  bool m_seekDropping{false};
  double m_seekDropBeforePts{DVD_NOPTS_VALUE};
  int m_seekDroppedPictures{0};

  BitstreamStats m_videoStats;

  CDVDMessageQueue m_messageQueue;
  CDVDMessageQueue& m_messageParent;
  CDVDStreamInfo m_hints;
  std::unique_ptr<IVideoCodec> m_pVideoCodec;
  CPtsTracker m_ptsTracker;
  std::list<std::pair<std::shared_ptr<CDVDMsg>, int>> m_packets;
  CDroppingStats m_droppingStats;
  IRenderManager& m_renderManager;
  VideoPicture m_picture;
  std::function<std::unique_ptr<IVideoCodec>(CDVDStreamInfo&, CProcessInfo&)> m_codecFactory;

  EOutputState m_outputSate{OUTPUT_NORMAL};
  // issue #111：渲染器配置连续失败次数与终止错误码（视频线程写，播放线程/OnExit 读）。
  std::atomic<int> m_fatalErrorCode{0};
  int m_renderFailCount{0};
};
