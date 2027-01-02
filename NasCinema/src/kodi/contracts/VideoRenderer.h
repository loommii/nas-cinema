// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。仅声明，无实现。
#pragma once

// 渲染边界。对应 Kodi：
//   • CBaseRenderer（几何 + 纯虚接口）  VideoRenderers/BaseRenderer.h:48-147
//   • CRenderManager                    VideoRenderers/RenderManager.h
//   • CRenderBuffer                     VideoRenderers/windows/RendererBase.h:57-...
//   • CGraphicContext（只取播放用的）     windowing/GraphicContext.h
//   • CWinSystemWin10DX 的 DX::Windowing()->* 调用面（RenderContext.h:26-29 + 全树 grep）
//
// 【4K 片源在 2K 显示器上的行为全在这层】三条结论都从这里落：
//   1) view 尺寸 = 交换链尺寸 = 输出模式（不是片源）：IWindowSystem::GetBackBuffer()
//   2) 输出矩形由几何公式算（CalcDestRect/CalcNormalRenderRect）：见 IRenderer 注释
//   3) 中间目标 = view 尺寸，DXVA-HD 一次缩放（RendererDXVA.cpp:202-204）
// 几何与显示模式的选择规则见 IRenderer / IWindowSystem 的成员注释。

#include "PlaybackTypes.h"
#include "VideoPicture.h"

#include <d3d11_1.h>
#include <dxgi1_5.h>
#include <windows.h>

#include <chrono>
#include <string>
#include <utility>
#include <vector>

class CD3DTexture;   // rendering/dx/…（与 DeviceResources 一起原样复制）
class CRendererBase; // 具体渲染器基类（windows/RendererBase.h）

// ---------------------------------------------------------------- 窗口/显示（替代 CWinSystemWin10*）

// 对应 CGraphicContext 的播放相关成员
class IGraphicContext
{
public:
  virtual ~IGraphicContext() = default;

  virtual const CRect& GetViewWindow() = 0; // 视频的 view 矩形（UWP：0,0,输出宽,输出高）
  virtual RESOLUTION_INFO GetResInfo() = 0;
  virtual RESOLUTION_INFO GetResInfo(RESOLUTION res) = 0;
  virtual RESOLUTION GetVideoResolution() = 0;
  virtual bool SetVideoResolution(RESOLUTION res, bool forceUpdate) = 0;
  virtual float GetFPS() = 0;           // 当前显示模式的刷新率
  virtual float GetDisplayLatency() = 0; // 队列延迟（PrepareNextRender 用）
  virtual bool IsFullScreenVideo() = 0;
  virtual bool IsCalibrating() = 0;
  virtual int GetStereoMode() = 0;
  virtual void SetStereoMode(int mode) = 0;
  virtual void ResetOverscan(RESOLUTION_INFO& res) = 0;
};

// 对应 CWinSystemWin10DX（+ CRenderSystemDX）里被播放层调到的部分。
// 实现方：render 模块的 CWinSystemUWP（重写）。
class IWindowSystem
{
public:
  virtual ~IWindowSystem() = default;

  virtual IGraphicContext& GetGfxContext() = 0;

  // --- 交换链 / 后缓冲。GetWidth/GetHeight 就是「输出模式像素尺寸」
  virtual CD3DTexture& GetBackBuffer() = 0;
  virtual bool IsFormatSupport(DXGI_FORMAT format, D3D11_FORMAT_SUPPORT usage) = 0;

  // --- HDR / 色彩
  virtual bool IsHDROutput() = 0;

  // --- 只读查询（t83，供播放桥上报 DisplayModeRequest/PlaybackInfo）
  // 两者都是 const：桥可以持有 `IWindowSystem const&` 直接查，不必 dynamic_cast 到具体窗口系统。
  // 刷新率取不到（无 HdmiDisplayInformation / 未初始化）返回 0；HDR 指当前是否真的以 EOTF2084 输出，
  // 不是「显示器支持 HDR」（后者是 IsHDRDisplaySettingEnabled）。
  virtual double GetCurrentRefreshRate() const = 0;
  virtual bool IsHdrOutputActive() const = 0;
  virtual bool IsHDRDisplaySettingEnabled() = 0; // 设置项「Use HDR display capabilities」
  // --- Dolby Vision（#143，22.0rc2；对齐上游 CWinSystemWin10.{h,cpp}:310-400）---
  // GetDisplayHDRCapabilities：Xbox 家族 + 系统有 HdmiDisplayMode.IsDolbyVisionLowLatencySupported
  // + 模式表里存在 IsDolbyVisionLowLatencySupported 的模式 → SetDolbyVision()；其余恒 false（桌面 UWP）。
  // SetDolbyVisionOutput：切 HdmiDisplayHdrOption::DolbyVisionLowLatency（关时按
  // m_dolbyVisionPreviousHdrState 恢复 Eotf2084/None）；无可用模式返回 false 并记下该模式防每帧重试。
  virtual CHDRCapabilities GetDisplayHDRCapabilities() const = 0;
  virtual bool SetDolbyVisionOutput(bool enabled) = 0;
  virtual bool IsTransferPQ() = 0;
  virtual void SetHdrColorSpace(const DXGI_COLOR_SPACE_TYPE colorSpace) = 0;
  virtual void SetHdrMetaData(DXGI_HDR_METADATA_HDR10& hdr10) = 0;
  // Xbox 上只改色空间、不重建交换链（DeviceResources.cpp:1361-1410）
  virtual HDR_STATUS ToggleHDR() = 0;
  virtual void SetTogglingHDR(bool on) = 0;
  virtual bool IsTogglingHDR() = 0;
  virtual void CacheSystemSdrPeakLuminance() = 0;
  virtual float GetGuiSdrPeakLuminance() = 0;
  virtual bool UseLimitedColor() = 0;

  // --- 呈现状态（RenderManager/渲染器每帧都会调）
  virtual std::pair<bool, int> GetDitherSettings() = 0; // (enabled, depth)
  virtual void GetViewPort(D3D11_VIEWPORT& viewPort) = 0;
  virtual void RestoreViewPort() = 0;
  virtual void ApplyStateBlock() = 0;
  virtual void SetScissors(const CRect& rect) = 0;
  virtual void ResetScissors() = 0;
  virtual void ClipRectToScissorRect(CRect& rect) = 0;
  virtual void SetAlphaBlendEnable(bool enable) = 0;

  // --- 显示模式（§10.4 / §10.5）
  virtual void UpdateResolutions() = 0;                 // 重新枚举（Xbox：HdmiDisplayInformation）
  virtual bool ChangeResolution(const RESOLUTION_INFO& res, bool forceChange = false) = 0;
  virtual bool IsFullScreen() = 0;
  virtual bool WindowedMode() = 0;
  virtual void OnResize(int width, int height) = 0;     // 切模式后手动补一次（WinSystemWin10.cpp:363-374）
  virtual void SetAlteringWindow(bool altering) = 0;
  virtual bool IsAlteringWindow() = 0;

  // --- 当前恒 false/不支持（接口留着，避免后续返工）
  virtual bool IsVideoSuperResolutionSettingEnabled() = 0;
  virtual bool SupportsVideoSuperResolution() = 0;
  virtual bool IsHighPrecisionProcessingSettingEnabled() = 0;
};

// ---------------------------------------------------------------- 渲染缓冲

// 对应 windows/RendererBase.h:57-… 的 CRenderBuffer（被 RendererDXVA/CRendererBase 共同使用）
class IRenderBuffer
{
public:
  virtual ~IRenderBuffer() = default;

  virtual void AppendPicture(const VideoPicture& picture) = 0;
  virtual void ReleasePicture() = 0;
  virtual bool UploadBuffer() = 0;
  virtual HRESULT GetResource(ID3D11Resource** ppResource, unsigned* index) const = 0;

  virtual bool GetDataPlanes(uint8_t* (&planes)[3], int (&strides)[3]) = 0;
  virtual unsigned GetViewCount() const = 0;
  virtual ID3D11View* GetView(unsigned viewIdx) = 0;
};

// ---------------------------------------------------------------- 渲染器 → 播放控制的回调

// 对应 Kodi VideoRenderers/RenderManager.h 的 IRenderMsg。
// CRenderManager 持有 IRenderMsg*（可空：无播放控制时渲染器仍可跑，只是不回报状态）。
// 签名由 render-engineer 在 t6 定下，t14 原样移进契约（未改一字），两边都只 include 这里。
class IRenderMsg
{
public:
  virtual ~IRenderMsg() = default;

  virtual void VideoParamsChange() = 0;
  virtual void UpdateClockSync(bool enabled) = 0;
  virtual void UpdateRenderInfo(CRenderInfo& info) = 0;
  virtual void UpdateRenderBuffers(int queued, int discard, int free) = 0;
  virtual void UpdateGuiRender(bool gui) = 0;
  virtual void UpdateVideoRender(bool video) = 0;
  virtual CVideoSettings GetVideoSettings() const = 0;
};

// ---------------------------------------------------------------- 渲染器（单帧）

// 对应 CBaseRenderer 的纯虚部分 + 几何（BaseRenderer.h:48-147）
class IRenderer
{
public:
  virtual ~IRenderer() = default;

  virtual bool Configure(const VideoPicture& picture, float fps, unsigned int orientation) = 0;
  virtual bool IsConfigured() = 0;
  virtual void AddVideoPicture(const VideoPicture& picture, int index) = 0;
  virtual void UnInit() = 0;
  virtual bool Flush(bool saveBuffers) = 0;
  virtual void SetBufferSize(int numBuffers) = 0;
  virtual void ReleaseBuffer(int idx) = 0;
  virtual bool NeedBuffer(int idx) = 0;
  virtual bool IsGuiLayer() = 0;

  virtual CRenderInfo GetRenderInfo() = 0;
  virtual void Update() = 0;
  virtual void RenderUpdate(int index,
                            int index2,
                            bool clear,
                            unsigned int flags,
                            unsigned int alpha) = 0;
  virtual bool ConfigChanged(const VideoPicture& picture) = 0;

  virtual bool SupportsMultiPassRendering() = 0;
  virtual bool Supports(ERENDERFEATURE feature) const = 0;
  virtual bool Supports(ESCALINGMETHOD method) const = 0;
  virtual bool WantsDoublePass() { return false; }

  // 22.0 新增（CBaseRenderer）：只变帧率时 RenderManager 免重建渲染器，改为 SetFps 就地改。
  virtual void SetFps(float fps) {}
  // 22.0 新增：当前旋转角（度）。RenderManager::GetOrientation 转发。
  virtual unsigned int GetOrientation() const { return 0; }
  // 22.0 新增：视频是否不经后缓冲（DRM plane / Android SurfaceView / Amlogic 视频层）。
  // 那些渲染器必须自己出捕获帧；其余走读后缓冲。注意：22.0 上游默认实现是 !IsGuiLayer()，
  // 但本工程 CWinRenderer 的 IsGuiLayer()==false 是自研「视频 pass / GUI 字幕 pass」双 pass 设计
  // （见 RenderManager.h 头注释），不能套用该默认值；本工程所有渲染器都画进后缓冲，恒 false。
  virtual bool VideoBypassesFramebuffer() { return false; }

  virtual void SetViewMode(int viewMode) = 0;
  // 几何结果：source=片源矩形、dest=输出矩形、view=整个 view（含黑边）。
  // CalcNormalRenderRect 的公式；这是「比例正确/不变形」的唯一来源。
  virtual void GetVideoRect(CRect& source, CRect& dest, CRect& view) const = 0;
  virtual float GetAspectRatio() const = 0;
  virtual void SetVideoSettings(const CVideoSettings& settings) = 0;
};

// ---------------------------------------------------------------- 渲染管理（多帧队列 + 时钟）

// 对应 CRenderManager（RenderManager.h）
class IRenderManager
{
public:
  virtual ~IRenderManager() = default;

  virtual void PreInit() = 0;
  virtual void UnInit() = 0;

  // buffers = 解码器报告的 AllowedReferences；实际队列 = min(buffers, 渲染器 max_buffer_size)，下限 2
  virtual bool Configure(const VideoPicture& picture,
                         float fps,
                         unsigned int orientation,
                         int buffers) = 0;
  virtual bool IsConfigured() const = 0;

  virtual void ShowVideo(bool enable) = 0;

  // 每帧一次：配置渲染器、时钟同步判定、回收 discard 缓冲
  virtual void FrameMove() = 0;
  // clear/flags/alpha/gui 语义同 Kodi；玩家层不传 gui=true
  virtual void Render(bool clear, uint32_t flags, uint32_t alpha, bool gui) = 0;

  virtual bool AddVideoPicture(const VideoPicture& picture,
                               std::atomic<bool>& bStop,
                               EINTERLACEMETHOD deintMethod,
                               bool wait) = 0;
  // 字幕 overlay 入队（对应 Kodi CRenderManager::AddOverlay，RenderManager.cpp:1049-1059）。
  // 由视频流线程在 OutputPicture 前调用（VideoPlayerVideo.cpp:803-844）；pts 是该 overlay 的绝对 PTS。
  // 只追加（t115）：旧实现者需补实现，见 contracts/CHANGELOG.md。
  virtual void AddOverlay(std::shared_ptr<class CDVDOverlay> o, double pts) = 0;

  // 字幕样式（t115，additive）：fontScale = 字号倍数（1.0 = 100%），
  // marginV = 距底刻度，单位是 Kodi 的 720 样式刻度（渲染侧乘 PlayResY/720，PlayResY 恒 1080，
  // 即 1 刻度 = 1.5 px）；UI 的 1080 画布像素由调用方换算（桥里是 (px*2+1)/3）。
  // 单位变更见 contracts/CHANGELOG.md。线程安全：任意线程可调，内部只改快照。
  virtual void SetSubtitleStyle(double fontScale, int marginV) = 0;
  // 返回可用缓冲下标；<0 = 超时（调用方回 OUTPUT_AGAIN）
  virtual int WaitForBuffer(std::atomic<bool>& bStop,
                            std::chrono::milliseconds timeout) = 0;

  virtual void Flush(bool wait, bool saveBuffers) = 0;
  virtual void DiscardBuffer() = 0;

  virtual void SetVideoSettings(const CVideoSettings& settings) = 0;
  virtual void SetViewMode(int viewMode) = 0;
  virtual void GetVideoRect(CRect& source, CRect& dest, CRect& view) const = 0;
  virtual float GetAspectRatio() const = 0;

  virtual bool GetStats(int& lateframes, double& pts, int& queued, int& discard) = 0;
  virtual int GetSkippedFrames() const = 0;
  virtual double GetDelay() const = 0; // 秒

  virtual bool Supports(ERENDERFEATURE feature) const = 0;
  virtual bool Supports(ESCALINGMETHOD method) const = 0;

  // 帧率/尺寸变化后重新选显示模式（RenderManager.cpp:911-921 → :891-909）
  virtual void TriggerUpdateResolution(float fps, int width, int height, std::string& stereomode) = 0;
};
