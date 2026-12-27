// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）VideoRenderers/WinRenderer.{h,cpp}。
// 归类 b（复制 + 补丁）。
#pragma once

// 渲染器选择器：几何由 CBaseRenderer 算，D3D 实现由 CRendererBase 子类做。
// 已实现 CRendererDXVA（首选）与 CRendererSoftware（DXVA 不可用时的兜底）；
// Pixel Shaders 未移植（缺 CYUV2RGBShader 与卷积 scaler，issue #122 暂缓）。

#include "kodi/render/BaseRenderer.h"

#include <chrono>
#include <memory>

class CRendererBase;
class CVideoBuffer;

class CWinRenderer : public CBaseRenderer
{
public:
  CWinRenderer();
  ~CWinRenderer() override;

  static CBaseRenderer* Create(CVideoBuffer* buffer);
  static bool Register();

  // --- IRenderer
  bool Configure(const VideoPicture& picture, float fps, unsigned int orientation) override;
  bool IsConfigured() override { return m_bConfigured; }
  void AddVideoPicture(const VideoPicture& picture, int index) override;
  void UnInit() override;
  bool Flush(bool saveBuffers) override;
  void SetBufferSize(int numBuffers) override;
  void ReleaseBuffer(int idx) override;
  bool NeedBuffer(int idx) override;
  bool IsGuiLayer() override { return false; }
  CRenderInfo GetRenderInfo() override;
  void Update() override;
  void RenderUpdate(int index, int index2, bool clear, unsigned int flags, unsigned int alpha) override;
  bool ConfigChanged(const VideoPicture& picture) override;
  bool SupportsMultiPassRendering() override { return false; }
  bool Supports(ESCALINGMETHOD method) const override;
  bool Supports(ERENDERFEATURE feature) const override;
  bool WantsDoublePass() override;

  int NextBuffer() const;

private:
  void PreInit();
  CRendererBase* SelectRenderer(const VideoPicture& picture);
  CRect GetScreenRect() const;

  std::unique_ptr<CRendererBase> m_renderer;
  bool m_bConfigured = false;
  // 出图路径的 1 Hz 诊断节流：这条路径静默失败会让整屏停在上一帧（t104），必须可见。
  std::chrono::steady_clock::time_point m_lastRenderDiag;
};
