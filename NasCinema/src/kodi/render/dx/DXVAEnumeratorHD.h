// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega VideoRenderers/HwDecRender/DXVAEnumeratorHD.{h,cpp}。
// 归类 b（复制 + 补丁）：DXVA-HD 的前置能力协商，缺了它处理器建不起来。
#pragma once

// 这层负责三件事，缺了都会黑屏或花屏：
//   1) 用 ffmpeg 的 AVColor* 推出 DXGI 色彩空间（AvToDxgiColorSpace，含 HDR10/HLG/601 的特例）
//   2) 用 ID3D11VideoProcessorEnumerator1 逐组合验证「输入格式+输入CS → 输出格式+输出CS」
//   3) 探测处理器能力（去隔行档位、ProcAmp 滤镜、HDR10 元数据支持、建议的前后参考帧数）
//
// 补丁（逐条）：
//   · CLog::LogFC(level, LOGVIDEO, ...) → CLog::LogF(level, ...)：平台层没有组件过滤
//   · StringUtils::Format 的 `{:<{}}` 对齐宽度 → 普通 `{} / {}`（我们只实现基础说明符）
//   · DX::Windowing()->Register(this)（设备丢失回调）不移植：本工程不做 device lost 恢复
//   · OnCreateDevice/OnDestroyDevice 保留但没人调（同上）

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/contracts/VideoPicture.h"
#include "kodi/platform/CriticalSection.h"

#include <d3d11_4.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <mutex>
#include <string>
#include <vector>

namespace DXVA
{
using namespace Microsoft::WRL;

// ProcAmp 滤镜（DXVA-HD 的亮度/对比度/色相/饱和度/降噪…）
struct ProcAmpFilter
{
  D3D11_VIDEO_PROCESSOR_FILTER filter;
  D3D11_VIDEO_PROCESSOR_FILTER_CAPS cap;
  const char* name;
};

extern const ProcAmpFilter PROCAMP_FILTERS[8];
constexpr size_t NUM_FILTERS = 8;

struct ProcAmpInfo
{
  bool bSupported{false};
  D3D11_VIDEO_PROCESSOR_FILTER_RANGE Range{};
};

struct ProcessorCapabilities
{
  bool m_valid{false};

  uint32_t m_procIndex{0};
  D3D11_VIDEO_PROCESSOR_CAPS m_vcaps{};
  D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS m_rateCaps{};
  ProcAmpInfo m_Filters[NUM_FILTERS]{};
  bool m_hasMetadataHDR10Support{false};
};

struct ProcessorFormats
{
  std::vector<DXGI_FORMAT> m_input;
  std::vector<DXGI_FORMAT> m_output;
  bool m_valid{false};
};

// 一组「输入格式/色彩空间 → 输出格式/色彩空间」的可行转换
struct ProcessorConversion
{
  DXGI_FORMAT m_inputFormat{DXGI_FORMAT_UNKNOWN};
  DXGI_COLOR_SPACE_TYPE m_inputCS{DXGI_COLOR_SPACE_RESERVED};
  DXGI_FORMAT m_outputFormat{DXGI_FORMAT_UNKNOWN};
  DXGI_COLOR_SPACE_TYPE m_outputCS{DXGI_COLOR_SPACE_RESERVED};

  ProcessorConversion() = default;
  ProcessorConversion(const DXGI_FORMAT& inputFormat,
                      const DXGI_COLOR_SPACE_TYPE& inputCS,
                      const DXGI_FORMAT& outputFormat,
                      const DXGI_COLOR_SPACE_TYPE& outputCS)
    : m_inputFormat(inputFormat),
      m_inputCS(inputCS),
      m_outputFormat(outputFormat),
      m_outputCS(outputCS)
  {
  }

  const std::string ToString() const;

  bool operator!=(const ProcessorConversion& other) const
  {
    return m_inputFormat != other.m_inputFormat || (m_inputCS != other.m_inputCS) ||
           m_outputFormat != other.m_outputFormat || m_outputCS != other.m_outputCS;
  }
  bool operator==(const ProcessorConversion& other) const { return !(*this != other); }
};

using ProcessorConversions = std::vector<ProcessorConversion>;

struct SupportedConversionsArgs
{
  AVColorPrimaries m_colorPrimaries{AVCOL_PRI_UNSPECIFIED};
  AVColorSpace m_colorSpace{AVCOL_SPC_UNSPECIFIED};
  AVColorTransferCharacteristic m_colorTransfer{AVCOL_TRC_UNSPECIFIED};
  bool m_fullRange{false};
  bool m_hdrOutput{false};

  SupportedConversionsArgs() = default;

  SupportedConversionsArgs(const VideoPicture& picture, bool isHdrOutput)
  {
    m_colorPrimaries = picture.color_primaries;
    m_colorSpace = picture.color_space;
    m_colorTransfer = picture.color_transfer;
    m_fullRange = picture.color_range == 1;
    m_hdrOutput = isHdrOutput;
  }

  SupportedConversionsArgs(const AVColorPrimaries& colorPrimaries,
                           const AVColorSpace& colorSpace,
                           const AVColorTransferCharacteristic& colorTransfer,
                           bool fullRange,
                           bool hdrOutput)
    : m_colorPrimaries(colorPrimaries),
      m_colorSpace(colorSpace),
      m_colorTransfer(colorTransfer),
      m_fullRange(fullRange),
      m_hdrOutput(hdrOutput)
  {
  }

  bool operator!=(const SupportedConversionsArgs& other) const
  {
    return m_colorPrimaries != other.m_colorPrimaries || m_colorTransfer != other.m_colorTransfer ||
           m_fullRange != other.m_fullRange || m_hdrOutput != other.m_hdrOutput;
  }
};

struct DXGIColorSpaceArgs
{
  AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED;
  AVColorSpace color_space = AVCOL_SPC_UNSPECIFIED;
  AVColorTransferCharacteristic color_transfer = AVCOL_TRC_UNSPECIFIED;
  bool full_range = false;
  AVChromaLocation chroma_location = AVCHROMA_LOC_UNSPECIFIED;

  explicit DXGIColorSpaceArgs(const VideoPicture& picture)
  {
    primaries = picture.color_primaries;
    color_space = picture.color_space;
    color_transfer = picture.color_transfer;
    full_range = picture.color_range == 1;
    chroma_location = picture.chroma_position;
  }

  DXGIColorSpaceArgs(AVColorPrimaries primaries,
                     AVColorSpace color_space,
                     AVColorTransferCharacteristic color_transfer,
                     bool full_range,
                     AVChromaLocation chroma_location)
    : primaries(primaries),
      color_space(color_space),
      color_transfer(color_transfer),
      full_range(full_range),
      chroma_location(chroma_location)
  {
  }
};

class CEnumeratorHD
{
public:
  CEnumeratorHD() = default;
  virtual ~CEnumeratorHD();

  bool Open(unsigned int width, unsigned int height, DXGI_FORMAT input_dxgi_format);
  void Close();

  ProcessorCapabilities ProbeProcessorCaps();
  bool CheckConversion(DXGI_FORMAT inputFormat,
                       DXGI_COLOR_SPACE_TYPE inputCS,
                       DXGI_FORMAT outputFormat,
                       DXGI_COLOR_SPACE_TYPE outputCS);
  bool IsFormatSupportedInput(DXGI_FORMAT format);
  bool IsFormatSupportedOutput(DXGI_FORMAT format);
  void LogSupportedConversions(const DXGI_FORMAT inputFormat,
                               const DXGI_COLOR_SPACE_TYPE inputNativeCS);

  bool IsInitialized() const { return m_pEnumerator != nullptr; }
  // ID3D11VideoProcessorEnumerator1（Win10 才有）—— 拿不到时 HDR 不可用，SDR 假定可用
  bool IsEnumerator1Available() { return m_pEnumerator1 != nullptr; }

  ComPtr<ID3D11VideoProcessor> CreateVideoProcessor(UINT RateConversionIndex);
  ComPtr<ID3D11VideoProcessorInputView> CreateVideoProcessorInputView(
      ID3D11Resource* pResource, const D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC* pDesc);
  ComPtr<ID3D11VideoProcessorOutputView> CreateVideoProcessorOutputView(
      ID3D11Resource* pResource, const D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC* pDesc);

  ProcessorConversions SupportedConversions(const SupportedConversionsArgs& args);

  // ffmpeg 的 AVColor* → DXGI 色彩空间；无对应值时返回 DXGI_COLOR_SPACE_CUSTOM
  static DXGI_COLOR_SPACE_TYPE AvToDxgiColorSpace(const DXGIColorSpaceArgs& csArgs);

private:
  void UnInit();
  bool OpenEnumerator();

  ProcessorFormats GetProcessorFormats(bool inputFormats, bool outputFormats) const;
  std::vector<DXGI_FORMAT> GetProcessorRGBOutputFormats() const;

  bool CheckConversionInternal(DXGI_FORMAT inputFormat,
                               DXGI_COLOR_SPACE_TYPE inputCS,
                               DXGI_FORMAT outputFormat,
                               DXGI_COLOR_SPACE_TYPE outputCS) const;
  bool IsFormatSupportedInternal(DXGI_FORMAT format, D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT support) const;

  ProcessorConversions ListConversions(DXGI_FORMAT inputFormat,
                                       const std::vector<DXGI_COLOR_SPACE_TYPE>& inputColorSpaces,
                                       const std::vector<DXGI_FORMAT>& outputFormats,
                                       const std::vector<DXGI_COLOR_SPACE_TYPE>& outputColorSpaces) const;
  ProcessorConversions LogAndListConversions(const DXGIColorSpaceArgs& inputArgs,
                                             const DXGIColorSpaceArgs& outputArgs) const;

  AVChromaLocation DefaultChromaSiting(const SupportedConversionsArgs& args) const;
  AVChromaLocation AlternativeChromaSiting(const AVChromaLocation& location) const;

  // mutable：SupportedConversions/LogSupportedConversions 在 const 路径里也会拿锁
  mutable CCriticalSection m_section;

  uint32_t m_width = 0;
  uint32_t m_height = 0;

  ComPtr<ID3D11VideoDevice> m_pVideoDevice;
  ComPtr<ID3D11VideoProcessorEnumerator> m_pEnumerator;
  ComPtr<ID3D11VideoProcessorEnumerator1> m_pEnumerator1;
  DXGI_FORMAT m_input_dxgi_format{DXGI_FORMAT_UNKNOWN};
};
} // namespace DXVA
