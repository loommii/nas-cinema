// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega VideoRenderers/windows/RendererDXVA.{h,cpp}。
// 归类 b（复制 + 补丁）：
//   · 不继承 CRendererHQ（HQ 卷积 scaler 属 PS 渲染器路径，不移植）→ HasHQScaler() 恒 false
//   · StereoCorrection() 契约里没有（2D 播放恒等），ApplyTransforms 的 default 分支直接用 destRect
//   · 软件缓冲上传用逐行 memcpy 代替 Kodi 的 SSE2 版（utils/memcpy_sse2.h 未移植），结果一致、略慢
#pragma once

#include "kodi/render/dx/DXVAEnumeratorHD.h"
#include "kodi/render/dx/DXVAHD.h"
#include "kodi/render/dx/RendererBase.h"

#include <map>
#include <memory>

class CRendererDXVA : public CRendererBase
{
public:
  class CRenderBufferImpl;
  ~CRendererDXVA() override = default;

  CRenderInfo GetRenderInfo() override;
  bool Supports(ESCALINGMETHOD method) const override;
  bool Supports(ERENDERFEATURE feature) const override;
  bool WantsDoublePass() override { return true; }
  bool Configure(const VideoPicture& picture, float fps, unsigned orientation) override;
  bool NeedBuffer(int idx) override;

  static CRendererBase* Create(CVideoSettings& videoSettings);
  // WinRenderer 用它给「要不要选 DXVA」打分（Kodi RendererDXVA.cpp:30-92）
  static void GetWeight(std::map<RenderMethod, int>& weights, const VideoPicture& picture);
  static DXGI_FORMAT GetDXGIFormat(AVPixelFormat format, DXGI_FORMAT default_fmt);

protected:
  explicit CRendererDXVA(CVideoSettings& videoSettings);

  void CheckVideoParameters() override;
  void RenderImpl(CD3DTexture& target, CRect& sourceRect, CPoint (&destPoints)[4], uint32_t flags) override;
  CRenderBuffer* CreateBuffer() override;
  std::string GetRenderMethodDebugInfo() const override;

  // HQ scaler 不移植：中间目标永远是 view 尺寸，DXVA-HD 一次缩放
  bool HasHQScaler() const { return false; }

  // #143：非 DV 时 DXVA 的中间目标格式 = DXVA-HD 转换的输出格式（配合 CheckVideoParameters 重建）
  DXGI_FORMAT GetIntermediateTargetFormat() const override { return m_conversion.m_outputFormat; }
  void ResetIntermediateTarget() override;

private:
  void FillBuffersSet(CRenderBuffer* (&buffers)[8]);
  CRect ApplyTransforms(const CRect& destRect) const;
  DXVA::ProcessorConversion ChooseConversion(const DXVA::ProcessorConversions& conversions) const;

  std::unique_ptr<DXVA::CProcessorHD> m_processor;
  std::shared_ptr<DXVA::CEnumeratorHD> m_enumerator;
  DXVA::ProcessorConversion m_conversion;
  DXVA::SupportedConversionsArgs m_conversionsArgs;
};

// 渲染缓冲。两条来源：
//   · 硬解（D3D11VA）：纹理来自解码器（IHardwareVideoBuffer），零拷贝
//   · 软解/其他：自己建一张 DYNAMIC 纹理并上传（Kodi 同结构）
class CRendererDXVA::CRenderBufferImpl : public CRenderBuffer
{
public:
  CRenderBufferImpl(AVPixelFormat av_pix_format, unsigned width, unsigned height);
  ~CRenderBufferImpl() override;

  bool UploadBuffer() override;
  HRESULT GetResource(ID3D11Resource** ppResource, unsigned* index) const override;

  static DXGI_FORMAT GetDXGIFormat(AVPixelFormat format, DXGI_FORMAT default_fmt = DXGI_FORMAT_UNKNOWN);

private:
  bool UploadToTexture();

  CD3DTexture m_texture;
};
