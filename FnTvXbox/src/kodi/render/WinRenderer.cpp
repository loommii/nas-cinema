// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）VideoRenderers/WinRenderer.cpp。
//
// 补丁：
//   1. RenderMethodDetails 里的 Software / PixelShaders 未实现，表里只留名字与权重 0 ——
//      Configure 会明确失败并打日志；DXVA 已实现（CRendererDXVA）。
//   2. m_iFlags 只算立体模式（GetFlagsStereoMode）；色彩矩阵/色度位置/色彩原色三个 flag 只服务
//      GL/PS shader 路径，DXVA-HD 走 VideoProcessorSetStreamColorSpace（DXVA 任务里做）。
//   3. GetWeight 要具体渲染器类型，未实现的渲染器用权重 0 占位（结构保留，加渲染器时不改判据）。

#include "kodi/render/WinRenderer.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/render/RenderFactory.h"
#include "kodi/render/dx/DeviceResources.h"
#include "kodi/render/dx/RenderContext.h"
#include "kodi/render/dx/RendererBase.h"
#include "kodi/render/dx/RendererDXVA.h"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace
{
struct RenderMethods
{
  RenderMethod method;
  const char* name;
  // 具体渲染器：create 为空表示尚未移植，weight 恒 0
  CRendererBase* (*create)(CVideoSettings&);
  void (*weights)(std::map<RenderMethod, int>&, const VideoPicture&);
};

const RenderMethods kRenderMethods[] = {
    // 软件 / Pixel Shader 两条路要 CYUV2RGBShader + 卷积 scaler，不移植
    {RENDER_SW, "Software", nullptr, nullptr},
    {RENDER_PS, "Pixel Shaders", nullptr, nullptr},
    {RENDER_DXVA, "DXVA", &CRendererDXVA::Create, &CRendererDXVA::GetWeight},
};

// 立体模式 → CBaseRenderer::m_iFlags 的位（Kodi RenderFlags.cpp:GetFlagsStereoMode）
unsigned int GetFlagsStereoMode(const std::string& mode)
{
  static std::map<std::string, unsigned int> convert;
  if (convert.empty())
  {
    convert["mono"] = 0u;
    convert["left_right"] = CONF_FLAGS_STEREO_MODE_SBS | CONF_FLAGS_STEREO_CADANCE_LEFT_RIGHT;
    convert["bottom_top"] = CONF_FLAGS_STEREO_MODE_TAB | CONF_FLAGS_STEREO_CADANCE_RIGHT_LEFT;
    convert["top_bottom"] = CONF_FLAGS_STEREO_MODE_TAB | CONF_FLAGS_STEREO_CADANCE_LEFT_RIGHT;
    convert["right_left"] = CONF_FLAGS_STEREO_MODE_SBS | CONF_FLAGS_STEREO_CADANCE_RIGHT_LEFT;
  }
  auto it = convert.find(mode);
  return it == convert.end() ? 0u : it->second;
}
} // namespace

CBaseRenderer* CWinRenderer::Create(CVideoBuffer* /*buffer*/)
{
  return new CWinRenderer();
}

bool CWinRenderer::Register()
{
  VIDEOPLAYER::CRendererFactory::RegisterRenderer("default", Create);
  return true;
}

CWinRenderer::CWinRenderer()
{
  m_format = 0;
  PreInit();
}

CWinRenderer::~CWinRenderer()
{
  CWinRenderer::UnInit();
}

void CWinRenderer::PreInit()
{
  m_bConfigured = false;
  m_renderer.reset();
}

void CWinRenderer::UnInit()
{
  m_renderer.reset();
  m_bConfigured = false;
}

CRendererBase* CWinRenderer::SelectRenderer(const VideoPicture& picture)
{
  int iRequestedMethod = RENDER_METHOD_AUTO;
  if (auto* component = CServiceBroker::GetSettingsComponent())
    iRequestedMethod = component->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_RENDERMETHOD);

  CLog::LogF(LOGDEBUG, "requested render method: {}", iRequestedMethod);

  std::map<RenderMethod, int> weights;
  for (const auto& details : kRenderMethods)
  {
    weights[details.method] = 0;
    if (details.weights)
      details.weights(weights, picture);
  }

  RenderMethod method = RENDER_INVALID;
  switch (iRequestedMethod)
  {
    case RENDER_METHOD_SOFTWARE:
      if (weights[RENDER_SW])
      {
        method = RENDER_SW;
        break;
      }
      [[fallthrough]];
    case RENDER_METHOD_D3D_PS:
      if (weights[RENDER_PS])
      {
        method = RENDER_PS;
        break;
      }
      [[fallthrough]];
    case RENDER_METHOD_DXVA:
      if (weights[RENDER_DXVA])
      {
        method = RENDER_DXVA;
        break;
      }
      [[fallthrough]];
    case RENDER_METHOD_AUTO:
    default:
    {
      const auto it = std::max_element(weights.begin(), weights.end(),
                                      [](const auto& a, const auto& b) { return a.second < b.second; });
      if (it != weights.end() && it->second > 0)
      {
        method = it->first;
        break;
      }

      // 没有任何渲染器能吃这种 video buffer（DXVA 的 GetWeight 判定为不支持）
      CLog::LogF(LOGERROR, "unable to select render method for video buffer");
      return nullptr;
    }
  }

  for (const auto& details : kRenderMethods)
  {
    if (details.method != method)
      continue;

    CLog::LogF(LOGDEBUG, "selected render method: {}", details.name);
    if (!details.create)
    {
      // 软件 / Pixel Shader 两条路没有移植（见 kRenderMethods 的注释）
      CLog::LogF(LOGERROR, "renderer '{}' is not compiled in yet", details.name);
      return nullptr;
    }
    return details.create(m_videoSettings);
  }

  return nullptr;
}

CRect CWinRenderer::GetScreenRect() const
{
  // Kodi 用 GfxContext 的 GetWidth/GetHeight；UWP 下 view window 就是 0,0,输出宽,输出高
  const CRect view = CServiceBroker::GetWinSystem()->GetGfxContext().GetViewWindow();
  CRect screenRect(0.0f, 0.0f, view.Width(), view.Height());
  return screenRect;
}

bool CWinRenderer::Configure(const VideoPicture& picture, float fps, unsigned int orientation)
{
  m_sourceWidth = picture.iWidth;
  m_sourceHeight = picture.iHeight;
  m_renderOrientation = orientation;
  m_fps = fps;
  m_iFlags = GetFlagsStereoMode(picture.stereoMode);
  m_format = picture.videoBuffer ? static_cast<int>(picture.videoBuffer->GetFormat()) : 0;

  // 输入画面比例 → 视图模式 → 三个矩形，比例正确性全靠这三步
  CalculateFrameAspectRatio(picture.iDisplayWidth, picture.iDisplayHeight);
  SetViewMode(m_videoSettings.m_ViewMode);
  ManageRenderArea();

  m_renderer.reset(SelectRenderer(picture));
  if (!m_renderer || !m_renderer->Configure(picture, fps, orientation))
  {
    m_renderer.reset();
    return false;
  }

  m_bConfigured = true;
  return true;
}

int CWinRenderer::NextBuffer() const
{
  return m_renderer ? m_renderer->NextBuffer() : -1;
}

void CWinRenderer::AddVideoPicture(const VideoPicture& picture, int index)
{
  if (m_renderer)
    m_renderer->AddVideoPicture(picture, index);
}

void CWinRenderer::Update()
{
  if (!m_bConfigured || !m_renderer)
    return;

  ManageRenderArea();
  m_renderer->ManageTextures();
}

void CWinRenderer::RenderUpdate(int index, int index2, bool clear, unsigned int flags, unsigned int alpha)
{
  if (!m_bConfigured || !m_renderer)
  {
    // 静默返回 = 这一帧没有任何视频上屏。1 Hz 报一条，否则屏幕上只看得出来「停在上一帧」。
    const auto now = std::chrono::steady_clock::now();
    if (m_lastRenderDiag.time_since_epoch().count() == 0 ||
        now - m_lastRenderDiag >= std::chrono::seconds(1))
    {
      m_lastRenderDiag = now;
      CLog::LogF(LOGWARNING,
                 "CWinRenderer::RenderUpdate - 跳过：configured={} renderer={}（本帧没有视频上屏）",
                 m_bConfigured, m_renderer ? 1 : 0);
    }
    return;
  }

  auto* resources = DX::DeviceResources::Get();
  if (clear && resources)
  {
    // Kodi 用 GfxContext.Clear(0)；UWP 下等价于清后缓冲（有限范围时用 16,16,16）
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    resources->ClearBackBuffer(black);
  }

  if (auto* winSystem = DX::Windowing())
  {
    winSystem->SetAlphaBlendEnable(alpha < 255);

    ManageRenderArea();

    // 1 Hz：把目标矩形与后缓冲尺寸打出来 —— 矩形退化成 0 时画了等于没画，画面上看不出来。
    const auto now = std::chrono::steady_clock::now();
    if (m_lastRenderDiag.time_since_epoch().count() == 0 ||
        now - m_lastRenderDiag >= std::chrono::seconds(1))
    {
      m_lastRenderDiag = now;
      const CRect screen = GetScreenRect();
      auto& backBuffer = winSystem->GetBackBuffer();
      CLog::LogF(LOGDEBUG,
                 "CWinRenderer::RenderUpdate - dest=({:.0f},{:.0f} {:.0f}x{:.0f}) screen={:.0f}x{:.0f} "
                 "backbuffer={}x{} fmt={} alpha={} clear={}",
                 m_destRect.x1, m_destRect.y1, m_destRect.Width(), m_destRect.Height(),
                 screen.Width(), screen.Height(), backBuffer.GetWidth(), backBuffer.GetHeight(),
                 static_cast<int>(backBuffer.GetFormat()), alpha, clear ? 1 : 0);
    }

    m_renderer->Render(index, index2, winSystem->GetBackBuffer(), m_sourceRect, m_destRect,
                       GetScreenRect(), flags);
    winSystem->SetAlphaBlendEnable(true);
  }
}

void CWinRenderer::SetBufferSize(int numBuffers)
{
  if (m_renderer)
    m_renderer->SetBufferSize(numBuffers);
}

bool CWinRenderer::Flush(bool saveBuffers)
{
  if (!m_bConfigured || !m_renderer)
    return false;

  return m_renderer->Flush(saveBuffers);
}

bool CWinRenderer::Supports(ERENDERFEATURE feature) const
{
  if (!m_bConfigured || !m_renderer)
    return CBaseRenderer::Supports(feature);

  return m_renderer->Supports(feature);
}

bool CWinRenderer::Supports(ESCALINGMETHOD method) const
{
  if (!m_bConfigured || !m_renderer)
    return false;

  return m_renderer->Supports(method);
}

bool CWinRenderer::WantsDoublePass()
{
  if (!m_bConfigured || !m_renderer)
    return false;

  return m_renderer->WantsDoublePass();
}

bool CWinRenderer::ConfigChanged(const VideoPicture& picture)
{
  if (!m_bConfigured)
    return true;

  const int format = picture.videoBuffer ? static_cast<int>(picture.videoBuffer->GetFormat()) : 0;
  return format != m_format;
}

CRenderInfo CWinRenderer::GetRenderInfo()
{
  if (!m_bConfigured || !m_renderer)
    return CBaseRenderer::GetRenderInfo();

  return m_renderer->GetRenderInfo();
}

void CWinRenderer::ReleaseBuffer(int idx)
{
  if (m_renderer)
    m_renderer->ReleaseBuffer(idx);
}

bool CWinRenderer::NeedBuffer(int idx)
{
  if (!m_renderer)
    return false;

  return m_renderer->NeedBuffer(idx);
}
