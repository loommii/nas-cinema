// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）VideoRenderers/BaseRenderer.{h,cpp}。
// 归类 b（复制 + 补丁）：几何公式一行未改，只把全局服务换成契约/平台层的同名访问器。
#pragma once

// 【画面比例正确性都在这里】：
//   CalcDestRect        → 片源尺寸在 view 里最大内接 + 居中 + 黑边
//   CalcNormalRenderRect→ 上面再按需要裁剪（非全屏/校准时与 view 求交）
//   ManageRenderArea    → 每帧把 view/source/dest 三个矩形算好，渲染器只读
//   SetViewMode         → Zoom/Stretch/Original/Custom 等模式的 pixelRatio+zoomAmount
// 4K 片源放到 2560x1440 上的「16:9 满屏 / 2.39:1 上下黑边」就是这里算出来的。

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/contracts/VideoRenderer.h"

#include <utility>
#include <vector>

#define MAX_FIELDS 3
#define NUM_BUFFERS 6

// windowing/GraphicContext.h 的立体视图常量（ManageRenderArea 用它裁左右/上下半屏）
#define RENDER_STEREO_VIEW_OFF 0
#define RENDER_STEREO_VIEW_LEFT 1
#define RENDER_STEREO_VIEW_RIGHT 2

enum EFIELDSYNC
{
  FS_NONE,
  FS_TOP,
  FS_BOT
};

// Render Methods（cores/VideoPlayer/VideoRenderers/BaseRenderer.h:36-44）
enum RenderMethods
{
  RENDER_METHOD_AUTO = 0,
  RENDER_METHOD_GLSL,
  RENDER_METHOD_SOFTWARE,
  RENDER_METHOD_D3D_PS,
  RENDER_METHOD_DXVA,
  RENDER_OVERLAYS = 99 // to retain compatibility
};

class CBaseRenderer : public IRenderer
{
public:
  CBaseRenderer();
  ~CBaseRenderer() override;

  // --- 子类实现（IRenderer 的纯虚部分由子类继续实现）
  CRenderInfo GetRenderInfo() override { return CRenderInfo(); }
  // Kodi CBaseRenderer.h:60-64 的默认实现（渲染器不支持时什么都不做）
  bool Flush(bool /*saveBuffers*/) override { return false; }
  void SetBufferSize(int /*numBuffers*/) override {}
  void ReleaseBuffer(int /*idx*/) override {}
  bool NeedBuffer(int /*idx*/) override { return false; }
  bool IsGuiLayer() override { return false; }
  bool Supports(ERENDERFEATURE feature) const override;
  void SetViewMode(int viewMode) override;
  void SetVideoSettings(const CVideoSettings& settings) override;
  void GetVideoRect(CRect& source, CRect& dest, CRect& view) const override;
  float GetAspectRatio() const override;

  // 22.0：只变帧率时由 RenderManager::Configure 直接改，免重建渲染器。
  void SetFps(float fps) override { m_fps = fps; }
  // 22.0：当前旋转角（度）。
  unsigned int GetOrientation() const override { return m_renderOrientation; }

  // --- 视图模式（IRenderer 里没有，留给子类与 UI 阶段用）
  void EnableAlwaysClip() { m_alwaysClip = true; }

  // Kodi 的 SettingOptionsRenderMethodsFiller 依赖设置框架与本地化字符串，本工程没有，未移植。

protected:
  void CalcDestRect(float offsetX,
                    float offsetY,
                    float width,
                    float height,
                    float inputFrameRatio,
                    float zoomAmount,
                    float verticalShift,
                    CRect& destRect);
  void CalcNormalRenderRect(float offsetX, float offsetY, float width, float height,
                            float inputFrameRatio, float zoomAmount, float verticalShift);
  void CalculateFrameAspectRatio(unsigned int desired_width, unsigned int desired_height);
  virtual void ManageRenderArea();
  virtual void ReorderDrawPoints();
  void MarkDirty();

  // 供需要「保存/恢复 dest 点」的子类使用（RendererShaders 的多 pass 路径）
  void saveRotatedCoords();
  void syncDestRectToRotatedPoints();
  void restoreRotatedCoords();

  unsigned int m_sourceWidth = 720;
  unsigned int m_sourceHeight = 480;
  float m_sourceFrameRatio = 1.0f;
  float m_fps = 0.0f;

  unsigned int m_renderOrientation = 0; // 逆时针角度
  // 0 左上、1 右上、2 右下、3 左下（CRect::GetQuad 的约定）
  CPoint m_rotatedDestCoords[4];
  CPoint m_savedRotatedDestCoords[4];

  CRect m_destRect;
  CRect m_sourceRect;
  CRect m_viewRect;

  unsigned m_iFlags = 0;
  int m_format = 0; // AVPixelFormat；头文件不引 ffmpeg，用 int（只做相等比较）

  CVideoSettings m_videoSettings;

private:
  bool m_alwaysClip = false;
};
