// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega VideoRenderers/HwDecRender/DXVAEnumeratorHD.cpp。
// 补丁见头文件。

#include "kodi/render/dx/DXVAEnumeratorHD.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/platform/StringUtils.h"
#include "kodi/render/dx/DeviceResources.h"
#include "kodi/render/dx/DirectXHelper.h"

#include <set>

extern "C"
{
#include <libavutil/pixdesc.h>
}

using namespace DXVA;
using namespace Microsoft::WRL;

namespace DXVA
{
const ProcAmpFilter PROCAMP_FILTERS[8] = {
    {D3D11_VIDEO_PROCESSOR_FILTER_BRIGHTNESS, D3D11_VIDEO_PROCESSOR_FILTER_CAPS_BRIGHTNESS,
     "Brightness"},
    {D3D11_VIDEO_PROCESSOR_FILTER_CONTRAST, D3D11_VIDEO_PROCESSOR_FILTER_CAPS_CONTRAST, "Contrast"},
    {D3D11_VIDEO_PROCESSOR_FILTER_HUE, D3D11_VIDEO_PROCESSOR_FILTER_CAPS_HUE, "Hue"},
    {D3D11_VIDEO_PROCESSOR_FILTER_SATURATION, D3D11_VIDEO_PROCESSOR_FILTER_CAPS_SATURATION,
     "Saturation"},
    {D3D11_VIDEO_PROCESSOR_FILTER_NOISE_REDUCTION,
     D3D11_VIDEO_PROCESSOR_FILTER_CAPS_NOISE_REDUCTION, "Noise Reduction"},
    {D3D11_VIDEO_PROCESSOR_FILTER_EDGE_ENHANCEMENT,
     D3D11_VIDEO_PROCESSOR_FILTER_CAPS_EDGE_ENHANCEMENT, "Edge Enhancement"},
    {D3D11_VIDEO_PROCESSOR_FILTER_ANAMORPHIC_SCALING,
     D3D11_VIDEO_PROCESSOR_FILTER_CAPS_ANAMORPHIC_SCALING, "Anamorphic Scaling"},
    {D3D11_VIDEO_PROCESSOR_FILTER_STEREO_ADJUSTMENT,
     D3D11_VIDEO_PROCESSOR_FILTER_CAPS_STEREO_ADJUSTMENT, "Stereo Adjustment"},
};
} // namespace DXVA

const std::string ProcessorConversion::ToString() const
{
  return StringUtils::Format("{} / {} to {} / {}", DX::DXGIFormatToString(m_inputFormat),
                             DX::DXGIColorSpaceTypeToString(m_inputCS),
                             DX::DXGIFormatToString(m_outputFormat),
                             DX::DXGIColorSpaceTypeToString(m_outputCS));
}

CEnumeratorHD::~CEnumeratorHD()
{
  UnInit();
}

void CEnumeratorHD::UnInit()
{
  Close();
}

void CEnumeratorHD::Close()
{
  std::unique_lock<CCriticalSection> lock(m_section);
  m_pEnumerator1 = nullptr;
  m_pEnumerator = nullptr;
  m_pVideoDevice = nullptr;
}

bool CEnumeratorHD::Open(unsigned int width, unsigned int height, DXGI_FORMAT input_dxgi_format)
{
  Close();

  std::unique_lock<CCriticalSection> lock(m_section);
  m_width = width;
  m_height = height;
  m_input_dxgi_format = input_dxgi_format;

  return OpenEnumerator();
}

bool CEnumeratorHD::OpenEnumerator()
{
  HRESULT hr{};
  auto* resources = DX::DeviceResources::Get();
  if (!resources || !resources->GetD3DDevice())
  {
    CLog::LogF(LOGWARNING, "video enumerator: DeviceResources 未就绪");
    return false;
  }

  ComPtr<ID3D11Device> pD3DDevice = resources->GetD3DDevice();
  if (FAILED(hr = pD3DDevice.As(&m_pVideoDevice)))
  {
    CLog::LogF(LOGWARNING, "video device initialization is failed. Error {}",
               DX::GetErrorDescription(hr));
    return false;
  }

  CLog::LogF(LOGDEBUG, "initializing video enumerator with params: {}x{}.", m_width, m_height);

  D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc = {};
  contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_INTERLACED_TOP_FIELD_FIRST;
  contentDesc.InputWidth = m_width;
  contentDesc.InputHeight = m_height;
  contentDesc.OutputWidth = m_width;
  contentDesc.OutputHeight = m_height;
  contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

  if (FAILED(hr = m_pVideoDevice->CreateVideoProcessorEnumerator(
                 &contentDesc, m_pEnumerator.ReleaseAndGetAddressOf())))
  {
    CLog::LogF(LOGWARNING, "failed to init video enumerator with params: {}x{}. Error {}", m_width,
               m_height, DX::GetErrorDescription(hr));
    return false;
  }

  if (FAILED(hr = m_pEnumerator.As(&m_pEnumerator1)))
  {
    CLog::LogF(LOGDEBUG, "ID3D11VideoProcessorEnumerator1 not available on this system. Message {}",
               DX::GetErrorDescription(hr));
  }

  return true;
}

ProcessorCapabilities CEnumeratorHD::ProbeProcessorCaps()
{
  std::unique_lock<CCriticalSection> lock(m_section);

  ProcessorCapabilities result{};
  if (!m_pEnumerator)
    return result;

  HRESULT hr{};

  // 支持的输入/输出格式清单（能力探测的第一手证据，t7 自测日志里要看得到）
  {
    const ProcessorFormats formats = GetProcessorFormats(true, true);
    if (formats.m_valid)
    {
      std::string inputList;
      for (const auto& it : formats.m_input)
        inputList.append("\n  " + DX::DXGIFormatToString(it));
      std::string outputList;
      for (const auto& it : formats.m_output)
        outputList.append("\n  " + DX::DXGIFormatToString(it));

      CLog::LogF(LOGDEBUG, "Supported input formats:{}", inputList);
      CLog::LogF(LOGDEBUG, "Supported output formats:{}", outputList);
    }
  }

  if (FAILED(hr = m_pEnumerator->GetVideoProcessorCaps(&result.m_vcaps)))
  {
    CLog::LogF(LOGWARNING, "failed to get processor caps. Error {}", DX::GetErrorDescription(hr));
    return result;
  }

  CLog::LogF(LOGDEBUG, "video processor has {} rate conversion.", result.m_vcaps.RateConversionCapsCount);
  CLog::LogF(LOGDEBUG, "video processor has {:#x} feature caps.", result.m_vcaps.FeatureCaps);
  CLog::LogF(LOGDEBUG, "video processor has {:#x} device caps.", result.m_vcaps.DeviceCaps);
  CLog::LogF(LOGDEBUG, "video processor has {:#x} input format caps.", result.m_vcaps.InputFormatCaps);
  CLog::LogF(LOGDEBUG, "video processor has {:#x} auto stream caps.", result.m_vcaps.AutoStreamCaps);
  CLog::LogF(LOGDEBUG, "video processor has {:#x} stereo caps.", result.m_vcaps.StereoCaps);
  CLog::LogF(LOGDEBUG, "video processor has {} max input streams.", result.m_vcaps.MaxInputStreams);
  CLog::LogF(LOGDEBUG, "video processor has {} max stream states.", result.m_vcaps.MaxStreamStates);

  if (result.m_vcaps.FeatureCaps & D3D11_VIDEO_PROCESSOR_FEATURE_CAPS_METADATA_HDR10)
  {
    CLog::LogF(LOGDEBUG, "video processor supports HDR10 metadata.");
    result.m_hasMetadataHDR10Support = true;
  }

  if (0 != (result.m_vcaps.FeatureCaps & D3D11_VIDEO_PROCESSOR_FEATURE_CAPS_LEGACY))
    CLog::LogF(LOGWARNING, "the video driver does not support full video processing capabilities.");

  if (result.m_vcaps.FeatureCaps & D3D11_VIDEO_PROCESSOR_FEATURE_CAPS_STEREO)
    CLog::LogF(LOGDEBUG, "video processor supports stereo.");

  if (result.m_vcaps.FeatureCaps & D3D11_VIDEO_PROCESSOR_FEATURE_CAPS_ROTATION)
    CLog::LogF(LOGDEBUG, "video processor supports rotation.");

  if (result.m_vcaps.FeatureCaps & D3D11_VIDEO_PROCESSOR_FEATURE_CAPS_SHADER_USAGE)
    CLog::LogF(LOGDEBUG, "video processor supports shader usage.");

  const UINT deinterlacingCaps = D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BLEND |
                                 D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BOB |
                                 D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE |
                                 D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_MOTION_COMPENSATION;
  unsigned maxProcCaps = 0;

  // 挑去隔行能力最强的处理器档位
  for (unsigned int i = 0; i < result.m_vcaps.RateConversionCapsCount; i++)
  {
    D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS convCaps;
    if (FAILED(hr = m_pEnumerator->GetVideoProcessorRateConversionCaps(i, &convCaps)))
    {
      CLog::LogF(LOGWARNING, "unable to retrieve processor rate conversion caps {}. Error {}", i,
                 DX::GetErrorDescription(hr));
      continue;
    }

    if ((convCaps.ProcessorCaps & deinterlacingCaps) > maxProcCaps)
    {
      result.m_procIndex = i;
      maxProcCaps = convCaps.ProcessorCaps & deinterlacingCaps;
    }
  }

  CLog::LogF(LOGDEBUG, "selected video processor index: {}.", result.m_procIndex);

  if (SUCCEEDED(hr = m_pEnumerator->GetVideoProcessorRateConversionCaps(result.m_procIndex,
                                                                       &result.m_rateCaps)))
  {
    CLog::LogF(LOGINFO, "supported deinterlace methods: blend:{}, bob:{}, adaptive:{}, mocomp:{}.",
               (result.m_rateCaps.ProcessorCaps & 0x1) != 0 ? "yes" : "no",
               (result.m_rateCaps.ProcessorCaps & 0x2) != 0 ? "yes" : "no",
               (result.m_rateCaps.ProcessorCaps & 0x4) != 0 ? "yes" : "no",
               (result.m_rateCaps.ProcessorCaps & 0x8) != 0 ? "yes" : "no");
  }
  else
  {
    CLog::LogF(LOGWARNING,
               "unable to retrieve processor rate conversion caps {}, the deinterlacing "
               "capabilities are unknown. Error {}",
               result.m_procIndex, DX::GetErrorDescription(hr));
  }

  CLog::LogF(LOGDEBUG,
             "selected video processor recommends {} future frames and {} past frames for best results.",
             result.m_rateCaps.FutureFrames, result.m_rateCaps.PastFrames);

  // ProcAmp 滤镜能力
  for (size_t i = 0; i < NUM_FILTERS; i++)
  {
    if (result.m_vcaps.FilterCaps & PROCAMP_FILTERS[i].cap)
    {
      result.m_Filters[i].Range = {};
      result.m_Filters[i].bSupported = SUCCEEDED(m_pEnumerator->GetVideoProcessorFilterRange(
          PROCAMP_FILTERS[i].filter, &result.m_Filters[i].Range));

      if (result.m_Filters[i].bSupported)
      {
        CLog::LogF(LOGDEBUG, "filter {} has following params - max: {}, min: {}, default: {}",
                   PROCAMP_FILTERS[i].name, result.m_Filters[i].Range.Maximum,
                   result.m_Filters[i].Range.Minimum, result.m_Filters[i].Range.Default);
      }
    }
    else
    {
      CLog::LogF(LOGDEBUG, "filter {} not supported by processor.", PROCAMP_FILTERS[i].name);
      result.m_Filters[i].bSupported = false;
    }
  }

  result.m_valid = true;
  return result;
}

ProcessorFormats CEnumeratorHD::GetProcessorFormats(bool inputFormats, bool outputFormats) const
{
  ProcessorFormats formats;
  if (!m_pEnumerator)
    return formats;

  UINT uiFlags{0};
  for (int fmt = DXGI_FORMAT_UNKNOWN; fmt <= DXGI_FORMAT_V408; fmt++)
  {
    const DXGI_FORMAT dxgiFormat = static_cast<DXGI_FORMAT>(fmt);
    const HRESULT hr = m_pEnumerator->CheckVideoProcessorFormat(dxgiFormat, &uiFlags);
    if (hr == S_OK)
    {
      if ((uiFlags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) && inputFormats)
        formats.m_input.push_back(dxgiFormat);
      if ((uiFlags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) && outputFormats)
        formats.m_output.push_back(dxgiFormat);
    }
    else if (FAILED(hr))
    {
      // E_INVALIDARG 是「这个格式不归视频处理器管」，不算错误（Kodi 会整张表丢掉）
      CLog::LogF(LOGDEBUG, "processor format {} not queryable, error {}",
                 DX::DXGIFormatToString(dxgiFormat), DX::GetErrorDescription(hr));
      return formats;
    }
  }
  formats.m_valid = true;
  return formats;
}

std::vector<DXGI_FORMAT> CEnumeratorHD::GetProcessorRGBOutputFormats() const
{
  const ProcessorFormats formats = GetProcessorFormats(false, true);
  if (!formats.m_valid)
    return {};

  std::vector<DXGI_FORMAT> result;
  result.reserve(formats.m_output.size());
  for (const auto& format : formats.m_output)
  {
    const std::string name = DX::DXGIFormatToString(format);
    if (name.find('R') != std::string::npos && name.find('G') != std::string::npos &&
        name.find('B') != std::string::npos)
      result.emplace_back(format);
  }
  return result;
}

bool CEnumeratorHD::CheckConversion(DXGI_FORMAT inputFormat,
                                    DXGI_COLOR_SPACE_TYPE inputCS,
                                    DXGI_FORMAT outputFormat,
                                    DXGI_COLOR_SPACE_TYPE outputCS)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  return CheckConversionInternal(inputFormat, inputCS, outputFormat, outputCS);
}

bool CEnumeratorHD::CheckConversionInternal(DXGI_FORMAT inputFormat,
                                            DXGI_COLOR_SPACE_TYPE inputCS,
                                            DXGI_FORMAT outputFormat,
                                            DXGI_COLOR_SPACE_TYPE outputCS) const
{
  if (!m_pEnumerator || !m_pEnumerator1)
    return false;

  BOOL supported = FALSE;
  const HRESULT hr = m_pEnumerator1->CheckVideoProcessorFormatConversion(inputFormat, inputCS,
                                                                        outputFormat, outputCS,
                                                                        &supported);
  if (SUCCEEDED(hr))
    return supported == TRUE;

  CLog::LogF(LOGERROR, "unable to validate the format conversion, error {}",
             DX::GetErrorDescription(hr));
  return false;
}

ProcessorConversions CEnumeratorHD::ListConversions(
    DXGI_FORMAT inputFormat,
    const std::vector<DXGI_COLOR_SPACE_TYPE>& inputColorSpaces,
    const std::vector<DXGI_FORMAT>& outputFormats,
    const std::vector<DXGI_COLOR_SPACE_TYPE>& outputColorSpaces) const
{
  ProcessorConversions result;
  if (!m_pEnumerator || !m_pEnumerator1)
    return result;

  for (const DXGI_COLOR_SPACE_TYPE& inputCS : inputColorSpaces)
  {
    for (const DXGI_FORMAT& outputFormat : outputFormats)
    {
      for (const DXGI_COLOR_SPACE_TYPE& outputCS : outputColorSpaces)
      {
        if (CheckConversionInternal(inputFormat, inputCS, outputFormat, outputCS))
          result.push_back(ProcessorConversion{inputFormat, inputCS, outputFormat, outputCS});
      }
    }
  }
  return result;
}

void CEnumeratorHD::LogSupportedConversions(const DXGI_FORMAT inputFormat,
                                            const DXGI_COLOR_SPACE_TYPE inputNativeCS)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (!m_pEnumerator)
    return;

  UINT uiFlags = 0;
  const HRESULT hr = m_pEnumerator->CheckVideoProcessorFormat(inputFormat, &uiFlags);
  if (FAILED(hr))
  {
    CLog::LogF(LOGDEBUG, "unable to retrieve processor support of input format {}. Error {}",
               DX::DXGIFormatToString(inputFormat), DX::GetErrorDescription(hr));
    return;
  }
  if (!(uiFlags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT))
  {
    CLog::LogF(LOGDEBUG, "input format {} not supported by the processor. No conversion possible.",
               DX::DXGIFormatToString(inputFormat));
    return;
  }

  if (!m_pEnumerator1)
    return;

  CLog::LogF(LOGDEBUG, "The source is {} / {}", DX::DXGIFormatToString(inputFormat),
             DX::DXGIColorSpaceTypeToString(inputNativeCS));

  std::vector<DXGI_COLOR_SPACE_TYPE> ycbcrColorSpaces;
  std::vector<DXGI_COLOR_SPACE_TYPE> rgbColorSpaces;

  for (UINT colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
       colorSpace < DXGI_COLOR_SPACE_YCBCR_STUDIO_G24_TOPLEFT_P2020; ++colorSpace)
  {
    const DXGI_COLOR_SPACE_TYPE cs = static_cast<DXGI_COLOR_SPACE_TYPE>(colorSpace);
    const std::string name = DX::DXGIColorSpaceTypeToString(cs);

    if (name.compare(0, 4, "RGB_") == 0)
      rgbColorSpaces.push_back(cs);
    if (name.compare(0, 6, "YCBCR_") == 0)
      ycbcrColorSpaces.push_back(cs);
  }

  const std::vector<DXGI_FORMAT> outputFormats = GetProcessorRGBOutputFormats();
  const ProcessorConversions conversions =
      ListConversions(inputFormat, ycbcrColorSpaces, outputFormats, rgbColorSpaces);

  std::string conversionsString;
  for (const ProcessorConversion& c : conversions)
  {
    conversionsString.append("\n  ");
    conversionsString.append(c.ToString());
    if (c.m_inputCS == inputNativeCS)
      conversionsString.append("  (N: 原生输入色空间)");
  }

  CLog::LogF(LOGDEBUG, "Supported conversions from format {}:{}", DX::DXGIFormatToString(inputFormat),
             conversionsString.empty() ? "（无）" : conversionsString);
}

bool CEnumeratorHD::IsFormatSupportedInput(DXGI_FORMAT format)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  return IsFormatSupportedInternal(format, D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT);
}

bool CEnumeratorHD::IsFormatSupportedOutput(DXGI_FORMAT format)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  return IsFormatSupportedInternal(format, D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT);
}

bool CEnumeratorHD::IsFormatSupportedInternal(DXGI_FORMAT format,
                                              D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT support) const
{
  if (!m_pEnumerator)
    return false;

  UINT uiFlags = 0;
  if (m_pEnumerator->CheckVideoProcessorFormat(format, &uiFlags) == S_OK && (uiFlags & support))
    return true;

  CLog::LogF(LOGERROR, "unsupported format {} for {}.", DX::DXGIFormatToString(format),
             DX::D3D11VideoProcessorFormatSupportToString(support));
  return false;
}

ComPtr<ID3D11VideoProcessor> CEnumeratorHD::CreateVideoProcessor(UINT RateConversionIndex)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (!m_pEnumerator || !m_pVideoDevice)
    return {};

  ComPtr<ID3D11VideoProcessor> videoProcessor;
  const HRESULT hr = m_pVideoDevice->CreateVideoProcessor(m_pEnumerator.Get(), RateConversionIndex,
                                                         videoProcessor.ReleaseAndGetAddressOf());
  if (FAILED(hr))
  {
    CLog::LogF(LOGDEBUG, "failed creating video processor with error {}.",
               DX::GetErrorDescription(hr));
    return {};
  }
  return videoProcessor;
}

ComPtr<ID3D11VideoProcessorInputView> CEnumeratorHD::CreateVideoProcessorInputView(
    ID3D11Resource* pResource, const D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC* pDesc)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (!m_pEnumerator || !m_pVideoDevice)
    return {};

  ComPtr<ID3D11VideoProcessorInputView> inputView;
  const HRESULT hr = m_pVideoDevice->CreateVideoProcessorInputView(pResource, m_pEnumerator.Get(),
                                                                  pDesc, inputView.GetAddressOf());
  if (hr != S_OK)
    CLog::LogF(FAILED(hr) ? LOGERROR : LOGWARNING, "CreateVideoProcessorInputView returned {}.",
               DX::GetErrorDescription(hr));
  return inputView;
}

ComPtr<ID3D11VideoProcessorOutputView> CEnumeratorHD::CreateVideoProcessorOutputView(
    ID3D11Resource* pResource, const D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC* pDesc)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (!m_pEnumerator || !m_pVideoDevice)
    return {};

  ComPtr<ID3D11VideoProcessorOutputView> outputView;
  const HRESULT hr = m_pVideoDevice->CreateVideoProcessorOutputView(
      pResource, m_pEnumerator.Get(), pDesc, outputView.GetAddressOf());
  if (hr != S_OK)
    CLog::LogF(FAILED(hr) ? LOGERROR : LOGWARNING, "CreateVideoProcessorOutputView returned {}.",
               DX::GetErrorDescription(hr));
  return outputView;
}

ProcessorConversions CEnumeratorHD::SupportedConversions(const SupportedConversionsArgs& args)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (!m_pEnumerator)
    return {};

  const char* pr = av_color_primaries_name(args.m_colorPrimaries);
  const char* cs = av_color_space_name(args.m_colorSpace);
  const char* tr = av_color_transfer_name(args.m_colorTransfer);

  CLog::LogF(LOGDEBUG, "source: primaries {}, color space {}, transfer {}, {} range, dest: {}",
             pr ? pr : "unknown", cs ? cs : "unknown", tr ? tr : "unknown",
             args.m_fullRange ? "full" : "limited", args.m_hdrOutput ? "HDR" : "SDR");

  DXGIColorSpaceArgs inputArgs(args.m_colorPrimaries, args.m_colorSpace, args.m_colorTransfer,
                               args.m_fullRange, DefaultChromaSiting(args));

  auto* winSystem = CServiceBroker::GetWinSystem();
  const bool limitedColor = winSystem && winSystem->UseLimitedColor();

  DXGIColorSpaceArgs outputArgs(args.m_hdrOutput ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709,
                                AVCOL_SPC_RGB,
                                args.m_hdrOutput ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_BT709,
                                !limitedColor, AVCHROMA_LOC_UNSPECIFIED);

  const DXGI_COLOR_SPACE_TYPE inputCS = AvToDxgiColorSpace(inputArgs);
  const DXGI_COLOR_SPACE_TYPE outputCS = AvToDxgiColorSpace(outputArgs);

  // 没有 Enumerator1（Win8）：SDR 假定可用，HDR 直接判不可用
  if (!m_pEnumerator1)
  {
    if (args.m_colorPrimaries == AVCOL_PRI_BT2020 &&
        (args.m_colorTransfer == AVCOL_TRC_SMPTE2084 ||
         args.m_colorTransfer == AVCOL_TRC_ARIB_STD_B67))
    {
      CLog::LogF(LOGWARNING, "ID3D11VideoProcessorEnumerator1 not available on legacy OS, HDR is not available.");
      return {};
    }

    CLog::LogF(LOGWARNING, "ID3D11VideoProcessorEnumerator1 not available on legacy OS, SDR is assumed to be available.");
    return {ProcessorConversion(m_input_dxgi_format, inputCS, DXGI_FORMAT_B8G8R8A8_UNORM, outputCS)};
  }

  CLog::LogF(LOGDEBUG, "natural dxgi color space mapping of source: {}, dest: {}",
             inputCS == DXGI_COLOR_SPACE_CUSTOM ? "NA" : DX::DXGIColorSpaceTypeToString(inputCS),
             outputCS == DXGI_COLOR_SPACE_CUSTOM ? "NA" : DX::DXGIColorSpaceTypeToString(outputCS));

  // 特例 1：HDR10 源 + SDR 输出 → 绕开处理器的色调映射，自己用输出 shader 做（§11.6）
  if (args.m_colorPrimaries == AVCOL_PRI_BT2020 && args.m_colorTransfer == AVCOL_TRC_SMPTE2084 &&
      !args.m_hdrOutput)
  {
    CLog::LogF(LOGDEBUG, "mapping exception to perform own HDR > SDR tone mapping");
    inputArgs.color_transfer = AVCOL_TRC_BT709;
  }

  // 特例 2：HLG。HDR 输出时转 PQ（Windows 不支持 HLG 直通）；SDR 输出按 SDR 传输函数
  if (args.m_colorPrimaries == AVCOL_PRI_BT2020 && args.m_colorTransfer == AVCOL_TRC_ARIB_STD_B67)
  {
    if (args.m_hdrOutput)
    {
      CLog::LogF(LOGDEBUG, "mapping exception for HLG > HDR");
      inputArgs.color_transfer = AVCOL_TRC_SMPTE2084;
    }
    else
    {
      CLog::LogF(LOGDEBUG, "mapping exception for HLG > SDR");
      inputArgs.color_transfer = AVCOL_TRC_BT709;
    }
  }

  ProcessorConversions conversions = LogAndListConversions(inputArgs, outputArgs);

  // HDR 源的色度采样位置常被 ffmpeg 标成 UNSPECIFIED；失败时试另一种（TOPLEFT ↔ LEFT）
  if (conversions.empty() && args.m_colorPrimaries == AVCOL_PRI_BT2020)
  {
    inputArgs.chroma_location = AlternativeChromaSiting(inputArgs.chroma_location);

    const char* loc = av_chroma_location_name(inputArgs.chroma_location);
    CLog::LogF(LOGDEBUG, "no supported conversions. Trying alternative chroma siting {} for HDR source.",
               loc ? loc : "unknown");

    conversions = LogAndListConversions(inputArgs, outputArgs);
  }

  if (conversions.empty())
    CLog::LogF(LOGWARNING, "no conversions supported.");
  else
  {
    for (const auto& c : conversions)
      CLog::LogF(LOGDEBUG, "supported conversion: {}", c.ToString());
  }

  return conversions;
}

ProcessorConversions CEnumeratorHD::LogAndListConversions(const DXGIColorSpaceArgs& inputArgs,
                                                         const DXGIColorSpaceArgs& outputArgs) const
{
  const DXGI_COLOR_SPACE_TYPE inputCS = AvToDxgiColorSpace(inputArgs);
  const DXGI_COLOR_SPACE_TYPE outputCS = AvToDxgiColorSpace(outputArgs);

  CLog::LogF(LOGDEBUG, "dxgi color space mapping of source: {}, dest color space: {}",
             inputCS == DXGI_COLOR_SPACE_CUSTOM ? "NA" : DX::DXGIColorSpaceTypeToString(inputCS),
             outputCS == DXGI_COLOR_SPACE_CUSTOM ? "NA" : DX::DXGIColorSpaceTypeToString(outputCS));

  if (inputCS == DXGI_COLOR_SPACE_CUSTOM || outputCS == DXGI_COLOR_SPACE_CUSTOM)
  {
    CLog::LogF(LOGDEBUG, "conversion is not possible because of source or destination without mapping to a DXGI color space value.");
    return {};
  }

  std::vector<DXGI_FORMAT> renderingOutputFormats = {DXGI_FORMAT_B8G8R8A8_UNORM};

  // GCN 及更老的 AMD：YCbCr(SDR) → 10bit RGB 的色度上采样是最近邻，画面会脏。
  // 这是 Kodi 的黑名单规则，Xbox 上 IsGCNOrOlder() 恒 false，不受影响。
  auto* resources = DX::DeviceResources::Get();
  if (!resources || !resources->IsGCNOrOlder() || inputArgs.primaries == AVCOL_PRI_BT2020)
    renderingOutputFormats.push_back(DXGI_FORMAT_R10G10B10A2_UNORM);

  return ListConversions(m_input_dxgi_format, std::vector<DXGI_COLOR_SPACE_TYPE>{inputCS},
                         renderingOutputFormats, std::vector<DXGI_COLOR_SPACE_TYPE>{outputCS});
}

// ffmpeg 的 AVColor* → DXGI 色彩空间。整段与 DXVAEnumeratorHD.cpp:699-798 一致。
DXGI_COLOR_SPACE_TYPE CEnumeratorHD::AvToDxgiColorSpace(const DXGIColorSpaceArgs& csArgs)
{
  // RGB
  if (csArgs.color_space == AVCOL_SPC_RGB)
  {
    if (!csArgs.full_range)
    {
      if (csArgs.primaries == AVCOL_PRI_BT2020)
      {
        if (csArgs.color_transfer == AVCOL_TRC_SMPTE2084)
          return DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020;

        return DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P2020;
      }
      return DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709;
    }

    if (csArgs.primaries == AVCOL_PRI_BT2020)
    {
      if (csArgs.color_transfer == AVCOL_TRC_SMPTE2084)
        return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;

      return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020;
    }
    if (csArgs.color_transfer == AVCOL_TRC_LINEAR || csArgs.color_transfer == AVCOL_TRC_LOG)
      return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;

    return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  }

  // UHDTV
  if (csArgs.primaries == AVCOL_PRI_BT2020)
  {
    if (csArgs.color_transfer == AVCOL_TRC_SMPTE2084)
    {
    // 全范围 G2084 的 DXGI 色空间不存在 → 无匹配。
    // 色度位置默认 TOPLEFT（UHD-BD 的标法，ffmpeg 常常不给标记）
      if (csArgs.full_range)
        return DXGI_COLOR_SPACE_CUSTOM;

      switch (csArgs.chroma_location)
      {
        case AVCHROMA_LOC_LEFT:
          return DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020;
        case AVCHROMA_LOC_TOPLEFT:
        case AVCHROMA_LOC_UNSPECIFIED:
          return DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020;
        default:
          return DXGI_COLOR_SPACE_CUSTOM;
      }
    }

    // HLG：SDR 输出时也可能被处理器支持（保留 HLG 传输函数）
    if (csArgs.color_transfer == AVCOL_TRC_ARIB_STD_B67)
    {
      if (csArgs.full_range)
        return DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020;
      return DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020;
    }

    // HDR 原色 + SDR 传输函数：非常规组合，用来避免处理器自作主张做色调映射
    switch (csArgs.chroma_location)
    {
      case AVCHROMA_LOC_LEFT:
        return csArgs.full_range ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020
                                 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020;
      case AVCHROMA_LOC_TOPLEFT:
      case AVCHROMA_LOC_UNSPECIFIED:
        return csArgs.full_range ? DXGI_COLOR_SPACE_CUSTOM
                                 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_TOPLEFT_P2020;
      default:
        return DXGI_COLOR_SPACE_CUSTOM;
    }
  }

  // SDTV（601）
  if (csArgs.primaries == AVCOL_PRI_BT470BG || csArgs.primaries == AVCOL_PRI_SMPTE170M)
  {
    if (csArgs.full_range)
      return DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601;
    return DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
  }

  // JPG（SMPTE170M 传输函数 + 全范围）
  if (csArgs.color_transfer == AVCOL_TRC_SMPTE170M)
  {
    if (csArgs.full_range)
      return DXGI_COLOR_SPACE_YCBCR_FULL_G22_NONE_P709_X601;
    return DXGI_COLOR_SPACE_CUSTOM;
  }

  // HDTV 兜底
  if (csArgs.full_range)
    return DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709;
  return DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
}

AVChromaLocation CEnumeratorHD::DefaultChromaSiting(const SupportedConversionsArgs& args) const
{
  // 色度位置对 RGB 不适用
  if (args.m_colorSpace == AVCOL_SPC_RGB)
    return AVCHROMA_LOC_UNSPECIFIED;

  // UHD-BD 与 HLG 规范都用 top-left
  if (args.m_colorPrimaries == AVCOL_PRI_BT2020 &&
      (args.m_colorTransfer == AVCOL_TRC_SMPTE2084 || args.m_colorTransfer == AVCOL_TRC_ARIB_STD_B67))
    return AVCHROMA_LOC_TOPLEFT;

  return AVCHROMA_LOC_LEFT;
}

AVChromaLocation CEnumeratorHD::AlternativeChromaSiting(const AVChromaLocation& location) const
{
  switch (location)
  {
    case AVCHROMA_LOC_TOPLEFT:
      return AVCHROMA_LOC_LEFT;
    case AVCHROMA_LOC_LEFT:
      return AVCHROMA_LOC_TOPLEFT;
    default:
      return AVCHROMA_LOC_UNSPECIFIED;
  }
}
