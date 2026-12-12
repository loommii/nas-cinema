// SPDX-License-Identifier: GPL-2.0-or-later
// 移植/改造自两处：
//   · Kodi 21.1-Omega rendering/dx/DeviceResources.{h,cpp}（GPL-2.0-or-later）—— 交换链、
//     后缓冲、HDR 色空间与元数据、Xbox 上不重建交换链的 ToggleHDR
//   · 本工程原来的 src/DeviceResources.{h,cpp}（已在真机验证过 CoreWindow 交换链、10bit 优先）
// 归类 b（复制 + 补丁）。与 Kodi 的有意偏离集中在输出尺寸，见下方 D7 说明。
#pragma once

// 【4K 片源在 2K 显示器上的第一环】交换链尺寸取输出模式，不取片源。
//
// D7（captain 决策，2026-11-29，依据 t12 实机数据）：Xbox 上 CoreWindow.Bounds 恒为
// 1920x1080、LogicalDpi=96，与 HDMI 模式无关，且切到 2560x1440 后全程没有 SizeChanged 事件。
// Kodi 的 outputSize = Bounds × dpi/96 在 Xbox 上只能算出 1080p，所以这里改为：
//   1) 先取 HdmiDisplayInformation.GetCurrentDisplayMode() 的原始像素分辨率（切模式后主动重算）
//   2) 拿不到（PC / 无 HdmiDisplayInformation）时退回 Bounds × dpi/96（Kodi 原公式）
// 交换链允许大于 Bounds（实测 2560x1440 + 10bit 创建成功）。
//
// 未移植的 Kodi 分支（写了也没有调用方）：桌面 SetFullScreen/ResizeTarget、立体交换链、
// device lost 恢复、deferred context、NV12 共享纹理探测、截图、DEBUG_INFO_RENDER。

#include "kodi/render/dx/D3DResource.h"
#include "kodi/render/dx/DirectXHelper.h"

#include "kodi/contracts/PlaybackTypes.h" // HDR_STATUS

#include <windows.h>

#include <d3d11_1.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Core.h>

#include <cstdint>
#include <string>
#include <vector>

namespace DX
{
class DeviceResources
{
public:
  // Kodi 用 shared_ptr 单例；我们由 App 持有并在这里登记，进程内唯一。
  static DeviceResources* Get();

  DeviceResources();
  ~DeviceResources();

  DeviceResources(const DeviceResources&) = delete;
  DeviceResources& operator=(const DeviceResources&) = delete;

  bool Initialize(winrt::Windows::UI::Core::CoreWindow const& window);
  void Shutdown();

  // --- 输出尺寸
  void SetLogicalSize(float width, float height);
  void SetDpi(float dpi);
  // 重算 m_outputSize（Xbox：HDMI 当前模式；PC：Bounds × dpi/96）
  bool UpdateRenderTargetSize();
  // 让交换链跟上 m_outputSize（尺寸没变则什么都不做）
  bool ApplyOutputSize();
  // 直接把交换链 resize 到指定像素（探针/diagnostics 用；正常路径走 ApplyOutputSize）
  bool Resize(uint32_t width, uint32_t height);

  winrt::Windows::Foundation::Size GetOutputSize() const { return m_outputSize; }
  winrt::Windows::Foundation::Size GetLogicalSize() const { return m_logicalSize; }
  float GetDpi() const { return m_dpi; }
  // 当前输出模式的刷新率（Xbox 取 HDMI 模式，PC 由 DisplayInformation 兜 60）
  float GetRefreshRate() const { return m_refreshRate; }

  // t54 诊断：HDMI 当前模式的原始值与刷新率（与内部 m_refreshRate 对照，判断口径是否一致）
  bool GetHdmiModeInfo(uint32_t& width, uint32_t& height, float& refreshRate) const;
  // t54 诊断：UpdateResolutions 被调用的次数。playback.log 跨会话累积，打点带上它才能分清是哪一场的哪一次。
  void BumpResolutionUpdateCount() { m_resolutionUpdateCount++; }
  int GetResolutionUpdateCount() const { return m_resolutionUpdateCount; }

  // t54 诊断：Present(1,0) 的真实阻塞时长。App::Run 的播放分支没有节流，「60 次/秒」只有两种可能：
  // ① 均耗时 ≈16.7ms → 交换链/合成就是 60Hz（UWP 需显式请求 120Hz 模式）；
  // ② 均耗时 ≈8.3ms 而次数仍是 60/s → 循环里另有东西限速。取走即清零（1 Hz 统计）。
  bool TakePresentStats(uint64_t& count, double& avgMs);
  uint32_t Width() const { return m_width; }
  uint32_t Height() const { return m_height; }

  // --- D3D
  bool HasValidDevice() const { return m_device != nullptr; }
  ID3D11Device* GetD3DDevice() const { return m_device.Get(); }
  ID3D11DeviceContext* GetD3DContext() const { return m_context.Get(); }
  ID3D11DeviceContext* GetImmediateContext() const { return m_context.Get(); }
  ID3D11Device* Device() const { return m_device.Get(); }
  ID3D11DeviceContext* Context() const { return m_context.Get(); }
  IDXGISwapChain1* GetSwapChain() const { return m_swapChain.Get(); }
  IDXGIFactory2* GetIDXGIFactory2() const { return m_factory.Get(); }
  ID3D11VideoDevice* GetVideoDevice() const { return m_videoDevice.Get(); }
  ID3D11VideoContext* GetVideoContext() const { return m_videoContext.Get(); }
  ID3D11RenderTargetView* RenderTarget() const { return m_rtv.Get(); }

  // Phase 2（UI 后端）追加：UI 层要知道后缓冲的真实格式与纹理，才能在 10bit/8bit 两条路径间选择。
  // 只读访问器，不改任何现有渲染行为。
  DXGI_FORMAT GetBackBufferFormat() const
  {
    return m_tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
  }
  ID3D11Texture2D* GetBackBufferTexture() const { return m_backBufferTex.Get(); }
  bool IsTenBitOutput() const { return m_tenBit; }
  D3D_FEATURE_LEVEL GetDeviceFeatureLevel() const { return m_featureLevel; }

  // 后缓冲包装：GetWidth/GetHeight 就是输出像素尺寸（DX::Windowing()->GetBackBuffer() 的返回）
  CD3DTexture& GetBackBuffer() { return m_backBufferTex; }

  bool IsFormatSupport(DXGI_FORMAT format, D3D11_FORMAT_SUPPORT usage) const;
  bool UseLimitedColor() const { return false; } // 恒全范围（Xbox 输出 0-255）
  bool IsTenBit() const { return m_tenBit; }

  // --- HDR
  HDR_STATUS QueryHdrStatus() const;
  HDR_STATUS ToggleHDR();
  void SetHdrMetaData(DXGI_HDR_METADATA_HDR10& hdr10) const;
  void SetHdrColorSpace(DXGI_COLOR_SPACE_TYPE colorSpace);
  bool IsHDROutput() const { return m_isHDROutput; }
  bool IsTransferPQ() const { return m_isTransferPQ; }
  void CacheSystemSdrPeakLuminance();
  float GetGuiSdrPeakLuminance() const { return m_sdrPeakLuminance; }

  // --- 呈现
  bool Present();
  void ClearBackBuffer(const float color[4]);

  // --- 适配器信息（DXVA 的分支判据：AMD 的色调映射骗驱动、GCN 的 10bit 输出黑名单）
  DXGI_ADAPTER_DESC GetAdapterDesc() const;
  // 旧 GCN 的 YCbCr→10bit RGB 上采样质量差（最近邻），Kodi 因此对它们屏蔽 10bit 输出。
  // 我们的判据简化：非 Xbox 且 AMD 即按旧架构处理（拿不到驱动版本，取保守方向）。
  bool IsGCNOrOlder() const;

  // 交换链支持的色空间（DXVA 枚举器用它给 conversion 打 "bb" 标记，仅日志用途）
  std::vector<DXGI_COLOR_SPACE_TYPE> GetSwapChainColorSpaces() const;

  // 桌面自测用：把外部创建的 device/context 挂进来（跳过 CoreWindow 交换链）。
  // 生产路径不会调它。
  bool AttachExternalDevice(ID3D11Device* device, ID3D11DeviceContext* context);
  void DetachExternalDevice();

  // --- 诊断
  std::wstring const& Diagnostics() const { return m_diag; }
  std::wstring const& LastError() const { return m_error; }

private:
  // 后缓冲：CD3DTexture 的子类，从交换链 GetBuffer 接手纹理并建 RTV
  class CBackBuffer : public CD3DTexture
  {
  public:
    CBackBuffer() : CD3DTexture() {}
    bool Acquire(ID3D11Texture2D* pTexture);
  };

  bool CreateDevice();
  bool CreateSwapChain(uint32_t width, uint32_t height);
  void DestroySwapChain();
  bool Fail(std::wstring const& msg);
  void UpdateDiagnostics();
  // 诊断（t54）：CoreWindow 交换链的 desc.Width/Height 可能被忽略，只有后缓冲纹理的 GetDesc()
  // 是 DXGI 真正给的尺寸 —— 它决定「Phase 1 能不能真 4K」。
  void LogRealBackBufferSize() const;

  // D7 的输出尺寸来源：拿得到返回 true 并填像素尺寸/刷新率
  static bool QueryHdmiCurrentMode(uint32_t& width, uint32_t& height, float& refreshRate);

  winrt::Windows::UI::Core::CoreWindow m_window{nullptr};

  Microsoft::WRL::ComPtr<ID3D11Device> m_device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
  Microsoft::WRL::ComPtr<IDXGIFactory2> m_factory;
  Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_rtv;
  Microsoft::WRL::ComPtr<ID3D11VideoDevice> m_videoDevice;
  Microsoft::WRL::ComPtr<ID3D11VideoContext> m_videoContext;

  CBackBuffer m_backBufferTex;

  D3D_FEATURE_LEVEL m_featureLevel = D3D_FEATURE_LEVEL_9_1;
  bool m_tenBit = false;
  HRESULT m_tenBitHr = E_FAIL;

  uint32_t m_width = 0;
  uint32_t m_height = 0;

  winrt::Windows::Foundation::Size m_outputSize{0.0f, 0.0f};
  winrt::Windows::Foundation::Size m_logicalSize{0.0f, 0.0f};
  float m_dpi = 96.0f;
  float m_refreshRate = 60.0f;
  uint64_t m_presentCount = 0;
  double m_presentMsSum = 0.0;
  int m_resolutionUpdateCount = 0;

  bool m_isHDROutput = false;
  bool m_isTransferPQ = false;
  float m_sdrPeakLuminance = 0.0f;

  std::wstring m_diag;
  std::wstring m_error;
};
} // namespace DX
