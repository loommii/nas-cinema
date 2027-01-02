// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）：
//   · windowing/win10/WinSystemWin10.cpp:308-380（ChangeResolution）
//   · windowing/win10/WinSystemWin10.cpp:382-458（UpdateResolutions / AddResolution）
//   · windowing/win10/WinSystemWin10.cpp:460-527（GetConnectedDisplays）
//   · windowing/GraphicContext.cpp 的播放子集（GetResInfo/GetFPS/GetDisplayLatency/ResetOverscan）
// 归类 c（重写），理由见头文件。

#include "kodi/render/WinSystem.h"

#include "DisplaySettings.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/platform/StringUtils.h"
#include "kodi/platform/SysInfo.h"
#include "kodi/player/ProcessInfo.h"
#include "kodi/render/dx/DeviceResources.h"
#include "kodi/render/dx/DolbyVisionEffect.h"

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Display.h>
#include <winrt/Windows.Graphics.Display.Core.h>

#include <atomic>
#include <cmath>
#include <string>

using namespace winrt::Windows::Foundation::Metadata;
using namespace winrt::Windows::Graphics::Display;
using namespace winrt::Windows::Graphics::Display::Core;

namespace
{
std::atomic<int> g_videoDisplayMode{0};

// #143：按当前「图像显示」档位同步 CProcessInfo::WantsDolbyVisionRpu（DV RPU 导出开关）。
// 22.0rc2 ProcessInfoWin10.cpp:49-58 = videoplayer.usemfdolbyvision && IsAvailable()；
// 本仓映射：自动(0)/杜比视界(3) 档允许，SDR(1)/HDR(2) 档不允许；effect 可用性静态缓存。
void SyncDolbyVisionRpuAllowed()
{
  static const bool effectAvailable = CDolbyVisionEffect::IsAvailable();
  const int mode = g_videoDisplayMode.load();
  CProcessInfo::SetDolbyVisionRpuAllowed((mode == 0 || mode == 3) && effectAvailable);
}
} // namespace

void SetVideoDisplayMode(int mode)
{
  // #143：四档（0 自动 / 1 SDR / 2 HDR / 3 杜比视界，官方 PlayerVideoDisplaySwitchModel）
  g_videoDisplayMode.store(mode == 1 ? 1 : (mode == 2 ? 2 : (mode == 3 ? 3 : 0)));
  SyncDolbyVisionRpuAllowed();
}

int GetVideoDisplayMode()
{
  return g_videoDisplayMode.load();
}

namespace
{
// 切显示模式的异步操作要在 UI 线程上一边泵事件一边等（.get() 会把套间锁死）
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

// SetDefaultDisplayModeAsync 返回 IAsyncAction（无返回值）
bool WaitAction(winrt::Windows::UI::Core::CoreWindow const& window,
                winrt::Windows::Foundation::IAsyncAction const& action,
                DWORD timeoutMs)
{
  return WaitOpOnDispatcher(window, action, timeoutMs);
}

// SetCurrentDisplayModeAsync 返回 IAsyncOperation<bool>
bool WaitOp(winrt::Windows::UI::Core::CoreWindow const& window,
            winrt::Windows::Foundation::IAsyncOperation<bool> const& op,
            DWORD timeoutMs)
{
  if (!WaitOpOnDispatcher(window, op, timeoutMs))
    return false;
  try
  {
    return op.GetResults();
  }
  catch (...)
  {
    return false;
  }
}

// Kodi WinSystemWin10.cpp:398-401：59/29/23 实际是 59.94/29.97/23.976
float NormalizeRefreshRate(float rate)
{
  const int rounded = static_cast<int>(rate + 0.5f);
  if (rounded == 59 || rounded == 29 || rounded == 23)
    return static_cast<float>(rounded + 1) / 1.001f;
  return rate;
}
} // namespace

// ---------------------------------------------------------------- CGraphicContextUWP

CGraphicContextUWP::CGraphicContextUWP(CWinSystemUWP& winSystem)
  : m_winSystem(winSystem), m_viewWindow(0.0f, 0.0f, 0.0f, 0.0f)
{
}

RESOLUTION_INFO CGraphicContextUWP::GetResInfo()
{
  return GetResInfo(m_videoResolution);
}

RESOLUTION_INFO CGraphicContextUWP::GetResInfo(RESOLUTION res)
{
  return CDisplaySettings::GetInstance().GetResolutionInfo(res);
}

bool CGraphicContextUWP::SetVideoResolution(RESOLUTION res, bool forceUpdate)
{
  if (res == m_videoResolution && !forceUpdate)
    return true;

  const RESOLUTION_INFO info = CDisplaySettings::GetInstance().GetResolutionInfo(res);
  if (!m_winSystem.ChangeResolution(info, forceUpdate))
    return false;

  m_videoResolution = res;
  return true;
}

float CGraphicContextUWP::GetFPS()
{
  // 输出模式的刷新率（CalcDestRect 不用它；PrepareNextRender 的 frametime 用它）
  const RESOLUTION_INFO info = GetResInfo();
  if (info.fRefreshRate > 0.0f)
    return info.fRefreshRate;
  return 60.0f;
}

float CGraphicContextUWP::GetDisplayLatency()
{
  // Kodi GraphicContext.cpp:937-947 的 fallback：(NoOfBuffers + 1) / FPS * 1000
  // 我们是 3 张后缓冲（与 Kodi 的 UWP 分支一致），所以是 4 帧
  constexpr int buffers = 3;
  const float fps = GetFPS();
  return fps > 0.0f ? (buffers + 1) / fps * 1000.0f : 0.0f;
}

void CGraphicContextUWP::ResetOverscan(RESOLUTION_INFO& res)
{
  // 设置页没有校准/overscan 选项 → 全屏无裁切
  res.Overscan.left = 0;
  res.Overscan.top = 0;
  res.Overscan.right = res.iWidth;
  res.Overscan.bottom = res.iHeight;
  res.guiInsets.left = 0;
  res.guiInsets.top = 0;
  res.guiInsets.right = 0;
  res.guiInsets.bottom = 0;
}

void CGraphicContextUWP::SetViewWindow(float width, float height)
{
  m_viewWindow.SetRect(0.0f, 0.0f, width, height);
}

// ---------------------------------------------------------------- CWinSystemUWP

CWinSystemUWP::CWinSystemUWP() : m_gfxContext(*this) {}

CWinSystemUWP::~CWinSystemUWP() = default;

bool CWinSystemUWP::Initialize(DX::DeviceResources* resources,
                               winrt::Windows::UI::Core::CoreWindow const& window)
{
  m_resources = resources;
  m_window = window;

  UpdateResolutions();

  m_hdrCapable = ProbeHdrCapability();
  LogHdrCapabilityOnce();

  // #143：启动即按当前档位（缺省自动）同步一次 DV RPU 导出开关（早于任何解码器打开）
  SyncDolbyVisionRpuAllowed();

  if (m_resources)
    m_gfxContext.SetViewWindow(static_cast<float>(m_resources->Width()),
                               static_cast<float>(m_resources->Height()));
  return true;
}

CD3DTexture& CWinSystemUWP::GetBackBuffer()
{
  if (!m_resources)
  {
    // 未初始化就被调用说明调用顺序错了（契约里这里返回引用，不能给空）。
    // 用一个空纹理兜住，避免直接崩在渲染线程上；日志只打一次。
    static CD3DTexture empty;
    static bool logged = false;
    if (!logged)
    {
      logged = true;
      CLog::LogF(LOGERROR, "CWinSystemUWP::GetBackBuffer 在 DeviceResources 初始化之前被调用");
    }
    return empty;
  }
  return m_resources->GetBackBuffer();
}

bool CWinSystemUWP::IsFormatSupport(DXGI_FORMAT format, D3D11_FORMAT_SUPPORT usage)
{
  return m_resources && m_resources->IsFormatSupport(format, usage);
}

bool CWinSystemUWP::IsHDROutput()
{
  return m_resources && m_resources->IsHDROutput();
}

// t83：播放桥用的两个只读查询。刷新率与 GetRefreshRate() 同源（DeviceResources 缓存的当前 HDMI 模式，
// 不重新枚举）；HDR 与 IsHDROutput() 同源（ToggleHDR 成功后 DeviceResources 记的是实际输出状态，
// 不是「显示器支持 HDR」）。两者取不到就返回 0 / false，不猜。
double CWinSystemUWP::GetCurrentRefreshRate() const
{
  LogReadOnlyQueriesIfChanged();
  return m_resources ? static_cast<double>(m_resources->GetRefreshRate()) : 0.0;
}

bool CWinSystemUWP::IsHdrOutputActive() const
{
  LogReadOnlyQueriesIfChanged();
  return m_resources && m_resources->IsHDROutput();
}

// 值变化才打一行（DEBUG）：t83 自测与主机取证都靠它，正常播放时不该刷屏。
void CWinSystemUWP::LogReadOnlyQueriesIfChanged() const
{
  const double hz = m_resources ? static_cast<double>(m_resources->GetRefreshRate()) : 0.0;
  const bool hdrActive = m_resources && m_resources->IsHDROutput();
  if (!m_queryLogged || hz != m_loggedRefreshRate || hdrActive != m_loggedHdrActive)
  {
    m_queryLogged = true;
    m_loggedRefreshRate = hz;
    m_loggedHdrActive = hdrActive;
    CLog::LogF(LOGDEBUG,
               "window query: refreshRate={:.3f}Hz hdrActive={} (source: DeviceResources 缓存的 HDMI "
               "当前模式；0/false 表示取不到)",
               hz, hdrActive ? 1 : 0);
  }
}

// #143：上游 WinSystemWin10.cpp:310-338（CHDRCapabilities CWinSystemWin10::GetDisplayHDRCapabilities() const）。
// 仅 Xbox 且系统暴露 HdmiDisplayMode.IsDolbyVisionLowLatencySupported 时查询模式表；
// 任一模式支持 DV 低延迟 → caps.SetDolbyVision()。CSysInfo::IsXbox() 等价上游 device family==Xbox。
CHDRCapabilities CWinSystemUWP::GetDisplayHDRCapabilities() const
{
  CHDRCapabilities caps;
  if (!CSysInfo::IsXbox() ||
      !ApiInformation::IsPropertyPresent(L"Windows.Graphics.Display.Core.HdmiDisplayMode",
                                         L"IsDolbyVisionLowLatencySupported"))
    return caps;

  try
  {
    const auto hdmiInfo = HdmiDisplayInformation::GetForCurrentView();
    if (!hdmiInfo)
      return caps;

    for (const auto& mode : hdmiInfo.GetSupportedDisplayModes())
    {
      if (mode.IsDolbyVisionLowLatencySupported())
      {
        caps.SetDolbyVision();
        break;
      }
    }
  }
  catch (const winrt::hresult_error& e)
  {
    CLog::LogF(LOGERROR, "unable to query HDMI display modes: {:#x}",
               static_cast<uint32_t>(e.code()));
    return {};
  }
  return caps;
}

// #143：上游 WinSystemWin10.cpp:342-405（bool CWinSystemWin10::SetDolbyVisionOutput(bool enabled)）。
// 适配：上游 Wait(hdmiInfo.RequestSetCurrentDisplayModeAsync(...)) 换成本仓 WaitOp（UI 线程泵事件等，
// 15 s 上限，与 ChangeResolution 一致）。
bool CWinSystemUWP::SetDolbyVisionOutput(bool enabled)
{
  if (!CSysInfo::IsXbox() ||
      !ApiInformation::IsPropertyPresent(L"Windows.Graphics.Display.Core.HdmiDisplayMode",
                                         L"IsDolbyVisionLowLatencySupported"))
    return false;

  // also called from the renderer's destructor
  try
  {
    const auto hdmiInfo = HdmiDisplayInformation::GetForCurrentView();
    if (!hdmiInfo)
      return false;

    const auto hdrOption = enabled ? HdmiDisplayHdrOption::DolbyVisionLowLatency
                                   : (m_dolbyVisionPreviousHdrState ? HdmiDisplayHdrOption::Eotf2084
                                                                    : HdmiDisplayHdrOption::None);
    const auto currentMode = hdmiInfo.GetCurrentDisplayMode();
    const auto isCurrentMode = [&](const UnsupportedDolbyVisionMode& mode)
    {
      return mode.width == currentMode.ResolutionWidthInRawPixels() &&
             mode.height == currentMode.ResolutionHeightInRawPixels() &&
             std::fabs(mode.refreshRate - currentMode.RefreshRate()) <= 0.00001;
    };
    if (enabled && isCurrentMode(m_unsupportedDolbyVisionMode))
      return false;

    for (const auto& mode : hdmiInfo.GetSupportedDisplayModes())
    {
      const bool supportsOption =
          hdrOption == HdmiDisplayHdrOption::DolbyVisionLowLatency
              ? mode.IsDolbyVisionLowLatencySupported()
              : hdrOption != HdmiDisplayHdrOption::Eotf2084 || mode.IsSmpte2084Supported();
      if (mode.ResolutionWidthInRawPixels() == currentMode.ResolutionWidthInRawPixels() &&
          mode.ResolutionHeightInRawPixels() == currentMode.ResolutionHeightInRawPixels() &&
          std::fabs(mode.RefreshRate() - currentMode.RefreshRate()) <= 0.00001 && supportsOption)
      {
        const bool hdrWasOn = DX::DeviceResources::Get()->IsHDROutput();
        const bool success =
            WaitOp(m_window, hdmiInfo.RequestSetCurrentDisplayModeAsync(mode, hdrOption), 15000);
        if (success)
          m_dolbyVisionPreviousHdrState = enabled && hdrWasOn;
        return success;
      }
    }

    if (enabled)
    {
      m_unsupportedDolbyVisionMode = {currentMode.ResolutionWidthInRawPixels(),
                                      currentMode.ResolutionHeightInRawPixels(),
                                      currentMode.RefreshRate()};
      CLog::LogF(LOGINFO, "no Dolby Vision output mode for {}x{} @ {:.3f}Hz",
                 m_unsupportedDolbyVisionMode.width, m_unsupportedDolbyVisionMode.height,
                 m_unsupportedDolbyVisionMode.refreshRate);
    }
  }
  catch (const winrt::hresult_error& e)
  {
    CLog::LogF(LOGERROR, "unable to {} Dolby Vision output: {:#x}", enabled ? "enable" : "disable",
               static_cast<uint32_t>(e.code()));
  }
  return false;
}

bool CWinSystemUWP::IsHDRDisplaySettingEnabled()
{
  // Kodi：`IsHDRDisplay() && 设置项`（windowing/WinSystem.cpp:304-312）。设置页没有 HDR 开关，
  // 所以能力判定就是全部条件 —— 但能力必须是「真的能切」，见 ProbeHdrCapability()（t53）。
  return m_hdrCapable;
}

// t53：只有「当前分辨率 + 当前刷新率下存在 IsSmpte2084Supported 的模式」才算有 HDR 能力。
// 否则 ToggleHDR 每次都会走到「找不到同分辨率同刷新率的 HDR10 模式」，而它每帧都会被调用。
bool CWinSystemUWP::ProbeHdrCapability() const
{
  if (!m_resources || m_resources->QueryHdrStatus() == HDR_STATUS::HDR_UNSUPPORTED)
    return false;

  try
  {
    auto hdmi = HdmiDisplayInformation::GetForCurrentView();
    if (!hdmi)
    {
      // 桌面 UWP 没有可用的 HDR 开关 API（Kodi 走 WIN32 的 SetHDRState，UWP 做不到）
      return false;
    }

    const auto current = hdmi.GetCurrentDisplayMode();
    if (!current)
      return false;

    // 阶梯匹配（与 DeviceResources::ToggleHDR 的选模式循环一致，t53）：
    //   ① 同 WxH + 同刷新率 + 2084  →  ② 同 WxH + 任意刷新率 + 2084
    // 严格同刷新率会把「HDR10 只在 60/120 提供、当前是 59.94」的屏误判成没能力。
    const auto modes = hdmi.GetSupportedDisplayModes();
    const auto curW = current.ResolutionWidthInRawPixels();
    const auto curH = current.ResolutionHeightInRawPixels();
    const double curRefresh = current.RefreshRate();

    bool sameResolutionAnyRefresh = false;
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

      if (mode.ResolutionWidthInRawPixels() != curW || mode.ResolutionHeightInRawPixels() != curH)
        continue;

      if (std::fabs(mode.RefreshRate() - curRefresh) <= 0.01f)
        return true; // 第一级：同分辨率同刷新率

      sameResolutionAnyRefresh = true;
    }

    // 明细先写进 m_hdrDetail，打印统一由 LogHdrCapabilityOnce() 负责（否则每次 UpdateResolutions 都会刷一条）
    m_hdrDetail = StringUtils::Format("当前 {}x{}@{:.3f}Hz；模式表 {} 条，其中 2084 支持 {} 条:{}", curW,
                                     curH, curRefresh, modes.Size(), hdrCount,
                                     hdrModes.empty() ? " （无）" : hdrModes);

    if (sameResolutionAnyRefresh)
    {
      m_hdrDetail += "（2084 模式刷新率与当前不同，切换时按阶梯匹配选）";
      return true; // 第二级：同分辨率任意刷新率
    }
  }
  catch (...)
  {
  }
  return false;
}

// 一次会话只打一行：无 HDR 能力时说明「按 SDR 输出 + toneMap」，不刷屏（t53 的验收判据）
void CWinSystemUWP::LogHdrCapabilityOnce()
{
  if (m_hdrWarned)
    return;
  m_hdrWarned = true;

  if (m_hdrCapable)
    CLog::LogF(LOGINFO, "HDR 能力：可切换（{}）", m_hdrDetail);
  else
    CLog::LogF(LOGWARNING,
               "HDR 能力：没有可用的 HDR10 模式（{}）→ 保持 SDR 输出，HDR 片源走输出 shader 的 tone mapping",
               m_hdrDetail);
}

bool CWinSystemUWP::IsTransferPQ()
{
  return m_resources && m_resources->IsTransferPQ();
}

void CWinSystemUWP::SetHdrColorSpace(const DXGI_COLOR_SPACE_TYPE colorSpace)
{
  if (m_resources)
    m_resources->SetHdrColorSpace(colorSpace);
}

void CWinSystemUWP::SetHdrMetaData(DXGI_HDR_METADATA_HDR10& hdr10)
{
  if (m_resources)
    m_resources->SetHdrMetaData(hdr10);
}

HDR_STATUS CWinSystemUWP::ToggleHDR()
{
  if (!m_resources)
    return HDR_STATUS::HDR_TOGGLE_FAILED;

  // t53：没有能力时不要进 DeviceResources::ToggleHDR —— 那里会枚举一遍显示模式并等异步操作，
  // 被渲染路径按帧调用时会阻塞渲染线程（实测 60 次/秒、全丢帧）。这里直接返回失败，调用方只需试一次。
  if (!m_hdrCapable)
    return HDR_STATUS::HDR_TOGGLE_FAILED;

  SetAlteringWindow(true);
  const HDR_STATUS status = m_resources->ToggleHDR();
  SetAlteringWindow(false);

  if (status == HDR_STATUS::HDR_TOGGLE_FAILED)
  {
    // 这次失败就按「本机切不了 HDR」处理：后续 ProcessHDR 不再尝试，退回 SDR + toneMap
    m_hdrCapable = false;
    m_hdrWarned = false; // 允许把「降级为 SDR」这条打出来（整场仍只有这一条）
    LogHdrCapabilityOnce();
  }

  // 切完显示模式后交换链尺寸可能变了（同分辨率同刷新率下理论上不变，
  // 但驱动/HDR 切换会重建后缓冲），补一次 OnResize 保证 view 与交换链一致。
  if (status != HDR_STATUS::HDR_TOGGLE_FAILED)
    OnResize(0, 0);

  return status;
}

void CWinSystemUWP::CacheSystemSdrPeakLuminance()
{
  if (m_resources)
    m_resources->CacheSystemSdrPeakLuminance();
}

float CWinSystemUWP::GetGuiSdrPeakLuminance()
{
  return m_resources ? m_resources->GetGuiSdrPeakLuminance() : 0.0f;
}

bool CWinSystemUWP::UseLimitedColor()
{
  return m_resources && m_resources->UseLimitedColor();
}

std::pair<bool, int> CWinSystemUWP::GetDitherSettings()
{
  // 10bit 输出不需要抖动；8bit 输出用 8bit 抖动（具体深度在 OutputShader 任务里生效）
  if (!m_resources)
    return {false, 8};
  if (m_resources->IsTenBit())
    return {false, 10};
  return {true, 8};
}

void CWinSystemUWP::GetViewPort(D3D11_VIEWPORT& viewPort)
{
  viewPort = m_viewPort;
}

void CWinSystemUWP::RestoreViewPort()
{
  auto* context = m_resources ? m_resources->GetD3DContext() : nullptr;
  if (context && m_viewPort.Width > 0.0f)
    context->RSSetViewports(1, &m_viewPort);
}

void CWinSystemUWP::ApplyStateBlock()
{
  auto* context = m_resources ? m_resources->GetD3DContext() : nullptr;
  if (!context)
    return;

  // Kodi 的 RenderSystemDX 有一套完整的状态块；播放层只需要「光栅化状态 + 无裁剪」
  if (!m_rasterizerState && m_resources->GetD3DDevice())
  {
    D3D11_RASTERIZER_DESC desc = {};
    desc.FillMode = D3D11_FILL_SOLID;
    desc.CullMode = D3D11_CULL_NONE;
    desc.ScissorEnable = FALSE;
    desc.DepthClipEnable = TRUE;
    m_resources->GetD3DDevice()->CreateRasterizerState(&desc, m_rasterizerState.GetAddressOf());
  }

  if (m_rasterizerState)
    context->RSSetState(m_rasterizerState.Get());
}

void CWinSystemUWP::SetScissors(const CRect& rect)
{
  auto* context = m_resources ? m_resources->GetD3DContext() : nullptr;
  if (!context)
    return;

  const D3D11_RECT r = {static_cast<LONG>(rect.x1), static_cast<LONG>(rect.y1),
                        static_cast<LONG>(rect.x2), static_cast<LONG>(rect.y2)};
  context->RSSetScissorRects(1, &r);
}

void CWinSystemUWP::ResetScissors()
{
  auto* context = m_resources ? m_resources->GetD3DContext() : nullptr;
  if (!context)
    return;

  const D3D11_RECT r = {0, 0, static_cast<LONG>(m_resources->Width()),
                        static_cast<LONG>(m_resources->Height())};
  context->RSSetScissorRects(1, &r);
}

void CWinSystemUWP::ClipRectToScissorRect(CRect& rect)
{
  const CRect scissor(0.0f, 0.0f, static_cast<float>(m_resources ? m_resources->Width() : 0),
                      static_cast<float>(m_resources ? m_resources->Height() : 0));
  rect.Intersect(scissor);
}

void CWinSystemUWP::SetAlphaBlendEnable(bool enable)
{
  auto* context = m_resources ? m_resources->GetD3DContext() : nullptr;
  if (!context || !m_resources->GetD3DDevice())
    return;

  if (enable && !m_blendStateOn)
  {
    D3D11_BLEND_DESC desc = {};
    desc.RenderTarget[0].BlendEnable = TRUE;
    desc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    m_resources->GetD3DDevice()->CreateBlendState(&desc, m_blendStateOn.GetAddressOf());
  }

  const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  context->OMSetBlendState(enable ? m_blendStateOn.Get() : nullptr, blendFactor, 0xFFFFFFFF);
}

bool CWinSystemUWP::AddResolution(const RESOLUTION_INFO& res)
{
  // 去重判据与 Kodi WinSystemWin10::AddResolution 一致
  auto& settings = CDisplaySettings::GetInstance();
  for (int i = RES_CUSTOM; i < static_cast<int>(settings.ResolutionInfoSize()); i++)
  {
    const RESOLUTION_INFO info = settings.GetResolutionInfo(static_cast<RESOLUTION>(i));
    if (info.iWidth == res.iWidth && info.iHeight == res.iHeight &&
        info.iScreenWidth == res.iScreenWidth && info.iScreenHeight == res.iScreenHeight &&
        info.fRefreshRate == res.fRefreshRate && info.dwFlags == res.dwFlags)
      return false;
  }

  settings.AddResolution(res);
  return true;
}

float CWinSystemUWP::GetRefreshRate() const
{
  return m_resources ? m_resources->GetRefreshRate() : 60.0f;
}

// 对应的 Kodi 实现见 windownig/win10/WinSystemWin10.cpp:382-440
void CWinSystemUWP::UpdateResolutions()
{
  if (!m_resources)
    return;

  m_resources->BumpResolutionUpdateCount();

  // --- 当前输出（桌面）模式：Xbox 上是 HdmiDisplayInformation 的当前模式（D7）
  const int screenWidth = static_cast<int>(m_resources->Width());
  const int screenHeight = static_cast<int>(m_resources->Height());
  const float refreshRate = NormalizeRefreshRate(m_resources->GetRefreshRate());

  RESOLUTION_INFO primary =
      MakeResolutionInfo(screenWidth, screenHeight, screenWidth, screenHeight, refreshRate, false, true);
  m_gfxContext.ResetOverscan(primary);
  CDisplaySettings::GetInstance().SetDesktopResolution(primary);
  CLog::LogF(LOGINFO, "Primary mode: {} (UpdateResolutions #{})", primary.strMode,
             m_resources->GetResolutionUpdateCount());

  // --- 模式表：只保留 HdmiDisplayInformation 报告的那些（Xbox 上通常只有 4K）
  CDisplaySettings::GetInstance().ClearCustomResolutions();

  try
  {
    auto hdmiInfo = HdmiDisplayInformation::GetForCurrentView();
    if (hdmiInfo)
    {
      auto modes = hdmiInfo.GetSupportedDisplayModes();
      for (uint32_t i = 0; i < modes.Size(); i++)
      {
        auto mode = modes.GetAt(i);
        if (!mode)
          continue;

        RESOLUTION_INFO res;
        res.iWidth = static_cast<int>(mode.ResolutionWidthInRawPixels());
        res.iHeight = static_cast<int>(mode.ResolutionHeightInRawPixels());
        res.bFullScreen = true;
        res.dwFlags = 0;
        res.fRefreshRate = mode.RefreshRate();
        res.fPixelRatio = 1.0f;
        res.iScreenWidth = res.iWidth;
        res.iScreenHeight = res.iHeight;
        res.iSubtitles = res.iHeight;
        res.strMode = MakeResolutionInfo(res.iWidth, res.iHeight, res.iScreenWidth, res.iScreenHeight,
                                         res.fRefreshRate, false, true)
                          .strMode;
        m_gfxContext.ResetOverscan(res);

        if (AddResolution(res))
          CLog::LogF(LOGINFO, "Additional mode: {} {}", res.strMode,
                     mode.IsSmpte2084Supported() ? "(HDR)" : "");
      }
    }
    else
    {
      CLog::LogF(LOGINFO, "模式表：当前视图没有 HdmiDisplayInformation（PC），只保留当前输出模式");
    }
  }
  catch (...)
  {
    CLog::LogF(LOGWARNING, "模式表：枚举异常，只保留当前输出模式");
  }

  if (m_resources)
    m_gfxContext.SetViewWindow(static_cast<float>(m_resources->Width()),
                               static_cast<float>(m_resources->Height()));

  // 模式表刷新后重算 HDR 能力（切了显示模式/换了显示器都走这里）
  const bool hdrCapable = ProbeHdrCapability();
  if (hdrCapable != m_hdrCapable)
  {
    m_hdrCapable = hdrCapable;
    m_hdrWarned = false; // 能力变化允许再打一次
    LogHdrCapabilityOnce();
  }
}

// Kodi WinSystemWin10.cpp:308-380
bool CWinSystemUWP::ChangeResolution(const RESOLUTION_INFO& res, bool forceChange)
{
  (void)forceChange;

  bool changed = false;

  try
  {
    auto hdmiInfo = HdmiDisplayInformation::GetForCurrentView();
    if (!hdmiInfo)
    {
      CLog::LogF(LOGDEBUG, "ChangeResolution: 没有 HdmiDisplayInformation，不支持切模式");
      return false;
    }

    const bool needHDR = IsHDROutput();
    const RESOLUTION_INFO desktop = CDisplaySettings::GetInstance().GetResolutionInfo(RES_DESKTOP);

    // 目标就是默认模式 → 用 SetDefaultDisplayModeAsync（Kodi 同分支）
    if (!needHDR && res.iScreenWidth == desktop.iScreenWidth &&
        res.iScreenHeight == desktop.iScreenHeight &&
        std::fabs(res.fRefreshRate - desktop.fRefreshRate) <= 0.00001f)
    {
      changed = WaitAction(m_window, hdmiInfo.SetDefaultDisplayModeAsync(), 15000);
    }
    else
    {
      auto modes = hdmiInfo.GetSupportedDisplayModes();
      HdmiDisplayMode selected{nullptr};
      for (uint32_t i = 0; i < modes.Size(); i++)
      {
        auto mode = modes.GetAt(i);
        if (!mode)
          continue;
        if (needHDR && mode.ColorSpace() != HdmiDisplayColorSpace::BT2020)
          continue;
        if (static_cast<int>(mode.ResolutionWidthInRawPixels()) != res.iScreenWidth ||
            static_cast<int>(mode.ResolutionHeightInRawPixels()) != res.iScreenHeight)
          continue;
        if (std::fabs(res.fRefreshRate - mode.RefreshRate()) > 0.00001f)
          continue;

        selected = mode;
        break;
      }

      if (selected)
      {
        changed = WaitOp(m_window,
                         hdmiInfo.RequestSetCurrentDisplayModeAsync(
                             selected, needHDR ? HdmiDisplayHdrOption::Eotf2084 : HdmiDisplayHdrOption::None),
                         15000);
        CLog::LogF(LOGINFO, "ChangeResolution: {} ({}) -> {}", res.strMode,
                   needHDR ? "HDR" : "SDR", changed ? "ok" : "failed");
      }
      else
      {
        CLog::LogF(LOGINFO, "ChangeResolution: 模式表里没有 {}，保持当前", res.strMode);
      }
    }
  }
  catch (...)
  {
    CLog::LogF(LOGWARNING, "ChangeResolution: 异常");
    return false;
  }

  // 切显示模式不会触发 CoreWindow::SizeChanged，必须自己补一次 resize，
  // 否则 view 尺寸与交换链不同步。
  if (changed)
    OnResize(0, 0);

  return changed;
}

void CWinSystemUWP::OnResize(int /*width*/, int /*height*/)
{
  // 参数故意不用：输出尺寸的唯一权威是 HdmiDisplayInformation 当前模式，
  // CoreWindow.Bounds 在 Xbox 上恒为 1920x1080，拿它当尺寸会永远停在 1080p。
  if (!m_resources)
    return;

  m_resources->UpdateRenderTargetSize();
  const float outWidth = m_resources->GetOutputSize().Width;
  const float outHeight = m_resources->GetOutputSize().Height;

  // 只 ResizeBuffers，不销毁重建交换链 —— Kodi 明确写了 Xbox 上重建会丢真 4K
  // （DeviceResources.cpp:1366-1368）。
  m_resources->ApplyOutputSize();

  m_gfxContext.SetViewWindow(outWidth, outHeight);

  RESOLUTION_INFO desktop = MakeResolutionInfo(static_cast<int>(m_resources->Width()),
                                              static_cast<int>(m_resources->Height()),
                                              static_cast<int>(m_resources->Width()),
                                              static_cast<int>(m_resources->Height()),
                                              NormalizeRefreshRate(m_resources->GetRefreshRate()), false, true);
  m_gfxContext.ResetOverscan(desktop);
  CDisplaySettings::GetInstance().SetDesktopResolution(desktop);

  m_viewPort.TopLeftX = 0.0f;
  m_viewPort.TopLeftY = 0.0f;
  m_viewPort.Width = static_cast<float>(m_resources->Width());
  m_viewPort.Height = static_cast<float>(m_resources->Height());
  m_viewPort.MinDepth = 0.0f;
  m_viewPort.MaxDepth = 1.0f;

  CLog::LogF(LOGINFO, "OnResize: output {}x{}, swapchain {}x{} @ {:.3f}Hz", desktop.iWidth,
             desktop.iHeight, m_resources->Width(), m_resources->Height(),
             desktop.fRefreshRate);
}
