// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）
// VideoRenderers/windows/RendererSoftware.{h,cpp}。
// 归类 b（复制 + 补丁）。
//
// 补丁（逐条）：
//   1. 删 DeviceResources::SetMultithreadProtected 切换 —— 本工程在设备初始化时已全局打开
//      D3D11 多线程保护（DeviceResources.cpp），不再按渲染器开关。
//   2. ~CRendererSoftware / Configure 前检查 picture.videoBuffer；GetWeight 在空 buffer 时直接返回，
//      避免 Kodi 原实现解引用空指针。
//   3. Configure 额外校验 D3D11VA 可读回格式与 sws 输入支持；不支持时直接失败并打 ERROR。
//   4. GetDataPlanes / UploadBuffer / ReleasePicture / RenderImpl 补空指针与失败日志；
//      QueueCopyFromGPU 失败（staging 未建）时保留源尺寸，不写入 0 尺寸。
//   5. swscale 源/目标尺寸取 min(buffer 尺寸, 中间目标尺寸)：D3D11VA 纹理可能带对齐 padding，
//      直接按 buffer 尺寸写目标会越界或拉伸底边；正常尺寸下与 Kodi 完全一致。
//   6. 不重写 FinalOutput：本工程 COutputShader::Render 尚无 limited color/对比度/亮度参数，
//      直接走基类 4 参版本；同时 Supports(ERENDERFEATURE) 对亮度/对比度返回 false，
//      避免上层以为软件路径会应用这两个设置。
//   7. RenderBufferImpl 补 GetResource：本工程 CRenderBuffer::GetResource 默认返回 E_NOT_SET，
//      由具体缓冲子类实现（见 RendererDXVA 的同名实现）。

#include "kodi/render/dx/RendererSoftware.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/render/dx/DeviceResources.h"
#include "kodi/render/dx/RenderContext.h"

#include <algorithm>

using namespace Microsoft::WRL;

CRendererBase* CRendererSoftware::Create(CVideoSettings& videoSettings)
{
  return new CRendererSoftware(videoSettings);
}

void CRendererSoftware::GetWeight(std::map<RenderMethod, int>& weights, const VideoPicture& picture)
{
  if (!picture.videoBuffer)
    return;

  unsigned weight = 0;
  const AVPixelFormat av_pixel_format = picture.videoBuffer->GetFormat();

  if (av_pixel_format == AV_PIX_FMT_D3D11VA_VLD)
  {
    const AVPixelFormat sw_format = GetAVFormat(GetDXGIFormat(picture));
    if (sw_format != AV_PIX_FMT_NONE && sws_isSupportedInput(sw_format))
      // double copying (GPU->CPU->(converting)->GPU)
      weight += 100;
  }
  else if (sws_isSupportedInput(av_pixel_format))
    weight += 200;

  if (weight > 0)
    weights[RENDER_SW] = static_cast<int>(weight);
}

CRendererSoftware::CRendererSoftware(CVideoSettings& videoSettings) : CRendererBase(videoSettings)
{
  m_renderMethodName = "Software";
}

CRendererSoftware::~CRendererSoftware()
{
  if (m_srcFilter)
  {
    sws_freeFilter(m_srcFilter);
    m_srcFilter = nullptr;
  }

  if (m_sw_scale_ctx)
  {
    sws_freeContext(m_sw_scale_ctx);
    m_sw_scale_ctx = nullptr;
  }
}

bool CRendererSoftware::Configure(const VideoPicture& picture, float fps, unsigned orientation)
{
  if (!picture.videoBuffer)
  {
    CLog::LogF(LOGERROR, "CRendererSoftware::Configure - videoBuffer 为空");
    return false;
  }

  if (!CRendererBase::Configure(picture, fps, orientation))
    return false;

  // #143：DV 生效时中间目标格式 = DV effect 输出格式（上游 RendererShaders::Configure 同），
  // 否则 = 后缓冲格式（原有口径）；尺寸恒为源尺寸（软解不做 DXVA-HD 缩放）
  if (!CreateIntermediateTarget(m_sourceWidth, m_sourceHeight, true, CurrentIntermediateFormat()))
    return false;

  m_format = picture.videoBuffer->GetFormat();
  if (m_format == AV_PIX_FMT_D3D11VA_VLD)
  {
    m_format = GetAVFormat(GetDXGIFormat(picture));
    if (m_format == AV_PIX_FMT_NONE)
    {
      CLog::LogF(LOGERROR,
                 "CRendererSoftware::Configure - DXGI 格式 {} 无法映射为 swscale 输入格式",
                 static_cast<int>(GetDXGIFormat(picture)));
      return false;
    }
  }

  if (!sws_isSupportedInput(m_format))
  {
    CLog::LogF(LOGERROR, "CRendererSoftware::Configure - swscale 不支持输入格式 {}",
               static_cast<int>(m_format));
    return false;
  }

  m_scaleErrorLogged = false;
  return true;
}

DXGI_FORMAT CRendererSoftware::GetIntermediateTargetFormat() const
{
  auto* winSystem = DX::Windowing();
  return winSystem ? winSystem->GetBackBuffer().GetFormat() : DXGI_FORMAT_UNKNOWN;
}

void CRendererSoftware::ResetIntermediateTarget()
{
  // 软解路径的中间目标要 DYNAMIC（swscale 直接 LockRect 写入），尺寸 = 源尺寸
  CreateIntermediateTarget(m_sourceWidth, m_sourceHeight, true, CurrentIntermediateFormat());
}

bool CRendererSoftware::Supports(ESCALINGMETHOD method) const
{
  return method == VS_SCALINGMETHOD_AUTO || method == VS_SCALINGMETHOD_LINEAR;
}

bool CRendererSoftware::Supports(ERENDERFEATURE feature) const
{
  // 基类 FinalOutput 走 4 参 COutputShader（没有对比度/亮度参数），这里如实声明不支持。
  if (feature == RENDERFEATURE_BRIGHTNESS || feature == RENDERFEATURE_CONTRAST)
    return false;

  return CRendererBase::Supports(feature);
}

void CRendererSoftware::RenderImpl(CD3DTexture& target,
                                   CRect& sourceRect,
                                   CPoint (&destPoints)[4],
                                   uint32_t flags)
{
  (void)sourceRect;
  (void)flags;

  // if creation failed
  if (!m_outputShader)
    return;

  auto it = m_renderBuffers.find(m_iBufferIndex);
  if (it == m_renderBuffers.end() || !it->second)
    return;

  CRenderBuffer* buf = it->second;
  const AVPixelFormat dstFormat = (target.GetFormat() == DXGI_FORMAT_R10G10B10A2_UNORM)
                                      ? AV_PIX_FMT_X2BGR10LE
                                      : AV_PIX_FMT_BGRA;

  const int swsFlags = SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_PRINT_INFO;

  // Known chroma interpolation problems of libswscale as of 7.1.100 / ffmpeg 6.0.1:
  // - 8 bit source and destination: swscale uses a "special converter" limited to nearest
  // neighbor for chroma. It's used when source size = dest size and filter lengths are 1.
  // - AV_PIX_FMT_X2BGR10 destination: full chroma interpolation is not available and there is no
  //  swscale API to retrieve the presence of support.
  //
  // - 10 bit source / 8 bit dest: "normal" scaler is used by default, with good results.
  // For simplicity assume that av_format cannot change 8 > 10 bit mid-stream (perf impact not measurable)

  if (!m_srcFilter && dstFormat == AV_PIX_FMT_BGRA &&
      (buf->av_format == AV_PIX_FMT_YUV420P || buf->av_format == AV_PIX_FMT_NV12))
  {
    m_srcFilter = sws_getDefaultFilter(0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0);

    sws_freeVec(m_srcFilter->lumH);
    SwsVector* vec = sws_allocVec(3);
    vec->coeff[0] = 0.0;
    vec->coeff[1] = 1.0;
    vec->coeff[2] = 0.0;
    m_srcFilter->lumH = vec;
  }

  // D3D11VA 纹理可能按对齐尺寸（如高度 1088）分配，中间目标是片源显示尺寸。
  // 两边取较小值：只转换并写出可见区域，避免越界或把对齐 padding 压进画面。
  const int scaleW = static_cast<int>(std::min<unsigned>(buf->GetWidth(), target.GetWidth()));
  const int scaleH = static_cast<int>(std::min<unsigned>(buf->GetHeight(), target.GetHeight()));
  if (scaleW <= 0 || scaleH <= 0)
    return;

  // 1. convert yuv to rgb
  m_sw_scale_ctx =
      sws_getCachedContext(m_sw_scale_ctx, scaleW, scaleH, buf->av_format, scaleW, scaleH, dstFormat,
                           swsFlags, m_srcFilter, nullptr, nullptr);

  if (!m_sw_scale_ctx)
  {
    if (!m_scaleErrorLogged)
    {
      m_scaleErrorLogged = true;
      CLog::LogF(LOGERROR,
                 "CRendererSoftware - 无法创建 swscale 上下文：{}x{} fmt {} -> {}（本帧不上屏）",
                 scaleW, scaleH, static_cast<int>(buf->av_format), static_cast<int>(dstFormat));
    }
    return;
  }

  sws_setColorspaceDetails(m_sw_scale_ctx, sws_getCoefficients(buf->color_space), buf->full_range,
                           sws_getCoefficients(AVCOL_SPC_BT709), buf->full_range, 0, 1 << 16,
                           1 << 16);

  uint8_t* src[3] = {};
  int srcStride[3] = {};
  if (!buf->GetDataPlanes(src, srcStride))
  {
    if (!m_scaleErrorLogged)
    {
      m_scaleErrorLogged = true;
      CLog::LogF(LOGERROR, "CRendererSoftware - 帧数据不可读（GetDataPlanes 失败，本帧不上屏）");
    }
    return;
  }

  D3D11_MAPPED_SUBRESOURCE mapping = {};
  if (target.LockRect(0, &mapping, D3D11_MAP_WRITE_DISCARD))
  {
    // sws_scale 无条件按 4 个平面拷贝入参（scale_internal 里 memcpy 整个数组），
    // 传入的数组必须声明 4 元素，否则会越界读到栈上相邻数据。
    uint8_t* swsSrc[4] = {src[0], src[1], src[2], nullptr};
    int swsSrcStride[4] = {srcStride[0], srcStride[1], srcStride[2], 0};
    uint8_t* dst[4] = {static_cast<uint8_t*>(mapping.pData), nullptr, nullptr, nullptr};
    int dstStride[4] = {static_cast<int>(mapping.RowPitch), 0, 0, 0};

    sws_scale(m_sw_scale_ctx, swsSrc, swsSrcStride, 0, scaleH, dst, dstStride);

    if (!target.UnlockRect(0))
    {
      if (!m_scaleErrorLogged)
      {
        m_scaleErrorLogged = true;
        CLog::LogF(LOGERROR, "failed to unlock swtarget texture.");
      }
    }
  }
  else if (!m_scaleErrorLogged)
  {
    m_scaleErrorLogged = true;
    CLog::LogF(LOGERROR, "failed to lock swtarget texture into memory.");
  }

  // rotate initial rect
  ReorderDrawPoints(CRect(destPoints[0].x, destPoints[0].y, destPoints[2].x, destPoints[2].y),
                    destPoints);
}

CRenderBuffer* CRendererSoftware::CreateBuffer()
{
  return new CRenderBufferImpl(m_format, m_sourceWidth, m_sourceHeight);
}

CRendererSoftware::CRenderBufferImpl::CRenderBufferImpl(AVPixelFormat av_pix_format,
                                                       unsigned width,
                                                       unsigned height)
  : CRenderBuffer(av_pix_format, width, height)
{
}

CRendererSoftware::CRenderBufferImpl::~CRenderBufferImpl()
{
  CRenderBufferImpl::ReleasePicture();
}

void CRendererSoftware::CRenderBufferImpl::AppendPicture(const VideoPicture& picture)
{
  __super::AppendPicture(picture);

  if (!videoBuffer)
    return;

  if (videoBuffer->GetFormat() == AV_PIX_FMT_D3D11VA_VLD)
  {
    QueueCopyFromGPU();
    if (m_staging && m_sDesc.Width && m_sDesc.Height)
    {
      m_widthTex = m_sDesc.Width;
      m_heightTex = m_sDesc.Height;
    }
  }
}

HRESULT CRendererSoftware::CRenderBufferImpl::GetResource(ID3D11Resource** ppResource,
                                                           unsigned* index) const
{
  if (!ppResource || !index)
    return E_POINTER;
  if (!videoBuffer)
    return E_FAIL;

  auto* hardware = dynamic_cast<IHardwareVideoBuffer*>(videoBuffer);
  if (!hardware)
    return E_NOINTERFACE;

  const HRESULT hr = hardware->GetResource(ppResource);
  if (SUCCEEDED(hr))
    *index = hardware->GetIdx();
  return hr;
}

bool CRendererSoftware::CRenderBufferImpl::GetDataPlanes(uint8_t* (&planes)[3],
                                                         int (&strides)[3])
{
  if (!videoBuffer)
    return false;

  planes[0] = planes[1] = planes[2] = nullptr;
  strides[0] = strides[1] = strides[2] = 0;

  switch (videoBuffer->GetFormat())
  {
    case AV_PIX_FMT_D3D11VA_VLD:
      if (!m_msr.pData)
        return false;
      planes[0] = static_cast<uint8_t*>(m_msr.pData);
      planes[1] = static_cast<uint8_t*>(m_msr.pData) +
                  static_cast<size_t>(m_msr.RowPitch) * m_sDesc.Height;
      strides[0] = strides[1] = static_cast<int>(m_msr.RowPitch);
      break;
    default:
      videoBuffer->GetPlanes(planes);
      videoBuffer->GetStrides(strides);
      break;
  }

  return true;
}

void CRendererSoftware::CRenderBufferImpl::ReleasePicture()
{
  if (m_staging && m_msr.pData != nullptr)
  {
    if (auto* resources = DX::DeviceResources::Get())
    {
      if (auto* context = resources->GetD3DContext())
        context->Unmap(m_staging.Get(), 0);
    }
    m_msr = {};
  }
  __super::ReleasePicture();
}

bool CRendererSoftware::CRenderBufferImpl::UploadBuffer()
{
  if (!videoBuffer)
    return false;

  if (videoBuffer->GetFormat() != AV_PIX_FMT_D3D11VA_VLD)
  {
    m_bLoaded = true;
    return true;
  }

  if (!m_staging)
    return false;

  if (m_msr.pData == nullptr)
  {
    auto* resources = DX::DeviceResources::Get();
    if (!resources || !resources->GetD3DContext())
      return false;

    // map will finish copying data from GPU to CPU
    m_bLoaded = SUCCEEDED(resources->GetD3DContext()->Map(m_staging.Get(), 0, D3D11_MAP_READ, 0,
                                                          &m_msr));
  }

  return m_bLoaded;
}
