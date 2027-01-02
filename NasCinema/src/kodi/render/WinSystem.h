// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）windowing/win10/WinSystemWin10*.{h,cpp} 的播放子集。
// 归类 c（重写）。
#pragma once

// 重写而非复制的原因：CWinSystemWin10 绑着 CoreWindow 事件泵、CWinEventsWin10、AppMessenger、
// CGraphicContext 一整套 GUI 窗口系统（3000+ 行），而播放层只要其中两段算法：
//   · UpdateResolutions / GetConnectedDisplays（Xbox 的模式表来自 HdmiDisplayInformation）
//   · ChangeResolution（切模式 + 切完手动补一次 OnResize）
// 这里用 ~400 行承载，对外就是契约的 IWindowSystem / IGraphicContext。

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/contracts/VideoRenderer.h"
#include "kodi/render/dx/D3DResource.h"

#include <windows.h>

#include <d3d11_1.h>
#include <wrl/client.h>

#include <winrt/Windows.UI.Core.h>

#include <memory>
#include <utility>
#include <vector>

namespace DX
{
class DeviceResources;
}

class CWinSystemUWP;

// 对应 CGraphicContext 的播放部分。交换链 resize 之后这里的 view window 跟着变。
class CGraphicContextUWP : public IGraphicContext
{
public:
  explicit CGraphicContextUWP(CWinSystemUWP& winSystem);

  const CRect& GetViewWindow() override { return m_viewWindow; }
  RESOLUTION_INFO GetResInfo() override;
  RESOLUTION_INFO GetResInfo(RESOLUTION res) override;
  RESOLUTION GetVideoResolution() override { return m_videoResolution; }
  bool SetVideoResolution(RESOLUTION res, bool forceUpdate) override;
  float GetFPS() override;
  float GetDisplayLatency() override;
  bool IsFullScreenVideo() override { return true; } // 只有全屏播放
  bool IsCalibrating() override { return false; }
  int GetStereoMode() override { return 0; } // RENDER_STEREO_MODE_OFF
  void SetStereoMode(int /*mode*/) override {}
  void ResetOverscan(RESOLUTION_INFO& res) override;

  // 交换链尺寸变化后由窗口系统调用（不是契约成员）
  void SetViewWindow(float width, float height);

private:
  CWinSystemUWP& m_winSystem;
  CRect m_viewWindow;
  RESOLUTION m_videoResolution = RES_DESKTOP;
};

class CWinSystemUWP : public IWindowSystem
{
public:
  CWinSystemUWP();
  ~CWinSystemUWP() override;

  // window 只用于「切显示模式」时泵事件（异步操作要在 UI 线程上推进），不参与其它逻辑
  bool Initialize(DX::DeviceResources* resources,
                  winrt::Windows::UI::Core::CoreWindow const& window);

  // --- IWindowSystem
  IGraphicContext& GetGfxContext() override { return m_gfxContext; }
  CD3DTexture& GetBackBuffer() override;
  bool IsFormatSupport(DXGI_FORMAT format, D3D11_FORMAT_SUPPORT usage) override;

  bool IsHDROutput() override;
  double GetCurrentRefreshRate() const override;
  bool IsHdrOutputActive() const override;
  bool IsHDRDisplaySettingEnabled() override;
  // #143：Dolby Vision 能力探测与输出切换（上游 WinSystemWin10.cpp:310-400）
  CHDRCapabilities GetDisplayHDRCapabilities() const override;
  bool SetDolbyVisionOutput(bool enabled) override;

  bool IsTransferPQ() override;
  void SetHdrColorSpace(const DXGI_COLOR_SPACE_TYPE colorSpace) override;
  void SetHdrMetaData(DXGI_HDR_METADATA_HDR10& hdr10) override;
  HDR_STATUS ToggleHDR() override;
  void SetTogglingHDR(bool on) override { m_togglingHDR = on; }
  bool IsTogglingHDR() override { return m_togglingHDR; }
  void CacheSystemSdrPeakLuminance() override;
  float GetGuiSdrPeakLuminance() override;
  bool UseLimitedColor() override;

  std::pair<bool, int> GetDitherSettings() override;
  void GetViewPort(D3D11_VIEWPORT& viewPort) override;
  void RestoreViewPort() override;
  void ApplyStateBlock() override;
  void SetScissors(const CRect& rect) override;
  void ResetScissors() override;
  void ClipRectToScissorRect(CRect& rect) override;
  void SetAlphaBlendEnable(bool enable) override;

  void UpdateResolutions() override;
  bool ChangeResolution(const RESOLUTION_INFO& res, bool forceChange = false) override;
  bool IsFullScreen() override { return true; }
  bool WindowedMode() override { return false; }
  // 切显示模式后必须手动调（CoreWindow 不会给 SizeChanged）
  void OnResize(int width, int height) override;
  void SetAlteringWindow(bool altering) override { m_alteringWindow = altering; }
  bool IsAlteringWindow() override { return m_alteringWindow; }

  bool IsVideoSuperResolutionSettingEnabled() override { return false; }
  bool SupportsVideoSuperResolution() override { return false; }
  bool IsHighPrecisionProcessingSettingEnabled() override { return false; }

  // --- 非契约成员（播放层用）
  bool AddResolution(const RESOLUTION_INFO& res);
  float GetRefreshRate() const;

private:
  DX::DeviceResources* m_resources = nullptr;
  winrt::Windows::UI::Core::CoreWindow m_window{nullptr};
  CGraphicContextUWP m_gfxContext;

  D3D11_VIEWPORT m_viewPort{};
  Microsoft::WRL::ComPtr<ID3D11RasterizerState> m_rasterizerState;
  Microsoft::WRL::ComPtr<ID3D11BlendState> m_blendStateOn;
  Microsoft::WRL::ComPtr<ID3D11BlendState> m_blendStateOff;

  bool m_togglingHDR = false;
  bool m_alteringWindow = false;

  // t53：HDR 能力缓存。Xbox 的 AdvancedColorInfo 会报「HDR 可用」，即使当前分辨率/刷新率下
  // 没有任何 IsSmpte2084Supported 的模式（无 HDR 显示器时就是这样）。只看前者，渲染层会每帧
  // 尝试 ToggleHDR，每次都要枚举一遍显示模式、阻塞渲染线程（实测 60 次/秒 → 全丢帧）。
  // 这里按「当前分辨率+刷新率存在 HDR10 模式」判定；失败一次后整场按 SDR 走。
  bool m_hdrCapable = false;
  bool m_hdrWarned = false;
  // #143：DV 输出状态（上游 WinSystemWin10.h:165-172）。
  // m_dolbyVisionPreviousHdrState：进 DV 输出前 HDR 是否为开；关闭 DV 时据此恢复 Eotf2084/None。
  bool m_dolbyVisionPreviousHdrState{false};
  // 当前显示模式不支持 DV 输出时不重试，直到模式改变（解锁「每帧枚举模式 + 异步切模式」）
  struct UnsupportedDolbyVisionMode
  {
    uint32_t width{0};
    uint32_t height{0};
    double refreshRate{0.0};
  } m_unsupportedDolbyVisionMode;
  // 能力判定的明细（当前输出 + 2084 模式统计）。ProbeHdrCapability 只负责填这里，
  // 打印统一走 LogHdrCapabilityOnce —— 否则每次 UpdateResolutions 都会刷一条。
  mutable std::string m_hdrDetail;
  bool ProbeHdrCapability() const;
  void LogHdrCapabilityOnce();

  // t83：两个只读查询的「值变化才打一行 DEBUG」状态（getter 是 const，故用 mutable）
  void LogReadOnlyQueriesIfChanged() const;
  mutable bool m_queryLogged = false;
  mutable double m_loggedRefreshRate = 0.0;
  mutable bool m_loggedHdrActive = false;
};

// issue #130 / #143 图像显示模式（全局进程级，由播放桥在每次会话打开前写入；官方四档）：
//   0 = 自动（Kodi 基线：按显示器 HDR 能力与片源动态切换；设备支持时可走杜比视界）
//   1 = SDR（不向 HDR 切换；HDR 片源走输出 shader 的 tone mapping）
//   2 = HDR（允许 HDR10；显示器无 HDR 能力时自动退回 SDR；不启用杜比视界）
//   3 = 杜比视界（允许 Dolby Vision 输出：系统 DV 渲染 effect + 显示 DV 低延迟均可用时，
//                 DV 片源经 effect 输出 display-referred RGB 并切 DolbyVisionLowLatency）
// 渲染器只在 Configure / 每帧 ProcessHDR 读取，改值后须重开播放才会走新的 Configure。
void SetVideoDisplayMode(int mode);
int GetVideoDisplayMode();
