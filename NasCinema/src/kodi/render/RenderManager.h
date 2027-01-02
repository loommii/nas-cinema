// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）VideoRenderers/RenderManager.{h,cpp}。
// 归类 b（复制 + 补丁）。补丁逐条见 RenderManager.cpp 文件头。
#pragma once

// 渲染队列 + 时钟同步：池与回收、vsync 追随、两级丢帧都在这。
//
// 三种调用来源不能混：
//   · 播放控制线程：Configure / AddVideoPicture / WaitForBuffer / Flush / DiscardBuffer
//   · 渲染线程（UWP 里就是 App::Run 的每轮）：FrameMove → Render
//   · GUI（本工程没有 Kodi GUI 层）：SetViewMode / GetStats
//
// 队列语义与 Kodi 一致：m_queued（待上屏）/ m_presentsource（正在上屏）/
// m_discard（上一帧，待回收）/ m_free。池大小 = min(解码器 AllowedReferences, 渲染器上限)，下限 2。

#include "kodi/contracts/Clock.h"
#include "kodi/contracts/Platform.h"
#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/contracts/VideoPicture.h"
#include "kodi/contracts/VideoRenderer.h"
#include "kodi/platform/Condition.h"
#include "kodi/platform/CriticalSection.h"
#include "kodi/platform/Event.h"
#include "kodi/platform/TimeUtils.h"
#include "kodi/render/BaseRenderer.h" // EFIELDSYNC / NUM_BUFFERS（队列与场序判据都用）
#include "kodi/render/overlay/SubtitleRenderer.h"

#include <atomic>
#include <deque>
#include <memory>
#include <string>

class CBaseRenderer;

// 渲染器 → 播放控制的回调（Kodi 的 IRenderMsg）已挪到契约 kodi/contracts/VideoRenderer.h，
// 上面已 include，签名一字未改（t14 移入，见 contracts/CHANGELOG.md）。不要在本文件里再定义一份：
// CRenderManager(IClock&, IRenderMsg*) 的指针可空。

class CRenderManager : public IRenderManager
{
public:
  CRenderManager(IClock& clock, IRenderMsg* player);
  ~CRenderManager() override;

  // --- IRenderManager
  void PreInit() override;
  void UnInit() override;
  bool Configure(const VideoPicture& picture, float fps, unsigned int orientation, int buffers) override;
  bool IsConfigured() const override;
  void ShowVideo(bool enable) override;
  void FrameMove() override;
  void Render(bool clear, uint32_t flags, uint32_t alpha, bool gui) override;
  bool AddVideoPicture(const VideoPicture& picture, std::atomic<bool>& bStop,
                       EINTERLACEMETHOD deintMethod, bool wait) override;
  void AddOverlay(std::shared_ptr<CDVDOverlay> o, double pts) override;
  void SetSubtitleStyle(double fontScale, int marginV) override;
  int WaitForBuffer(std::atomic<bool>& bStop, std::chrono::milliseconds timeout) override;
  void Flush(bool wait, bool saveBuffers) override;
  void DiscardBuffer() override;
  void SetVideoSettings(const CVideoSettings& settings) override;
  void SetViewMode(int viewMode) override;
  void GetVideoRect(CRect& source, CRect& dest, CRect& view) const override;
  float GetAspectRatio() const override;
  bool GetStats(int& lateframes, double& pts, int& queued, int& discard) override;
  int GetSkippedFrames() const override;
  double GetDelay() const override;
  bool Supports(ERENDERFEATURE feature) const override;
  bool Supports(ESCALINGMETHOD method) const override;
  void TriggerUpdateResolution(float fps, int width, int height, std::string& stereomode) override;

  // --- Kodi 侧额外接口（播放控制与 App 会用）
  void FrameWait(std::chrono::milliseconds duration);
  RESOLUTION GetResolution();
  void UpdateResolution();
  // Kodi 的 SetDelay 单位是毫秒（视频延迟补偿）；GetDelay() 按契约返回秒
  void SetDelay(int delayMs) { m_videoDelay = delayMs; }

  // 22.0 新增：当前旋转角（转发渲染器）；屏幕上的画面领先时钟多少（DVD 时钟单位）。
  unsigned int GetOrientation() const;
  double GetDisplayLatency() const { return m_displayLatency; }

protected:
  void PresentSingle(bool clear, uint32_t flags, uint32_t alpha);
  void PresentFields(bool clear, uint32_t flags, uint32_t alpha);
  void PresentBlend(bool clear, uint32_t flags, uint32_t alpha);

  void PrepareNextRender();
  bool IsPresenting();
  bool IsGuiLayer();

  bool ConfigureRenderer();
  void CreateRenderer();
  void DeleteRenderer();

  void UpdateLatencyTweak();
  void CheckEnableClockSync();

  IRenderer* m_pRenderer = nullptr;

  mutable CCriticalSection m_statelock;
  CCriticalSection m_presentlock;
  CCriticalSection m_datalock;
  bool m_bTriggerUpdateResolution = false;
  bool m_bRenderGUI = true;
  bool m_renderedOverlay = false;
  std::atomic_bool m_showVideo{false};

  // 字幕 overlay 渲染器（对应 Kodi RenderManager.h 的 OVERLAY::CRenderer m_overlays）。
  // 数据由视频流线程 AddOverlay 写入，渲染线程在 Render(gui=true) 里消费。
  OVERLAY::CSubtitleRenderer m_overlays;

  enum EPRESENTSTEP
  {
    PRESENT_IDLE = 0,
    PRESENT_FLIP,
    PRESENT_FRAME,
    PRESENT_FRAME2,
    PRESENT_READY,
  };

  enum EPRESENTMETHOD
  {
    PRESENT_METHOD_SINGLE = 0,
    PRESENT_METHOD_BLEND,
    PRESENT_METHOD_BOB,
  };

  enum ERENDERSTATE
  {
    STATE_UNCONFIGURED = 0,
    STATE_CONFIGURING,
    STATE_CONFIGURED,
  };
  ERENDERSTATE m_renderState = STATE_UNCONFIGURED;
  CEvent m_stateEvent;

  double m_latencyTweak = 0.0;  // 毫秒（AdvancedSettings 的显示延迟补偿）
  // 22.0：改为原子（Render 线程写、查询侧读）；DVD_TIME_BASE，含 latencyTweak 与 frame latency
  std::atomic<double> m_displayLatency{0.0};
  std::atomic_int m_videoDelay{0};

  int m_QueueSize = 2;
  int m_QueueSkip = 0;

  struct SPresent
  {
    double pts;
    EFIELDSYNC presentfield;
    EPRESENTMETHOD presentmethod;
  } m_Queue[NUM_BUFFERS]{};

  std::deque<int> m_free;
  std::deque<int> m_queued;
  std::deque<int> m_discard;

  std::unique_ptr<VideoPicture> m_pConfigPicture;
  // 22.0：当前配置的元数据（替代 21.1 的 m_width/m_height/m_dwidth/m_dheight/m_stereomode 五个字段）。
  // IsSameParams 判等；videoBuffer 不持有（SetParams 会把 videoBuffer 置空）。
  VideoPicture m_picture{};
  float m_fps = 0.0f;
  unsigned int m_orientation = 0;
  int m_NumberBuffers = 0;

  int m_lateframes = -1;
  double m_presentpts = 0.0;
  EPRESENTSTEP m_presentstep = PRESENT_IDLE;
  XbmcThreads::EndTime<> m_presentTimer;
  bool m_forceNext = false;
  int m_presentsource = 0;
  int m_presentsourcePast = -1;
  XbmcThreads::ConditionVariable m_presentevent;
  CEvent m_flushEvent;
  CEvent m_initEvent;
  IClock& m_dvdClock;
  IRenderMsg* m_playerPort;

  struct CClockSync
  {
    void Reset();
    double m_error{0.0};
    int m_errCount{0};
    double m_syncOffset{0.0};
    bool m_enabled{false};
  };
  CClockSync m_clockSync;

  // a/v 诊断（t26）：1 Hz 打一行原始值，区分「渲染队列的 pts 是 0/NOPTS」与
  // 「GetStats 之后被钳掉」。只在 DEBUG 级别打，不是每帧。
  void LogAVDiag();
  XbmcThreads::EndTime<> m_avDiagTimer;
  // 同一份配置里只警告一次「解码器没给 pts」，避免刷屏
  bool m_warnedInvalidPts = false;

  // t35：每个渲染缓冲的当前持有者（取值见 EBufferOwner），只在 DEBUG 日志里输出，
  // 不参与任何判定。
  enum EBufferOwner : char
  {
    BUF_FREE = 'F',
    BUF_QUEUED = 'Q',
    BUF_SOURCE = 'S',
    BUF_PAST = 'P',
    BUF_DISCARD = 'D',
  };
  char m_bufOwner[NUM_BUFFERS] = {};
  unsigned m_bufSourceCount[NUM_BUFFERS] = {};
  void MarkBuffer(int idx, char owner);
  std::string BufferStateText() const;
};
