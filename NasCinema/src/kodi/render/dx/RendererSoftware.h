// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）VideoRenderers/windows/RendererSoftware.{h,cpp}。
// 归类 b（复制 + 补丁）。补丁逐条见 .cpp 顶部。
#pragma once

#include "kodi/render/dx/RendererBase.h"

#include <map>

extern "C"
{
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

class CRendererSoftware : public CRendererBase
{
  class CRenderBufferImpl;

public:
  ~CRendererSoftware() override;

  bool Configure(const VideoPicture& picture, float fps, unsigned orientation) override;
  bool Supports(ESCALINGMETHOD method) const override;
  bool Supports(ERENDERFEATURE feature) const override;

  static CRendererBase* Create(CVideoSettings& videoSettings);
  static void GetWeight(std::map<RenderMethod, int>& weights, const VideoPicture& picture);

protected:
  explicit CRendererSoftware(CVideoSettings& videoSettings);
  // #143：非 DV 时 Software 的中间目标格式 = 后缓冲格式（上游 RendererSoftware 同：缺省
  // CreateIntermediateTarget 的 format 参数取 backbuffer format）；DV 生效时由基类换成 effect 输出格式
  DXGI_FORMAT GetIntermediateTargetFormat() const override;
  void ResetIntermediateTarget() override;
  CRenderBuffer* CreateBuffer() override;
  void RenderImpl(CD3DTexture& target, CRect& sourceRect, CPoint (&destPoints)[4],
                  uint32_t flags) override;

private:
  SwsContext* m_sw_scale_ctx = nullptr;
  SwsFilter* m_srcFilter = nullptr;
  // 一次 Configure 期间只打一次 swscale 失败日志，避免渲染线程每帧刷屏。
  bool m_scaleErrorLogged = false;
};

class CRendererSoftware::CRenderBufferImpl : public CRenderBuffer
{
public:
  explicit CRenderBufferImpl(AVPixelFormat av_pix_format, unsigned width, unsigned height);
  ~CRenderBufferImpl() override;

  void AppendPicture(const VideoPicture& picture) override;
  bool GetDataPlanes(uint8_t* (&planes)[3], int (&strides)[3]) override;
  HRESULT GetResource(ID3D11Resource** ppResource, unsigned* index) const override;

  void ReleasePicture() override;
  bool UploadBuffer() override;

private:
  D3D11_MAPPED_SUBRESOURCE m_msr{};
};
