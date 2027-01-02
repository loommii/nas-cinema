// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）VideoRenderers/RenderManager.cpp。
//
// 补丁（几何/队列/时钟数学一行未改）：
//   1. 删 capture（CRenderCapture）、debug overlay（CDebugRenderer）与 GUI 的 overlay 根节点；
//      字幕 overlay 改由 render/overlay/SubtitleRenderer 画（裁剪项）。
//   2. PreInit/UnInit/Flush 里的 CServiceBroker::GetAppMessenger() 跨线程投递删掉，改为就地执行：
//      UWP 里渲染与播放控制都在同一个线程（App::Run 的事件泵 + 播放线程里调），没有
//      CApplication::FrameMove 的消息泵可投递。调用契约不变，只是不再有 2 秒超时。
//   3. WaitForBuffer 里的 g_application.GetRenderGUI()（GUI 是否在渲染）替换为 m_bRenderGUI：
//      没有 GUI 层时它恒为 true，语义退化为「只要窗口还能 present 就不丢缓冲」。
//   4. CWinSystemBase::GetFrameLatencyAdjustment() 在契约里没有（Windows 上 Kodi 也返回 0），按 0 处理。
//   5. 时钟类型 CDVDClock& → IClock&（契约 Clock.h），方法名一致。
//   6. 渲染器由渲染器工厂建（CRendererFactory），m_pRenderer 类型 CBaseRenderer* → IRenderer*。
//
// 22.0rc2 对齐（#138 S6）：
//   a. Configure 改用 VideoPicture::IsSameParams / SetParams（m_picture 替代 m_width/.../m_stereomode）；
//      只有帧率变化时不再重建渲染器，改 SetFps + 置 m_bTriggerUpdateResolution + 清 clockSync/vsync 状态。
//   b. ConfigureRenderer 后 UpdateLatencyTweak()；UpdateVideoRender 改用 VideoBypassesFramebuffer()（本工程恒 false）。
//   c. PrepareNextRender：m_displayLatency 改 atomic；时钟暂停且渲染器非 bypass 时不再叠加显示延迟与
//      VSync 偏移（m_dvdClock.IsPaused()）。
//   d. 新增 GetOrientation() / GetDisplayLatency()；删除 IsVideoLayer()（22.0 由 VideoBypassesFramebuffer 取代）。
//   e. 未跟：Captures/CaptureService（本工程无截图使命）、m_overlays.PrepareOverlays / HasVisibleOverlay
//      （SubtitleRenderer 是自研精简版，仍在 Render 时渲染）、RenderHDOoverlays（无 HDR overlay 路径）、
//      GetLatencyTweak 的 HDR 参数（本工程 AdvancedSettings 桩恒 0）。

#include "RenderManager.h"

#include "BaseRenderer.h"
#include "DisplaySettings.h"
#include "RenderFactory.h"
#include "Resolution.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/platform/StringUtils.h"
#include "dx/DeviceResources.h" // t54 诊断：读 HDMI 模式的原始刷新率与 Present 阻塞统计

#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>

using namespace std::chrono_literals;

void CRenderManager::CClockSync::Reset()
{
  m_error = 0;
  m_errCount = 0;
  m_syncOffset = 0;
  m_enabled = false;
}

CRenderManager::CRenderManager(IClock& clock, IRenderMsg* player)
  : m_presentTimer(0ms), m_dvdClock(clock), m_playerPort(player), m_avDiagTimer(0ms)
{
}

CRenderManager::~CRenderManager()
{
  delete m_pRenderer;
}

void CRenderManager::GetVideoRect(CRect& source, CRect& dest, CRect& view) const
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_pRenderer)
    m_pRenderer->GetVideoRect(source, dest, view);
}

float CRenderManager::GetAspectRatio() const
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  return m_pRenderer ? m_pRenderer->GetAspectRatio() : 1.0f;
}

unsigned int CRenderManager::GetOrientation() const
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->GetOrientation();
  return 0;
}

void CRenderManager::SetVideoSettings(const CVideoSettings& settings)
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_pRenderer)
    m_pRenderer->SetVideoSettings(settings);
}

// 对应 Kodi RenderManager.cpp:1049-1059。
// 下标取 m_free.front()（下一个要上屏的缓冲），不能用 m_presentsource：
// ProcessOverlays 在视频线程、AddVideoPicture 之前调用，此刻 m_presentsource 还是
// 屏幕上那一帧，overlay 挂上去后它马上被回收，而 Render(gui=true) 查的是新的
// m_presentsource —— 两边永远错位，字幕一帧都画不出来。
void CRenderManager::AddOverlay(std::shared_ptr<CDVDOverlay> o, double pts)
{
  int idx;
  {
    std::unique_lock<CCriticalSection> lock(m_presentlock);
    if (m_free.empty())
      return;
    idx = m_free.front();
  }
  std::unique_lock<CCriticalSection> lock(m_datalock);
  m_overlays.AddOverlay(std::move(o), pts, idx);
}

void CRenderManager::SetSubtitleStyle(double fontScale, int marginV)
{
  // UI 的字号是百分比（90/100/125/150/200），libass 的 font_scale 是倍数。
  // marginV 是 Kodi 的 720 样式刻度（桥侧由 UI 的 1080 画布像素换算），
  // CSubtitleRenderer 在 ApplyStyle 里乘 PlayResY/720 得到 script 单位。
  m_overlays.SetSubtitleStyle(fontScale, marginV);
}

bool CRenderManager::Configure(const VideoPicture& picture, float fps, unsigned int orientation, int buffers)
{
  // 参数没变就免重建（Kodi 会顺带比较 ConfigChanged：像素格式变了必须重建）
  {
    std::unique_lock<CCriticalSection> lock(m_statelock);

    if (!m_bRenderGUI)
      return true;

    // 22.0：用 VideoPicture::IsSameParams（尺寸/显示尺寸/立体模式/色彩/hdrType/亮度元数据）
    if (m_pRenderer != nullptr && m_picture.IsSameParams(picture) && m_orientation == orientation &&
        m_NumberBuffers == buffers && !m_pRenderer->ConfigChanged(picture))
    {
      if (m_fps != fps)
      {
        // 22.0：只有帧率变了不重建渲染器，就地 SetFps 并让上层重选显示模式；
        // 旧帧率留下的 vsync/丢帧状态一并清掉（CheckEnableClockSync 下一轮重算）。
        CLog::Log(LOGDEBUG, "CRenderManager::Configure - framerate changed from {:4.2f} to {:4.2f}",
                  m_fps, fps);
        m_fps = fps;
        m_pRenderer->SetFps(fps);
        m_bTriggerUpdateResolution = true;
        m_clockSync.Reset();
        m_dvdClock.SetVsyncAdjust(0);
        m_lateframes = -1;
      }
      return true;
    }
  }

  CLog::Log(LOGDEBUG,
            "CRenderManager::Configure - change configuration. %dx%d. display: %dx%d. framerate: %.2f",
            static_cast<int>(picture.iWidth), static_cast<int>(picture.iHeight),
            static_cast<int>(picture.iDisplayWidth), static_cast<int>(picture.iDisplayHeight), fps);

  // 等上一帧彻底上屏（最长 5 秒）
  {
    std::unique_lock<CCriticalSection> lock(m_presentlock);
    const XbmcThreads::EndTime<> endtime(5000ms);
    m_forceNext = true;
    while (m_presentstep != PRESENT_IDLE)
    {
      if (endtime.IsTimePast())
      {
        CLog::Log(LOGWARNING, "CRenderManager::Configure - timeout waiting for state");
        m_forceNext = false;
        return false;
      }
      m_presentevent.wait(lock, endtime.GetTimeLeft());
    }
    m_forceNext = false;
  }

  {
    std::unique_lock<CCriticalSection> lock(m_statelock);
    m_picture.SetParams(picture);
    m_fps = fps;
    m_orientation = orientation;
    m_NumberBuffers = buffers;
    m_renderState = STATE_CONFIGURING;
    m_stateEvent.Reset();
    m_clockSync.Reset();
    m_dvdClock.SetVsyncAdjust(0);
    m_pConfigPicture = std::make_unique<VideoPicture>();
    m_pConfigPicture->CopyRef(picture);

    // 对应 Kodi RenderManager.cpp:230-231：重建时重置字幕 overlay 与立体模式。
    m_overlays.Reset();
    m_overlays.SetStereoMode(m_picture.stereoMode);

    std::unique_lock<CCriticalSection> lock2(m_presentlock);
    m_presentstep = PRESENT_READY;
    m_presentevent.notifyAll();
  }

  if (!m_stateEvent.Wait(1000ms))
  {
    CLog::Log(LOGWARNING, "CRenderManager::Configure - timeout waiting for configure");
    return false;
  }

  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_renderState != STATE_CONFIGURED)
  {
    CLog::Log(LOGWARNING, "CRenderManager::Configure - failed to configure");
    return false;
  }

  return true;
}

// 在渲染线程上真正配置渲染器（帧循环里由 FrameMove 触发）
bool CRenderManager::ConfigureRenderer()
{
  // 锁顺序固定：statelock → presentlock → datalock，反向会死锁
  std::unique_lock<CCriticalSection> lock(m_statelock);
  std::unique_lock<CCriticalSection> lock2(m_presentlock);
  std::unique_lock<CCriticalSection> lock3(m_datalock);

  if (m_pRenderer)
    DeleteRenderer();

  if (!m_pRenderer)
  {
    CreateRenderer();
    if (!m_pRenderer)
      return false;
  }

  if (m_playerPort)
    m_pRenderer->SetVideoSettings(m_playerPort->GetVideoSettings());

  const bool result = m_pConfigPicture && m_pRenderer->Configure(*m_pConfigPicture, m_fps, m_orientation);
  if (result)
  {
    CRenderInfo info = m_pRenderer->GetRenderInfo();
    const int renderbuffers = static_cast<int>(info.max_buffer_size);
    m_QueueSize = renderbuffers;
    if (m_NumberBuffers > 0)
      m_QueueSize = std::min(m_NumberBuffers, renderbuffers);

    if (m_QueueSize < 2)
    {
      m_QueueSize = 2;
      CLog::Log(LOGWARNING, "CRenderManager::Configure - queue size too small (%d, %d, %d)", m_QueueSize,
                renderbuffers, m_NumberBuffers);
    }

    m_pRenderer->SetBufferSize(m_QueueSize);
    m_pRenderer->Update();

    if (m_playerPort)
    {
      m_playerPort->UpdateRenderInfo(info);
      m_playerPort->UpdateGuiRender(true);
      // 22.0：UpdateVideoRender(VideoBypassesFramebuffer())（21.1 是 !IsGuiLayer()；本工程恒 false）
      m_playerPort->UpdateVideoRender(m_pRenderer->VideoBypassesFramebuffer());
    }

    m_queued.clear();
    m_discard.clear();
    m_free.clear();
    m_presentsource = 0;
    m_presentsourcePast = -1;
    // t35 诊断：初始化每个缓冲的持有者（0 号是正在上屏的 source）
    for (int i = 0; i < NUM_BUFFERS; i++)
    {
      m_bufOwner[i] = BUF_FREE;
      m_bufSourceCount[i] = 0;
    }
    for (int i = 1; i < m_QueueSize; i++)
      m_free.push_back(i);
    MarkBuffer(0, BUF_SOURCE);

    m_bRenderGUI = true;
    m_bTriggerUpdateResolution = true;
    m_presentstep = PRESENT_IDLE;
    m_presentpts = DVD_NOPTS_VALUE;
    m_lateframes = -1;
    m_presentevent.notifyAll();
    m_renderedOverlay = false;
    m_clockSync.Reset();
    m_dvdClock.SetVsyncAdjust(0);
    m_warnedInvalidPts = false;

    m_renderState = STATE_CONFIGURED;

    CLog::Log(LOGDEBUG, "CRenderManager::Configure - %d", m_QueueSize);
  }
  else
  {
    m_renderState = STATE_UNCONFIGURED;
  }

  m_pConfigPicture.reset();

  m_stateEvent.Set();
  if (m_playerPort)
    m_playerPort->VideoParamsChange();
  return result;
}

bool CRenderManager::IsConfigured() const
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  return m_renderState == STATE_CONFIGURED;
}

void CRenderManager::ShowVideo(bool enable)
{
  m_showVideo = enable;
  if (!enable)
    DiscardBuffer();
}

void CRenderManager::FrameWait(std::chrono::milliseconds duration)
{
  const XbmcThreads::EndTime<> timeout{duration};
  std::unique_lock<CCriticalSection> lock(m_presentlock);
  while (m_presentstep == PRESENT_IDLE && !timeout.IsTimePast())
    m_presentevent.wait(lock, timeout.GetTimeLeft());
}

bool CRenderManager::IsPresenting()
{
  if (!IsConfigured())
    return false;

  std::unique_lock<CCriticalSection> lock(m_presentlock);
  return !m_presentTimer.IsTimePast();
}

void CRenderManager::FrameMove()
{
  bool firstFrame = false;
  UpdateResolution();

  {
    std::unique_lock<CCriticalSection> lock(m_statelock);

    if (m_renderState == STATE_UNCONFIGURED)
      return;

    if (m_renderState == STATE_CONFIGURING)
    {
      lock.unlock();
      if (!ConfigureRenderer())
        return;

      // 22.0：配置完成后按新显示模式刷新延迟补偿（Kodi 同位置）
      UpdateLatencyTweak();
      firstFrame = true;
      FrameWait(50ms);
    }

    CheckEnableClockSync();
  }

  {
    std::unique_lock<CCriticalSection> lock2(m_presentlock);

    if (m_queued.empty())
      m_presentstep = PRESENT_IDLE;
    else
      m_presentTimer = XbmcThreads::EndTime<>(1000ms);

    if (m_presentstep == PRESENT_READY)
      PrepareNextRender();

    if (m_presentstep == PRESENT_FLIP)
    {
      m_presentstep = PRESENT_FRAME;
      m_presentevent.notifyAll();
    }

    // 回收上一帧：渲染器要留（交织/后处理）就先不回收
    for (std::deque<int>::iterator it = m_discard.begin(); it != m_discard.end();)
    {
      if ((m_pRenderer && !m_pRenderer->NeedBuffer(*it)) || !m_bRenderGUI)
      {
        if (m_pRenderer)
          m_pRenderer->ReleaseBuffer(*it);
        // 对应 Kodi RenderManager.cpp:333：回收缓冲时一并清掉挂在这个下标上的字幕 overlay。
        // 漏了这句，缓冲复用后旧 overlay 还在，Render 每帧重画一遍
        // （实测 24 s 内 ApplyStyle 13 万次，libass 一直在算已经失效的事件）。
        m_overlays.Release(*it);
        m_free.push_back(*it);
        MarkBuffer(*it, BUF_FREE);
        it = m_discard.erase(it);
      }
      else
      {
        ++it;
      }
    }

    if (m_playerPort)
      m_playerPort->UpdateRenderBuffers(static_cast<int>(m_queued.size()),
                                        static_cast<int>(m_discard.size()),
                                        static_cast<int>(m_free.size()));
    m_bRenderGUI = true;
  }

  LogAVDiag();

  if (m_playerPort)
    m_playerPort->UpdateGuiRender(IsGuiLayer() || firstFrame);
}

void CRenderManager::PreInit()
{
  {
    std::unique_lock<CCriticalSection> lock(m_statelock);
    if (m_renderState != STATE_UNCONFIGURED)
      return;
  }

  std::unique_lock<CCriticalSection> lock(m_statelock);

  if (!m_pRenderer)
    CreateRenderer();

  UpdateLatencyTweak();

  m_QueueSize = 2;
  m_QueueSkip = 0;
  m_presentstep = PRESENT_IDLE;
  m_bRenderGUI = true;

  m_initEvent.Set();
}

void CRenderManager::UnInit()
{
  std::unique_lock<CCriticalSection> lock(m_statelock);

  DeleteRenderer();

  // 对应 Kodi RenderManager.cpp:399：释放字幕 overlay 资源。
  m_overlays.UnInit();
  m_renderedOverlay = false;

  m_renderState = STATE_UNCONFIGURED;
  m_picture.Reset();
  m_bRenderGUI = false;

  m_initEvent.Set();
}

void CRenderManager::Flush(bool /*wait*/, bool saveBuffers)
{
  if (!m_pRenderer)
    return;

  CLog::Log(LOGDEBUG, "CRenderManager::Flush - flushing renderer");

  std::unique_lock<CCriticalSection> lock(m_statelock);
  std::unique_lock<CCriticalSection> lock2(m_presentlock);
  std::unique_lock<CCriticalSection> lock3(m_datalock);

  if (m_pRenderer)
  {
    if (!m_pRenderer->Flush(saveBuffers))
    {
      m_queued.clear();
      m_discard.clear();
      m_free.clear();
      m_presentsource = 0;
      m_presentsourcePast = -1;
      m_presentstep = PRESENT_IDLE;
      for (int i = 1; i < m_QueueSize; i++)
        m_free.push_back(i);
    }
  }
  // 对应 Kodi RenderManager.cpp:433：清字幕 overlay 缓存。
  m_overlays.Flush();
  m_renderedOverlay = false;
  m_flushEvent.Set();
}

void CRenderManager::CreateRenderer()
{
  if (m_pRenderer)
    return;

  CVideoBuffer* buffer = nullptr;
  if (m_pConfigPicture)
    buffer = m_pConfigPicture->videoBuffer;

  auto renderers = VIDEOPLAYER::CRendererFactory::GetRenderers();
  for (auto& id : renderers)
  {
    if (id == "default")
      continue;

    m_pRenderer = VIDEOPLAYER::CRendererFactory::CreateRenderer(id, buffer);
    if (m_pRenderer)
      return;
  }
  m_pRenderer = VIDEOPLAYER::CRendererFactory::CreateRenderer("default", buffer);
}

void CRenderManager::DeleteRenderer()
{
  if (m_pRenderer)
  {
    CLog::Log(LOGDEBUG, "CRenderManager::DeleteRenderer - deleting renderer");
    delete m_pRenderer;
    m_pRenderer = nullptr;
  }
}

void CRenderManager::SetViewMode(int viewMode)
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_pRenderer)
    m_pRenderer->SetViewMode(viewMode);
  if (m_playerPort)
    m_playerPort->VideoParamsChange();
}

RESOLUTION CRenderManager::GetResolution()
{
  RESOLUTION res = CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution();

  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_renderState == STATE_UNCONFIGURED)
    return res;

  auto* settingsComponent = CServiceBroker::GetSettingsComponent();
  if (settingsComponent &&
      settingsComponent->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) !=
          ADJUST_REFRESHRATE_OFF)
    res = CResolutionUtils::ChooseBestResolution(m_fps, m_picture.iWidth, m_picture.iHeight,
                                                 !m_picture.stereoMode.empty());

  return res;
}

void CRenderManager::Render(bool clear, uint32_t flags, uint32_t alpha, bool gui)
{
  {
    std::unique_lock<CCriticalSection> lock(m_statelock);
    if (m_renderState != STATE_CONFIGURED || !m_pRenderer)
      return;
  }

  if (!gui && m_pRenderer->IsGuiLayer())
    return;

  if (!gui || m_pRenderer->IsGuiLayer())
  {
    SPresent& m = m_Queue[m_presentsource];

    if (m.presentmethod == PRESENT_METHOD_BOB)
      PresentFields(clear, flags, alpha);
    else if (m.presentmethod == PRESENT_METHOD_BLEND)
      PresentBlend(clear, flags, alpha);
    else
      PresentSingle(clear, flags, alpha);
  }

  if (gui)
  {
    if (!m_pRenderer->IsGuiLayer())
      m_pRenderer->Update();

    // 对应 Kodi RenderManager.cpp:731-735：字幕 overlay 的挂点。
    // m_renderedOverlay 表示这一帧有没有字幕上屏，IsGuiLayer() 靠它判断 UI 层要不要重绘：
    // 恒 false 会让 UI 以为没东西画，恒 true 会每帧强制重绘。按 HasOverlay 的真实结果写。
    CRect src, dst, view;
    m_pRenderer->GetVideoRect(src, dst, view);
    m_overlays.SetVideoRect(src, dst, view);
    m_renderedOverlay = m_overlays.HasOverlay(m_presentsource);
    if (m_renderedOverlay)
      m_overlays.Render(m_presentsource);
  }

  {
    std::unique_lock<CCriticalSection> lock(m_presentlock);

    SPresent& m = m_Queue[m_presentsource];
    if (m_presentstep == PRESENT_FRAME)
    {
      if (m.presentmethod == PRESENT_METHOD_BOB)
        m_presentstep = PRESENT_FRAME2;
      else
        m_presentstep = PRESENT_IDLE;
    }
    else if (m_presentstep == PRESENT_FRAME2)
    {
      m_presentstep = PRESENT_IDLE;
    }

    if (m_presentstep == PRESENT_IDLE)
    {
      if (!m_queued.empty())
        m_presentstep = PRESENT_READY;
    }

    m_presentevent.notifyAll();
  }
}

bool CRenderManager::IsGuiLayer()
{
  {
    std::unique_lock<CCriticalSection> lock(m_statelock);

    if (!m_pRenderer)
      return false;

    // 对应 Kodi RenderManager.cpp:806-807：m_renderedOverlay 来自上一帧 Render，
    // m_overlays.HasOverlay 是当前帧的实时判断。只看前者会漏掉
    // 「刚挂上字幕、还没 Render 过」的那一帧。
    if ((m_pRenderer->IsGuiLayer() && IsPresenting()) || m_renderedOverlay ||
        m_overlays.HasOverlay(m_presentsource))
      return true;
  }
  return false;
}

/* simple present method */
void CRenderManager::PresentSingle(bool clear, uint32_t flags, uint32_t alpha)
{
  const SPresent& m = m_Queue[m_presentsource];

  if (m.presentfield == FS_BOT)
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_BOT, alpha);
  else if (m.presentfield == FS_TOP)
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_TOP, alpha);
  else
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags, alpha);
}

/* 交织：两场紧接着各渲染一次 */
void CRenderManager::PresentFields(bool clear, uint32_t flags, uint32_t alpha)
{
  const SPresent& m = m_Queue[m_presentsource];

  if (m_presentstep == PRESENT_FRAME)
  {
    if (m.presentfield == FS_BOT)
      m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear,
                                flags | RENDER_FLAG_BOT | RENDER_FLAG_FIELD0, alpha);
    else
      m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear,
                                flags | RENDER_FLAG_TOP | RENDER_FLAG_FIELD0, alpha);
  }
  else
  {
    if (m.presentfield == FS_TOP)
      m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear,
                                flags | RENDER_FLAG_BOT | RENDER_FLAG_FIELD1, alpha);
    else
      m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear,
                                flags | RENDER_FLAG_TOP | RENDER_FLAG_FIELD1, alpha);
  }
}

void CRenderManager::PresentBlend(bool clear, uint32_t flags, uint32_t alpha)
{
  const SPresent& m = m_Queue[m_presentsource];

  if (m.presentfield == FS_BOT)
  {
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear,
                              flags | RENDER_FLAG_BOT | RENDER_FLAG_NOOSD, alpha);
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, false,
                              flags | RENDER_FLAG_TOP, alpha / 2);
  }
  else
  {
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear,
                              flags | RENDER_FLAG_TOP | RENDER_FLAG_NOOSD, alpha);
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, false,
                              flags | RENDER_FLAG_BOT, alpha / 2);
  }
}

void CRenderManager::UpdateLatencyTweak()
  {
  const double refresh = static_cast<double>(CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS());
  auto* settingsComponent = CServiceBroker::GetSettingsComponent();
  m_latencyTweak =
      settingsComponent ? settingsComponent->GetAdvancedSettings()->GetLatencyTweak(refresh) : 0.0;
}

void CRenderManager::UpdateResolution()
{
  if (!m_bTriggerUpdateResolution)
    return;

  auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  if (!gfx.IsFullScreenVideo())
    return;

  auto* settingsComponent = CServiceBroker::GetSettingsComponent();
  if (settingsComponent &&
      settingsComponent->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) !=
          ADJUST_REFRESHRATE_OFF &&
      m_fps > 0.0f)
  {
    const RESOLUTION res = CResolutionUtils::ChooseBestResolution(
        m_fps, m_picture.iWidth, m_picture.iHeight, !m_picture.stereoMode.empty());
    gfx.SetVideoResolution(res, false);
    UpdateLatencyTweak();
    if (m_pRenderer)
      m_pRenderer->Update();
  }
  m_bTriggerUpdateResolution = false;
  if (m_playerPort)
    m_playerPort->VideoParamsChange();
}

void CRenderManager::TriggerUpdateResolution(float fps, int width, int height, std::string& stereomode)
{
  if (width)
  {
    m_fps = fps;
    m_picture.iWidth = width;
    m_picture.iHeight = height;
    m_picture.stereoMode = stereomode;
  }
  m_bTriggerUpdateResolution = true;
}

bool CRenderManager::AddVideoPicture(const VideoPicture& picture, std::atomic<bool>& bStop,
                                     EINTERLACEMETHOD deintMethod, bool wait)
{
  std::unique_lock<CCriticalSection> lock(m_presentlock);

  if (m_free.empty())
    return false;

  const int index = m_free.front();

  {
    std::unique_lock<CCriticalSection> lock2(m_datalock);
    if (!m_pRenderer)
      return false;

    m_pRenderer->AddVideoPicture(picture, index);
  }

  // 交织内容的场序
  EFIELDSYNC displayField = FS_NONE;
  if (picture.iFlags & DVP_FLAG_INTERLACED)
  {
    if (deintMethod != VS_INTERLACEMETHOD_NONE)
    {
      if (picture.iFlags & DVP_FLAG_TOP_FIELD_FIRST)
        displayField = FS_TOP;
      else
        displayField = FS_BOT;
    }
  }

  EPRESENTMETHOD presentmethod = PRESENT_METHOD_SINGLE;
  if (deintMethod == VS_INTERLACEMETHOD_NONE)
  {
    presentmethod = PRESENT_METHOD_SINGLE;
    displayField = FS_NONE;
  }
  else
  {
    if (displayField == FS_NONE)
      presentmethod = PRESENT_METHOD_SINGLE;
    else
    {
      if (deintMethod == VS_INTERLACEMETHOD_RENDER_BLEND)
        presentmethod = PRESENT_METHOD_BLEND;
      else if (deintMethod == VS_INTERLACEMETHOD_RENDER_BOB)
        presentmethod = PRESENT_METHOD_BOB;
      else
      {
        if (!m_pRenderer->WantsDoublePass())
          presentmethod = PRESENT_METHOD_SINGLE;
        else
          presentmethod = PRESENT_METHOD_BOB;
      }
    }
  }

  SPresent& m = m_Queue[index];
  m.presentfield = displayField;
  m.presentmethod = presentmethod;
  m.pts = picture.pts;

  // t26 诊断：解码器没填 pts 时，这里存进去的是 DVD_NOPTS_VALUE（或 0），
  // 之后 presentpts = pts - displayLatency 恒为负 → player 侧 GetCurrentPts 钳成 0
  // → 心跳里的 a/v 会随时间线性增长。只警告一次，避免每帧刷屏。
  if (!m_warnedInvalidPts &&
      (picture.pts == DVD_NOPTS_VALUE || (picture.pts == 0.0 && m_dvdClock.GetClock() > DVD_TIME_BASE)))
  {
    m_warnedInvalidPts = true;
    CLog::LogF(LOGWARNING,
               "CRenderManager - video picture pts is invalid (pts={:.0f}, dts={:.0f}, clock={:.3f}s). "
               "心跳里的 a/v 会因此线性增长；pts/dts 的填充点在解码器 GetPictureCommon",
               picture.pts, picture.dts, m_dvdClock.GetClock() / DVD_TIME_BASE);
  }
  m_queued.push_back(m_free.front());
  m_free.pop_front();
  MarkBuffer(index, BUF_QUEUED);
  if (m_playerPort)
    m_playerPort->UpdateRenderBuffers(static_cast<int>(m_queued.size()),
                                      static_cast<int>(m_discard.size()),
                                      static_cast<int>(m_free.size()));

  // 唤醒等待的渲染线程
  if (m_presentstep == PRESENT_IDLE)
  {
    m_presentstep = PRESENT_READY;
    m_presentevent.notifyAll();
  }

  if (wait)
  {
    m_forceNext = true;
    const XbmcThreads::EndTime<> endtime(200ms);
    while (m_presentstep == PRESENT_READY)
    {
      m_presentevent.wait(lock, 20ms);
      if (endtime.IsTimePast() || bStop)
      {
        if (!bStop)
          CLog::Log(LOGWARNING, "CRenderManager::AddVideoPicture - timeout waiting for render");
        break;
      }
    }
    m_forceNext = false;
  }

  return true;
}

bool CRenderManager::Supports(ERENDERFEATURE feature) const
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  return m_pRenderer ? m_pRenderer->Supports(feature) : false;
}

bool CRenderManager::Supports(ESCALINGMETHOD method) const
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  return m_pRenderer ? m_pRenderer->Supports(method) : false;
}

int CRenderManager::WaitForBuffer(std::atomic<bool>& bStop, std::chrono::milliseconds timeout)
{
  std::unique_lock<CCriticalSection> lock(m_presentlock);

  // GUI 不在渲染（没有窗口）时按「按时丢弃」走，避免播放控制线程被卡死。
  // 补丁 3：Kodi 读 g_application.GetRenderGUI()，我们只有 m_bRenderGUI。
  if (!m_bRenderGUI)
  {
    m_bRenderGUI = false;
    double presenttime = 0;
    const double clock = m_dvdClock.GetClock();
    if (!m_queued.empty())
      presenttime = m_Queue[m_queued.front()].pts;
    else
      presenttime = clock + 0.02;

    auto sleeptime = std::chrono::milliseconds(static_cast<int>((presenttime - clock) * 1000));
    if (sleeptime < 0ms)
      sleeptime = 0ms;
    sleeptime = std::min(sleeptime, 20ms);
    m_presentevent.wait(lock, sleeptime);
    DiscardBuffer();
    return 0;
  }

  const XbmcThreads::EndTime<> endtime{timeout};
  while (m_free.empty())
  {
    m_presentevent.wait(lock, std::min(50ms, timeout));
    if (endtime.IsTimePast() || bStop)
      return -1;
  }

  // 对应 Kodi RenderManager.cpp:1119-1120：释放该缓冲上残留的字幕 overlay（上游原注
  // 「this won't happen on AddOverlay」）。FrameMove 的回收循环只覆盖 m_discard，
  // 刚回收到 m_free 的这个还没走过那一步。
  m_overlays.Release(m_free.front());

  return static_cast<int>(m_queued.size() + m_discard.size());
}

// 挑「现在该上屏的那一帧」：vsync 追随 + 两级丢帧。
void CRenderManager::PrepareNextRender()
{
  if (m_queued.empty())
  {
    CLog::Log(LOGERROR, "CRenderManager::PrepareNextRender - asked to prepare with nothing available");
    m_presentstep = PRESENT_IDLE;
    m_presentevent.notifyAll();
    return;
  }

  if (!m_showVideo && !m_forceNext)
    return;

  auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  const double frameOnScreen = m_dvdClock.GetClock();
  const double fps = gfx.GetFPS();
  const double frametime = fps > 0.0 ? (1.0 / fps * DVD_TIME_BASE) : (1.0 / 60.0 * DVD_TIME_BASE);

  // GetFrameLatencyAdjustment 在契约里没有；Windows 上 Kodi 也返回 0（补丁 4）
  m_displayLatency = DVD_MSEC_TO_TIME(m_latencyTweak +
                                     static_cast<double>(gfx.GetDisplayLatency()) - m_videoDelay - 0.0);

  // 22.0：暂停时时钟不前进，再加显示延迟会挑到比实际画面更靠前的一帧。
  // 仅对「画进后缓冲、每次刷新重挑」的渲染器成立；硬件平面队列渲染器（VideoBypassesFramebuffer）
  // 不能收回已释放的帧，暂停期间仍要按原样提前一帧。本工程所有渲染器都为 false。
  const bool isPaused =
      m_dvdClock.IsPaused() && !(m_pRenderer && m_pRenderer->VideoBypassesFramebuffer());
  double renderPts = frameOnScreen;
  if (!isPaused)
    renderPts += m_displayLatency.load();

  const double nextFramePts =
      m_dvdClock.GetClockSpeed() < 0 ? renderPts : m_Queue[m_queued.front()].pts;

  if (m_clockSync.m_enabled)
  {
    // 每 30 帧取一次平均误差写回时钟，与显示器 vsync 对齐就靠这一步
    const double err = std::fmod(renderPts - nextFramePts, frametime);
    m_clockSync.m_error += err;
    m_clockSync.m_errCount++;
    if (m_clockSync.m_errCount > 30)
    {
      const double average = m_clockSync.m_error / m_clockSync.m_errCount;
      m_clockSync.m_syncOffset = average;
      m_clockSync.m_error = 0;
      m_clockSync.m_errCount = 0;

      m_dvdClock.SetVsyncAdjust(-average);
    }
    if (!isPaused)
      renderPts += frametime / 2 - m_clockSync.m_syncOffset;
  }
  else
  {
    m_dvdClock.SetVsyncAdjust(0);
  }

  bool combined = false;
  if (m_presentsourcePast >= 0)
  {
    m_discard.push_back(m_presentsourcePast);
    MarkBuffer(m_presentsourcePast, BUF_DISCARD);
    m_presentsourcePast = -1;
    combined = true;
  }

  if (renderPts >= nextFramePts || m_forceNext)
  {
    // 看看后面排队的帧是不是也到点了（一次跳过多个迟到的帧）
    auto iter = m_queued.begin();
    int idx = *iter;
    ++iter;
    while (iter != m_queued.end())
    {
      // 可上屏窗口是 [pts .. pts + x*frametime]；m_lateframes 越大越难追上，
      // 所以迟到超过 6 帧后干脆不留余量（x=0），宁可跳帧也别让解码器堆帧。
      const double x = (m_lateframes <= 6) ? 0.98 : 0;
      if (renderPts < m_Queue[*iter].pts + x * frametime)
        break;
      idx = *iter;
      ++iter;
    }

    // 丢掉迟到的帧
    while (m_queued.front() != idx)
    {
      if (m_presentsourcePast >= 0)
      {
        m_discard.push_back(m_presentsourcePast);
        MarkBuffer(m_presentsourcePast, BUF_DISCARD);
        m_QueueSkip++;
      }
      m_presentsourcePast = m_queued.front();
      MarkBuffer(m_presentsourcePast, BUF_PAST);
      m_queued.pop_front();
    }

    const int lateframes =
        static_cast<int>((renderPts - m_Queue[idx].pts) * static_cast<double>(m_fps / DVD_TIME_BASE));
    if (lateframes)
      m_lateframes += lateframes;
    else
      m_lateframes = 0;

    m_presentstep = PRESENT_FLIP;
    m_discard.push_back(m_presentsource);
    MarkBuffer(m_presentsource, BUF_DISCARD);
    m_presentsource = idx;
    MarkBuffer(idx, BUF_SOURCE);
    m_bufSourceCount[idx]++;
    m_queued.pop_front();
    m_presentpts = m_Queue[idx].pts - m_displayLatency.load();
    m_presentevent.notifyAll();

    if (m_playerPort)
      m_playerPort->UpdateRenderBuffers(static_cast<int>(m_queued.size()),
                                        static_cast<int>(m_discard.size()),
                                        static_cast<int>(m_free.size()));
  }
  else if (!combined && renderPts > (nextFramePts - frametime))
  {
    // 还没到点但已经很近：先把它准备好（下一轮 FrameMove 的 PRESENT_FLIP 会翻上去）
    m_lateframes = 0;
    m_presentstep = PRESENT_FLIP;
    m_presentsourcePast = m_presentsource;
    MarkBuffer(m_presentsource, BUF_PAST);
    m_presentsource = m_queued.front();
    MarkBuffer(m_presentsource, BUF_SOURCE);
    m_bufSourceCount[m_presentsource]++;
    m_queued.pop_front();
    m_presentpts = m_Queue[m_presentsource].pts - m_displayLatency.load() - frametime / 2;
    m_presentevent.notifyAll();
  }
}

// t26：1 Hz 打出 a/v 诊断的全部原始值。心跳里的 a/v = (apts - vpts) 只有一个数字，
// 分不清是队列里的 pts 本来就是 0/NOPTS（解码器没填，上游问题），还是 presentpts
// 被 displayLatency 拉成负数（渲染侧问题）。这里同时给出 srcPts、frontPts、vpts 与 latency。
static const char* PresentStepName(int step); // 见文件后部定义

void CRenderManager::LogAVDiag()
{
  // 1 Hz 节流放在最前面：两个分支共用，且 TakePresentStats() 会清零累计量，
  // 每秒只能取一次 —— 无论当前是 INFO 还是 DEBUG。
  if (!m_avDiagTimer.IsTimePast())
    return;
  m_avDiagTimer = XbmcThreads::EndTime<>(1000ms);

  // 第一段：上屏节奏，无条件打 INFO —— 长跑就是 INFO 级，这一行不能又被级别挡住。
  // 判据：present≈刷新率且 avg≈1/刷新率 → 交换链在等 vsync；avg≈16.7ms 而 HDMI 是 120Hz → 合成 60Hz。
  if (auto* resources = DX::DeviceResources::Get())
  {
    uint32_t hdmiWidth = 0;
    uint32_t hdmiHeight = 0;
    float hdmiRefresh = 0.0f;
    resources->GetHdmiModeInfo(hdmiWidth, hdmiHeight, hdmiRefresh);

    uint64_t presentCount = 0;
    double presentAvgMs = 0.0;
    resources->TakePresentStats(presentCount, presentAvgMs);

    if (auto* winSystem = CServiceBroker::GetWinSystem())
    {
      auto& gfx = winSystem->GetGfxContext();
      CLog::LogF(LOGINFO,
                 "render present: hdmiMode={}x{}@{:.3f}Hz resources={:.3f}Hz gfxFPS={:.3f} "
                 "resInfo=\"{}\" latency={:.1f}ms present={}/s avg={:.2f}ms upd={} level={}",
                 hdmiWidth, hdmiHeight, hdmiRefresh, resources->GetRefreshRate(), gfx.GetFPS(),
                 gfx.GetResInfo().strMode, gfx.GetDisplayLatency(), presentCount, presentAvgMs,
                 resources->GetResolutionUpdateCount(),
                 CLog::IsLogLevelLogged(LOGDEBUG) ? "DEBUG" : "INFO");
    }
  }

  // 第二段：队列/bufs 明细，仅 DEBUG。它每帧依赖 m_presentlock 与 m_Queue，噪声大。
  if (!CLog::IsLogLevelLogged(LOGDEBUG))
    return;

  auto ptsText = [](double pts) {
    if (pts == DVD_NOPTS_VALUE)
      return std::string("NOPTS");
    return StringUtils::Format("{:.3f}s", pts / DVD_TIME_BASE);
  };

  std::unique_lock<CCriticalSection> lock(m_presentlock);

  const double srcPts = m_Queue[m_presentsource].pts;
  const double frontPts = m_queued.empty() ? DVD_NOPTS_VALUE : m_Queue[m_queued.front()].pts;

  CLog::LogF(LOGDEBUG,
             "render diag: clock={:.3f}s srcPts={} frontPts={} vpts={} latency={:.3f}s fps={:.3f} "
             "queued={} discard={} free={} showVideo={} presentstep={}({}) src={} past={} bufs[{}]",
             m_dvdClock.GetClock() / DVD_TIME_BASE, ptsText(srcPts), ptsText(frontPts),
             ptsText(m_presentpts), m_displayLatency.load() / DVD_TIME_BASE, m_fps,
             static_cast<int>(m_queued.size()), static_cast<int>(m_discard.size()),
             static_cast<int>(m_free.size()), m_showVideo.load() ? 1 : 0,
             static_cast<int>(m_presentstep), PresentStepName(static_cast<int>(m_presentstep)),
             m_presentsource, m_presentsourcePast, BufferStateText());
}

// t35：presentstep 打名字，排查时不用对照数字（0 IDLE / 1 FLIP / 2 FRAME / 3 FRAME2 / 4 READY）
static const char* PresentStepName(int step)
{
  switch (step)
  {
    case 0:
      return "IDLE";
    case 1:
      return "FLIP";
    case 2:
      return "FRAME";
    case 3:
      return "FRAME2";
    case 4:
      return "READY";
    default:
      return "?";
  }
}

// t35：缓冲持有者诊断。所有迁移点都在这里登记；只记录，不参与任何判定。
void CRenderManager::MarkBuffer(int idx, char owner)
{
  if (idx >= 0 && idx < NUM_BUFFERS)
    m_bufOwner[idx] = owner;
}

std::string CRenderManager::BufferStateText() const
{
  std::string text = "src=";
  for (int i = 0; i < NUM_BUFFERS; i++)
  {
    if (m_bufOwner[i] == BUF_SOURCE)
    {
      text += std::to_string(i) + "(" + std::to_string(m_bufSourceCount[i]) + ")";
      break;
    }
  }

  auto listOf = [this](char owner) {
    std::string list;
    for (int i = 0; i < NUM_BUFFERS; i++)
    {
      if (m_bufOwner[i] == owner)
      {
        if (!list.empty())
          list += ",";
        list += std::to_string(i);
      }
    }
    return list.empty() ? std::string("-") : list;
  };

  text += " queued=[" + listOf(BUF_QUEUED) + "]";
  text += " discard=[" + listOf(BUF_DISCARD) + "]";
  text += " past=[" + listOf(BUF_PAST) + "]";
  text += " free=[" + listOf(BUF_FREE) + "]";
  return text;
}

void CRenderManager::DiscardBuffer()
{
  std::unique_lock<CCriticalSection> lock2(m_presentlock);

  while (!m_queued.empty())
  {
    m_discard.push_back(m_queued.front());
    MarkBuffer(m_queued.front(), BUF_DISCARD);
    m_queued.pop_front();
  }

  if (m_presentstep == PRESENT_READY)
    m_presentstep = PRESENT_IDLE;
  m_presentevent.notifyAll();
}

bool CRenderManager::GetStats(int& lateframes, double& pts, int& queued, int& discard)
{
  std::unique_lock<CCriticalSection> lock(m_presentlock);
  lateframes = m_lateframes / 10;
  pts = m_presentpts;
  queued = static_cast<int>(m_queued.size());
  discard = static_cast<int>(m_discard.size());
  return true;
}

int CRenderManager::GetSkippedFrames() const
{
  return m_QueueSkip;
}

double CRenderManager::GetDelay() const
{
  // 契约要求秒；Kodi 的 GetDelay 是毫秒的视频延迟补偿
  return static_cast<double>(m_videoDelay.load()) / 1000.0;
}

void CRenderManager::CheckEnableClockSync()
{
  // 刷新率是片源帧率的整数倍时才启用 vsync 追随
  double diff = 1.0;

  if (m_fps != 0)
  {
    double fps = static_cast<double>(m_fps);
    double refreshrate, clockspeed;
    int missedvblanks;
    if (m_dvdClock.GetClockInfo(missedvblanks, clockspeed, refreshrate))
      fps *= clockspeed;

    diff = static_cast<double>(CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS()) / fps;
    if (diff < 1.0)
      diff = 1.0 / diff;

    // 与最近整数倍的距离
    diff = std::abs(std::round(diff) - diff);
  }

  if (diff < 0.0005)
  {
    m_clockSync.m_enabled = true;
  }
  else
  {
    m_clockSync.m_enabled = false;
    m_dvdClock.SetVsyncAdjust(0);
  }

  if (m_playerPort)
    m_playerPort->UpdateClockSync(m_clockSync.m_enabled);
}
