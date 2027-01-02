// SPDX-License-Identifier: GPL-2.0-or-later
// 移植/改造自 Kodi 21.1-Omega rendering/dx/DeviceResources.cpp（GPL-2.0-or-later）
// 与本工程原 src/DeviceResources.cpp。与 Kodi 的偏离见头文件注释（D7）。

#include "kodi/render/dx/DeviceResources.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/platform/StringUtils.h"

#include <winrt/Windows.Graphics.Display.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.Display.Core.h>

#include <cmath>
#include <sstream>

using namespace winrt;
using namespace winrt::Windows::Graphics::Display;
using namespace winrt::Windows::Graphics::Display::Core;

namespace
{
DX::DeviceResources* g_deviceResources = nullptr;

std::wstring HrText(HRESULT hr)
{
  wchar_t buf[32];
  swprintf_s(buf, L"0x%08X", static_cast<unsigned>(hr));
  return buf;
}

// 异步操作在 UI 线程上的同步等待：不能 .get()（会把套间锁死、回调进不来），
// 只能一边 ProcessEvents 一边轮询状态。与 App.cpp 的探针实现同一套写法。
template<typename TOp>
bool WaitOpOnDispatcher(winrt::Windows::UI::Core::CoreWindow const& window, TOp const& op, DWORD timeoutMs)
{
  if (!op)
    return false;

  const ULONGLONG deadline = GetTickCount64() + timeoutMs;
  while (op.Status() == winrt::Windows::Foundation::AsyncStatus::Started)
  {
    if (window)
      window.Dispatcher().ProcessEvents(winrt::Windows::UI::Core::CoreProcessEventsOption::ProcessAllIfPresent);
    if (GetTickCount64() > deadline)
      return false;
    ::Sleep(1);
  }
  return op.Status() == winrt::Windows::Foundation::AsyncStatus::Completed;
}
} // namespace

namespace DX
{
DeviceResources* DeviceResources::Get()
{
  return g_deviceResources;
}

DeviceResources::DeviceResources() = default;

DeviceResources::~DeviceResources()
{
  Shutdown();
}

bool DeviceResources::Fail(std::wstring const& msg)
{
  m_error = msg;
  OutputDebugStringW(msg.c_str());
  CLog::LogF(LOGERROR, "DeviceResources: {}", winrt::to_string(winrt::hstring(msg.c_str())));
  return false;
}

// 对照 Kodi DeviceResources::CreateDeviceResources()
bool DeviceResources::CreateDevice()
{
  // 没有 VIDEO_SUPPORT 做不了 DXVA-HD（CreateVideoProcessor 直接失败）。
  // BGRA_SUPPORT：D2D 的 ID2D1Factory1::CreateDevice 要求设备带 BGRA 支持，缺了它
  // CDrawContext::Initialize 在主机上必然失败、UI 绘制层起不来（实测 2026-11-30）；
  // 对视频/DXVA 无副作用（VIDEO_SUPPORT 仍在）。
  const UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;

  static const D3D_FEATURE_LEVEL levels[] = {
      D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1,
      D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
  };

  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                _countof(levels), D3D11_SDK_VERSION, m_device.GetAddressOf(),
                                &m_featureLevel, m_context.GetAddressOf());
  if (FAILED(hr))
    return Fail(L"创建 D3D11 设备失败（VIDEO_SUPPORT）：" + HrText(hr));

  // 后台解码线程与 UI 线程共用同一个 immediate context，不开多线程保护会死锁
  // （旧实现踩过：ReadFrame 第一次调用就不再返回）。
  {
    Microsoft::WRL::ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(m_context.As(&mt)) && mt)
      mt->SetMultithreadProtected(TRUE);
  }

  // DXVA-HD 入口
  if (FAILED(m_device.As(&m_videoDevice)) || FAILED(m_context.As(&m_videoContext)))
  {
    CLog::LogF(LOGERROR, "创建 ID3D11VideoDevice/VideoContext 失败，硬解不可用");
    m_videoDevice = nullptr;
    m_videoContext = nullptr;
  }

  Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
  if (FAILED(m_device.As(&dxgiDevice)))
    return Fail(L"取 IDXGIDevice 失败");

  Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
  if (FAILED(dxgiDevice->GetAdapter(&adapter)))
    return Fail(L"取 IDXGIAdapter 失败");

  if (FAILED(adapter->GetParent(IID_PPV_ARGS(&m_factory))))
    return Fail(L"取 IDXGIFactory2 失败");

  return true;
}

bool DeviceResources::Initialize(winrt::Windows::UI::Core::CoreWindow const& window)
{
  if (!window)
    return Fail(L"Initialize 收到空 CoreWindow");
  m_window = window;

  g_deviceResources = this;

  if (!CreateDevice())
    return false;

  const auto bounds = m_window.Bounds();
  m_logicalSize = {bounds.Width, bounds.Height};
  try
  {
    m_dpi = DisplayInformation::GetForCurrentView().LogicalDpi();
  }
  catch (...)
  {
    m_dpi = 96.0f;
  }

  if (!UpdateRenderTargetSize())
    return false;

  const uint32_t w = static_cast<uint32_t>(m_outputSize.Width + 0.5f);
  const uint32_t h = static_cast<uint32_t>(m_outputSize.Height + 0.5f);
  if (w == 0 || h == 0)
  {
    return Fail(L"输出尺寸为 0（Bounds=" + std::to_wstring(bounds.Width) + L"x" +
                std::to_wstring(bounds.Height) + L"，dpi=" + std::to_wstring(m_dpi) + L"）");
  }

  if (!CreateSwapChain(w, h))
    return false;

  // 启动时就已经是 HDR 输出 → 立刻切 PQ 色空间（Kodi: DeviceResources.cpp:755-756）
  if (m_isHDROutput)
    SetHdrColorSpace(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);

  UpdateDiagnostics();
  CLog::LogF(LOGINFO, "{}", winrt::to_string(winrt::hstring(m_diag.c_str())));
  return true;
}

bool DeviceResources::QueryHdmiCurrentMode(uint32_t& width, uint32_t& height, float& refreshRate)
{
  try
  {
    auto hdmi = HdmiDisplayInformation::GetForCurrentView();
    if (!hdmi)
      return false;

    auto mode = hdmi.GetCurrentDisplayMode();
    if (!mode)
      return false;

    width = mode.ResolutionWidthInRawPixels();
    height = mode.ResolutionHeightInRawPixels();
    refreshRate = mode.RefreshRate();
    return width > 0 && height > 0;
  }
  catch (...)
  {
    // 非 Xbox / 无 HDMI 输出：HdmiDisplayInformation 不可用，走 Bounds × dpi
    return false;
  }
}

void DeviceResources::SetLogicalSize(float width, float height)
{
  m_logicalSize = {width, height};
}

void DeviceResources::SetDpi(float dpi)
{
  m_dpi = dpi > 0.0f ? dpi : 96.0f;
}

bool DeviceResources::UpdateRenderTargetSize()
{
  // Kodi 原公式（PC 兜底）：outputSize = logicalSize × dpi/96
  float width = static_cast<float>(ConvertDipsToPixels(m_logicalSize.Width, m_dpi));
  float height = static_cast<float>(ConvertDipsToPixels(m_logicalSize.Height, m_dpi));
  float refresh = 60.0f;

  // D7：Xbox 上 Bounds 恒为 1920x1080、dpi=96，切模式也不触发 SizeChanged，
  // 只有 HdmiDisplayInformation 知道真实输出像素。拿不到就保留上面的兜底值。
  uint32_t hdmiWidth = 0, hdmiHeight = 0;
  if (QueryHdmiCurrentMode(hdmiWidth, hdmiHeight, refresh))
  {
    width = static_cast<float>(hdmiWidth);
    height = static_cast<float>(hdmiHeight);
  }

  m_refreshRate = refresh;
  m_outputSize.Width = width > 0.0f ? width : 1.0f;
  m_outputSize.Height = height > 0.0f ? height : 1.0f;
  return true;
}

bool DeviceResources::ApplyOutputSize()
{
  const uint32_t w = static_cast<uint32_t>(m_outputSize.Width + 0.5f);
  const uint32_t h = static_cast<uint32_t>(m_outputSize.Height + 0.5f);
  if (w == 0 || h == 0)
    return false;

  if (!m_swapChain)
    return CreateSwapChain(w, h);

  return Resize(w, h);
}

// 对照 Kodi DX::DeviceResources::CreateSwapChain + ResizeBuffers（UWP 子集）
bool DeviceResources::CreateSwapChain(uint32_t width, uint32_t height)
{
  DXGI_SWAP_CHAIN_DESC1 desc = {};
  desc.Width = width;
  desc.Height = height;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.Stereo = false;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  // Kodi: Xbox don't like 6 backbuffers (3 is fine even for 4K 60 fps)
  desc.BufferCount = 3;
  // Kodi: FLIP_DISCARD improves performance (needed in some systems for 4K HDR 60 fps)
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  desc.SampleDesc.Count = 1;
  desc.SampleDesc.Quality = 0;
  desc.Scaling = DXGI_SCALING_STRETCH;

  // 10bit 判定与 Kodi 一致：HDR 输出必然要 10bit；SDR 也先试 10bit（Xbox 上创建成功过）
  const HDR_STATUS hdrStatus = QueryHdrStatus();
  const bool isHdrEnabled = (hdrStatus == HDR_STATUS::HDR_ON);
  bool use10bit = (hdrStatus != HDR_STATUS::HDR_UNSUPPORTED);

  int use10bitSetting = 0; // 0=Auto 1=Never 2=Always
  if (auto* component = CServiceBroker::GetSettingsComponent())
    use10bitSetting = component->GetSettings()->GetInt(CSettings::SETTING_VIDEOSCREEN_10BITSURFACES);
  if (use10bitSetting == 1)
    use10bit = false;
  else if (use10bitSetting == 2)
    use10bit = true;

  Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain;

  // Kodi 注释原文：Xbox needs 10 bit swapchain to output true 4K resolution
  // 22.0：门槛从 feature level 11_0 放宽到 10_0（R10G10B10A2 交换链在 10_0 起就支持）
  m_tenBitHr = E_FAIL;
  if (m_featureLevel >= D3D_FEATURE_LEVEL_10_0 && (isHdrEnabled || use10bit))
  {
    DXGI_SWAP_CHAIN_DESC1 tenBit = desc;
    tenBit.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    m_tenBitHr = m_factory->CreateSwapChainForCoreWindow(m_device.Get(), winrt::get_unknown(m_window),
                                                       &tenBit, nullptr, swapChain.GetAddressOf());
    m_tenBit = SUCCEEDED(m_tenBitHr);
    if (!m_tenBit)
      swapChain = nullptr;
  }

  if (!swapChain)
  {
    const HRESULT hr = m_factory->CreateSwapChainForCoreWindow(m_device.Get(), winrt::get_unknown(m_window),
                                                              &desc, nullptr, swapChain.GetAddressOf());
    if (FAILED(hr))
    {
      return Fail(L"CreateSwapChainForCoreWindow 失败：" + HrText(hr) + L"（10bit 尝试结果 " +
                  HrText(m_tenBitHr) + L"）");
    }
    m_tenBit = false;
  }

  m_swapChain = swapChain;
  m_isHDROutput = m_tenBit && isHdrEnabled;

  if (!m_backBufferTex.Acquire(nullptr)) // 先清掉旧的
    return false;

  Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
  if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.GetAddressOf()))))
    return Fail(L"取后缓冲失败");

  if (!m_backBufferTex.Acquire(backBuffer.Get()))
    return Fail(L"创建后缓冲 RTV 失败");

  m_rtv = m_backBufferTex.GetRenderTarget();
  m_width = width;
  m_height = height;

  // 与 kodi.log 对行的关键一行：{10|8} bit swapchain is used with …
  CLog::LogF(LOGINFO, "{} bit swapchain is used with {} flip {} buffers and {} output (format {})",
             m_tenBit ? 10 : 8, desc.BufferCount, "discard", m_isHDROutput ? "HDR" : "SDR",
             DXGIFormatToString(m_tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM));

  LogRealBackBufferSize();
  return true;
}

bool DeviceResources::Resize(uint32_t width, uint32_t height)
{
  if (!m_swapChain)
    return CreateSwapChain(width, height);
  if (width == m_width && height == m_height)
    return true;
  if (width == 0 || height == 0)
    return false;

  m_rtv = nullptr;
  m_backBufferTex.Release();
  if (m_context)
  {
    m_context->OMSetRenderTargets(0, nullptr, nullptr);
    m_context->Flush();
  }

  // 后缓冲引用必须先释放，否则 ResizeBuffers 返回 DXGI_ERROR_INVALID_CALL
  const HRESULT hr = m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
  if (FAILED(hr))
    return Fail(L"ResizeBuffers 失败：" + HrText(hr));

  Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
  if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.GetAddressOf()))))
    return Fail(L"Resize 后取后缓冲失败");

  if (!m_backBufferTex.Acquire(backBuffer.Get()))
    return Fail(L"Resize 后创建 RTV 失败");

  m_rtv = m_backBufferTex.GetRenderTarget();
  m_width = width;
  m_height = height;
  UpdateDiagnostics();
  CLog::LogF(LOGDEBUG, "swapchain resized to {}x{}", m_width, m_height);
  LogRealBackBufferSize();
  return true;
}

void DeviceResources::DestroySwapChain()
{
  m_rtv = nullptr;
  m_backBufferTex.Release();
  m_swapChain = nullptr;
  if (m_context)
    m_context->Flush();
}

bool DeviceResources::IsFormatSupport(DXGI_FORMAT format, D3D11_FORMAT_SUPPORT usage) const
{
  if (!m_device)
    return false;
  UINT support = 0;
  return SUCCEEDED(m_device->CheckFormatSupport(format, &support)) && (support & usage) != 0;
}

DXGI_ADAPTER_DESC DeviceResources::GetAdapterDesc() const
{
  DXGI_ADAPTER_DESC desc = {};

  if (m_device)
  {
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (SUCCEEDED(m_device.As(&dxgiDevice)) && SUCCEEDED(dxgiDevice->GetAdapter(&adapter)))
      adapter->GetDesc(&desc);
  }

  // Xbox 上 GetDesc() 返回 VendorId == 0，但 GPU 是 AMD：
  // DXVA 里「骗掉 AMD 驱动的自动色调映射」那条必须生效（Kodi DeviceResources.cpp:156-176）。
  // 判据与输出尺寸同源：拿得到 HdmiDisplayInformation 就是主机。
  uint32_t hdmiWidth = 0;
  uint32_t hdmiHeight = 0;
  float hdmiRefresh = 0.0f;
  if (QueryHdmiCurrentMode(hdmiWidth, hdmiHeight, hdmiRefresh))
    desc.VendorId = PCIV_AMD;

  return desc;
}

bool DeviceResources::IsGCNOrOlder() const
{
  // Xbox 一概不屏蔽 10bit（Kodi：DeviceResources.cpp:1497-1503）
  uint32_t hdmiWidth = 0, hdmiHeight = 0;
  float refresh = 0.0f;
  if (QueryHdmiCurrentMode(hdmiWidth, hdmiHeight, refresh))
    return false;

  return GetAdapterDesc().VendorId == PCIV_AMD;
}

std::vector<DXGI_COLOR_SPACE_TYPE> DeviceResources::GetSwapChainColorSpaces() const
{
  std::vector<DXGI_COLOR_SPACE_TYPE> result;
  if (!m_swapChain)
    return result;

  Microsoft::WRL::ComPtr<IDXGISwapChain3> swapChain3;
  if (FAILED(m_swapChain.As(&swapChain3)))
    return result;

  UINT colorSpaceSupport = 0;
  for (UINT colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
       colorSpace < DXGI_COLOR_SPACE_YCBCR_STUDIO_G24_TOPLEFT_P2020; colorSpace++)
  {
    const DXGI_COLOR_SPACE_TYPE cs = static_cast<DXGI_COLOR_SPACE_TYPE>(colorSpace);
    if (SUCCEEDED(swapChain3->CheckColorSpaceSupport(cs, &colorSpaceSupport)) &&
        (colorSpaceSupport & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
      result.push_back(cs);
  }
  return result;
}

bool DeviceResources::AttachExternalDevice(ID3D11Device* device, ID3D11DeviceContext* context)
{
  if (!device || !context)
    return false;

  m_device = device;
  m_context = context;
  m_featureLevel = device->GetFeatureLevel();
  m_dpi = 96.0f;
  m_logicalSize = {static_cast<float>(m_outputSize.Width), static_cast<float>(m_outputSize.Height)};
  m_isHDROutput = false;
  m_isTransferPQ = false;
  m_tenBit = false;

  if (FAILED(m_device.As(&m_videoDevice)) || FAILED(m_context.As(&m_videoContext)))
  {
    m_videoDevice = nullptr;
    m_videoContext = nullptr;
  }

  g_deviceResources = this;
  UpdateDiagnostics();
  return true;
}

void DeviceResources::DetachExternalDevice()
{
  m_videoContext = nullptr;
  m_videoDevice = nullptr;
  m_context = nullptr;
  m_device = nullptr;
  if (g_deviceResources == this)
    g_deviceResources = nullptr;
}

HDR_STATUS DeviceResources::QueryHdrStatus() const
{
  try
  {
    const auto info = DisplayInformation::GetForCurrentView();
    const auto colorInfo = info.GetAdvancedColorInfo();
    if (colorInfo.CurrentAdvancedColorKind() == AdvancedColorKind::HighDynamicRange)
      return HDR_STATUS::HDR_ON;
    if (colorInfo.IsAdvancedColorKindAvailable(AdvancedColorKind::HighDynamicRange))
      return HDR_STATUS::HDR_OFF;
    return HDR_STATUS::HDR_UNSUPPORTED;
  }
  catch (...)
  {
    return HDR_STATUS::HDR_UNSUPPORTED;
  }
}

void DeviceResources::CacheSystemSdrPeakLuminance()
{
  try
  {
    const auto colorInfo = DisplayInformation::GetForCurrentView().GetAdvancedColorInfo();
    // Kodi（CWIN32Util::GetGuiSdrPeakLuminance）用 SdrWhiteLevelInNits/80 做色调映射参考
    m_sdrPeakLuminance = colorInfo.SdrWhiteLevelInNits() / 80.0f;
  }
  catch (...)
  {
    m_sdrPeakLuminance = 0.0f;
  }
}

void DeviceResources::SetHdrColorSpace(const DXGI_COLOR_SPACE_TYPE colorSpace)
{
  if (!m_swapChain)
    return;

  Microsoft::WRL::ComPtr<IDXGISwapChain3> swapChain3;
  if (FAILED(m_swapChain.As(&swapChain3)))
    return;

  if (SUCCEEDED(swapChain3->SetColorSpace1(colorSpace)))
  {
    m_isTransferPQ = (colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    if (m_isTransferPQ)
      CacheSystemSdrPeakLuminance();

    CLog::LogF(LOGDEBUG, "DXGI SetColorSpace1 {} success", DXGIColorSpaceTypeToString(colorSpace));
  }
  else
  {
    CLog::LogF(LOGERROR, "DXGI SetColorSpace1 {} failed", DXGIColorSpaceTypeToString(colorSpace));
  }
}

void DeviceResources::SetHdrMetaData(DXGI_HDR_METADATA_HDR10& hdr10) const
{
  if (!m_swapChain)
    return;

  Microsoft::WRL::ComPtr<IDXGISwapChain4> swapChain4;
  if (FAILED(m_swapChain.As(&swapChain4)))
    return;

  if (SUCCEEDED(swapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(hdr10), &hdr10)))
  {
    // 与 kodi.log 的 HDR 元数据行对齐（单位已换算成 nits / CIE x,y）
    constexpr double FACTOR_1 = 50000.0;
    constexpr double FACTOR_2 = 10000.0;
    CLog::LogF(LOGINFO,
               "RP {:.3f} {:.3f} | GP {:.3f} {:.3f} | BP {:.3f} {:.3f} | WP {:.3f} {:.3f} | "
               "Max ML {:.0f} | min ML {:.4f} | Max CLL {} | Max FALL {}",
               hdr10.RedPrimary[0] / FACTOR_1, hdr10.RedPrimary[1] / FACTOR_1,
               hdr10.GreenPrimary[0] / FACTOR_1, hdr10.GreenPrimary[1] / FACTOR_1,
               hdr10.BluePrimary[0] / FACTOR_1, hdr10.BluePrimary[1] / FACTOR_1,
               hdr10.WhitePoint[0] / FACTOR_1, hdr10.WhitePoint[1] / FACTOR_1,
               hdr10.MaxMasteringLuminance / FACTOR_2, hdr10.MinMasteringLuminance / FACTOR_2,
               hdr10.MaxContentLightLevel, hdr10.MaxFrameAverageLightLevel);
  }
  else
  {
    CLog::LogF(LOGERROR, "DXGI SetHDRMetaData failed");
  }
}

HDR_STATUS DeviceResources::ToggleHDR()
{
  // Xbox uses only full screen windowed mode and not needs recreate swapchain.
  // Recreate swapchain causes native 4K resolution is lost and quality obtained is
  // equivalent to 1080p upscaled to 4K (Kodi DeviceResources.cpp:1366-1368)。
  const bool wantHdr = !m_isHDROutput;

  try
  {
    auto hdmi = HdmiDisplayInformation::GetForCurrentView();
    if (!hdmi)
    {
      // 桌面 UWP 没有可用的 HDR 开关 API（Kodi 走 WIN32 的 SetHDRState，UWP 做不到）
      CLog::LogF(LOGWARNING, "ToggleHDR: 当前视图没有 HdmiDisplayInformation，无法切换 HDR");
      return HDR_STATUS::HDR_TOGGLE_FAILED;
    }

    const auto current = hdmi.GetCurrentDisplayMode();
    const auto modes = hdmi.GetSupportedDisplayModes();

    // 阶梯匹配（t53）：Kodi 切 HDR 不依赖「找到一条 HDR10 模式」，它直接翻 DISPLAYCONFIG 的高级色彩
    // 状态；UWP 只有 HdmiDisplayInformation 的模式表，严格要求「同分辨率+同刷新率」会把支持 HDR10
    // 但刷新率对不上的屏（59.94 vs 60、2084 只在 60/120 提供）误判成没能力。所以：
    //   ① 同 WxH + 同刷新率 + 2084  →  ② 同 WxH + 任意刷新率 + 2084
    // 判据必须与 CWinSystemUWP::ProbeHdrCapability() 一致，否则 probe 说有、切的时候找不到。
    HdmiDisplayMode selected{nullptr};
    double selectedRefresh = 0.0;
    for (int pass = 0; pass < 2 && !selected; pass++)
    {
      for (uint32_t i = 0; i < modes.Size(); i++)
      {
        auto mode = modes.GetAt(i);
        if (!mode)
          continue;
        if (mode.ResolutionWidthInRawPixels() != current.ResolutionWidthInRawPixels() ||
            mode.ResolutionHeightInRawPixels() != current.ResolutionHeightInRawPixels())
          continue;
        if (pass == 0 && std::fabs(mode.RefreshRate() - current.RefreshRate()) > 0.01f)
          continue;
        if (wantHdr && !mode.IsSmpte2084Supported())
          continue;
        // 关 HDR 不分级：只能落在「非 2084」模式上。否则会选中一条 HDR10 模式、却以
        // HdmiDisplayHdrOption::None 去请求并把 m_isHDROutput 记成 false —— 屏幕实际仍是 HDR10，
        // 下轮 Configure 又判 streamIsHDR != IsHDROutput 再切一次，来回震荡（t53 review）。
        if (!wantHdr && mode.IsSmpte2084Supported())
          continue;

        selected = mode;
        selectedRefresh = mode.RefreshRate();
        break;
      }
    }

    if (!selected)
    {
      // 诊断一行到底：当前输出 + 模式表规模 + 2084 模式逐条列出（接屏后靠它区分「屏不支持」与「匹配太严」）
      std::string hdrModes;
      int hdrCount = 0;
      for (uint32_t i = 0; i < modes.Size(); i++)
      {
        auto mode = modes.GetAt(i);
        if (!mode || !mode.IsSmpte2084Supported())
          continue;
        hdrCount++;
        hdrModes += StringUtils::Format(" {}x{}@{:.3f}Hz", mode.ResolutionWidthInRawPixels(),
                                        mode.ResolutionHeightInRawPixels(), mode.RefreshRate());
      }
      CLog::LogF(LOGWARNING,
                 "ToggleHDR: 找不到 {} 模式；当前输出 {}x{}@{:.3f}Hz；模式表 {} 条，其中 2084 支持 {} 条:{}",
                 wantHdr ? "HDR10" : "SDR", current.ResolutionWidthInRawPixels(),
                 current.ResolutionHeightInRawPixels(), current.RefreshRate(), modes.Size(), hdrCount,
                 hdrModes.empty() ? " （无）" : hdrModes);
      return HDR_STATUS::HDR_TOGGLE_FAILED;
    }

    if (std::fabs(selectedRefresh - current.RefreshRate()) > 0.01f)
      CLog::LogF(LOGINFO, "ToggleHDR: 选中 {:.3f}Hz 的 {} 模式（当前 {:.3f}Hz，阶梯匹配第二级）",
                 selectedRefresh, wantHdr ? "HDR10" : "SDR", current.RefreshRate());

    auto op = hdmi.RequestSetCurrentDisplayModeAsync(
        selected, wantHdr ? HdmiDisplayHdrOption::Eotf2084 : HdmiDisplayHdrOption::None);
    if (!WaitOpOnDispatcher(m_window, op, 10000) || !op.GetResults())
    {
      CLog::LogF(LOGWARNING, "ToggleHDR: RequestSetCurrentDisplayModeAsync 失败");
      return HDR_STATUS::HDR_TOGGLE_FAILED;
    }
  }
  catch (...)
  {
    CLog::LogF(LOGWARNING, "ToggleHDR: 切换显示模式抛出异常");
    return HDR_STATUS::HDR_TOGGLE_FAILED;
  }

  // 同一个交换链上改色空间（不重建，见上面的 Kodi 注释）
  m_isHDROutput = wantHdr;
  SetHdrColorSpace(wantHdr ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                           : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
  CLog::LogF(LOGINFO, "HDR {} ({})", wantHdr ? "on" : "off", m_isHDROutput ? "HDR" : "SDR");
  return wantHdr ? HDR_STATUS::HDR_ON : HDR_STATUS::HDR_OFF;
}

bool DeviceResources::GetHdmiModeInfo(uint32_t& width, uint32_t& height, float& refreshRate) const
{
  return QueryHdmiCurrentMode(width, height, refreshRate);
}

bool DeviceResources::TakePresentStats(uint64_t& count, double& avgMs)
{
  count = m_presentCount;
  avgMs = m_presentCount > 0 ? m_presentMsSum / static_cast<double>(m_presentCount) : 0.0;
  m_presentCount = 0;
  m_presentMsSum = 0.0;
  return count > 0;
}

bool DeviceResources::Present()
{
  if (!m_swapChain)
    return false;

  // t54：量 Present 的真实阻塞时长（1 Hz 汇总，见 TakePresentStats）
  LARGE_INTEGER presentFreq{}, presentStart{}, presentEnd{};
  QueryPerformanceFrequency(&presentFreq);
  QueryPerformanceCounter(&presentStart);

  const HRESULT hr = m_swapChain->Present(1, 0);

  QueryPerformanceCounter(&presentEnd);
  if (presentFreq.QuadPart > 0)
  {
    m_presentMsSum += static_cast<double>(presentEnd.QuadPart - presentStart.QuadPart) * 1000.0 /
                      static_cast<double>(presentFreq.QuadPart);
    m_presentCount++;
  }

  if (FAILED(hr))
  {
    m_error = L"Present 失败：" + HrText(hr);
    CLog::LogF(LOGERROR, "Present failed: {}", DX::GetErrorDescription(hr));
    return false;
  }
  return true;
}

void DeviceResources::ClearBackBuffer(const float color[4])
{
  if (!m_context || !m_rtv)
    return;
  m_context->OMSetRenderTargets(1, m_rtv.GetAddressOf(), nullptr);
  m_context->ClearRenderTargetView(m_rtv.Get(), color);
}

void DeviceResources::LogRealBackBufferSize() const
{
  DXGI_SWAP_CHAIN_DESC1 real = {};
  if (m_swapChain)
    m_swapChain->GetDesc1(&real);

  D3D11_TEXTURE2D_DESC bb = {};
  if (m_backBufferTex.Get())
    m_backBufferTex.Get()->GetDesc(&bb);

  CLog::LogF(LOGINFO, "swapchain 实际：desc={}x{} fmt={}；backbuffer={}x{} fmt={}；请求值={}x{}",
             real.Width, real.Height, static_cast<int>(real.Format), bb.Width, bb.Height,
             static_cast<int>(bb.Format), m_width, m_height);

  if (bb.Width != m_width || bb.Height != m_height)
  {
    CLog::LogF(LOGWARNING,
               "swapchain 实际尺寸与 m_width/m_height 不一致（viewport/scissor/CD3DTexture 都按 {}x{} 用）"
               "→ 几何映射会错；后续按 backbuffer={}x{} 决定",
               m_width, m_height, bb.Width, bb.Height);
  }
}

void DeviceResources::UpdateDiagnostics()
{
  std::wostringstream os;
  os << L"特性等级=0x" << std::hex << static_cast<unsigned>(m_featureLevel) << std::dec
     << L"，Bounds=" << m_logicalSize.Width << L"x" << m_logicalSize.Height << L"，dpi=" << m_dpi
     << L"，输出=" << m_outputSize.Width << L"x" << m_outputSize.Height
     << L"，交换链=" << m_width << L"x" << m_height
     << L"，10bit=" << (m_tenBit ? L"是" : L"否") << L"(" << HrText(m_tenBitHr) << L")"
     << L"，HDR输出=" << (m_isHDROutput ? L"是" : L"否")
     << L"，刷新率=" << m_refreshRate
     << L"，VideoDevice=" << (m_videoDevice ? L"是" : L"否");
  m_diag = os.str();
}

void DeviceResources::Shutdown()
{
  DestroySwapChain();
  m_videoContext = nullptr;
  m_videoDevice = nullptr;
  m_context = nullptr;
  m_device = nullptr;
  m_factory = nullptr;
  m_window = nullptr;
  m_width = m_height = 0;
  m_tenBit = false;
  m_isHDROutput = false;
  m_isTransferPQ = false;
  if (g_deviceResources == this)
    g_deviceResources = nullptr;
}

// CBackBuffer：从交换链接手纹理并建 RTV（Kodi rendering/dx/DeviceResources.cpp:180-215）
bool DeviceResources::CBackBuffer::Acquire(ID3D11Texture2D* pTexture)
{
  Release();

  if (!pTexture)
    return true;

  D3D11_TEXTURE2D_DESC desc = {};
  pTexture->GetDesc(&desc);

  m_texture = pTexture;
  m_width = desc.Width;
  m_height = desc.Height;
  m_format = desc.Format;
  m_usage = desc.Usage;

  D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
  rtvDesc.Format = desc.Format;
  rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
  rtvDesc.Texture2DArray.MipSlice = 0;
  rtvDesc.Texture2DArray.ArraySize = 1;
  rtvDesc.Texture2DArray.FirstArraySlice = m_viewIdx;

  auto* resources = DeviceResources::Get();
  ID3D11Device* device = resources ? resources->GetD3DDevice() : nullptr;
  if (!device)
    return false;

  return SUCCEEDED(device->CreateRenderTargetView(pTexture, &rtvDesc, m_renderTargets[m_viewIdx].GetAddressOf()));
}
} // namespace DX
