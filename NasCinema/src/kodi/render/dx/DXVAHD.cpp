// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega VideoRenderers/HwDecRender/DXVAHD.cpp。补丁见头文件。

#define DEFAULT_STREAM_INDEX (0)

#include "kodi/render/dx/DXVAHD.h"

#include "kodi/contracts/VideoRenderer.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/render/dx/DeviceResources.h"
#include "kodi/render/dx/DirectXHelper.h"
#include "kodi/render/dx/RenderContext.h"
#include "kodi/render/dx/RendererBase.h"

#include <algorithm>
#include <mutex>
#include <vector>

using namespace DXVA;
using namespace Microsoft::WRL;

CProcessorHD::~CProcessorHD()
{
  UnInit();
}

void CProcessorHD::UnInit()
{
  std::unique_lock<CCriticalSection> lock(m_section);
  m_enumerator = nullptr;
  // 22.0：清掉能力缓存，避免下次 Open/ReInit 前仍被视为已探测有效
  m_procCaps.m_valid = false;
  Close();
}

void CProcessorHD::Close()
{
  std::unique_lock<CCriticalSection> lock(m_section);
  m_pVideoProcessor = nullptr;
  m_pVideoContext = nullptr;
  m_pVideoDevice = nullptr;
  m_configured = false;
  ClearViewCache();
}

void CProcessorHD::ClearViewCache()
{
  m_inputViews.clear();
  m_outputViews.clear();
}

// 对照 Kodi DXVAHD.cpp:88-118
bool CProcessorHD::InitProcessor()
{
  m_pVideoDevice = nullptr;
  m_pVideoContext = nullptr;

  auto* resources = DX::DeviceResources::Get();
  if (!resources || !resources->GetD3DDevice())
  {
    CLog::LogF(LOGWARNING, "video processor: DeviceResources 未就绪");
    return false;
  }

  HRESULT hr = resources->GetD3DContext()->QueryInterface(IID_PPV_ARGS(m_pVideoContext.GetAddressOf()));
  if (FAILED(hr))
  {
    CLog::LogF(LOGWARNING, "video context initialization is failed. Error {}",
               DX::GetErrorDescription(hr));
    return false;
  }

  if (FAILED(hr = resources->GetD3DDevice()->QueryInterface(IID_PPV_ARGS(m_pVideoDevice.GetAddressOf()))))
  {
    CLog::LogF(LOGWARNING, "video device initialization is failed. Error {}",
               DX::GetErrorDescription(hr));
    return false;
  }

  if (!m_enumerator)
    return false;

  m_procCaps = m_enumerator->ProbeProcessorCaps();
  return m_procCaps.m_valid;
}

bool CProcessorHD::CheckFormats() const
{
  if (!m_isValidConversion)
    return true;

  return m_enumerator && m_enumerator->IsFormatSupportedOutput(m_conversion.m_outputFormat);
}

bool CProcessorHD::Open(const VideoPicture& picture, std::shared_ptr<CEnumeratorHD> enumerator)
{
  Close();

  std::unique_lock<CCriticalSection> lock(m_section);

  m_color_primaries = picture.color_primaries;
  m_color_transfer = picture.color_transfer;
  m_enumerator = std::move(enumerator);

  if (!InitProcessor())
    return false;

  return OpenProcessor();
}

bool CProcessorHD::ReInit()
{
  std::unique_lock<CCriticalSection> lock(m_section);
  Close();

  if (!InitProcessor())
    return false;

  return CheckFormats();
}

// 对照 Kodi DXVAHD.cpp:160-232。这四条是 DXVA-HD 在 Xbox 上能用的关键。
bool CProcessorHD::OpenProcessor()
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if ((!m_pVideoDevice || !m_pVideoContext || !m_enumerator || !m_procCaps.m_valid) && !ReInit())
  {
    CLog::LogF(LOGDEBUG, "invalid state, failed to re-initialize.");
    return false;
  }

  CLog::LogF(LOGDEBUG, "creating processor.");

  m_pVideoProcessor = m_enumerator->CreateVideoProcessor(m_procCaps.m_procIndex);
  if (!m_pVideoProcessor)
  {
    CLog::LogF(LOGDEBUG, "failed creating video processor.");
    return false;
  }

  // 关掉驱动的自动处理（去隔行/去噪由我们显式指定），并固定帧率转换策略
  m_pVideoContext->VideoProcessorSetStreamAutoProcessingMode(m_pVideoProcessor.Get(), 0, FALSE);
  m_pVideoContext->VideoProcessorSetStreamOutputRate(
      m_pVideoProcessor.Get(), 0, D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL, FALSE, 0);

  // 允许对处理器的输出纹理再做 shader 采样（我们要用输出 shader 做色调映射）
  ComPtr<ID3D11VideoContext1> videoCtx1;
  if (SUCCEEDED(m_pVideoContext.As(&videoCtx1)))
    videoCtx1->VideoProcessorSetOutputShaderUsage(m_pVideoProcessor.Get(), 1);
  else
    CLog::LogF(LOGWARNING, "unable to retrieve ID3D11VideoContext1 to allow usage of shaders on "
                           "video processor output surfaces.");

  // 输出背景（黑）：letterbox 区域由处理器填黑
  D3D11_VIDEO_COLOR color;
  color.YCbCr = {0.0625f, 0.5f, 0.5f, 1.0f};
  m_pVideoContext->VideoProcessorSetOutputBackgroundColor(m_pVideoProcessor.Get(), TRUE, &color);

  // AMD/HDR：处理器默认会做色调映射并改动高码值，我们要的是「直通 + 自己映射」。
  // 骗它说显示器支持全 PQ 档位（0-10000 nits）即可关掉（Kodi DXVAHD.cpp:201-229）。
  const DXGI_ADAPTER_DESC ad = DX::DeviceResources::Get()->GetAdapterDesc();
  const bool streamIsHDR =
      (m_color_primaries == AVCOL_PRI_BT2020) &&
      (m_color_transfer == AVCOL_TRC_SMPTE2084 || m_color_transfer == AVCOL_TRC_ARIB_STD_B67);

  if (m_procCaps.m_hasMetadataHDR10Support && ad.VendorId == DX::PCIV_AMD && streamIsHDR)
  {
    ComPtr<ID3D11VideoContext2> videoCtx2;
    if (SUCCEEDED(m_pVideoContext.As(&videoCtx2)))
    {
      DXGI_HDR_METADATA_HDR10 hdr10 = {};
      hdr10.MaxMasteringLuminance = 10000;
      hdr10.MinMasteringLuminance = 0;

      videoCtx2->VideoProcessorSetOutputHDRMetaData(m_pVideoProcessor.Get(),
                                                    DXGI_HDR_METADATA_TYPE_HDR10,
                                                    sizeof(DXGI_HDR_METADATA_HDR10), &hdr10);

      CLog::LogF(LOGDEBUG, "video processor tone mapping disabled.");
    }
    else
    {
      CLog::LogF(LOGDEBUG,
                 "unable to retrieve ID3D11VideoContext2 to disable video processor tone mapping.");
    }
  }

  return true;
}

// ProcAmp 滤镜：把用户的 0..100 映射到驱动给的 [min,max] 区间（Kodi DXVAHD.cpp:234-254）
void CProcessorHD::ApplyFilter(D3D11_VIDEO_PROCESSOR_FILTER filter, int value, int min, int max,
                               int def) const
{
  if (static_cast<size_t>(filter) >= NUM_FILTERS)
    return;

  if (!m_procCaps.m_Filters[filter].bSupported)
    return;

  const D3D11_VIDEO_PROCESSOR_FILTER_RANGE range = m_procCaps.m_Filters[filter].Range;
  int val;

  if (value > def)
    val = range.Default + (range.Maximum - range.Default) * (value - def) / (max - def);
  else if (value < def)
    val = range.Default + (range.Minimum - range.Default) * (value - def) / (min - def);
  else
    val = range.Default;

  m_pVideoContext->VideoProcessorSetStreamFilter(m_pVideoProcessor.Get(), DEFAULT_STREAM_INDEX, filter,
                                                val != range.Default, val);
}

// 输入视图按（纹理, 数组切片）缓存：解码 surface 只有 6~32 张，稳态下命中率接近 100%
ID3D11VideoProcessorInputView* CProcessorHD::GetInputView(CRenderBuffer* view)
{
  if (!m_enumerator || !view)
    return nullptr;

  ComPtr<ID3D11Resource> resource;
  unsigned arrayIdx = 0;
  if (FAILED(view->GetResource(resource.GetAddressOf(), &arrayIdx)))
    return nullptr;

  const InputViewKey key{resource.Get(), arrayIdx};
  auto it = m_inputViews.find(key);
  if (it != m_inputViews.end())
    return it->second.Get();

  D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc = {};
  desc.FourCC = 0;
  desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
  desc.Texture2D.MipSlice = 0;
  desc.Texture2D.ArraySlice = arrayIdx;

  ComPtr<ID3D11VideoProcessorInputView> inputView =
      m_enumerator->CreateVideoProcessorInputView(resource.Get(), &desc);
  if (!inputView)
    return nullptr;

  m_inputViews.emplace(key, inputView);
  return inputView.Get();
}

// 输出视图按纹理缓存（中间目标恰好 1 张）
ID3D11VideoProcessorOutputView* CProcessorHD::GetOutputView(ID3D11Resource* target)
{
  if (!m_enumerator || !target)
    return nullptr;

  auto it = m_outputViews.find(target);
  if (it != m_outputViews.end())
    return it->second.Get();

  D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC desc = {};
  desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
  desc.Texture2D.MipSlice = 0;

  ComPtr<ID3D11VideoProcessorOutputView> outputView =
      m_enumerator->CreateVideoProcessorOutputView(target, &desc);
  if (!outputView)
    return nullptr;

  m_outputViews.emplace(target, outputView);
  return outputView.Get();
}

// 对照 Kodi DXVAHD.cpp:274-385：所有参数都「只在变化时下发」
bool CProcessorHD::CheckVideoParameters(const CRect& src,
                                        const CRect& dst,
                                        const UINT& rotation,
                                        const float& contrast,
                                        const float& brightness,
                                        const CRenderBuffer& rb)
{
  bool updatedParameter = false;

  if (!m_configured || m_lastSrc != src)
  {
    const RECT sourceRect = {static_cast<LONG>(src.x1), static_cast<LONG>(src.y1),
                             static_cast<LONG>(src.x2), static_cast<LONG>(src.y2)};
    m_pVideoContext->VideoProcessorSetStreamSourceRect(m_pVideoProcessor.Get(), DEFAULT_STREAM_INDEX,
                                                       TRUE, &sourceRect);
    m_lastSrc = src;
    updatedParameter = true;
  }

  if (!m_configured || m_lastDst != dst)
  {
    const RECT dstRect = {static_cast<LONG>(dst.x1), static_cast<LONG>(dst.y1),
                          static_cast<LONG>(dst.x2), static_cast<LONG>(dst.y2)};

    // StreamDestRect 管「源画面落在输出的哪块」，OutputTargetRect 管「Blt 的输出区域」，
    // 两个都设才是 Kodi 的行为（缺 OutputTargetRect 时 DXVA-HD 会拉满整个目标）
    m_pVideoContext->VideoProcessorSetStreamDestRect(m_pVideoProcessor.Get(), DEFAULT_STREAM_INDEX,
                                                     TRUE, &dstRect);
    m_pVideoContext->VideoProcessorSetOutputTargetRect(m_pVideoProcessor.Get(), TRUE, &dstRect);

    m_lastDst = dst;
    updatedParameter = true;
  }

  if (!m_configured || m_lastBrightness != brightness)
  {
    ApplyFilter(D3D11_VIDEO_PROCESSOR_FILTER_BRIGHTNESS, static_cast<int>(brightness), 0, 100, 50);
    m_lastBrightness = brightness;
    updatedParameter = true;
  }

  if (!m_configured || m_lastContrast != contrast)
  {
    ApplyFilter(D3D11_VIDEO_PROCESSOR_FILTER_CONTRAST, static_cast<int>(contrast), 0, 100, 50);
    m_lastContrast = contrast;
    updatedParameter = true;
  }

  if (!m_configured)
  {
    ApplyFilter(D3D11_VIDEO_PROCESSOR_FILTER_HUE, 50, 0, 100, 50);
    ApplyFilter(D3D11_VIDEO_PROCESSOR_FILTER_SATURATION, 50, 0, 100, 50);
  }

  if (!m_configured || m_lastRotation != rotation)
  {
    m_pVideoContext->VideoProcessorSetStreamRotation(
        m_pVideoProcessor.Get(), DEFAULT_STREAM_INDEX, rotation != 0,
        static_cast<D3D11_VIDEO_PROCESSOR_ROTATION>(rotation / 90));
    m_lastRotation = rotation;
    updatedParameter = true;
  }

  // 色彩空间：优先用 VideoContext1（能表达 PQ/2020），拿不到再退回老 API
  ComPtr<ID3D11VideoContext1> videoCtx1;
  if (SUCCEEDED(m_pVideoContext.As(&videoCtx1)))
  {
    if (!m_configured || m_lastConversion != m_conversion)
    {
      videoCtx1->VideoProcessorSetStreamColorSpace1(m_pVideoProcessor.Get(), DEFAULT_STREAM_INDEX,
                                                    m_conversion.m_inputCS);
      videoCtx1->VideoProcessorSetOutputColorSpace1(m_pVideoProcessor.Get(),
                                                    m_conversion.m_outputCS);
      m_lastConversion = m_conversion;
      updatedParameter = true;
    }
  }
  else if (!m_configured || m_lastColorSpace != rb.color_space || m_lastFullRange != rb.full_range)
  {
    const bool isBT601 = rb.color_space == AVCOL_SPC_BT470BG || rb.color_space == AVCOL_SPC_SMPTE170M;

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE colorSpace = {};
    colorSpace.Usage = 0;                                  // 0 播放，1 处理
    colorSpace.RGB_Range = rb.full_range ? 0u : 1u;         // 0 全范围，1 有限范围
    colorSpace.YCbCr_Matrix = isBT601 ? 0u : 1u;            // 0 BT.601，1 BT.709
    colorSpace.YCbCr_xvYCC = 0u;
    colorSpace.Nominal_Range = rb.full_range ? 2u : 1u;     // 2 全范围，1 studio 范围

    m_pVideoContext->VideoProcessorSetStreamColorSpace(m_pVideoProcessor.Get(), DEFAULT_STREAM_INDEX,
                                                       &colorSpace);

    // 输出色彩空间：范围转换留给后面的阶段做
    colorSpace.Usage = 0;
    colorSpace.RGB_Range = DX::Windowing() && DX::Windowing()->UseLimitedColor() ? 1u : 0u;
    colorSpace.YCbCr_Matrix = 1u;
    colorSpace.YCbCr_xvYCC = 1u;
    colorSpace.Nominal_Range = 0u;

    m_pVideoContext->VideoProcessorSetOutputColorSpace(m_pVideoProcessor.Get(), &colorSpace);

    m_lastColorSpace = rb.color_space;
    m_lastFullRange = rb.full_range;
    updatedParameter = true;
  }

  return updatedParameter;
}

// 对照 Kodi DXVAHD.cpp:387-526
bool CProcessorHD::Render(CRect src,
                          CRect dst,
                          ID3D11Resource* target,
                          CRenderBuffer** views,
                          DWORD flags,
                          UINT frameIdx,
                          UINT rotation,
                          float contrast,
                          float brightness)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (!m_pVideoProcessor && !OpenProcessor())
    return false;

  if (!views[2])
    return false;

  const bool updatedParam = CheckVideoParameters(src, dst, rotation, contrast, brightness, *views[2]);

  D3D11_VIDEO_FRAME_FORMAT dxvaFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;

  if ((flags & RENDER_FLAG_FIELD0) && (flags & RENDER_FLAG_TOP))
    dxvaFrameFormat = D3D11_VIDEO_FRAME_FORMAT_INTERLACED_TOP_FIELD_FIRST;
  else if ((flags & RENDER_FLAG_FIELD1) && (flags & RENDER_FLAG_BOT))
    dxvaFrameFormat = D3D11_VIDEO_FRAME_FORMAT_INTERLACED_TOP_FIELD_FIRST;
  else if ((flags & RENDER_FLAG_FIELD0) && (flags & RENDER_FLAG_BOT))
    dxvaFrameFormat = D3D11_VIDEO_FRAME_FORMAT_INTERLACED_BOTTOM_FIELD_FIRST;
  else if ((flags & RENDER_FLAG_FIELD1) && (flags & RENDER_FLAG_TOP))
    dxvaFrameFormat = D3D11_VIDEO_FRAME_FORMAT_INTERLACED_BOTTOM_FIELD_FIRST;

  m_pVideoContext->VideoProcessorSetStreamFrameFormat(m_pVideoProcessor.Get(), DEFAULT_STREAM_INDEX,
                                                      dxvaFrameFormat);

  D3D11_VIDEO_PROCESSOR_STREAM streamData = {};
  streamData.Enable = TRUE;

  const bool frameProgressive = dxvaFrameFormat == D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  const bool secondField = ((flags & RENDER_FLAG_FIELD1) && !frameProgressive) ? 1 : 0;
  streamData.InputFrameOrField = frameIdx + (secondField ? 1 : 0);
  streamData.OutputIndex = secondField;

  // 同一帧被重复上屏（23.976 在 59.94 上放）时不必再 Blt 一次：中间目标不清屏，
  // 上一帧的处理器输出还在。另外 nVidia 去隔行要求不能重复喂同一场。
  if (m_configured && m_lastInputFrameOrField == streamData.InputFrameOrField &&
      m_lastOutputIndex == streamData.OutputIndex && !updatedParam)
    return true;

  m_lastInputFrameOrField = streamData.InputFrameOrField;
  m_lastOutputIndex = streamData.OutputIndex;

  unsigned int providedPast = 0;
  for (int i = 3; i < 8; i++)
  {
    if (views[i])
      providedPast++;
  }
  unsigned int providedFuture = 0;
  for (int i = 1; i >= 0; i--)
  {
    if (views[i])
      providedFuture++;
  }

  const int futureFrames = std::min(static_cast<int>(providedFuture), static_cast<int>(m_procCaps.m_rateCaps.FutureFrames));
  const int pastFrames = std::min(static_cast<int>(providedPast), static_cast<int>(m_procCaps.m_rateCaps.PastFrames));

  std::vector<ID3D11VideoProcessorInputView*> pastViews(pastFrames, nullptr);
  std::vector<ID3D11VideoProcessorInputView*> futureViews(futureFrames, nullptr);

  streamData.PastFrames = pastFrames;
  streamData.FutureFrames = futureFrames;
  streamData.ppPastSurfaces = pastViews.data();
  streamData.ppFutureSurfaces = futureViews.data();

  const int start = 2 - futureFrames;
  const int end = 2 + pastFrames;
  int count = 0;

  for (int i = start; i <= end; i++)
  {
    if (!views[i])
      continue;

    ID3D11VideoProcessorInputView* view = GetInputView(views[i]);
    if (!view)
      continue;

    if (i > 2)
    {
      // 过去的帧顺序 { ?, T-3, T-2, T-1 }
      pastViews[2 + pastFrames - i] = view;
    }
    else if (i == 2)
    {
      streamData.pInputSurface = view;
    }
    else
    {
      // 未来的帧顺序 { T+1, T+2, ... }
      futureViews[1 - i] = view;
    }
    count++;
  }

  if (count != pastFrames + futureFrames + 1)
  {
    CLog::LogF(LOGERROR, "incomplete views set.");
    return false;
  }

  ID3D11VideoProcessorOutputView* outputView = GetOutputView(target);
  HRESULT hr = E_FAIL;
  if (outputView)
  {
    hr = m_pVideoContext->VideoProcessorBlt(m_pVideoProcessor.Get(), outputView, 0, 1, &streamData);
    if (hr != S_OK)
    {
      CLog::LogF(FAILED(hr) ? LOGERROR : LOGWARNING,
                 "VideoProcessorBlt returned {} while VideoProcessorBlt execution.",
                 DX::GetErrorDescription(hr));
      // 视图可能因为目标重建而失效，清缓存让下一帧重试
      ClearViewCache();
    }
  }

  if (!m_configured)
    m_configured = true;

  return outputView && !FAILED(hr);
}

bool CProcessorHD::SetConversion(const ProcessorConversion& conversion)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (!m_enumerator)
    return false;

  if (!m_enumerator->IsFormatSupportedInput(conversion.m_inputFormat) ||
      !m_enumerator->IsFormatSupportedOutput(conversion.m_outputFormat))
    return false;

  if (m_enumerator->IsEnumerator1Available() &&
      !m_enumerator->CheckConversion(conversion.m_inputFormat, conversion.m_inputCS,
                                     conversion.m_outputFormat, conversion.m_outputCS))
  {
    CLog::LogF(LOGERROR, "Conversion {} is not supported", conversion.ToString());
    return false;
  }

  m_conversion = conversion;
  m_isValidConversion = true;
  return true;
}

bool CProcessorHD::Supports(ERENDERFEATURE feature) const
{
  switch (feature)
  {
    case RENDERFEATURE_BRIGHTNESS:
      return m_procCaps.m_Filters[D3D11_VIDEO_PROCESSOR_FILTER_BRIGHTNESS].bSupported;
    case RENDERFEATURE_CONTRAST:
      return m_procCaps.m_Filters[D3D11_VIDEO_PROCESSOR_FILTER_CONTRAST].bSupported;
    case RENDERFEATURE_ROTATION:
      return (m_procCaps.m_vcaps.FeatureCaps & D3D11_VIDEO_PROCESSOR_FEATURE_CAPS_ROTATION) != 0;
    default:
      return false;
  }
}
