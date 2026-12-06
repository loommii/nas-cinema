// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega VideoRenderers/HwDecRender/DXVAHD.{h,cpp}。
// 归类 b（复制 + 补丁）：
//   · 删 VSR（超分）全部分支（裁剪项）
//   · 输入/输出视图缓存：Kodi 每帧 CreateVideoProcessorInputView/OutputView，
//     这里按（纹理, 数组切片）缓存复用（每帧一次的 DXGI 调用开销主要在这里）
//   · 不注册设备丢失回调（本工程不做 device lost 恢复）
#pragma once

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/contracts/VideoPicture.h"
#include "kodi/platform/CriticalSection.h"
#include "kodi/render/dx/DXVAEnumeratorHD.h"

#include <d3d11_4.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <map>
#include <mutex>
#include <utility>

class CRenderBuffer;

namespace DXVA
{
using namespace Microsoft::WRL;

// DXVA-HD 视频处理器：一次 VideoProcessorBlt 完成
// 「解码纹理 → 缩放/色彩转换 → 中间目标（= view 尺寸）」。
class CProcessorHD
{
public:
  CProcessorHD() = default;
  ~CProcessorHD();

  void UnInit();
  bool Open(const VideoPicture& picture, std::shared_ptr<CEnumeratorHD> enumerator);
  void Close();
  bool Render(CRect src,
              CRect dst,
              ID3D11Resource* target,
              CRenderBuffer** views,
              DWORD flags,
              UINT frameIdx,
              UINT rotation,
              float contrast,
              float brightness);
  uint8_t PastRefs() const { return std::min(m_procCaps.m_rateCaps.PastFrames, 4u); }

  bool SetConversion(const ProcessorConversion& conversion);
  bool Supports(ERENDERFEATURE feature) const;

  // 处理器能力（自测/日志用）
  const ProcessorCapabilities& GetProcessorCaps() const { return m_procCaps; }
  const ProcessorConversion& GetConversion() const { return m_conversion; }

private:
  bool ReInit();
  bool InitProcessor();
  bool CheckFormats() const;
  bool OpenProcessor();
  void ApplyFilter(D3D11_VIDEO_PROCESSOR_FILTER filter, int value, int min, int max, int def) const;

  // 视图缓存：key = (纹理指针, 数组切片) → 输入视图；输出视图按纹理指针缓存
  ID3D11VideoProcessorInputView* GetInputView(CRenderBuffer* view);
  ID3D11VideoProcessorOutputView* GetOutputView(ID3D11Resource* target);
  void ClearViewCache();

  bool CheckVideoParameters(const CRect& src,
                            const CRect& dst,
                            const UINT& rotation,
                            const float& contrast,
                            const float& brightness,
                            const CRenderBuffer& rb);

  mutable CCriticalSection m_section;

  ComPtr<ID3D11VideoDevice> m_pVideoDevice;
  ComPtr<ID3D11VideoContext> m_pVideoContext;
  ComPtr<ID3D11VideoProcessor> m_pVideoProcessor;
  std::shared_ptr<CEnumeratorHD> m_enumerator;

  AVColorPrimaries m_color_primaries{AVCOL_PRI_UNSPECIFIED};
  AVColorTransferCharacteristic m_color_transfer{AVCOL_TRC_UNSPECIFIED};
  ProcessorCapabilities m_procCaps;

  ProcessorConversion m_conversion;
  bool m_isValidConversion{false};

  // 自初始化以来是否成功处理过至少一帧（决定「只在变化时下发参数」）
  bool m_configured{false};

  // 与上一帧比较用的缓存
  UINT m_lastInputFrameOrField{0};
  UINT m_lastOutputIndex{0};
  CRect m_lastSrc{};
  CRect m_lastDst{};
  UINT m_lastRotation{0};
  float m_lastContrast{0.0f};
  float m_lastBrightness{0.0f};
  ProcessorConversion m_lastConversion{};
  AVColorSpace m_lastColorSpace{AVCOL_SPC_UNSPECIFIED};
  bool m_lastFullRange{false};

  using InputViewKey = std::pair<ID3D11Resource*, unsigned>;
  std::map<InputViewKey, ComPtr<ID3D11VideoProcessorInputView>> m_inputViews;
  std::map<ID3D11Resource*, ComPtr<ID3D11VideoProcessorOutputView>> m_outputViews;
};
} // namespace DXVA
