// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega VideoRenderers/windows/RendererDXVA.cpp。补丁见头文件。

#include "kodi/render/dx/RendererDXVA.h"

#include "kodi/contracts/VideoCodec.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/platform/StringUtils.h"
#include "kodi/render/dx/DecoderBuffer.h"
#include "kodi/render/dx/DeviceResources.h"
#include "kodi/render/dx/DirectXHelper.h"
#include "kodi/render/dx/RenderContext.h"

#include <algorithm>
#include <cstring>

using namespace DXVA;
using namespace Microsoft::WRL;

namespace
{
// Kodi 用 FFALIGN（libavutil），这里只按 32 对齐，自己算，少一个 ffmpeg 依赖点
inline unsigned Align32(unsigned value)
{
  return (value + 31u) & ~31u;
}

// 对照 CWIN32Util::CropSource（platform/win32/WIN32Util.cpp）：把超出目标的画面裁掉，
// 并按比例修正源矩形。旋转分支与上游一致。
void CropSource(CRect& src, CRect& dst, const CRect& target, UINT rotation)
{
  const float s_width = src.Width();
  const float s_height = src.Height();
  const float d_width = dst.Width();
  const float d_height = dst.Height();

  if (dst.x1 < target.x1)
  {
    switch (rotation)
    {
      case 90:
        src.y1 -= (dst.x1 - target.x1) * s_height / d_width;
        break;
      case 180:
        src.x2 += (dst.x1 - target.x1) * s_width / d_width;
        break;
      case 270:
        src.y2 += (dst.x1 - target.x1) * s_height / d_width;
        break;
      default:
        src.x1 -= (dst.x1 - target.x1) * s_width / d_width;
        break;
    }
    dst.x1 = target.x1;
  }
  if (dst.y1 < target.y1)
  {
    switch (rotation)
    {
      case 90:
        src.x1 -= (dst.y1 - target.y1) * s_width / d_height;
        break;
      case 180:
        src.y2 += (dst.y1 - target.y1) * s_height / d_height;
        break;
      case 270:
        src.x2 += (dst.y1 - target.y1) * s_width / d_height;
        break;
      default:
        src.y1 -= (dst.y1 - target.y1) * s_height / d_height;
        break;
    }
    dst.y1 = target.y1;
  }
  if (dst.x2 > target.x2)
  {
    switch (rotation)
    {
      case 90:
        src.y2 -= (dst.x2 - target.x2) * s_height / d_width;
        break;
      case 180:
        src.x1 += (dst.x2 - target.x2) * s_width / d_width;
        break;
      case 270:
        src.y1 += (dst.x2 - target.x2) * s_height / d_width;
        break;
      default:
        src.x2 -= (dst.x2 - target.x2) * s_width / d_width;
        break;
    }
    dst.x2 = target.x2;
  }
  if (dst.y2 > target.y2)
  {
    switch (rotation)
    {
      case 90:
        src.x2 -= (dst.y2 - target.y2) * s_width / d_height;
        break;
      case 180:
        src.y1 += (dst.y2 - target.y2) * s_height / d_height;
        break;
      case 270:
        src.x1 += (dst.y2 - target.y2) * s_width / d_height;
        break;
      default:
        src.y2 -= (dst.y2 - target.y2) * s_height / d_height;
        break;
    }
    dst.y2 = target.y2;
  }

  // 调用方期望整数坐标
  src.x1 = std::floor(src.x1);
  src.y1 = std::floor(src.y1);
  src.x2 = std::ceil(src.x2);
  src.y2 = std::ceil(src.y2);
  dst.x1 = std::floor(dst.x1);
  dst.y1 = std::floor(dst.y1);
  dst.x2 = std::ceil(dst.x2);
  dst.y2 = std::ceil(dst.y2);
}

// 逐行拷贝（Kodi 的 copy_plane / memcpy_aligned 是 SSE2 版，语义相同）。
// P010/P016 的 16bit 容器要求 10bit/12bit 样本左对齐（值 << 6）：软解 yuv420p10le 的
// 样本只有低 10 位有效，直接放进 P010 纹理会被 VideoProcessor 当成 <<6 后的值，
// 结果亮度/色度只剩最低几位 —— 画面变绿且几乎不动（issue #103 软解实机现象）。
// 对应上游 memcpy_aligned(bpp != 0 && bpp != 16) 的 xmm << (16 - bpp)。
// width 是「样本/字节数」：8bit 按字节，10/16bit 按 16bit 样本；行拷贝长度同时受源/目标
// stride 约束，避免奇数宽度色度行在窄 stride 上越界（issue #109）。
void CopyPlane(const uint8_t* src,
               int srcStride,
               unsigned height,
               unsigned width,
               uint8_t* dst,
               int dstStride,
               uint8_t bpp = 8)
{
  if (bpp == 10)
  {
    size_t samples = width;
    if (srcStride > 0)
      samples = std::min(samples, static_cast<size_t>(srcStride) / 2);
    if (dstStride > 0)
      samples = std::min(samples, static_cast<size_t>(dstStride) / 2);
    for (unsigned y = 0; y < height; y++)
    {
      const uint16_t* s = reinterpret_cast<const uint16_t*>(src + static_cast<size_t>(y) * srcStride);
      uint16_t* d = reinterpret_cast<uint16_t*>(dst + static_cast<size_t>(y) * dstStride);
      for (size_t x = 0; x < samples; x++)
        d[x] = static_cast<uint16_t>(s[x] << 6);
    }
    return;
  }
  size_t bytes = bpp == 8 ? width : static_cast<size_t>(width) * 2;
  if (srcStride > 0)
    bytes = std::min(bytes, static_cast<size_t>(srcStride));
  if (dstStride > 0)
    bytes = std::min(bytes, static_cast<size_t>(dstStride));
  for (unsigned y = 0; y < height; y++)
    memcpy(dst + static_cast<size_t>(y) * dstStride, src + static_cast<size_t>(y) * srcStride, bytes);
}

// YUV420P 的 U/V 两个平面 → 交织成 NV12 的 UV 平面
void ConvertYuv420PlanarToNV12(const uint8_t* const (&src)[3],
                               const int (&srcStride)[3],
                               unsigned height,
                               unsigned width,
                               uint8_t* dst,
                               int dstStride,
                               uint8_t bpp)
{
  const unsigned chromaHeight = height >> 1;
  // 奇数宽度按向上取整：Kodi 的 chroma_width = (width + 1) >> 1（memcpy_sse2.h:174、:254），
  // 用 width >> 1 会漏掉最右一列色度（issue #109）。
  size_t chromaWidth = (width + 1) >> 1;
  const size_t bytesPerSample = bpp == 8 ? 1 : 2;
  if (srcStride[1] > 0)
    chromaWidth = std::min(chromaWidth, static_cast<size_t>(srcStride[1]) / bytesPerSample);
  if (srcStride[2] > 0)
    chromaWidth = std::min(chromaWidth, static_cast<size_t>(srcStride[2]) / bytesPerSample);
  if (dstStride > 0)
    chromaWidth = std::min(chromaWidth, static_cast<size_t>(dstStride) / (2 * bytesPerSample));

  for (unsigned y = 0; y < chromaHeight; y++)
  {
    const uint8_t* u = src[1] + static_cast<size_t>(y) * srcStride[1];
    const uint8_t* v = src[2] + static_cast<size_t>(y) * srcStride[2];
    uint8_t* out = dst + static_cast<size_t>(y) * dstStride;

    if (bytesPerSample == 1)
    {
      for (size_t x = 0; x < chromaWidth; x++)
      {
        out[x * 2] = u[x];
        out[x * 2 + 1] = v[x];
      }
    }
    else
    {
      const uint16_t* u16 = reinterpret_cast<const uint16_t*>(u);
      const uint16_t* v16 = reinterpret_cast<const uint16_t*>(v);
      uint16_t* out16 = reinterpret_cast<uint16_t*>(out);
      const uint8_t shift = bpp == 10 ? 6 : 0; // P010 左对齐；上游 convert_yuv420_p01x_chrome 同
      for (size_t x = 0; x < chromaWidth; x++)
      {
        out16[x * 2] = static_cast<uint16_t>(u16[x] << shift);
        out16[x * 2 + 1] = static_cast<uint16_t>(v16[x] << shift);
      }
    }
  }
}
} // namespace

CRendererBase* CRendererDXVA::Create(CVideoSettings& videoSettings)
{
  return new CRendererDXVA(videoSettings);
}

CRendererDXVA::CRendererDXVA(CVideoSettings& videoSettings) : CRendererBase(videoSettings)
{
  m_renderMethodName = "DXVA";
}

// 对照 Kodi RendererDXVA.cpp:30-92：给「选哪个渲染器」打分
void CRendererDXVA::GetWeight(std::map<RenderMethod, int>& weights, const VideoPicture& picture)
{
  unsigned weight = 0;

  if (!picture.videoBuffer)
    return;

  const AVPixelFormat avPixelFormat = picture.videoBuffer->GetFormat();
  const DXGI_FORMAT dxgiFormat = GetDXGIFormat(avPixelFormat, CRendererBase::GetDXGIFormat(picture));

  if (dxgiFormat == DXGI_FORMAT_UNKNOWN)
  {
    CLog::LogF(LOGWARNING, "Unknown texture format is not supported.");
    return;
  }

  if (avPixelFormat != AV_PIX_FMT_D3D11VA_VLD)
  {
    // 软解缓冲要自己建纹理：先验证这个格式能不能建 DYNAMIC 纹理
    CD3D11_TEXTURE2D_DESC texDesc(dxgiFormat, Align32(picture.iWidth), Align32(picture.iHeight), 1, 1,
                                 D3D11_BIND_DECODER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);

    auto* resources = DX::DeviceResources::Get();
    if (!resources || !resources->GetD3DDevice() ||
        FAILED(resources->GetD3DDevice()->CreateTexture2D(&texDesc, nullptr, nullptr)))
    {
      CLog::LogF(LOGWARNING, "Texture format {} is not supported.",
                 DX::DXGIFormatToString(dxgiFormat));
      return;
    }
  }

  CEnumeratorHD enumerator;
  if (!enumerator.Open(picture.iWidth, picture.iHeight, dxgiFormat))
    return;

  if (enumerator.SupportedConversions({picture, IntendToRenderAsHDR(picture)}).empty())
  {
    CLog::LogF(LOGWARNING, "DXVA will not be used.");
    return;
  }

  if (avPixelFormat == AV_PIX_FMT_D3D11VA_VLD)
  {
    weight += 1000;
  }
  else if (avPixelFormat == AV_PIX_FMT_NV12 || avPixelFormat == AV_PIX_FMT_P010 ||
           avPixelFormat == AV_PIX_FMT_P016)
  {
    weight += 500; // 单次拷贝
  }
  else if (avPixelFormat == AV_PIX_FMT_YUV420P || avPixelFormat == AV_PIX_FMT_YUV420P10 ||
           avPixelFormat == AV_PIX_FMT_YUV420P16)
  {
    weight += 400; // 单次拷贝 + 格式转换
  }

  // 交织的硬解素材优先走 DXVA（交给处理器的去隔行）
  if (avPixelFormat == AV_PIX_FMT_D3D11VA_VLD && (picture.iFlags & DVP_FLAG_INTERLACED))
    weight += 1000;

  if (weight > 0)
    weights[RENDER_DXVA] = static_cast<int>(weight);
}

CRenderInfo CRendererDXVA::GetRenderInfo()
{
  CRenderInfo info = CRendererBase::GetRenderInfo();
  info.m_deintMethods.push_back(VS_INTERLACEMETHOD_DXVA_AUTO);
  return info;
}

bool CRendererDXVA::Configure(const VideoPicture& picture, float fps, unsigned orientation)
{
  if (!CRendererBase::Configure(picture, fps, orientation))
    return false;

  if (!picture.videoBuffer)
    return false;

  m_format = picture.videoBuffer->GetFormat();
  const DXGI_FORMAT dxgiFormat = GetDXGIFormat(m_format, CRendererBase::GetDXGIFormat(picture));

  m_enumerator = std::make_shared<CEnumeratorHD>();
  if (!m_enumerator->Open(picture.iWidth, picture.iHeight, dxgiFormat))
  {
    CLog::LogF(LOGERROR, "unable to open DXVA-HD enumerator");
    m_enumerator.reset();
    return false;
  }

  // Kodi RendererDXVA.cpp:123-126：DEBUG 下把「处理器支持的全部转换」打出来（Kodi 还按 LOGVIDEO
  // 组件过滤，平台层没有组件机制，这里只判级别）。t11 拿它和 Kodi 的日志逐行比对。
  if (CLog::IsLogLevelLogged(LOGDEBUG))
  {
    m_enumerator->LogSupportedConversions(
        dxgiFormat, CEnumeratorHD::AvToDxgiColorSpace(DXGIColorSpaceArgs(picture)));
  }

  m_conversionsArgs = SupportedConversionsArgs{picture, IntendToRenderAsHDR(picture)};

  const ProcessorConversions conversions = m_enumerator->SupportedConversions(m_conversionsArgs);
  if (conversions.empty())
  {
    CLog::LogF(LOGERROR, "unable to create DXVA processor: no supported conversion");
    m_enumerator.reset();
    return false;
  }

  m_conversion = ChooseConversion(conversions);
  // 与 kodi.log 对行的一行
  CLog::LogF(LOGINFO, "chosen conversion: {}", m_conversion.ToString());

  m_processor = std::make_unique<CProcessorHD>();
  if (!m_processor->Open(picture, m_enumerator) || !m_processor->SetConversion(m_conversion))
  {
    CLog::LogF(LOGERROR, "unable to create DXVA processor");
    m_processor.reset();
    m_enumerator.reset();
    return false;
  }

  return true;
}

bool CRendererDXVA::NeedBuffer(int idx)
{
  auto it = m_renderBuffers.find(idx);
  if (it == m_renderBuffers.end() || !it->second || !m_processor)
    return false;

  if (it->second->IsLoaded() && (it->second->pictureFlags & DVP_FLAG_INTERLACED))
  {
    if (it->second->frameIdx + (m_processor->PastRefs() * 2u) >=
        m_renderBuffers[m_iBufferIndex]->frameIdx)
      return true;
  }
  return false;
}

void CRendererDXVA::CheckVideoParameters()
{
  CRendererBase::CheckVideoParameters();

  auto it = m_renderBuffers.find(m_iBufferIndex);
  if (it == m_renderBuffers.end() || !it->second)
    return;

  CRenderBuffer* buf = it->second;

  if (m_enumerator)
  {
    const SupportedConversionsArgs args{buf->primaries, buf->color_space, buf->color_transfer,
                                        buf->full_range, ActualRenderAsHDR()};

    if (m_conversionsArgs != args)
    {
      CLog::LogF(LOGINFO, "source format change detected");

      const ProcessorConversions conversions = m_enumerator->SupportedConversions(args);
      // 无可用转换时保留当前那组（Kodi 原注：画面不理想但不会黑屏）
      const ProcessorConversion conversion =
          conversions.empty() ? m_conversion : ChooseConversion(conversions);

      if (m_conversion != conversion)
      {
        CLog::LogF(LOGINFO, "new conversion: {}", conversion.ToString());
        if (m_processor)
          m_processor->SetConversion(conversion);
        m_conversion = conversion;
      }
      m_conversionsArgs = args;
    }
  }

  // 中间目标 = view 尺寸，格式取转换的输出格式（10bit 交换链 → R10G10B10A2）。
  // #143：DV 帧（effect 生效且有 RPU）时改为源尺寸 + effect 输出格式（上游 RendererShaders
  // 的中间目标口径：source 尺寸、格式 = effect 的 display-referred RGB 格式）；无 RPU 的 DV 帧
  // 走 DXVA-HD 的 P010 兜底，回到 view 尺寸 + 转换输出格式（与普通帧同）。
  if (IsDolbyVisionActive() && buf->doviRpu)
    CreateIntermediateTarget(m_sourceWidth, m_sourceHeight, false, CurrentIntermediateFormat());
  else
    CreateIntermediateTarget(m_viewWidth, m_viewHeight, false, m_conversion.m_outputFormat);
}

void CRendererDXVA::ResetIntermediateTarget()
{
  // #143：DisableDolbyVisionEffect / StopDolbyVisionOutput 时把中间目标恢复为 DXVA 的常规形态。
  // Configure 早期（view 尚未算出/未收到 Render）跳过 —— CheckVideoParameters 每帧会接管。
  if (m_viewWidth == 0 || m_viewHeight == 0)
    return;
  CreateIntermediateTarget(m_viewWidth, m_viewHeight, false, m_conversion.m_outputFormat);
}

void CRendererDXVA::RenderImpl(CD3DTexture& target, CRect& sourceRect, CPoint (&destPoints)[4],
                               uint32_t flags)
{
  if (!m_processor)
    return;

  CRect src = sourceRect;
  CRect dst = ApplyTransforms(CRect(destPoints[0].x, destPoints[0].y, destPoints[2].x, destPoints[2].y));
  const CRect trg(0.0f, 0.0f, static_cast<float>(target.GetWidth()),
                  static_cast<float>(target.GetHeight()));

  CropSource(src, dst, trg, m_renderOrientation);

  auto it = m_renderBuffers.find(m_iBufferIndex);
  if (it == m_renderBuffers.end() || !it->second)
    return;

  CRenderBuffer* buf = it->second;
  CRenderBuffer* views[8] = {};
  FillBuffersSet(views);

  m_processor->Render(src, dst, target.Get(), views, flags, static_cast<UINT>(buf->frameIdx % UINT32_MAX),
                      m_renderOrientation, m_videoSettings.m_Contrast, m_videoSettings.m_Brightness);

  // DXVA-HD 已经把画面缩放+摆位到 dst，最终输出的源矩形/目标点要换成它算出来的
  dst.GetQuad(&destPoints[0]);
  sourceRect = dst;
}

CRect CRendererDXVA::ApplyTransforms(const CRect& destRect) const
{
  CRect result;
  CPoint rotated[4];
  ReorderDrawPoints(destRect, rotated);

  switch (m_renderOrientation)
  {
    case 90:
      result = CRect(rotated[3].x, rotated[3].y, rotated[1].x, rotated[1].y);
      break;
    case 180:
      result = destRect;
      break;
    case 270:
      result = CRect(rotated[1].x, rotated[1].y, rotated[3].x, rotated[3].y);
      break;
    default:
      // Kodi 这里调 GfxContext::StereoCorrection()；契约里没有该成员，2D 播放是恒等变换
      result = destRect;
      break;
  }

  return result;
}

void CRendererDXVA::FillBuffersSet(CRenderBuffer* (&buffers)[8])
{
  int past = 0;
  int future = 0;

  CRenderBuffer* buf = m_renderBuffers[m_iBufferIndex];
  buffers[2] = buf;

  // 未来帧：T+2、T+4（frameIdx 每次 +2）
  while (future < 2)
  {
    bool found = false;
    for (int i = 0; i < m_iNumBuffers; i++)
    {
      if (m_renderBuffers[i]->frameIdx == buf->frameIdx + (future * 2 + 2))
      {
        if (m_renderBuffers[i]->IsLoaded() || m_renderBuffers[i]->UploadBuffer())
        {
          buffers[1 - future++] = m_renderBuffers[i];
          found = true;
          break;
        }
      }
    }
    if (!found)
      break;
  }

  // 过去帧：T-2..T-8
  while (past < 4)
  {
    bool found = false;
    for (int i = 0; i < m_iNumBuffers; i++)
    {
      if (m_renderBuffers[i]->frameIdx == buf->frameIdx - (past * 2 + 2))
      {
        if (m_renderBuffers[i]->IsLoaded())
        {
          buffers[3 + past++] = m_renderBuffers[i];
          found = true;
          break;
        }
      }
    }
    if (!found)
      break;
  }
}

bool CRendererDXVA::Supports(ERENDERFEATURE feature) const
{
  if (feature == RENDERFEATURE_BRIGHTNESS || feature == RENDERFEATURE_CONTRAST ||
      feature == RENDERFEATURE_ROTATION)
  {
    if (m_processor)
      return m_processor->Supports(feature);
    return false;
  }

  return CRendererBase::Supports(feature);
}

bool CRendererDXVA::Supports(ESCALINGMETHOD method) const
{
  // CRendererHQ 未移植：只有硬件缩放与 AUTO 可用（软件卷积 scaler 属 PS 渲染器路径）
  return method == VS_SCALINGMETHOD_DXVA_HARDWARE || method == VS_SCALINGMETHOD_AUTO;
}

CRenderBuffer* CRendererDXVA::CreateBuffer()
{
  return new CRenderBufferImpl(m_format, m_sourceWidth, m_sourceHeight);
}

std::string CRendererDXVA::GetRenderMethodDebugInfo() const
{
  return StringUtils::Format("conversion: {}", m_conversion.ToString());
}

DXGI_FORMAT CRendererDXVA::GetDXGIFormat(AVPixelFormat format, DXGI_FORMAT default_fmt)
{
  return CRenderBufferImpl::GetDXGIFormat(format, default_fmt);
}

ProcessorConversion CRendererDXVA::ChooseConversion(const ProcessorConversions& conversions) const
{
  auto* winSystem = DX::Windowing();

  const bool preferHighPrecision =
      winSystem && winSystem->IsHighPrecisionProcessingSettingEnabled();

  const bool tenBitBackBuffer =
      winSystem && winSystem->GetBackBuffer().GetFormat() == DXGI_FORMAT_R10G10B10A2_UNORM;

  // 10bit 交换链或用户开了高精度 → 优先 R10G10B10A2 输出
  if (preferHighPrecision || tenBitBackBuffer)
  {
    const auto it = std::find_if(conversions.cbegin(), conversions.cend(),
                                 [](const ProcessorConversion& c) {
                                   return c.m_outputFormat == DXGI_FORMAT_R10G10B10A2_UNORM;
                                 });
    if (it != conversions.end())
      return *it;

    CLog::LogF(LOGDEBUG, "no compatible high precision format found.");
  }

  const auto it = std::find_if(conversions.cbegin(), conversions.cend(),
                               [](const ProcessorConversion& c) {
                                 return c.m_outputFormat == DXGI_FORMAT_B8G8R8A8_UNORM;
                               });
  if (it != conversions.end())
    return *it;

  CLog::LogF(LOGWARNING, "no conversion to wanted formats found, defaulting to first conversion.");
  return conversions.front();
}

// ---------------------------------------------------------------- CRenderBufferImpl

CRendererDXVA::CRenderBufferImpl::CRenderBufferImpl(AVPixelFormat av_pix_format, unsigned width,
                                                    unsigned height)
  : CRenderBuffer(av_pix_format, width, height)
{
  const DXGI_FORMAT dxgiFormat = GetDXGIFormat(av_pix_format);
  if (dxgiFormat == DXGI_FORMAT_UNKNOWN)
    return;

  m_widthTex = Align32(width);
  m_heightTex = Align32(height);

  if (!m_texture.Create(m_widthTex, m_heightTex, 1, D3D11_USAGE_DYNAMIC, dxgiFormat))
  {
    // 典型原因：该格式不支持 DYNAMIC 用法（P010/P016 在部分驱动上要求 DEFAULT + 解码器绑定）
    CLog::LogF(LOGERROR, "unable to create {}x{} {} texture for software upload", m_widthTex,
               m_heightTex, DX::DXGIFormatToString(dxgiFormat));
  }
}

CRendererDXVA::CRenderBufferImpl::~CRenderBufferImpl()
{
  CRenderBufferImpl::ReleasePicture();
}

bool CRendererDXVA::CRenderBufferImpl::UploadBuffer()
{
  if (!videoBuffer)
    return false;

  if (videoBuffer->GetFormat() == AV_PIX_FMT_D3D11VA_VLD)
  {
    // 硬解：纹理就在解码器手里，不需要上传
    m_bLoaded = true;
    return true;
  }

  return UploadToTexture();
}

HRESULT CRendererDXVA::CRenderBufferImpl::GetResource(ID3D11Resource** ppResource,
                                                      unsigned* index) const
{
  if (!ppResource || !index)
    return E_POINTER;

  if (!videoBuffer)
    return E_FAIL;

  if (videoBuffer->GetFormat() == AV_PIX_FMT_D3D11VA_VLD)
  {
    // 解码缓冲只要实现 IHardwareVideoBuffer 就能零拷贝（见 dx/DecoderBuffer.h）
    auto* hardware = dynamic_cast<IHardwareVideoBuffer*>(videoBuffer);
    if (!hardware)
    {
      CLog::LogF(LOGWARNING, "D3D11VA 缓冲没有实现 IHardwareVideoBuffer，无法零拷贝取纹理");
      return E_NOINTERFACE;
    }

    const HRESULT hr = hardware->GetResource(ppResource);
    if (SUCCEEDED(hr))
      *index = hardware->GetIdx();
    return hr;
  }

  ComPtr<ID3D11Resource> resource = m_texture.Get();
  if (!resource)
    return E_FAIL;

  *ppResource = resource.Detach();
  *index = 0;
  return S_OK;
}

DXGI_FORMAT CRendererDXVA::CRenderBufferImpl::GetDXGIFormat(AVPixelFormat format,
                                                            DXGI_FORMAT default_fmt)
{
  switch (format)
  {
    case AV_PIX_FMT_NV12:
    case AV_PIX_FMT_YUV420P:
      return DXGI_FORMAT_NV12;
    case AV_PIX_FMT_P010:
    case AV_PIX_FMT_YUV420P10:
      return DXGI_FORMAT_P010;
    case AV_PIX_FMT_P016:
    case AV_PIX_FMT_YUV420P16:
      return DXGI_FORMAT_P016;
    default:
      return default_fmt;
  }
}

bool CRendererDXVA::CRenderBufferImpl::UploadToTexture()
{
  D3D11_MAPPED_SUBRESOURCE rect = {};
  if (!m_texture.LockRect(0, &rect, D3D11_MAP_WRITE_DISCARD))
    return false;

  uint8_t* pData = static_cast<uint8_t*>(rect.pData);
  uint8_t* dst[2] = {pData, pData + m_texture.GetHeight() * rect.RowPitch};
  const int dstStride[2] = {static_cast<int>(rect.RowPitch), static_cast<int>(rect.RowPitch)};

  uint8_t* src[3] = {};
  int srcStride[3] = {};
  videoBuffer->GetPlanes(src);
  videoBuffer->GetStrides(srcStride);

  const unsigned width = m_width;
  const unsigned height = m_height;
  const AVPixelFormat bufferFormat = videoBuffer->GetFormat();

  if (bufferFormat == AV_PIX_FMT_NV12 || bufferFormat == AV_PIX_FMT_P010 ||
      bufferFormat == AV_PIX_FMT_P016)
  {
    const uint8_t bpp = bufferFormat == AV_PIX_FMT_NV12 ? 8 : 16;
    // 半平面色度每行有 ceil(width/2) 个 UV 对，每对 2 个样本；按 width 拷贝在奇数宽度下
    // 会漏掉最后一对（issue #109）。
    const unsigned chromaWidth = (width + 1) >> 1;
    CopyPlane(src[0], srcStride[0], height, width, dst[0], dstStride[0], bpp);
    CopyPlane(src[1], srcStride[1], height >> 1, chromaWidth * 2, dst[1], dstStride[1], bpp);
  }
  else if (bufferFormat == AV_PIX_FMT_YUV420P)
  {
    CopyPlane(src[0], srcStride[0], height, width, dst[0], dstStride[0]);
    const uint8_t* srcPlanes[3] = {src[0], src[1], src[2]};
    ConvertYuv420PlanarToNV12(srcPlanes, srcStride, height, width, dst[1], dstStride[1], 8);
  }
  else if (bufferFormat == AV_PIX_FMT_YUV420P10 || bufferFormat == AV_PIX_FMT_YUV420P16)
  {
    const uint8_t bpp = bufferFormat == AV_PIX_FMT_YUV420P10 ? 10 : 16;
    CopyPlane(src[0], srcStride[0], height, width, dst[0], dstStride[0], bpp);
    const uint8_t* srcPlanes[3] = {src[0], src[1], src[2]};
    ConvertYuv420PlanarToNV12(srcPlanes, srcStride, height, width, dst[1], dstStride[1], bpp);
  }
  else
  {
    m_texture.UnlockRect(0);
    return false;
  }

  m_bLoaded = m_texture.UnlockRect(0);
  return m_bLoaded;
}
