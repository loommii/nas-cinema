// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）VideoRenderers/BaseRenderer.cpp。
//
// 补丁（语义均不变，逐条说明）：
//   1. CServiceBroker::GetWinSystem()->GetGfxContext() 保留原写法，返回契约 IGraphicContext
//   2. g_graphicsContext.GetStereoView() → GetStereoMode()：契约没有独立的 stereo view
//      （Kodi 里 2D 播放时两者都是 OFF/0，立体不做）
//   3. CDisplaySettings 换成 src/kodi/render/DisplaySettings.h 的同名实现
//   4. MarkDirty() 不发 GUI 脏矩形（本工程没有 Kodi GUI 层），函数体留空
//   5. SettingOptionsRenderMethodsFiller / GetShaderFormat（GL 专用）未移植
//   6. 22.0 对齐（#138 S6）：GetAspectRatio 直接返回 m_sourceFrameRatio（去掉相消的冗余乘法）；
//      ManageRenderArea 的 viewRect 变化打 DEBUG；新增 SetFps / GetOrientation（契约见 VideoRenderer.h）；
//      stereo_view 仍走本工程 GetStereoMode() 整数，未跟 22.0 的 RenderStereoView 枚举（不启 3D）。

#include "BaseRenderer.h"

#include "DisplaySettings.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/MathUtils.h"
#include "kodi/platform/ServiceBroker.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

CBaseRenderer::CBaseRenderer()
{
  for (int i = 0; i < 4; i++)
  {
    m_rotatedDestCoords[i].x = 0;
    m_rotatedDestCoords[i].y = 0;
    m_savedRotatedDestCoords[i].x = 0;
    m_savedRotatedDestCoords[i].y = 0;
  }
}

CBaseRenderer::~CBaseRenderer() = default;

float CBaseRenderer::GetAspectRatio() const
{
  // 22.0：直接返回 m_sourceFrameRatio（21.1 还乘 sourceWidth/sourceHeight * sourceHeight/sourceWidth，
  // 两项正好相消；22.0 去掉了冗余乘法与宽/高为 0 时返回 1.0f 的守卫）
  return m_sourceFrameRatio;
}

void CBaseRenderer::GetVideoRect(CRect& source, CRect& dest, CRect& view) const
{
  source = m_sourceRect;
  dest = m_destRect;
  view = m_viewRect;
}

void CBaseRenderer::ReorderDrawPoints()
{
  // 0 左上、1 右上、2 右下、3 左下
  float origMat[4][2] = {{m_destRect.x1, m_destRect.y1},
                         {m_destRect.x2, m_destRect.y1},
                         {m_destRect.x2, m_destRect.y2},
                         {m_destRect.x1, m_destRect.y2}};

  int pointOffset = static_cast<int>(m_renderOrientation / 90);

  // 渲染器不支持旋转时按 0 度处理，交给 ffmpeg 侧（Kodi 原注）
  if (!Supports(RENDERFEATURE_ROTATION))
    pointOffset = 0;

  for (int destIdx = 0, srcIdx = pointOffset; destIdx < 4; destIdx++)
  {
    m_rotatedDestCoords[destIdx].x = origMat[srcIdx][0];
    m_rotatedDestCoords[destIdx].y = origMat[srcIdx][1];

    srcIdx++;
    srcIdx = srcIdx % 4;
  }
}

void CBaseRenderer::saveRotatedCoords()
{
  for (int i = 0; i < 4; i++)
    m_savedRotatedDestCoords[i] = m_rotatedDestCoords[i];
}

void CBaseRenderer::syncDestRectToRotatedPoints()
{
  m_rotatedDestCoords[0].x = m_destRect.x1;
  m_rotatedDestCoords[0].y = m_destRect.y1;
  m_rotatedDestCoords[1].x = m_destRect.x2;
  m_rotatedDestCoords[1].y = m_destRect.y1;
  m_rotatedDestCoords[2].x = m_destRect.x2;
  m_rotatedDestCoords[2].y = m_destRect.y2;
  m_rotatedDestCoords[3].x = m_destRect.x1;
  m_rotatedDestCoords[3].y = m_destRect.y2;
}

void CBaseRenderer::restoreRotatedCoords()
{
  for (int i = 0; i < 4; i++)
    m_rotatedDestCoords[i] = m_savedRotatedDestCoords[i];
}

void CBaseRenderer::CalcDestRect(float offsetX,
                                 float offsetY,
                                 float width,
                                 float height,
                                 float inputFrameRatio,
                                 float zoomAmount,
                                 float verticalShift,
                                 CRect& destRect)
{
  // 空 view：输出空矩形（调用方据此跳过渲染）
  if (height == 0 || width == 0)
  {
    destRect.SetRect(0.0f, 0.0f, 0.0f, 0.0f);
    return;
  }

  // 尽量放大并保持比例，多出来的部分就是黑边。
  // outputFrameRatio 还要除掉屏幕像素比（用户的 pixelRatio 设置已乘在 inputFrameRatio 上）。
  const float outputResPixelRatio =
      CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo().fPixelRatio;
  float outputFrameRatio =
      inputFrameRatio / (outputResPixelRatio > 0.0f ? outputResPixelRatio : 1.0f);

  // 允许一定误差把画面撑到更大（videoplayer.errorinaspect，单位百分之一）
  auto* settingsComponent = CServiceBroker::GetSettingsComponent();
  const int errorInAspect =
      settingsComponent ? settingsComponent->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_ERRORINASPECT) : 0;
  float fCorrection = width / height / outputFrameRatio - 1.0f;
  const float fAllowed = errorInAspect * 0.01f;
  if (fCorrection > fAllowed)
    fCorrection = fAllowed;
  if (fCorrection < -fAllowed)
    fCorrection = -fAllowed;

  outputFrameRatio *= 1.0f + fCorrection;

  const bool isRotated = (m_renderOrientation == 90 || m_renderOrientation == 270);

  float newWidth;
  float newHeight;

  if (!isRotated)
  {
    newWidth = width;
    newHeight = newWidth / outputFrameRatio;
    if (newHeight > height)
    {
      newHeight = height;
      newWidth = newHeight * outputFrameRatio;
    }
  }
  else
  {
    newHeight = std::min(width, height);
    newWidth = newHeight / outputFrameRatio;
    if (newWidth > width)
    {
      newWidth = std::min(width, height);
      newHeight = newWidth * outputFrameRatio;
    }
  }

  // 用户缩放
  newWidth *= zoomAmount;
  newHeight *= zoomAmount;

  // 差不到一个像素就直接贴满（16:9 片源放到 16:9 屏幕上靠这一步消除 1px 黑边）
  if (std::abs(newWidth - width) < 1.0f)
    newWidth = width;
  if (std::abs(newHeight - height) < 1.0f)
    newHeight = height;

  float posY = (height - newHeight) / 2;
  float posX = (width - newWidth) / 2;

  // 垂直位移 -1..1 只在上下黑边内平移（没有黑边时无效）
  const float blackBarSize = std::max((height - newHeight) / 2.0f, 0.0f);
  posY += blackBarSize * std::max(std::min(verticalShift, 1.0f), -1.0f);

  // -2..-1 与 1..2 会把画面推出屏幕
  const float shiftRange = std::min(newHeight, newHeight - (newHeight - height) / 2.0f);
  if (verticalShift > 1.0f)
    posY += shiftRange * (verticalShift - 1.0f);
  else if (verticalShift < -1.0f)
    posY += shiftRange * (verticalShift + 1.0f);

  destRect.x1 = static_cast<float>(MathUtils::round_int(static_cast<double>(posX + offsetX)));
  destRect.x2 = destRect.x1 + MathUtils::round_int(static_cast<double>(newWidth));
  destRect.y1 = static_cast<float>(MathUtils::round_int(static_cast<double>(posY + offsetY)));
  destRect.y2 = destRect.y1 + MathUtils::round_int(static_cast<double>(newHeight));
}

void CBaseRenderer::CalcNormalRenderRect(float offsetX,
                                         float offsetY,
                                         float width,
                                         float height,
                                         float inputFrameRatio,
                                         float zoomAmount,
                                         float verticalShift)
{
  CalcDestRect(offsetX, offsetY, width, height, inputFrameRatio, zoomAmount, verticalShift,
               m_destRect);

  if (height == 0 || width == 0)
    return;

  // 非全屏视频或校准时与 view 求交，并按比例修正 source（裁剪）
  auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  if (m_alwaysClip || !(gfx.IsFullScreenVideo() || gfx.IsCalibrating()))
  {
    CRect original(m_destRect);
    m_destRect.Intersect(CRect(offsetX, offsetY, offsetX + width, offsetY + height));
    if (m_destRect != original)
    {
      const float scaleX = m_sourceRect.Width() / original.Width();
      const float scaleY = m_sourceRect.Height() / original.Height();
      m_sourceRect.x1 += (m_destRect.x1 - original.x1) * scaleX;
      m_sourceRect.y1 += (m_destRect.y1 - original.y1) * scaleY;
      m_sourceRect.x2 += (m_destRect.x2 - original.x2) * scaleX;
      m_sourceRect.y2 += (m_destRect.y2 - original.y2) * scaleY;
    }
  }

  ReorderDrawPoints();
}

// VCD/SVCD/DVD 的非方形像素修正（Kodi 原注保留在源码，这里只留结论）
void CBaseRenderer::CalculateFrameAspectRatio(unsigned int desired_width, unsigned int desired_height)
{
  if (desired_width == 0 || desired_height == 0)
    return;

  m_sourceFrameRatio = (float)desired_width / desired_height;

  // 容器声明的显示尺寸与解码尺寸一致 → 方形像素，直接用
  if (m_sourceWidth == desired_width && m_sourceHeight == desired_height)
    return;

  if (m_sourceWidth == 0 || m_sourceHeight == 0)
    return;

  const float imageFrameRatio = (float)m_sourceWidth / m_sourceHeight;

  const float PALPixelRatio = 16.0f / 15.0f;
  const float NTSCPixelRatio = 8.0f / 9.0f;
  const float Non4by3Correction = m_sourceFrameRatio / (4.0f / 3.0f);

  if (m_sourceWidth == 352)
  { // VCD
    if (m_sourceHeight == 240)
      m_sourceFrameRatio = imageFrameRatio * NTSCPixelRatio;
    if (m_sourceHeight == 288)
      m_sourceFrameRatio = imageFrameRatio * PALPixelRatio;
  }
  if (m_sourceWidth == 480)
  { // SVCD
    if (m_sourceHeight == 480)
      m_sourceFrameRatio = imageFrameRatio * 3.0f / 2.0f * NTSCPixelRatio * Non4by3Correction;
    if (m_sourceHeight == 576)
      m_sourceFrameRatio = imageFrameRatio * 3.0f / 2.0f * PALPixelRatio * Non4by3Correction;
  }
  if (m_sourceWidth == 720)
  { // DVD
    if (m_sourceHeight == 480)
      m_sourceFrameRatio = imageFrameRatio * NTSCPixelRatio * Non4by3Correction;
    if (m_sourceHeight == 576)
      m_sourceFrameRatio = imageFrameRatio * PALPixelRatio * Non4by3Correction;
  }
}

void CBaseRenderer::ManageRenderArea()
{
  // 22.0：view 尺寸变化时打一条 DEBUG（排查分辨率切换用）
  const CRect newRect = CServiceBroker::GetWinSystem()->GetGfxContext().GetViewWindow();
  if (newRect.Width() != m_viewRect.Width() || newRect.Height() != m_viewRect.Height())
    CLog::Log(LOGDEBUG, "CBaseRenderer::ManageRenderArea: viewRect {:.0f}x{:.0f} -> {:.0f}x{:.0f}",
              m_viewRect.Width(), m_viewRect.Height(), newRect.Width(), newRect.Height());
  m_viewRect = newRect;

  m_sourceRect.x1 = 0.0f;
  m_sourceRect.y1 = 0.0f;
  m_sourceRect.x2 = (float)m_sourceWidth;
  m_sourceRect.y2 = (float)m_sourceHeight;

  const unsigned int stereo_mode = CONF_FLAGS_STEREO_MODE_MASK(m_iFlags);
  int stereo_view = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode();

  if (CONF_FLAGS_STEREO_CADENCE(m_iFlags) == CONF_FLAGS_STEREO_CADANCE_RIGHT_LEFT)
  {
    if (stereo_view == RENDER_STEREO_VIEW_LEFT)
      stereo_view = RENDER_STEREO_VIEW_RIGHT;
    else if (stereo_view == RENDER_STEREO_VIEW_RIGHT)
      stereo_view = RENDER_STEREO_VIEW_LEFT;
  }

  switch (stereo_mode)
  {
    case CONF_FLAGS_STEREO_MODE_TAB:
      if (stereo_view == RENDER_STEREO_VIEW_LEFT)
        m_sourceRect.y2 *= 0.5f;
      else if (stereo_view == RENDER_STEREO_VIEW_RIGHT)
        m_sourceRect.y1 += m_sourceRect.y2 * 0.5f;
      break;

    case CONF_FLAGS_STEREO_MODE_SBS:
      if (stereo_view == RENDER_STEREO_VIEW_LEFT)
        m_sourceRect.x2 *= 0.5f;
      else if (stereo_view == RENDER_STEREO_VIEW_RIGHT)
        m_sourceRect.x1 += m_sourceRect.x2 * 0.5f;
      break;

    default:
      break;
  }

  auto& displaySettings = CDisplaySettings::GetInstance();
  CalcNormalRenderRect(m_viewRect.x1, m_viewRect.y1, m_viewRect.Width(), m_viewRect.Height(),
                       GetAspectRatio() * displaySettings.GetPixelRatio(),
                       displaySettings.GetZoomAmount(), displaySettings.GetVerticalShift());
}

void CBaseRenderer::SetViewMode(int viewMode)
{
  if (viewMode < ViewModeNormal || viewMode > ViewModeZoom110Width)
    viewMode = ViewModeNormal;

  m_videoSettings.m_ViewMode = viewMode;

  // 校准后的全屏尺寸
  const RESOLUTION_INFO info = CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo();
  float screenWidth = (float)(info.Overscan.right - info.Overscan.left);
  float screenHeight = (float)(info.Overscan.bottom - info.Overscan.top);

  const float sourceFrameRatio = GetAspectRatio();

  const bool is43 = (sourceFrameRatio < 8.f / (3.f * std::sqrt(3.f)) &&
                     m_videoSettings.m_ViewMode == ViewModeNormal);

  // 拆分分辨率（半宽/半高的模式串）换算因子
  const float xscale = info.iWidth > 0 ? (float)info.iScreenWidth / (float)info.iWidth : 1.0f;
  const float yscale = info.iHeight > 0 ? (float)info.iScreenHeight / (float)info.iHeight : 1.0f;

  screenWidth *= xscale;
  screenHeight *= yscale;

  auto& displaySettings = CDisplaySettings::GetInstance();
  displaySettings.SetVerticalShift(0.0f);
  displaySettings.SetNonLinearStretched(false);

  auto* settingsComponent = CServiceBroker::GetSettingsComponent();
  const int stretch43 =
      settingsComponent ? settingsComponent->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_STRETCH43) : 0;

  if (m_videoSettings.m_ViewMode == ViewModeZoom || (is43 && stretch43 == ViewModeZoom))
  { // 放大到没有黑边
    displaySettings.SetPixelRatio(1.0f);
    const float outputFrameRatio =
        sourceFrameRatio * displaySettings.GetPixelRatio() / info.fPixelRatio;
    float newHeight = screenHeight;
    float newWidth = newHeight * outputFrameRatio;
    displaySettings.SetZoomAmount(newWidth / screenWidth);
    if (newWidth < screenWidth)
    {
      newWidth = screenWidth;
      newHeight = newWidth / outputFrameRatio;
      displaySettings.SetZoomAmount(newHeight / screenHeight);
    }
  }
  else if (m_videoSettings.m_ViewMode == ViewModeStretch4x3)
  { // 拉到 4:3
    displaySettings.SetZoomAmount(1.0f);
    displaySettings.SetPixelRatio((4.0f / 3.0f) / sourceFrameRatio);
  }
  else if (m_videoSettings.m_ViewMode == ViewModeWideZoom ||
           (is43 && stretch43 == ViewModeWideZoom))
  { // 超级缩放（非线性）
    const float stretchAmount = (screenWidth / screenHeight) * info.fPixelRatio / sourceFrameRatio;
    displaySettings.SetPixelRatio(std::pow(stretchAmount, float(2.0 / 3.0)));
    displaySettings.SetZoomAmount(
        std::pow(stretchAmount, float((stretchAmount < 1.0f) ? -1.0 / 3.0 : 1.0 / 3.0)));
    displaySettings.SetNonLinearStretched(true);
  }
  else if (m_videoSettings.m_ViewMode == ViewModeStretch16x9 ||
           m_videoSettings.m_ViewMode == ViewModeStretch16x9Nonlin ||
           (is43 && (stretch43 == ViewModeStretch16x9 || stretch43 == ViewModeStretch16x9Nonlin)))
  { // 拉到 16:9
    displaySettings.SetZoomAmount(1.0f);
    displaySettings.SetPixelRatio((screenWidth / screenHeight) * info.fPixelRatio / sourceFrameRatio);
    const bool nonlin = (is43 && stretch43 == ViewModeStretch16x9Nonlin) ||
                        m_videoSettings.m_ViewMode == ViewModeStretch16x9Nonlin;
    displaySettings.SetNonLinearStretched(nonlin);
  }
  else if (m_videoSettings.m_ViewMode == ViewModeOriginal)
  { // 按原始高度 1:1 显示
    displaySettings.SetPixelRatio(1.0f);
    const float outputFrameRatio =
        sourceFrameRatio * displaySettings.GetPixelRatio() / info.fPixelRatio;
    float newHeight = screenWidth / outputFrameRatio;
    if (newHeight > screenHeight)
      newHeight = screenHeight;
    displaySettings.SetZoomAmount(newHeight > 0.0f ? m_sourceHeight / newHeight : 1.0f);
  }
  else if (m_videoSettings.m_ViewMode == ViewModeCustom)
  {
    displaySettings.SetZoomAmount(m_videoSettings.m_CustomZoomAmount);
    displaySettings.SetPixelRatio(m_videoSettings.m_CustomPixelRatio);
    displaySettings.SetNonLinearStretched(m_videoSettings.m_CustomNonLinStretch);
    displaySettings.SetVerticalShift(m_videoSettings.m_CustomVerticalShift);
  }
  else if (m_videoSettings.m_ViewMode == ViewModeZoom120Width)
  {
    const float fitHeightZoom = sourceFrameRatio * screenHeight / (info.fPixelRatio * screenWidth);
    displaySettings.SetPixelRatio(1.0f);
    displaySettings.SetZoomAmount(fitHeightZoom < 1.0f ? 1.0f : (fitHeightZoom > 1.2f ? 1.2f : fitHeightZoom));
  }
  else if (m_videoSettings.m_ViewMode == ViewModeZoom110Width)
  {
    const float fitHeightZoom = sourceFrameRatio * screenHeight / (info.fPixelRatio * screenWidth);
    displaySettings.SetPixelRatio(1.0f);
    displaySettings.SetZoomAmount(fitHeightZoom < 1.0f ? 1.0f : (fitHeightZoom > 1.1f ? 1.1f : fitHeightZoom));
  }
  else // ViewModeNormal
  {
    displaySettings.SetPixelRatio(1.0f);
    displaySettings.SetZoomAmount(1.0f);
  }

  // 把生效值回写到 custom 字段（Kodi 的 @TODO，行为相同）
  m_videoSettings.m_CustomZoomAmount = displaySettings.GetZoomAmount();
  m_videoSettings.m_CustomPixelRatio = displaySettings.GetPixelRatio();
  m_videoSettings.m_CustomNonLinStretch = displaySettings.IsNonLinearStretched();
  m_videoSettings.m_CustomVerticalShift = displaySettings.GetVerticalShift();
}

void CBaseRenderer::MarkDirty()
{
  // 没有 Kodi GUI 层，脏矩形无接收方。
}

void CBaseRenderer::SetVideoSettings(const CVideoSettings& settings)
{
  m_videoSettings = settings;
}

bool CBaseRenderer::Supports(ERENDERFEATURE feature) const
{
  switch (feature)
  {
    case RENDERFEATURE_BRIGHTNESS:
    case RENDERFEATURE_CONTRAST:
    case RENDERFEATURE_STRETCH:
    case RENDERFEATURE_NONLINSTRETCH:
    case RENDERFEATURE_ZOOM:
    case RENDERFEATURE_VERTICAL_SHIFT:
    case RENDERFEATURE_PIXEL_RATIO:
    case RENDERFEATURE_ROTATION:
    case RENDERFEATURE_POSTPROCESS:
    case RENDERFEATURE_TONEMAP:
      return true;
    default:
      return false;
  }
}
