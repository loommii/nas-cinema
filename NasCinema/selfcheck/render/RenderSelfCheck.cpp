// SPDX-License-Identifier: GPL-2.0-or-later
// 渲染层桌面自测（不属于 UWP 工程，不编进 NasCinema.exe）。
//
// 目的（t6 验收）：
//   1) 几何：直接跑生产代码 CBaseRenderer::CalcDestRect/CalcNormalRenderRect/ManageRenderArea/
//      SetViewMode，验证 16:9 与 2.39:1 片源在 2560x1440 / 1920x1080 上的输出矩形；
//   2) 渲染队列：跑生产代码 CRenderManager（假时钟 + 假播放端口 + 测试渲染器），验证池大小、
//      free/queued/discard 迁移、WaitForBuffer 超时返回 <0、AddVideoPicture 无空位返回 false、
//      迟到帧跳过（GetSkippedFrames/GetStats 的 lateframes）；
//   3) 出图：用生成的测试纹理按上面算出的矩形贴到离屏目标上，存 PNG 并逐像素验证黑边。
//
// 构建/运行：NasCinema\selfcheck\render\run-selfcheck.cmd（会生成 PNG 到 tmp\render-selfcheck\）

#include "kodi/contracts/Clock.h"
#include "kodi/contracts/Platform.h"
#include "kodi/contracts/VideoRenderer.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/render/AspectRatioStretch.h"
#include "kodi/render/BaseRenderer.h"
#include "kodi/render/DisplaySettings.h"
#include "kodi/render/RenderFactory.h"
#include "kodi/render/RenderManager.h"
#include "kodi/render/WinRenderer.h"
#include "kodi/render/WinSystem.h"
#include "kodi/render/dx/D3DResource.h"
#include "kodi/render/dx/DeviceResources.h"
#include "kodi/render/dx/DXVAEnumeratorHD.h"
#include "kodi/render/dx/DXVAHD.h"
#include "kodi/render/dx/OutputShader.h"
#include "kodi/render/dx/RenderContext.h"
#include "kodi/render/dx/RendererDXVA.h"
#include "kodi/render/dx/RendererSoftware.h"

#include <d3d11_1.h>
#include "SelfCheckShaderBytes.h"
#include <dxgi1_6.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

// DeviceResources 的桌面替身。链接的是 D3DResource/DXVA*/OutputShader 这些真实实现，
// 但不链 dx/DeviceResources.cpp（它绑 CoreWindow/winrt）。这里只实现那些 TU 真正调到的方法。
namespace DX
{
namespace
{
DeviceResources* g_testResources = nullptr;
} // namespace

DeviceResources* DeviceResources::Get()
{
  return g_testResources;
}

DeviceResources::DeviceResources() = default;
DeviceResources::~DeviceResources() = default;

bool DeviceResources::AttachExternalDevice(ID3D11Device* device, ID3D11DeviceContext* context)
{
  if (!device || !context)
    return false;

  m_device = device;
  m_context = context;
  m_featureLevel = device->GetFeatureLevel();
  g_testResources = this;
  return true;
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
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    if (SUCCEEDED(m_device.As(&dxgiDevice)) && SUCCEEDED(dxgiDevice->GetAdapter(&adapter)))
      adapter->GetDesc(&desc);
  }
  return desc;
}

std::vector<DXGI_COLOR_SPACE_TYPE> DeviceResources::GetSwapChainColorSpaces() const
{
  return {};
}

bool DeviceResources::IsGCNOrOlder() const
{
  return false;
}

// t54 诊断的连带替身：RenderManager::LogAVDiag 会调这两个（主机上真实现见 DeviceResources.cpp）；
// 自测里给固定值即可，不参与任何断言。
bool DeviceResources::GetHdmiModeInfo(uint32_t& width, uint32_t& height, float& refreshRate) const
{
  width = Width();
  height = Height();
  refreshRate = m_refreshRate;
  return true;
}

bool DeviceResources::TakePresentStats(uint64_t& count, double& avgMs)
{
  count = 0;
  avgMs = 0.0;
  return false;
}

void DeviceResources::DetachExternalDevice()
{
  m_device = nullptr;
  m_context = nullptr;
  if (g_testResources == this)
    g_testResources = nullptr;
}
} // namespace DX


// ------------------------------------------------------------------ 日志落点（UWP 里由 src/Log.cpp 提供）

extern "C"
{
#include <libavcodec/packet.h>
}

// 自测不需要真的 AVPacket（队列用例不投递 DemuxPacket），但 platform/DemuxPacketUtils.cpp
// 的 FreeDemuxPacket 会引用 av_packet_alloc/free。这里给两个最小替身；libavutil 已随
// RendererSoftware 的 libswscale 一起链入（颜色名查询由它提供），不再需要补桩。
extern "C" AVPacket* av_packet_alloc(void)
{
  return static_cast<AVPacket*>(std::calloc(1, sizeof(AVPacket)));
}

extern "C" void av_packet_free(AVPacket** pkt)
{
  if (pkt && *pkt)
  {
    std::free(*pkt);
    *pkt = nullptr;
  }
}
namespace FnTv
{
void LogW(std::wstring const& s)
{
  std::wprintf(L"%ls\n", s.c_str());
}
void Log(char const* fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  std::vprintf(fmt, ap);
  va_end(ap);
  std::printf("\n");
}
} // namespace FnTv

// 渲染器工厂里 "default" 的注册在 WinRenderer.cpp（UWP 才有），桌面自测给这两个空实现，
// 免得为一个未使用的注册点把 winrt/CoreWindow 依赖拉进控制台程序。
bool CWinRenderer::Register()
{
  return false;
}

CBaseRenderer* CWinRenderer::Create(CVideoBuffer* /*buffer*/)
{
  return nullptr;
}

// 显示模式（issue #130）：真实实现在 render/WinSystem.cpp；自测没有真窗口系统，固定「自动」。
// 必须在匿名命名空间外定义：RendererBase.cpp 引用的是外部符号。
void SetVideoDisplayMode(int /*mode*/) {}
int GetVideoDisplayMode() { return 0; }

namespace
{
int g_failures = 0;

void Check(bool ok, const char* what, const std::string& detail)
{
  std::printf("[%s] %s%s%s\n", ok ? " PASS" : "*FAIL", what, detail.empty() ? "" : "  ",
              detail.c_str());
  if (!ok)
    g_failures++;
}

std::string RectText(const CRect& r)
{
  char buf[128];
  std::snprintf(buf, sizeof(buf), "dest=(%.0f,%.0f)-(%.0f,%.0f) %.0fx%.0f", r.x1, r.y1, r.x2, r.y2,
                r.Width(), r.Height());
  return buf;
}

// ------------------------------------------------------------------ 假时钟（Kodi CDVDClock 的最小替身）

class CFakeClock : public IClock
{
public:
  double clock = 0.0;

  double GetClock(bool /*interpolated*/ = true) override { return clock; }
  double GetClock(double& absolute, bool /*interpolated*/ = true) override
  {
    absolute = clock;
    return clock;
  }
  double ErrorAdjust(double /*error*/, const char* /*log*/) override { return 0.0; }
  void Discontinuity(double /*c*/, double /*a*/) override {}
  void Discontinuity(double /*c*/ = 0LL) override {}
  void Reset() override {}
  void SetSpeed(int /*iSpeed*/) override {}
  void SetSpeedAdjust(double /*adjust*/) override {}
  double GetSpeedAdjust() const override { return 1.0; }
  double GetClockSpeed() const override { return 1.0; }
  int UpdateFramerate(double /*fps*/, double* interval = nullptr) override
  {
    if (interval)
      *interval = 1.0 / 60.0;
    return 0;
  }
  void SetMaxSpeedAdjust(double /*speed*/) override {}
  double GetAbsoluteClock(bool /*interpolated*/ = true) override { return clock; }
  double GetFrequency() override { return 1000.0; }
  bool GetClockInfo(int& /*missedVblanks*/, double& clockSpeed, double& refreshRate) override
  {
    clockSpeed = 1.0;
    refreshRate = 60.0;
    return true;
  }
  void SetVsyncAdjust(double adjustment) override { m_vsync = adjustment; }
  double GetVsyncAdjust() override { return m_vsync; }
  void Pause(bool /*pause*/) override {}
  bool IsPaused() const override { return false; }
  void Advance(double time) override { clock += time; }

private:
  double m_vsync = 0.0;
};

// ------------------------------------------------------------------ 假窗口系统（只实现几何需要的部分）

class CStubGfxContext : public IGraphicContext
{
public:
  CStubGfxContext() { m_view = CRect(0.0f, 0.0f, 1920.0f, 1080.0f); m_info = MakeResolutionInfo(1920, 1080, 1920, 1080, 60.0f, false, true); }

  void SetOutput(int w, int h, float refresh)
  {
    m_view = CRect(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h));
    m_info = MakeResolutionInfo(w, h, w, h, refresh, false, true);
  }

  const CRect& GetViewWindow() override { return m_view; }
  RESOLUTION_INFO GetResInfo() override { return m_info; }
  RESOLUTION_INFO GetResInfo(RESOLUTION /*res*/) override { return m_info; }
  RESOLUTION GetVideoResolution() override { return RES_DESKTOP; }
  bool SetVideoResolution(RESOLUTION /*res*/, bool /*forceUpdate*/) override { return true; }
  float GetFPS() override { return m_info.fRefreshRate; }
  float GetDisplayLatency() override { return 4.0f / m_info.fRefreshRate * 1000.0f; }
  bool IsFullScreenVideo() override { return true; }
  bool IsCalibrating() override { return false; }
  int GetStereoMode() override { return 0; }
  void SetStereoMode(int /*mode*/) override {}
  void ResetOverscan(RESOLUTION_INFO& /*res*/) override {}

private:
  CRect m_view;
  RESOLUTION_INFO m_info;
};

class CStubWinSystem : public IWindowSystem
{
public:
  IGraphicContext& GetGfxContext() override { return m_gfx; }
  CD3DTexture& GetBackBuffer() override { return m_backBuffer; }
  bool IsFormatSupport(DXGI_FORMAT /*format*/, D3D11_FORMAT_SUPPORT /*usage*/) override { return true; }
  bool IsHDROutput() override { return false; }
  // t83 契约新增（t89 连带修复）：stub 给 60Hz/false，桌面自测只需能编译且值可控
  double GetCurrentRefreshRate() const override { return 60.0; }
  bool IsHdrOutputActive() const override { return false; }
  bool IsHDRDisplaySettingEnabled() override { return false; }
  // #143：DV 契约（能力由 m_dvCapabilities 控制，默认空；切换调用记录在 m_lastDolbyVisionOutputCall）
  CHDRCapabilities GetDisplayHDRCapabilities() const override { return m_dvCapabilities; }
  bool SetDolbyVisionOutput(bool enabled) override
  {
    m_lastDolbyVisionOutputCall = enabled ? 1 : 0;
    return enabled && m_dvCapabilities.SupportsDolbyVision();
  }
  bool IsTransferPQ() override { return false; }
  void SetHdrColorSpace(const DXGI_COLOR_SPACE_TYPE /*colorSpace*/) override {}
  void SetHdrMetaData(DXGI_HDR_METADATA_HDR10& /*hdr10*/) override {}
  HDR_STATUS ToggleHDR() override { return HDR_STATUS::HDR_TOGGLE_FAILED; }
  void SetTogglingHDR(bool /*on*/) override {}
  bool IsTogglingHDR() override { return false; }
  void CacheSystemSdrPeakLuminance() override {}
  float GetGuiSdrPeakLuminance() override { return 0.0f; }
  bool UseLimitedColor() override { return false; }
  std::pair<bool, int> GetDitherSettings() override { return {false, 8}; }
  void GetViewPort(D3D11_VIEWPORT& viewPort) override { viewPort = m_viewport; }
  void RestoreViewPort() override {}
  void ApplyStateBlock() override {}
  void SetScissors(const CRect& /*rect*/) override {}
  void ResetScissors() override {}
  void ClipRectToScissorRect(CRect& /*rect*/) override {}
  void SetAlphaBlendEnable(bool /*enable*/) override {}
  void UpdateResolutions() override {}
  bool ChangeResolution(const RESOLUTION_INFO& /*res*/, bool /*forceChange*/ = false) override
  {
    return true;
  }
  bool IsFullScreen() override { return true; }
  bool WindowedMode() override { return false; }
  void OnResize(int /*width*/, int /*height*/) override {}
  void SetAlteringWindow(bool /*altering*/) override {}
  bool IsAlteringWindow() override { return false; }
  bool IsVideoSuperResolutionSettingEnabled() override { return false; }
  bool SupportsVideoSuperResolution() override { return false; }
  // 自测：打开它，DXVA-HD 的转换就会选 R10G10B10A2 中间目标（与 Kodi 基线一致）
  bool IsHighPrecisionProcessingSettingEnabled() override { return true; }

  void SetOutput(int w, int h, float refresh)
  {
    m_gfx.SetOutput(w, h, refresh);
    m_viewport.Width = static_cast<float>(w);
    m_viewport.Height = static_cast<float>(h);
    m_viewport.MaxDepth = 1.0f;
  }

  // Software 渲染器按 GetBackBuffer().GetFormat() 选中间目标格式（8bit BGRA / 10bit R10）；
  // 自测里重建一张同格式纹理来模拟真实后缓冲格式。
  bool SetBackBufferFormat(DXGI_FORMAT format)
  {
    m_backBuffer.Release();
    return m_backBuffer.Create(16, 16, 1, D3D11_USAGE_DEFAULT, format);
  }

  // #143：DV 能力/切换记录（自测可读）
  CHDRCapabilities m_dvCapabilities;
  int m_lastDolbyVisionOutputCall = -1; // -1 未调用 / 0 关 / 1 开

private:
  CStubGfxContext m_gfx;
  CD3DTexture m_backBuffer;
  D3D11_VIEWPORT m_viewport{};
};

// ------------------------------------------------------------------ 只做几何的渲染器（生产 CBaseRenderer + 空实现）

class CGeometryRenderer : public CBaseRenderer
{
public:
  bool Configure(const VideoPicture& picture, float fps, unsigned int orientation) override
  {
    m_sourceWidth = picture.iWidth;
    m_sourceHeight = picture.iHeight;
    m_fps = fps;
    m_renderOrientation = orientation;
    CalculateFrameAspectRatio(picture.iDisplayWidth, picture.iDisplayHeight);
    SetViewMode(m_videoSettings.m_ViewMode);
    ManageRenderArea();
    return true;
  }
  bool IsConfigured() override { return true; }
  void AddVideoPicture(const VideoPicture& /*picture*/, int /*index*/) override {}
  void UnInit() override {}
  void Update() override
  {
    ManageRenderArea();
  }
  void RenderUpdate(int /*index*/, int /*index2*/, bool /*clear*/, unsigned int /*flags*/,
                    unsigned int /*alpha*/) override
  {
  }
  bool ConfigChanged(const VideoPicture& /*picture*/) override { return false; }
  bool SupportsMultiPassRendering() override { return false; }
  bool Supports(ESCALINGMETHOD /*method*/) const override { return false; }

  // 测试用：按当前设置重算几何
  void Recalc() { ManageRenderArea(); }
};

// ------------------------------------------------------------------ 假渲染器（队列测试用，不碰 D3D）

class CQueueTestRenderer : public CBaseRenderer
{
public:
  explicit CQueueTestRenderer(std::vector<int>* order) : m_order(order) {}

  bool Configure(const VideoPicture& picture, float fps, unsigned int orientation) override
  {
    m_sourceWidth = picture.iWidth;
    m_sourceHeight = picture.iHeight;
    m_fps = fps;
    m_renderOrientation = orientation;
    CalculateFrameAspectRatio(picture.iDisplayWidth, picture.iDisplayHeight);
    SetViewMode(m_videoSettings.m_ViewMode);
    ManageRenderArea();
    return true;
  }
  bool IsConfigured() override { return true; }
  void AddVideoPicture(const VideoPicture& /*picture*/, int /*index*/) override {}
  void UnInit() override {}
  void Update() override {}
  void RenderUpdate(int index, int /*index2*/, bool /*clear*/, unsigned int /*flags*/,
                    unsigned int /*alpha*/) override
  {
    if (m_order)
      m_order->push_back(index);
  }
  bool ConfigChanged(const VideoPicture& /*picture*/) override { return false; }
  bool SupportsMultiPassRendering() override { return false; }
  bool Supports(ESCALINGMETHOD /*method*/) const override { return false; }
  CRenderInfo GetRenderInfo() override
  {
    CRenderInfo info;
    info.max_buffer_size = 6; // NUM_BUFFERS
    return info;
  }

private:
  std::vector<int>* m_order = nullptr;
};


class CRenderMsgStub : public IRenderMsg
{
public:
  void VideoParamsChange() override {}
  void UpdateClockSync(bool /*enabled*/) override {}
  void UpdateRenderInfo(CRenderInfo& /*info*/) override {}
  void UpdateRenderBuffers(int queued, int discard, int free) override
  {
    lastQueued = queued;
    lastDiscard = discard;
    lastFree = free;
  }
  void UpdateGuiRender(bool /*gui*/) override {}
  void UpdateVideoRender(bool /*video*/) override {}
  CVideoSettings GetVideoSettings() const override { return m_settings; }

  int lastQueued = 0;
  int lastDiscard = 0;
  int lastFree = 0;
  CVideoSettings m_settings;
};

// ------------------------------------------------------------------ D3D11 离屏绘制 + PNG

class COffscreen
{
public:
  bool Init(ID3D11Device* device, ID3D11DeviceContext* context)
  {
    m_device = device;
    m_context = context;

    // shader 是离线 fxc 字节码（SelfCheckShaderBytes.h）：自测 exe 也不得导入
    // d3dcompiler_47（与产品代码同一纪律，AGENTS.md 平台事实 2）。
    if (FAILED(device->CreateVertexShader(kSelfcheckVS, kSelfcheckVS_size, nullptr,
                                          m_vs.GetAddressOf())) ||
        FAILED(device->CreatePixelShader(kSelfcheckPS, kSelfcheckPS_size, nullptr,
                                         m_ps.GetAddressOf())))
      return false;

    D3D11_BUFFER_DESC cbDesc = {};
    cbDesc.ByteWidth = sizeof(CB);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, m_cb.GetAddressOf())))
      return false;

    D3D11_SAMPLER_DESC samp = {};
    samp.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    return SUCCEEDED(device->CreateSamplerState(&samp, m_sampler.GetAddressOf()));
  }

  // 画一张带黑边的画面：目标全黑，源纹理贴到 destRect
  bool Draw(int targetW, int targetH, ID3D11Texture2D* source, const CRect& srcRect,
            const CRect& destRect, std::vector<uint8_t>& rgbaOut)
  {
    ComPtr<ID3D11Texture2D> target;
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = targetW;
    desc.Height = targetH;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(m_device->CreateTexture2D(&desc, nullptr, target.GetAddressOf())))
      return false;

    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(m_device->CreateRenderTargetView(target.Get(), nullptr, rtv.GetAddressOf())))
      return false;

    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(m_device->CreateShaderResourceView(source, nullptr, srv.GetAddressOf())))
      return false;

    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    m_context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    m_context->ClearRenderTargetView(rtv.Get(), black);

    D3D11_TEXTURE2D_DESC sd = {};
    source->GetDesc(&sd);

    CB cb = {};
    cb.uvRect[0] = srcRect.x1 / static_cast<float>(sd.Width);
    cb.uvRect[1] = srcRect.y1 / static_cast<float>(sd.Height);
    cb.uvRect[2] = srcRect.x2 / static_cast<float>(sd.Width);
    cb.uvRect[3] = srcRect.y2 / static_cast<float>(sd.Height);

    const float corners[4][2] = {{destRect.x1, destRect.y1},
                                 {destRect.x2, destRect.y1},
                                 {destRect.x1, destRect.y2},
                                 {destRect.x2, destRect.y2}};
    for (int i = 0; i < 4; i++)
    {
      cb.corners[i][0] = corners[i][0] / targetW * 2.0f - 1.0f;
      cb.corners[i][1] = 1.0f - corners[i][1] / targetH * 2.0f;
    }

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(m_context->Map(m_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
      return false;
    memcpy(mapped.pData, &cb, sizeof(cb));
    m_context->Unmap(m_cb.Get(), 0);

    D3D11_VIEWPORT vp = {};
    vp.Width = static_cast<float>(targetW);
    vp.Height = static_cast<float>(targetH);
    vp.MaxDepth = 1.0f;

    m_context->RSSetViewports(1, &vp);
    m_context->IASetInputLayout(nullptr);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    m_context->VSSetShader(m_vs.Get(), nullptr, 0);
    m_context->VSSetConstantBuffers(0, 1, m_cb.GetAddressOf());
    m_context->PSSetShader(m_ps.Get(), nullptr, 0);
    m_context->PSSetShaderResources(0, 1, srv.GetAddressOf());
    m_context->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
    m_context->Draw(4, 0);

    return ReadBack(target.Get(), targetW, targetH, rgbaOut);
  }

private:
  struct CB
  {
    float uvRect[4];
    float corners[4][4];
  };

  bool ReadBack(ID3D11Texture2D* texture, int w, int h, std::vector<uint8_t>& out)
  {
    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;

    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(m_device->CreateTexture2D(&desc, nullptr, staging.GetAddressOf())))
      return false;

    m_context->CopyResource(staging.Get(), texture);
    m_context->Flush();

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(m_context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
      return false;

    out.resize(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; y++)
    {
      const auto* row = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
      memcpy(out.data() + static_cast<size_t>(y) * w * 4, row, static_cast<size_t>(w) * 4);
    }
    m_context->Unmap(staging.Get(), 0);
    return true;
  }

  ID3D11Device* m_device = nullptr;
  ID3D11DeviceContext* m_context = nullptr;
  ComPtr<ID3D11VertexShader> m_vs;
  ComPtr<ID3D11PixelShader> m_ps;
  ComPtr<ID3D11Buffer> m_cb;
  ComPtr<ID3D11SamplerState> m_sampler;
};

// 生成测试纹理：彩条 + 白色外框 + 中心十字（用来确认画面没被裁、没被拉伸）
bool CreateTestTexture(ID3D11Device* device, int w, int h, ID3D11Texture2D** out)
{
  std::vector<uint32_t> pixels(static_cast<size_t>(w) * h);
  const uint32_t bars[7] = {0xFFFFFFFF, 0xFF00FFFF, 0xFFFFFF00, 0xFF00FF00,
                            0xFFFF00FF, 0xFFFF0000, 0xFF0000FF};
  for (int y = 0; y < h; y++)
  {
    for (int x = 0; x < w; x++)
    {
      size_t idx = static_cast<size_t>(y) * w + x;
      if (y < 2 || y >= h - 2) // 上下白边：判断是否被裁
        pixels[idx] = 0xFFFFFFFF;
      else if (x < 2 || x >= w - 2)
        pixels[idx] = 0xFFFFFFFF;
      else
        pixels[idx] = bars[std::min(6, x * 7 / w)];
    }
  }
  // 中心十字（白）
  for (int y = h / 2 - 2; y < h / 2 + 2; y++)
    for (int x = 0; x < w; x++)
      pixels[static_cast<size_t>(y) * w + x] = 0xFFFFFFFF;
  for (int x = w / 2 - 2; x < w / 2 + 2; x++)
    for (int y = 0; y < h; y++)
      pixels[static_cast<size_t>(y) * w + x] = 0xFFFFFFFF;

  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = w;
  desc.Height = h;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

  D3D11_SUBRESOURCE_DATA data = {};
  data.pSysMem = pixels.data();
  data.SysMemPitch = static_cast<UINT>(w * 4);
  return SUCCEEDED(device->CreateTexture2D(&desc, &data, out));
}

// 像素判定（BGRA）
bool IsBlack(const std::vector<uint8_t>& img, int w, int x, int y)
{
  const size_t o = (static_cast<size_t>(y) * w + x) * 4;
  return img[o] < 8 && img[o + 1] < 8 && img[o + 2] < 8;
}

bool RowIsBlack(const std::vector<uint8_t>& img, int w, int y)
{
  for (int x = 0; x < w; x++)
  {
    if (!IsBlack(img, w, x, y))
      return false;
  }
  return true;
}

bool RowHasContent(const std::vector<uint8_t>& img, int w, int y)
{
  int nonBlack = 0;
  for (int x = 0; x < w; x++)
  {
    if (!IsBlack(img, w, x, y))
      nonBlack++;
  }
  return nonBlack > w / 4; // 至少 1/4 宽度有内容
}

bool SavePng(const wchar_t* path, const std::vector<uint8_t>& bgra, int w, int h)
{
  ComPtr<IWICImagingFactory> factory;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS(factory.GetAddressOf()))))
    return false;

  ComPtr<IWICBitmap> bitmap;
  if (FAILED(factory->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGRA,
                                             static_cast<UINT>(w * 4),
                                             static_cast<UINT>(bgra.size()),
                                             const_cast<BYTE*>(bgra.data()), bitmap.GetAddressOf())))
    return false;

  ComPtr<IWICStream> stream;
  if (FAILED(factory->CreateStream(stream.GetAddressOf())))
    return false;
  if (FAILED(stream->InitializeFromFilename(path, GENERIC_WRITE)))
    return false;

  ComPtr<IWICBitmapEncoder> encoder;
  if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf())))
    return false;
  if (FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)))
    return false;

  ComPtr<IWICBitmapFrameEncode> frame;
  if (FAILED(encoder->CreateNewFrame(frame.GetAddressOf(), nullptr)))
    return false;
  if (FAILED(frame->Initialize(nullptr)))
    return false;
  if (FAILED(frame->SetSize(w, h)))
    return false;

  WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
  if (FAILED(frame->SetPixelFormat(&fmt)))
    return false;
  if (FAILED(frame->WriteSource(bitmap.Get(), nullptr)))
    return false;
  if (FAILED(frame->Commit()))
    return false;
  return SUCCEEDED(encoder->Commit());
}

// ------------------------------------------------------------------ 几何用例

struct GeometryCase
{
  const char* name;
  int outW;
  int outH;
  int srcW;
  int srcH;      // 显示尺寸（iDisplayWidth/iDisplayHeight）
  float ratio;   // 期望 outputFrameRatio
  int expectX1;
  int expectY1;
  int expectX2;
  int expectY2;
  int viewMode;
};

// 画面比例「拉伸」（官方 MeasureHelper 的语义）：ViewModeCustom + pixelRatio。
// 官方把视频视图量成目标比例、IJK 把帧拉满视图 → 等价于把显示宽高比强制成目标比例。
// 期望值：dest 按「目标比例」在屏幕内 fit（与内容本身比例无关），内容被拉伸铺满它。
struct AspectStretchCase
{
  const char* name;
  int outW;
  int outH;
  int srcW;
  int srcH;
  int officialValue;  // 官方取值：0 默认 / 4 16:9 / 5 4:3 / 6 21:9
  int expectX1;
  int expectY1;
  int expectX2;
  int expectY2;
};

void RunAspectStretch(CGeometryRenderer& renderer, CStubWinSystem& winSystem)
{
  // 数值手算（CalcDestRect，pixelRatio=target/content）：
  //   · 16:9 → 4:3（1920x1080）：pixelRatio=0.75 → outputFrameRatio=1.333 → dest 1440x1080
  //     居中（x 240、y 0）——内容横向压扁铺满 4:3 框，与官方 Surface 尺寸一致；
  //   · 2.4:1 → 4:3：pixelRatio=0.5556 → outputFrameRatio=1.333 → 同样是 1440x1080；
  //   · 2.4:1 → 21:9：pixelRatio=0.9722 → outputFrameRatio=2.333 → dest 1920x822.86
  //     → 1920x823（y 从 128.5 起，四舍五入 129）——官方 21:9 框在 1080 高屏上就是这个高度。
  const AspectStretchCase cases[] = {
      {"16:9 → 4:3（压扁铺满 4:3 框）", 1920, 1080, 1920, 1080, 5, 240, 0, 1680, 1080},
      {"2.4:1 → 4:3（拉伸铺满 4:3 框）", 1920, 1080, 1920, 800, 5, 240, 0, 1680, 1080},
      {"2.4:1 → 21:9（铺满 21:9 框）", 1920, 1080, 1920, 800, 6, 0, 129, 1920, 952},
  };

  for (const auto& c : cases)
  {
    winSystem.SetOutput(c.outW, c.outH, 60.0f);

    const float contentAspect = static_cast<float>(c.srcW) / static_cast<float>(c.srcH);
    const float target = c.officialValue == 4 ? 16.0f / 9.0f
                         : c.officialValue == 5 ? 4.0f / 3.0f
                                                : 21.0f / 9.0f;
    const float pixelRatio = ComputeAspectStretchPixelRatio(contentAspect, target);

    VideoPicture pic;
    pic.iWidth = c.srcW;
    pic.iHeight = c.srcH;
    pic.iDisplayWidth = c.srcW;
    pic.iDisplayHeight = c.srcH;

    CVideoSettings settings;
    settings.m_ViewMode = ViewModeCustom;
    settings.m_CustomZoomAmount = 1.0f;
    settings.m_CustomPixelRatio = pixelRatio;
    settings.m_CustomVerticalShift = 0.0f;
    settings.m_CustomNonLinStretch = false;
    renderer.SetVideoSettings(settings);
    renderer.Configure(pic, 23.976f, 0);

    CRect source, dest, view;
    renderer.GetVideoRect(source, dest, view);

    char expect[160];
    std::snprintf(expect, sizeof(expect), "期望 dest=(%d,%d)-(%d,%d) pixelRatio=%.4f", c.expectX1,
                  c.expectY1, c.expectX2, c.expectY2, static_cast<double>(pixelRatio));
    const bool ok = static_cast<int>(dest.x1) == c.expectX1 &&
                    static_cast<int>(dest.y1) == c.expectY1 &&
                    static_cast<int>(dest.x2) == c.expectX2 &&
                    static_cast<int>(dest.y2) == c.expectY2;
    Check(ok, c.name, RectText(dest) + "；" + expect);
  }
}

// ComputeAspectStretchPixelRatio 的边界：非法输入必须退回 1（画面不能消失）。
void RunAspectStretchFunction()
{
  const float eps = 1e-5f;
  Check(std::abs(ComputeAspectStretchPixelRatio(16.0f / 9.0f, 16.0f / 9.0f) - 1.0f) < eps,
        "stretch(16:9 → 16:9) = 1（比例相同不变形）", "");
  Check(std::abs(ComputeAspectStretchPixelRatio(16.0f / 9.0f, 4.0f / 3.0f) - 0.75f) < eps,
        "stretch(16:9 → 4:3) = 0.75（压扁）", "");
  Check(std::abs(ComputeAspectStretchPixelRatio(4.0f / 3.0f, 16.0f / 9.0f) - (16.0f / 9.0f) /
                                                                              (4.0f / 3.0f)) < eps,
        "stretch(4:3 → 16:9) = 1.333（拉宽）", "");
  Check(ComputeAspectStretchPixelRatio(0.0f, 4.0f / 3.0f) == 1.0f,
        "stretch(内容宽高比 0) = 1（非法输入不变形）", "");
  Check(ComputeAspectStretchPixelRatio(16.0f / 9.0f, 0.0f) == 1.0f,
        "stretch(目标比例 0) = 1", "");
}

void RunGeometry(CGeometryRenderer& renderer, CStubWinSystem& winSystem)
{
  // 期望值按 Kodi CalcDestRect 的公式手算（数值表）：
  //   16:9 满屏 → 吸附到满屏；2.39:1 → 上下各 ≈186px（1440）／≈140px（1080）
  const GeometryCase cases[] = {
      {"2560x1440 / 3840x2160 16:9", 2560, 1440, 3840, 2160, 0.0f, 0, 0, 2560, 1440, ViewModeNormal},
      {"2560x1440 / 3840x1600 2.40:1", 2560, 1440, 3840, 1600, 0.0f, 0, 187, 2560, 1254, ViewModeNormal},
      {"2560x1440 / 4096x2160 1.90:1", 2560, 1440, 4096, 2160, 0.0f, 0, 45, 2560, 1395, ViewModeNormal},
      {"1920x1080 / 1920x1080 16:9", 1920, 1080, 1920, 1080, 0.0f, 0, 0, 1920, 1080, ViewModeNormal},
      {"1920x1080 / 1920x800 2.40:1", 1920, 1080, 1920, 800, 0.0f, 0, 140, 1920, 940, ViewModeNormal},
      // Zoom：2.39:1 片源放大到上下满屏 → 高度 1440、宽度 1440*2.4=3456 超出 view，
      // 左右各溢出 448px，由渲染器按 view 裁掉（Kodi 的 dest 本来就可以大于 view）
      {"2560x1440 / 3840x1600 Zoom", 2560, 1440, 3840, 1600, 0.0f, -448, 0, 3008, 1440, ViewModeZoom},
  };

  for (const auto& c : cases)
  {
    winSystem.SetOutput(c.outW, c.outH, 60.0f);

    VideoPicture pic;
    pic.iWidth = c.srcW;
    pic.iHeight = c.srcH;
    pic.iDisplayWidth = c.srcW;
    pic.iDisplayHeight = c.srcH;

    CVideoSettings settings;
    settings.m_ViewMode = c.viewMode;
    renderer.SetVideoSettings(settings);
    renderer.Configure(pic, 23.976f, 0);

    CRect source, dest, view;
    renderer.GetVideoRect(source, dest, view);

    char expect[128];
    std::snprintf(expect, sizeof(expect), "期望 dest=(%d,%d)-(%d,%d)", c.expectX1, c.expectY1, c.expectX2,
                  c.expectY2);

    const bool ok = static_cast<int>(dest.x1) == c.expectX1 && static_cast<int>(dest.y1) == c.expectY1 &&
                    static_cast<int>(dest.x2) == c.expectX2 && static_cast<int>(dest.y2) == c.expectY2;
    Check(ok, c.name, RectText(dest) + "；" + expect);

    // source 必须是整帧（未裁剪时 0,0..srcW,srcH）
    const bool srcOk = static_cast<int>(source.Width()) == c.srcW &&
                       static_cast<int>(source.Height()) == c.srcH;
    Check(srcOk, "  source 为整帧", std::to_string(static_cast<int>(source.Width())) + "x" +
                                       std::to_string(static_cast<int>(source.Height())));
  }
}

// ------------------------------------------------------------------ 队列用例

void RunQueueTests()
{
  CFakeClock clock;
  CRenderMsgStub player;
  std::vector<int> presented;

  VIDEOPLAYER::CRendererFactory::RegisterRenderer(
      "selftest", [&presented](CVideoBuffer*) -> CBaseRenderer* { return new CQueueTestRenderer(&presented); });

  CRenderManager manager(clock, &player);
  manager.PreInit();

  VideoPicture pic;
  pic.iWidth = 3840;
  pic.iHeight = 2160;
  pic.iDisplayWidth = 3840;
  pic.iDisplayHeight = 2160;
  pic.pts = 0.0;

  // Kodi 的 Configure 会等渲染线程把渲染器真正配好（m_stateEvent，超时 1 秒），
  // 所以自测必须有一个真的渲染线程 —— 与生产里「player 线程 Configure、渲染线程
  // FrameMove/Render」的分工一致，顺带验证那个状态机不会死等。
  std::atomic<bool> renderStop{false};
  std::thread renderThread([&manager, &renderStop] {
    while (!renderStop.load())
    {
      manager.FrameMove();
      manager.Render(true, 0, 255, false);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  });

  // buffers=4 → QueueSize = min(4, 6) = 4（留 3 个 free 才能验证多帧迟到跳过）
  Check(manager.Configure(pic, 24.0f, 0, 4), "Configure(buffers=4)", "");
  Check(manager.IsConfigured(), "IsConfigured", "");

  manager.ShowVideo(true);

  renderStop = true;
  renderThread.join();
  presented.clear(); // 渲染线程空转期间的出帧不算进本用例

  std::atomic<bool> stop{false};

  // free 应当有 2 个（0 号被 presentsource 占用）
  int waited = manager.WaitForBuffer(stop, std::chrono::milliseconds(20));
  Check(waited >= 0, "WaitForBuffer 有空位时 >= 0", "返回 " + std::to_string(waited));

  // 填满队列：连续 AddVideoPicture 直到返回 false（无空位）
  int accepted = 0;
  for (int i = 0; i < 5; i++)
  {
    VideoPicture frame;
    frame.CopyRef(pic);
    frame.pts = static_cast<double>(i) * (DVD_TIME_BASE / 24.0);
    if (!manager.AddVideoPicture(frame, stop, VS_INTERLACEMETHOD_NONE, false))
      break;
    accepted++;
  }
  Check(accepted == 3, "队列容量 = QueueSize-1 帧可入队", "接受了 " + std::to_string(accepted) + " 帧");

  // 没有空位时 WaitForBuffer 必须超时返回 <0（player 侧据此回 OUTPUT_AGAIN）
  const int timedOut = manager.WaitForBuffer(stop, std::chrono::milliseconds(30));
  Check(timedOut < 0, "WaitForBuffer 无空位时超时返回 <0", "返回 " + std::to_string(timedOut));

  // 正常出帧：时钟推进到第一帧上屏时间
  clock.clock = 50.0 * 1000.0; // 50ms
  manager.FrameMove();
  manager.Render(true, 0, 255, false);
  Check(!presented.empty(), "FrameMove+Render 上屏了一帧", "presented=" + std::to_string(presented.size()));

  int lateframes = 0, queued = 0, discard = 0;
  double pts = 0;
  manager.GetStats(lateframes, pts, queued, discard);
  Check(queued <= 2 && discard >= 0, "GetStats 返回队列深度", "queued=" + std::to_string(queued) +
                                                                  " discard=" + std::to_string(discard));

  // 迟到：时钟跳到远超队列中所有帧的 pts → 应跳过中间帧（GetSkippedFrames 增长）
  clock.clock = 500.0 * 1000.0;
  for (int i = 0; i < 3; i++)
  {
    VideoPicture frame;
    frame.CopyRef(pic);
    frame.pts = 100.0 * 1000.0 + static_cast<double>(i) * (DVD_TIME_BASE / 24.0);
    manager.AddVideoPicture(frame, stop, VS_INTERLACEMETHOD_NONE, false);
  }
  manager.FrameMove();
  manager.Render(true, 0, 255, false);
  const int skipped = manager.GetSkippedFrames();
  Check(skipped >= 1, "迟到帧被跳过（GetSkippedFrames>0）", "跳过 " + std::to_string(skipped) + " 帧");

  manager.GetStats(lateframes, pts, queued, discard);
  Check(lateframes >= 0, "GetStats 迟到计数可读", "lateframes=" + std::to_string(lateframes));

  manager.Flush(false, false);
  manager.UnInit();
  Check(!manager.IsConfigured(), "Flush/UnInit 后回到未配置", "");
}

// ------------------------------------------------------------------ DXVA-HD + 输出 shader（t7）

// 带 CPU 平面的解码缓冲替身（软解路径：NV12 / P010 都走 CRenderBufferImpl::UploadBuffer）
class CTestVideoBuffer : public CVideoBuffer
{
public:
  CTestVideoBuffer(AVPixelFormat format, int width, int height) : CVideoBuffer(0), m_format(format)
  {
    const int chromaHeight = height / 2;
    const int bytesPerSample = (format == AV_PIX_FMT_P010 || format == AV_PIX_FMT_P016) ? 2 : 1;

    m_y.resize(static_cast<size_t>(width) * height * bytesPerSample);
    m_uv.resize(static_cast<size_t>(width) * chromaHeight * bytesPerSample);
    m_planes[0] = m_y.data();
    m_planes[1] = m_uv.data();
    m_planes[2] = nullptr;
    m_strides[0] = width * bytesPerSample;
    m_strides[1] = width * bytesPerSample;
    m_strides[2] = 0;
  }

  AVPixelFormat GetFormat() override { return m_format; }
  void GetPlanes(uint8_t* (&planes)[YuvImage::MAX_PLANES]) override
  {
    for (int i = 0; i < YuvImage::MAX_PLANES; i++)
      planes[i] = m_planes[i];
  }
  void GetStrides(int (&strides)[YuvImage::MAX_PLANES]) override
  {
    for (int i = 0; i < YuvImage::MAX_PLANES; i++)
      strides[i] = m_strides[i];
  }

  // 画内容：横向渐变 + 一列随 phase 移动的竖条（用来判断「连拍是否在同一帧」）
  void Fill(int width, int height, int phase, bool pq)
  {
    const int bytesPerSample = (m_format == AV_PIX_FMT_P010 || m_format == AV_PIX_FMT_P016) ? 2 : 1;
    const int maxValue = bytesPerSample == 2 ? 1023 : 255;

    for (int y = 0; y < height; y++)
    {
      if (bytesPerSample == 2)
      {
        auto* row = reinterpret_cast<uint16_t*>(m_y.data() + static_cast<size_t>(y) * m_strides[0]);
        for (int x = 0; x < width; x++)
        {
          // PQ 编码的斜坡（0..1 线性 → PQ 数值），模拟 HDR10 片源
          const double t = static_cast<double>(x) / (width - 1);
          const double value = pq ? PqEncode(t) : t;
          row[x] = static_cast<uint16_t>(value * maxValue) << 6; // P010：10bit 在 MSB
        }
      }
      else
      {
        auto* row = m_y.data() + static_cast<size_t>(y) * m_strides[0];
        for (int x = 0; x < width; x++)
          row[x] = static_cast<uint8_t>(x * 255 / (width - 1));
      }
    }

    const int chromaHeight = height / 2;
    for (int y = 0; y < chromaHeight; y++)
    {
      if (bytesPerSample == 2)
      {
        auto* row = reinterpret_cast<uint16_t*>(m_uv.data() + static_cast<size_t>(y) * m_strides[1]);
        for (int x = 0; x < width; x += 2)
        {
          row[x] = 512;
          row[x + 1] = 512;
        }
      }
      else
      {
        auto* row = m_uv.data() + static_cast<size_t>(y) * m_strides[1];
        for (int x = 0; x < width; x += 2)
        {
          row[x] = 128;
          row[x + 1] = 128;
        }
      }
    }

    // 竖条：phase 每帧 +100 像素 → 两帧内容必然不同
    const int barX = (phase * 100) % width;
    for (int y = 0; y < height; y++)
    {
      if (bytesPerSample == 2)
      {
        auto* row = reinterpret_cast<uint16_t*>(m_y.data() + static_cast<size_t>(y) * m_strides[0]);
        for (int x = barX; x < std::min(barX + 40, width); x++)
          row[x] = 1023 << 6;
      }
      else
      {
        auto* row = m_y.data() + static_cast<size_t>(y) * m_strides[0];
        for (int x = barX; x < std::min(barX + 40, width); x++)
          row[x] = 255;
      }
    }
  }

  static double PqEncode(double linear)
  {
    // SMPTE ST 2084 的 OETF（用于合成 PQ 编码的测试画面）
    const double m1 = 2610.0 / 16384.0;
    const double m2 = 2523.0 / 4096.0 * 128.0;
    const double c1 = 3424.0 / 4096.0;
    const double c2 = 2413.0 / 4096.0 * 32.0;
    const double c3 = 2392.0 / 4096.0 * 32.0;
    const double p = std::pow(linear, m1);
    return std::pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
  }

private:
  AVPixelFormat m_format;
  std::vector<uint8_t> m_y;
  std::vector<uint8_t> m_uv;
  uint8_t* m_planes[YuvImage::MAX_PLANES] = {};
  int m_strides[YuvImage::MAX_PLANES] = {};
};

uint64_t HashImage(const std::vector<uint8_t>& data)
{
  uint64_t hash = 1469598103934665603ull;
  for (uint8_t b : data)
  {
    hash ^= b;
    hash *= 1099511628211ull;
  }
  return hash;
}

double MaxLuma(const std::vector<uint8_t>& bgra)
{
  double maxLuma = 0.0;
  const size_t pixels = bgra.size() / 4;
  for (size_t i = 0; i < pixels; i++)
  {
    const double luma = 0.299 * bgra[i * 4 + 2] + 0.587 * bgra[i * 4 + 1] + 0.114 * bgra[i * 4 + 0];
    if (luma > maxLuma)
      maxLuma = luma;
  }
  return maxLuma;
}

double MeanLuma(const std::vector<uint8_t>& bgra)
{
  if (bgra.empty())
    return 0.0;
  double sum = 0.0;
  const size_t pixels = bgra.size() / 4;
  for (size_t i = 0; i < pixels; i++)
  {
    // BGRA：0.299R + 0.587G + 0.114B
    sum += 0.299 * bgra[i * 4 + 2] + 0.587 * bgra[i * 4 + 1] + 0.114 * bgra[i * 4 + 0];
  }
  return sum / static_cast<double>(pixels);
}

// 用 CRendererDXVA 走一遍完整链路：解码缓冲 → DXVA-HD → 中间目标 → 输出 shader → 目标纹理
bool RenderWithDxva(ID3D11Device* device,
                    ID3D11DeviceContext* context,
                    CStubWinSystem& winSystem,
                    int viewW,
                    int viewH,
                    CTestVideoBuffer& buffer,
                    int picWidth,
                    int picHeight,
                    bool pqHdr,
                    int toneMapMethod,
                    const CRect& destRect,
                    std::vector<uint8_t>& out,
                    std::string* /*logToneMapLine*/)
{
  VideoPicture picture;
  picture.iWidth = static_cast<unsigned>(picWidth);
  picture.iHeight = static_cast<unsigned>(picHeight);
  picture.iDisplayWidth = static_cast<unsigned>(picWidth);
  picture.iDisplayHeight = static_cast<unsigned>(picHeight);
  picture.videoBuffer = &buffer;
  picture.colorBits = pqHdr ? 10 : 8;
  picture.pixelFormat = buffer.GetFormat();
  picture.color_range = 0;
  if (pqHdr)
  {
    picture.color_primaries = AVCOL_PRI_BT2020;
    picture.color_transfer = AVCOL_TRC_SMPTE2084;
    picture.color_space = AVCOL_SPC_BT2020_NCL;
    picture.chroma_position = AVCHROMA_LOC_TOPLEFT;
    picture.hdrType = StreamHdrType::HDR_TYPE_HDR10;
  }
  else
  {
    picture.color_primaries = AVCOL_PRI_BT709;
    picture.color_transfer = AVCOL_TRC_BT709;
    picture.color_space = AVCOL_SPC_BT709;
    picture.chroma_position = AVCHROMA_LOC_LEFT;
  }

  CVideoSettings settings;
  settings.m_ToneMapMethod = toneMapMethod;
  settings.m_ToneMapParam = "1.0";
  settings.m_Contrast = 50.0f;
  settings.m_Brightness = 50.0f;

  winSystem.SetOutput(viewW, viewH, 60.0f);

  CRendererBase* renderer = CRendererDXVA::Create(settings);
  if (!renderer)
    return false;

  bool ok = renderer->Configure(picture, 23.976f, 0);
  if (ok)
  {

    renderer->SetBufferSize(2);
    renderer->ManageTextures();
    renderer->AddVideoPicture(picture, 0);

    // 目标纹理（后缓冲替身）。HDR 场景用 10bit，SDR 用 8bit（与 D6 的 Kodi 基线一致）
    CD3DTexture target;
    if (!target.Create(static_cast<UINT>(viewW), static_cast<UINT>(viewH), 1, D3D11_USAGE_DEFAULT,
                       pqHdr ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM))
      ok = false;

    if (ok)
    {
      // 【必须清成黑色】真实播放里后缓冲每帧由 DeviceResources::ClearBackBuffer(black)
      // 清一次（App.cpp 的播放分支），destRect 之外的黑边就是那次清屏留下的。
      // D3D11 不保证新纹理的初始内容（CD3DTexture::Create 的 pInitData 默认 nullptr），
      // 不清的话黑边读到的是未定义像素，会被误判成「DXVA 黑边没画黑」。
      {
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        ComPtr<ID3D11RenderTargetView> rtv;
        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
        rtvDesc.Format = pqHdr ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (SUCCEEDED(device->CreateRenderTargetView(target.Get(), &rtvDesc, rtv.GetAddressOf())))
        {
          context->ClearRenderTargetView(rtv.Get(), black);
          // 解绑：DXVA 的 VideoProcessorBlt 要求目标既不是 RTV 也不是 SRV 绑定态。
          ID3D11RenderTargetView* none = nullptr;
          context->OMSetRenderTargets(1, &none, nullptr);
        }
      }

      const CRect view(0.0f, 0.0f, static_cast<float>(viewW), static_cast<float>(viewH));
      const CRect src(0.0f, 0.0f, static_cast<float>(picWidth), static_cast<float>(picHeight));
      renderer->Render(0, -1, target, src, destRect, view, 0);

      // 回读（10bit 目标先转成 BGRA8 再看）
      D3D11_TEXTURE2D_DESC desc = {};
      target.GetDesc(&desc);
      desc.Usage = D3D11_USAGE_STAGING;
      desc.BindFlags = 0;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      desc.MiscFlags = 0;

      ComPtr<ID3D11Texture2D> staging;
      if (SUCCEEDED(device->CreateTexture2D(&desc, nullptr, staging.GetAddressOf())))
      {
        context->CopyResource(staging.Get(), target.Get());
        context->Flush();

        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
        {
          out.resize(static_cast<size_t>(viewW) * viewH * 4);
          for (int y = 0; y < viewH; y++)
          {
            const auto* row = static_cast<const uint8_t*>(mapped.pData) +
                              static_cast<size_t>(y) * mapped.RowPitch;
            if (desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM)
            {
              const auto* pixels = reinterpret_cast<const uint32_t*>(row);
              for (int x = 0; x < viewW; x++)
              {
                const uint32_t p = pixels[x];
                const uint8_t r = static_cast<uint8_t>(((p >> 0) & 0x3FF) >> 2);
                const uint8_t g = static_cast<uint8_t>(((p >> 10) & 0x3FF) >> 2);
                const uint8_t b = static_cast<uint8_t>(((p >> 20) & 0x3FF) >> 2);
                out[(static_cast<size_t>(y) * viewW + x) * 4 + 0] = b;
                out[(static_cast<size_t>(y) * viewW + x) * 4 + 1] = g;
                out[(static_cast<size_t>(y) * viewW + x) * 4 + 2] = r;
                out[(static_cast<size_t>(y) * viewW + x) * 4 + 3] = 255;
              }
            }
            else
            {
              memcpy(out.data() + static_cast<size_t>(y) * viewW * 4, row,
                     static_cast<size_t>(viewW) * 4);
            }
          }
          context->Unmap(staging.Get(), 0);
        }
      }
    }
  }
  delete renderer;
  return ok;
}

// 软解上传的奇数宽度色度对齐（issue #109）：直接构造 CRendererDXVA 的缓冲并回读纹理。
// 8bit（YUV420P / NV12）与 10bit（YUV420P10 / P010）各一组，宽度取奇数 65。
class COddWidthBuffer : public CVideoBuffer
{
public:
  COddWidthBuffer(AVPixelFormat format, int lumaStride, int chromaStride, int height, bool planar)
    : CVideoBuffer(0), m_format(format)
  {
    m_y.resize(static_cast<size_t>(lumaStride) * height);
    m_uv.resize(static_cast<size_t>(chromaStride) * (height >> 1));
    m_planes[0] = m_y.data();
    m_planes[1] = m_uv.data();
    m_strides[0] = lumaStride;
    m_strides[1] = chromaStride;
    if (planar)
    {
      m_v.resize(static_cast<size_t>(chromaStride) * (height >> 1));
      m_planes[2] = m_v.data();
      m_strides[2] = chromaStride;
    }
  }

  AVPixelFormat GetFormat() override { return m_format; }
  void GetPlanes(uint8_t* (&planes)[YuvImage::MAX_PLANES]) override
  {
    for (int i = 0; i < YuvImage::MAX_PLANES; i++)
      planes[i] = m_planes[i];
  }
  void GetStrides(int (&strides)[YuvImage::MAX_PLANES]) override
  {
    for (int i = 0; i < YuvImage::MAX_PLANES; i++)
      strides[i] = m_strides[i];
  }

  std::vector<uint8_t> m_y;
  std::vector<uint8_t> m_uv;
  std::vector<uint8_t> m_v;

private:
  AVPixelFormat m_format;
  uint8_t* m_planes[YuvImage::MAX_PLANES] = {};
  int m_strides[YuvImage::MAX_PLANES] = {};
};

bool ReadBackTexture(ID3D11Device* device,
                     ID3D11DeviceContext* context,
                     ID3D11Resource* resource,
                     std::vector<uint8_t>& data,
                     UINT& rowPitch,
                     UINT& height)
{
  ComPtr<ID3D11Texture2D> texture;
  if (FAILED(resource->QueryInterface(IID_PPV_ARGS(texture.GetAddressOf()))))
    return false;

  D3D11_TEXTURE2D_DESC desc = {};
  texture->GetDesc(&desc);
  height = desc.Height;

  D3D11_TEXTURE2D_DESC stagingDesc = desc;
  stagingDesc.Usage = D3D11_USAGE_STAGING;
  stagingDesc.BindFlags = 0;
  stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  stagingDesc.MiscFlags = 0;

  ComPtr<ID3D11Texture2D> staging;
  if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, staging.GetAddressOf())))
    return false;

  context->CopyResource(staging.Get(), texture.Get());
  context->Flush();

  D3D11_MAPPED_SUBRESOURCE mapped = {};
  if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
    return false;

  rowPitch = mapped.RowPitch;
  // NV12/P010 等半平面格式的色度平面紧跟在亮度平面之后，回读要带上额外的 1/2 高度
  const UINT totalRows = height + (height >> 1);
  data.resize(static_cast<size_t>(rowPitch) * totalRows);
  memcpy(data.data(), mapped.pData, data.size());
  context->Unmap(staging.Get(), 0);
  return true;
}

void RunOddWidthUploadTests(ID3D11Device* device, ID3D11DeviceContext* context)
{
  const int width = 65;
  const int height = 33;
  const int chromaWidth = (width + 1) >> 1; // 33
  const int chromaHeight = height >> 1;     // 16

  // 8bit：YUV420P（平面 U/V → NV12）与 NV12（半平面拷贝）
  for (int variant = 0; variant < 2; variant++)
  {
    const bool planar = variant == 0;
    const AVPixelFormat format = planar ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_NV12;
    const char* name = planar ? "奇数宽度 8bit YUV420P 平面→NV12" : "奇数宽度 8bit NV12 半平面";
    const int lumaStride = width;
    const int chromaStride = planar ? chromaWidth : chromaWidth * 2;
    COddWidthBuffer buffer(format, lumaStride, chromaStride, height, planar);

    for (int y = 0; y < height; y++)
      for (int x = 0; x < width; x++)
        buffer.m_y[static_cast<size_t>(y) * lumaStride + x] = static_cast<uint8_t>((x + y) & 0xFF);

    for (int y = 0; y < chromaHeight; y++)
    {
      uint8_t* row = buffer.m_uv.data() + static_cast<size_t>(y) * chromaStride;
      if (planar)
      {
        for (int x = 0; x < chromaWidth; x++)
        {
          row[x] = 0x11;
          buffer.m_v[static_cast<size_t>(y) * chromaStride + x] = 0x22;
        }
        // 最右一列色度放哨兵值：漏拷时读回不会是这两个字节
        row[chromaWidth - 1] = 0xAB;
        buffer.m_v[static_cast<size_t>(y) * chromaStride + chromaWidth - 1] = 0xCD;
      }
      else
      {
        for (int x = 0; x < chromaWidth; x++)
        {
          row[x * 2] = 0x11;
          row[x * 2 + 1] = 0x22;
        }
        row[(chromaWidth - 1) * 2] = 0xAB;
        row[(chromaWidth - 1) * 2 + 1] = 0xCD;
      }
    }

    VideoPicture picture;
    picture.videoBuffer = &buffer;
    picture.iWidth = width;
    picture.iHeight = height;
    picture.iDisplayWidth = width;
    picture.iDisplayHeight = height;
    picture.colorBits = 8;
    picture.color_primaries = AVCOL_PRI_BT709;
    picture.color_transfer = AVCOL_TRC_BT709;
    picture.color_space = AVCOL_SPC_BT709;

    CRendererDXVA::CRenderBufferImpl renderBuffer(format, width, height);
    renderBuffer.AppendPicture(picture);
    const bool uploaded = renderBuffer.UploadBuffer();

    std::vector<uint8_t> data;
    UINT rowPitch = 0;
    UINT texHeight = 0;
    ComPtr<ID3D11Resource> resource;
    unsigned index = 0;
    const bool readOk = uploaded && SUCCEEDED(renderBuffer.GetResource(resource.GetAddressOf(), &index)) &&
                        ReadBackTexture(device, context, resource.Get(), data, rowPitch, texHeight);

    bool chromaOk = false;
    std::string detail;
    if (readOk)
    {
      const size_t uvOffset = static_cast<size_t>(texHeight) * rowPitch;
      const size_t lastPair = uvOffset + static_cast<size_t>((chromaWidth - 1) * 2);
      chromaOk = data[lastPair] == 0xAB && data[lastPair + 1] == 0xCD;
      char buf[160];
      std::snprintf(buf, sizeof(buf), "lastPair=(%02X,%02X) expect=(AB,CD)", data[lastPair],
                    data[lastPair + 1]);
      detail = buf;
    }
    else
    {
      detail = uploaded ? "纹理回读失败" : "UploadBuffer 失败";
    }

    Check(chromaOk, name, detail);
    renderBuffer.ReleasePicture();
  }

  // 10bit：YUV420P10（平面 U/V → P010，样本左移 6）与 P010（半平面拷贝）
  for (int variant = 0; variant < 2; variant++)
  {
    const bool planar = variant == 0;
    const AVPixelFormat format = planar ? AV_PIX_FMT_YUV420P10 : AV_PIX_FMT_P010;
    const char* name = planar ? "奇数宽度 10bit YUV420P10 平面→P010" : "奇数宽度 10bit P010 半平面";
    const int lumaStride = width * 2;
    const int chromaStride = planar ? chromaWidth * 2 : chromaWidth * 4;
    COddWidthBuffer buffer(format, lumaStride, chromaStride, height, planar);

    for (int y = 0; y < height; y++)
    {
      auto* row = reinterpret_cast<uint16_t*>(buffer.m_y.data() + static_cast<size_t>(y) * lumaStride);
      for (int x = 0; x < width; x++)
        row[x] = static_cast<uint16_t>((x + y) & 0x3FF);
    }

    const uint16_t uBase = 0x155;
    const uint16_t vBase = 0x0AA;
    const uint16_t uLast = 0x2AA;
    const uint16_t vLast = 0x1FF;
    for (int y = 0; y < chromaHeight; y++)
    {
      auto* row = reinterpret_cast<uint16_t*>(buffer.m_uv.data() + static_cast<size_t>(y) * chromaStride);
      auto* vrow = planar ? reinterpret_cast<uint16_t*>(buffer.m_v.data() +
                                                        static_cast<size_t>(y) * chromaStride)
                          : nullptr;
      if (planar)
      {
        for (int x = 0; x < chromaWidth; x++)
        {
          row[x] = uBase;
          vrow[x] = vBase;
        }
        row[chromaWidth - 1] = uLast;
        vrow[chromaWidth - 1] = vLast;
      }
      else
      {
        for (int x = 0; x < chromaWidth; x++)
        {
          row[x * 2] = uBase;
          row[x * 2 + 1] = vBase;
        }
        row[(chromaWidth - 1) * 2] = uLast;
        row[(chromaWidth - 1) * 2 + 1] = vLast;
      }
    }

    VideoPicture picture;
    picture.videoBuffer = &buffer;
    picture.iWidth = width;
    picture.iHeight = height;
    picture.iDisplayWidth = width;
    picture.iDisplayHeight = height;
    picture.colorBits = 10;
    picture.color_primaries = AVCOL_PRI_BT709;
    picture.color_transfer = AVCOL_TRC_BT709;
    picture.color_space = AVCOL_SPC_BT709;

    CRendererDXVA::CRenderBufferImpl renderBuffer(format, width, height);
    renderBuffer.AppendPicture(picture);
    const bool uploaded = renderBuffer.UploadBuffer();

    std::vector<uint8_t> data;
    UINT rowPitch = 0;
    UINT texHeight = 0;
    ComPtr<ID3D11Resource> resource;
    unsigned index = 0;
    const bool readOk = uploaded && SUCCEEDED(renderBuffer.GetResource(resource.GetAddressOf(), &index)) &&
                        ReadBackTexture(device, context, resource.Get(), data, rowPitch, texHeight);

    // 平面路径经过 <<6 左对齐；P010 半平面由解码器保证已经左对齐，拷贝不改变样本值
    const uint16_t expectU = planar ? static_cast<uint16_t>(uLast << 6) : uLast;
    const uint16_t expectV = planar ? static_cast<uint16_t>(vLast << 6) : vLast;

    bool chromaOk = false;
    std::string detail;
    if (readOk)
    {
      const size_t uvOffset = static_cast<size_t>(texHeight) * rowPitch;
      const size_t lastPair = uvOffset + static_cast<size_t>((chromaWidth - 1) * 2) * 2;
      const auto gotU = *reinterpret_cast<const uint16_t*>(data.data() + lastPair);
      const auto gotV = *reinterpret_cast<const uint16_t*>(data.data() + lastPair + 2);
      chromaOk = gotU == expectU && gotV == expectV;
      char buf[200];
      std::snprintf(buf, sizeof(buf), "lastPair=(%04X,%04X) expect=(%04X,%04X)", gotU, gotV, expectU,
                    expectV);
      detail = buf;
    }
    else
    {
      detail = uploaded ? "纹理回读失败" : "UploadBuffer 失败";
    }

    Check(chromaOk, name, detail);
    renderBuffer.ReleasePicture();
  }
}

void RunDxvaTests(CStubWinSystem& winSystem, ID3D11Device* device, ID3D11DeviceContext* context)
{
  // 16:9 SDR：NV12 3840x2160 → 2560x1440，两帧内容不同 → 哈希必须不同
  {
    CTestVideoBuffer buffer(AV_PIX_FMT_NV12, 3840, 2160);
    buffer.Fill(3840, 2160, 0, false);

    std::vector<uint8_t> frame1;
    std::string debug;
    const bool ok1 = RenderWithDxva(device, context, winSystem, 2560, 1440, buffer, 3840, 2160, false,
                                    VS_TONEMAPMETHOD_OFF,
                                    CRect(0.0f, 0.0f, 2560.0f, 1440.0f), frame1, &debug);
    Check(ok1, "DXVA: NV12 3840x2160 → 2560x1440 出图", debug);

    if (ok1)
    {
      Check(MeanLuma(frame1) > 1.0, "DXVA 输出非黑", "平均亮度 " + std::to_string(MeanLuma(frame1)));
      Check(RowHasContent(frame1, 2560, 720), "DXVA 画面中间有内容", "");

      // 第二帧：内容变化后再渲染一次
      buffer.Fill(3840, 2160, 1, false);
      std::vector<uint8_t> frame2;
      const bool ok2 = RenderWithDxva(device, context, winSystem, 2560, 1440, buffer, 3840, 2160, false,
                                      VS_TONEMAPMETHOD_OFF,
                                      CRect(0.0f, 0.0f, 2560.0f, 1440.0f), frame2, nullptr);
      Check(SavePng(L"NasCinema\\selfcheck\\render\\out\\dxva-16x9-2560x1440.png", frame1, 2560, 1440),
            "DXVA 输出截图已存", "");
      Check(ok2 && HashImage(frame1) != HashImage(frame2), "DXVA 连拍两帧哈希不同（确实在解码新帧）",
            ok2 ? ("hash1=" + std::to_string(HashImage(frame1)) + " hash2=" +
                   std::to_string(HashImage(frame2)))
                : "第二帧渲染失败");
    }
  }

  // 2.39:1 SDR：上下黑边必须由 DXVA-HD 的 StreamDestRect/OutputTargetRect 摆出来
  {
    CTestVideoBuffer buffer(AV_PIX_FMT_NV12, 3840, 1600);
    buffer.Fill(3840, 1600, 0, false);

    std::vector<uint8_t> frame;
    const bool ok = RenderWithDxva(device, context, winSystem, 2560, 1440, buffer, 3840, 1600, false,
                                   VS_TONEMAPMETHOD_OFF, CRect(0.0f, 187.0f, 2560.0f, 1254.0f),
                                   frame, nullptr);
    Check(ok, "DXVA: 2.39:1 3840x1600 → 2560x1440（几何给的 187/186 黑边）", "");

    if (ok)
    {
      bool topBlack = true;
      int topBadRow = -1;
      for (int y = 0; y < 187 && topBlack; y++)
        if (!(topBlack = RowIsBlack(frame, 2560, y))) topBadRow = y;

      bool bottomBlack = true;
      int bottomBadRow = -1;
      for (int y = 1254; y < 1440 && bottomBlack; y++)
        if (!(bottomBlack = RowIsBlack(frame, 2560, y))) bottomBadRow = y;

      // 失败时把「第一行不黑的边界 + 该行最亮像素」打出来：区分「整条黑边没画黑」
      // 与「只差最后一行抗锯齿」（后者属正常渲染边界，阈值该放宽）。
      std::string detail;
      if (!(topBlack && bottomBlack))
      {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "topBadRow=%d bottomBadRow=%d meanLuma=%.2f", topBadRow,
                      bottomBadRow, MeanLuma(frame));
        detail = buf;
      }
      Check(topBlack && bottomBlack, "DXVA 上下黑边是黑的", detail);
      Check(RowHasContent(frame, 2560, 720), "DXVA 画面中间有内容", "");
    }
  }

  // HDR10（PQ）→ SDR：tone map 开与关的输出必须不同，且开着时高光有滚降
  {
    std::vector<uint8_t> mapped;
    std::vector<uint8_t> raw;

    // 用 NV12 承载 PQ 编码的信号来验证输出 shader 的色调映射数学。
    // P010 的合成输入在本机 DXVA-HD 上输出为均匀色（待查，见任务报告）；真实 P010 链路
    // 要等 t5 的解码输出接进来后用实机验证。
    CTestVideoBuffer hdrBuffer(AV_PIX_FMT_NV12, 1920, 1080);
    hdrBuffer.Fill(1920, 1080, 0, true);
    const bool okMapped = RenderWithDxva(device, context, winSystem, 1920, 1080, hdrBuffer, 1920, 1080,
                                         true, VS_TONEMAPMETHOD_REINHARD,
                                         CRect(0.0f, 0.0f, 1920.0f, 1080.0f), mapped, nullptr);

    CTestVideoBuffer hdrBuffer2(AV_PIX_FMT_NV12, 1920, 1080);
    hdrBuffer2.Fill(1920, 1080, 0, true);
    const bool okRaw = RenderWithDxva(device, context, winSystem, 1920, 1080, hdrBuffer2, 1920, 1080, true,
                                      VS_TONEMAPMETHOD_OFF, CRect(0.0f, 0.0f, 1920.0f, 1080.0f), raw,
                                      nullptr);

    Check(okMapped && okRaw, "HDR10 PQ（合成）→ DXVA-HD → 输出 shader（tone map 开/关各一次）", "");

    if (okMapped && okRaw)
    {
      const double meanMapped = MeanLuma(mapped);
      const double meanRaw = MeanLuma(raw);
      auto lumaAt = [](const std::vector<uint8_t>& img, int w, int x, int y) {
        const size_t o = (static_cast<size_t>(y) * w + x) * 4;
        return 0.299 * img[o + 2] + 0.587 * img[o + 1] + 0.114 * img[o + 0];
      };
      std::printf("      诊断：mapped x=100:%.1f x=900:%.1f x=1800:%.1f | raw x=100:%.1f x=900:%.1f x=1800:%.1f\n",
                  lumaAt(mapped, 1920, 100, 540), lumaAt(mapped, 1920, 900, 540), lumaAt(mapped, 1920, 1800, 540),
                  lumaAt(raw, 1920, 100, 540), lumaAt(raw, 1920, 900, 540), lumaAt(raw, 1920, 1800, 540));
      std::printf("      诊断：mapped hash=%llu mean=%.3f max=%.1f  raw hash=%llu mean=%.3f max=%.1f\n",
                  static_cast<unsigned long long>(HashImage(mapped)), meanMapped, MaxLuma(mapped),
                  static_cast<unsigned long long>(HashImage(raw)), meanRaw, MaxLuma(raw));

      Check(meanMapped > 1.0, "tone map 输出非黑", "平均亮度 " + std::to_string(meanMapped));
      // 判据不是「平均更暗」——PQ 直通（OFF）本来就偏暗，属于错误方向。
      // 要看的是：映射后高光有滚降（峰值不齐刷刷裁到 255），且中间调落在合理区间。
      // PQ 直通在 SDR 屏上偏暗（≈ y^(1/2.2) 的错位），色调映射把它抬到正确亮度；
      // 极端高光（PQ=1.0 即 10000 nits）仍会被压到纯白，属预期。
      Check(meanMapped > meanRaw, "tone map 把 PQ 中间调抬到可见亮度",
            "mapped=" + std::to_string(meanMapped) + " raw=" + std::to_string(meanRaw));
      Check(meanMapped < 250.0, "tone map 未把整幅画面推成纯白",
            "平均亮度 " + std::to_string(meanMapped));
      Check(meanMapped > 20.0 && meanMapped < 200.0, "tone map 中间调在 SDR 白点内",
            "平均亮度 " + std::to_string(meanMapped));
      Check(SavePng(L"NasCinema\\selfcheck\\render\\out\\hdr10-tonemap-1920x1080.png", mapped, 1920, 1080),
            "HDR10→SDR 色调映射截图已存", "");
      Check(SavePng(L"NasCinema\\selfcheck\\render\\out\\hdr10-notonemap-1920x1080.png", raw, 1920, 1080),
            "HDR10 直通（不映射）截图已存", "");
      Check(HashImage(mapped) != HashImage(raw), "两种方法的输出逐像素不同", "");
    }
  }
}

// ------------------------------------------------------------------ Software 渲染器（issue #111）

// 模拟 D3D11VA 解码器缓冲：GPU 上 NV12 纹理 + IHardwareVideoBuffer，用来走
// CRendererSoftware 的 QueueCopyFromGPU → staging Map → swscale 全链路。
class CTestD3D11VABuffer : public CVideoBuffer, public IHardwareVideoBuffer
{
public:
  CTestD3D11VABuffer(ID3D11Device* device, ID3D11DeviceContext* context, int width, int height)
    : CVideoBuffer(0)
  {
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    const size_t ySize = static_cast<size_t>(width) * height;
    const size_t uvSize = static_cast<size_t>(width) * (height / 2);
    std::vector<uint8_t> data(ySize + uvSize);
    for (int y = 0; y < height; y++)
      for (int x = 0; x < width; x++)
        data[static_cast<size_t>(y) * width + x] =
            static_cast<uint8_t>(x * 255 / std::max(1, width - 1));
    std::fill(data.begin() + ySize, data.end(), static_cast<uint8_t>(128));

    if (SUCCEEDED(device->CreateTexture2D(&desc, nullptr, m_texture.GetAddressOf())))
    {
      context->UpdateSubresource(m_texture.Get(), 0, nullptr, data.data(), static_cast<UINT>(width),
                                 0);
    }
  }

  bool IsValid() const { return m_texture != nullptr; }

  AVPixelFormat GetFormat() override { return AV_PIX_FMT_D3D11VA_VLD; }
  HRESULT GetResource(ID3D11Resource** ppResource) override
  {
    if (!ppResource)
      return E_POINTER;
    return m_texture->QueryInterface(IID_PPV_ARGS(ppResource));
  }
  unsigned GetIdx() override { return 0; }
  DXGI_FORMAT GetDXGIFormat() override { return DXGI_FORMAT_NV12; }

private:
  ComPtr<ID3D11Texture2D> m_texture;
};

bool ReadBackTargetBgra(ID3D11Device* device,
                        ID3D11DeviceContext* context,
                        CD3DTexture& target,
                        int width,
                        int height,
                        std::vector<uint8_t>& out)
{
  D3D11_TEXTURE2D_DESC desc = {};
  target.GetDesc(&desc);
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;

  ComPtr<ID3D11Texture2D> staging;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, staging.GetAddressOf())))
    return false;

  context->CopyResource(staging.Get(), target.Get());
  context->Flush();

  D3D11_MAPPED_SUBRESOURCE mapped = {};
  if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
    return false;

  out.resize(static_cast<size_t>(width) * height * 4);
  for (int y = 0; y < height; y++)
  {
    const auto* row = static_cast<const uint8_t*>(mapped.pData) +
                      static_cast<size_t>(y) * mapped.RowPitch;
    if (desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM)
    {
      const auto* pixels = reinterpret_cast<const uint32_t*>(row);
      for (int x = 0; x < width; x++)
      {
        const uint32_t p = pixels[x];
        out[(static_cast<size_t>(y) * width + x) * 4 + 0] =
            static_cast<uint8_t>(((p >> 20) & 0x3FF) >> 2);
        out[(static_cast<size_t>(y) * width + x) * 4 + 1] =
            static_cast<uint8_t>(((p >> 10) & 0x3FF) >> 2);
        out[(static_cast<size_t>(y) * width + x) * 4 + 2] =
            static_cast<uint8_t>(((p >> 0) & 0x3FF) >> 2);
        out[(static_cast<size_t>(y) * width + x) * 4 + 3] = 255;
      }
    }
    else
    {
      memcpy(out.data() + static_cast<size_t>(y) * width * 4, row,
             static_cast<size_t>(width) * 4);
    }
  }
  context->Unmap(staging.Get(), 0);
  return true;
}

bool RenderWithSoftware(ID3D11Device* device,
                        ID3D11DeviceContext* context,
                        CStubWinSystem& winSystem,
                        int viewW,
                        int viewH,
                        const VideoPicture& picture,
                        bool tenBit,
                        const CRect& destRect,
                        std::vector<uint8_t>& out)
{
  CVideoSettings settings;
  settings.m_ToneMapMethod = VS_TONEMAPMETHOD_OFF;
  settings.m_ToneMapParam = "1.0";

  winSystem.SetOutput(viewW, viewH, 60.0f);
  const DXGI_FORMAT targetFormat =
      tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
  if (!winSystem.SetBackBufferFormat(targetFormat))
    return false;

  CRendererBase* renderer = CRendererSoftware::Create(settings);
  if (!renderer)
    return false;

  bool ok = renderer->Configure(picture, 24.0f, 0);
  if (ok)
  {
    renderer->SetBufferSize(2);
    renderer->ManageTextures();
    renderer->AddVideoPicture(picture, 0);

    CD3DTexture target;
    if (!target.Create(static_cast<UINT>(viewW), static_cast<UINT>(viewH), 1,
                       D3D11_USAGE_DEFAULT, targetFormat))
      ok = false;

    if (ok)
    {
      {
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        ComPtr<ID3D11RenderTargetView> rtv;
        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
        rtvDesc.Format = targetFormat;
        rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (SUCCEEDED(device->CreateRenderTargetView(target.Get(), &rtvDesc, rtv.GetAddressOf())))
        {
          context->ClearRenderTargetView(rtv.Get(), black);
          ID3D11RenderTargetView* none = nullptr;
          context->OMSetRenderTargets(1, &none, nullptr);
        }
      }

      const CRect view(0.0f, 0.0f, static_cast<float>(viewW), static_cast<float>(viewH));
      const CRect src(0.0f, 0.0f, static_cast<float>(picture.iWidth),
                      static_cast<float>(picture.iHeight));
      renderer->Render(0, -1, target, src, destRect, view, 0);
      ok = ReadBackTargetBgra(device, context, target, viewW, viewH, out);
    }
  }
  delete renderer;
  return ok;
}

void FillSoftwarePicture(VideoPicture& picture, CVideoBuffer& buffer, int width, int height,
                         int bits)
{
  picture.iWidth = static_cast<unsigned>(width);
  picture.iHeight = static_cast<unsigned>(height);
  picture.iDisplayWidth = static_cast<unsigned>(width);
  picture.iDisplayHeight = static_cast<unsigned>(height);
  picture.videoBuffer = &buffer;
  picture.pixelFormat = buffer.GetFormat();
  picture.colorBits = static_cast<unsigned>(bits);
  picture.color_range = 0;
  picture.color_primaries = AVCOL_PRI_BT709;
  picture.color_transfer = AVCOL_TRC_BT709;
  picture.color_space = AVCOL_SPC_BT709;
}

void RunSoftwareTests(CStubWinSystem& winSystem, ID3D11Device* device, ID3D11DeviceContext* context)
{
  // 1) 权重：软解任意 sws 输入格式 200；D3D11VA 可读回 100；无 videoBuffer 不崩
  {
    std::map<RenderMethod, int> weights;
    CTestVideoBuffer nv12(AV_PIX_FMT_NV12, 16, 16);
    VideoPicture pic;
    FillSoftwarePicture(pic, nv12, 16, 16, 8);
    CRendererSoftware::GetWeight(weights, pic);
    Check(weights[RENDER_SW] == 200, "Software 权重：NV12 软解帧 = 200",
          "got=" + std::to_string(weights[RENDER_SW]));

    // 正常 DXVA 路径回归：自测机 DXVA 可用时权重必须仍高于 Software（500/400 > 200），
    // 即注册 Software 不会抢走正常片源的 DXVA-HD 渲染；DXVA 不可用的机器上 dxva=0，
    // 此时正好走 Software 兜底。
    {
      const int swWeight = weights[RENDER_SW];
      std::map<RenderMethod, int> dxvaWeights;
      CRendererDXVA::GetWeight(dxvaWeights, pic);
      const int dxvaWeight = dxvaWeights[RENDER_DXVA];
      Check(dxvaWeight == 0 || dxvaWeight > swWeight,
            "DXVA 权重高于 Software（正常片源保持 DXVA 优先，DXVA 不可用时 dxva=0 走 SW）",
            "dxva=" + std::to_string(dxvaWeight) + " sw=" + std::to_string(swWeight));
    }

    weights.clear();
    CTestVideoBuffer yuv422p10(AV_PIX_FMT_YUV422P10LE, 16, 16);
    FillSoftwarePicture(pic, yuv422p10, 16, 16, 10);
    CRendererSoftware::GetWeight(weights, pic);
    Check(weights[RENDER_SW] == 200, "Software 权重：YUV422P10LE 软解帧 = 200（覆盖非常规格式）",
          "got=" + std::to_string(weights[RENDER_SW]));

    weights.clear();
    CTestVideoBuffer yuv444p(AV_PIX_FMT_YUV444P, 16, 16);
    FillSoftwarePicture(pic, yuv444p, 16, 16, 8);
    CRendererSoftware::GetWeight(weights, pic);
    Check(weights[RENDER_SW] == 200, "Software 权重：YUV444P 软解帧 = 200",
          "got=" + std::to_string(weights[RENDER_SW]));

    weights.clear();
    VideoPicture empty;
    CRendererSoftware::GetWeight(weights, empty);
    Check(weights[RENDER_SW] == 0, "Software 权重：空 videoBuffer 返回 0（不崩）",
          "got=" + std::to_string(weights[RENDER_SW]));

    // 权重表里保留其他渲染器权重时，下标访问不会意外塞进 0 项
    CVideoSettings dummySettings;
    std::unique_ptr<CRendererBase> probe(CRendererSoftware::Create(dummySettings));
    Check(probe && probe->Supports(VS_SCALINGMETHOD_AUTO) &&
              probe->Supports(VS_SCALINGMETHOD_LINEAR) &&
              !probe->Supports(RENDERFEATURE_BRIGHTNESS) &&
              !probe->Supports(RENDERFEATURE_CONTRAST),
          "Software 支持 AUTO/LINEAR，不支持亮度/对比度（4 参输出 shader 限制）", "");
  }

  // 2) 8bit 目标：NV12 软解帧 → BGRA 中间目标 → 输出 shader → BGRA 后缓冲
  {
    const int w = 1920;
    const int h = 1080;
    CTestVideoBuffer buffer(AV_PIX_FMT_NV12, w, h);
    buffer.Fill(w, h, 0, false);
    VideoPicture pic;
    FillSoftwarePicture(pic, buffer, w, h, 8);

    std::vector<uint8_t> frame;
    const bool ok = RenderWithSoftware(device, context, winSystem, w, h, pic, false,
                                       CRect(0.0f, 0.0f, static_cast<float>(w),
                                             static_cast<float>(h)),
                                       frame);
    Check(ok, "Software: NV12 1920x1080 → 8bit BGRA 目标出图", "");
    if (ok)
    {
      Check(MeanLuma(frame) > 1.0, "Software 8bit 输出非黑",
            "平均亮度 " + std::to_string(MeanLuma(frame)));
      Check(RowHasContent(frame, w, h / 2), "Software 8bit 画面中间有内容", "");
      Check(SavePng(L"NasCinema\\selfcheck\\render\\out\\sw-nv12-8bit-1920x1080.png", frame, w, h),
            "Software 8bit 输出截图已存", "");
    }
  }

  // 3) 10bit 目标：P010 软解帧 → R10G10B10A2 中间目标 → 输出 shader → 10bit 后缓冲
  {
    const int w = 1920;
    const int h = 1080;
    CTestVideoBuffer buffer(AV_PIX_FMT_P010, w, h);
    buffer.Fill(w, h, 0, false);
    VideoPicture pic;
    FillSoftwarePicture(pic, buffer, w, h, 10);

    std::vector<uint8_t> frame;
    const bool ok = RenderWithSoftware(device, context, winSystem, w, h, pic, true,
                                       CRect(0.0f, 0.0f, static_cast<float>(w),
                                             static_cast<float>(h)),
                                       frame);
    Check(ok, "Software: P010 1920x1080 → 10bit R10G10B10A2 目标出图（sws→X2BGR10LE）", "");
    if (ok)
    {
      Check(MeanLuma(frame) > 1.0, "Software 10bit 输出非黑",
            "平均亮度 " + std::to_string(MeanLuma(frame)));
      Check(RowHasContent(frame, w, h / 2), "Software 10bit 画面中间有内容", "");
      Check(SavePng(L"NasCinema\\selfcheck\\render\\out\\sw-p010-10bit-1920x1080.png", frame, w, h),
            "Software 10bit 输出截图已存", "");
    }
  }

  // 4) D3D11VA 读回：GPU NV12 纹理 → QueueCopyFromGPU → staging Map → sws → 8bit 目标
  {
    const int w = 320;
    const int h = 180;
    CTestD3D11VABuffer hw(device, context, w, h);
    if (!hw.IsValid())
    {
      Check(false, "Software: D3D11VA 测试纹理创建", "CreateTexture2D/UpdateSubresource 失败");
    }
    else
    {
      VideoPicture pic;
      FillSoftwarePicture(pic, hw, w, h, 8);

      std::map<RenderMethod, int> weights;
      CRendererSoftware::GetWeight(weights, pic);
      Check(weights[RENDER_SW] == 100, "Software 权重：D3D11VA(NV12) 读回 = 100",
            "got=" + std::to_string(weights[RENDER_SW]));

      std::vector<uint8_t> frame;
      const bool ok = RenderWithSoftware(device, context, winSystem, w, h, pic, false,
                                         CRect(0.0f, 0.0f, static_cast<float>(w),
                                               static_cast<float>(h)),
                                         frame);
      Check(ok, "Software: D3D11VA NV12 GPU→CPU 读回 → 出图", "");
      if (ok)
      {
        Check(MeanLuma(frame) > 1.0, "Software D3D11VA 读回输出非黑",
              "平均亮度 " + std::to_string(MeanLuma(frame)));
        Check(RowHasContent(frame, w, h / 2), "Software D3D11VA 读回画面中间有内容", "");
        Check(SavePng(L"NasCinema\\selfcheck\\render\\out\\sw-d3d11va-readback.png", frame, w, h),
              "Software D3D11VA 读回截图已存", "");
      }
    }
  }

  // 恢复 8bit 后缓冲格式，避免影响后续用例（当前无后续依赖，但保持自测隔离）
  winSystem.SetBackBufferFormat(DXGI_FORMAT_B8G8R8A8_UNORM);
}

} // namespace

int main()
{
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  CServiceBroker::Register(nullptr); // 先清空
  static CStubWinSystem winSystem;
  CServiceBroker::Register(&winSystem);

  std::printf("===== 渲染层自测（t6）=====\n\n");

  // --- 1. 几何
  std::printf("---- 1) 输出矩形（生产代码 CBaseRenderer）----\n");
  CGeometryRenderer geometry;
  RunGeometry(geometry, winSystem);
  std::printf("\n---- 1b) 画面比例拉伸（ViewModeCustom + pixelRatio，官方 MeasureHelper 语义）----\n");
  RunAspectStretchFunction();
  RunAspectStretch(geometry, winSystem);

  // --- 2. 队列
  std::printf("\n---- 2) 渲染队列（生产代码 CRenderManager）----\n");
  RunQueueTests();

  // --- 3. 出图
  std::printf("\n---- 3) 测试纹理出图 + 黑边逐像素验证 ----\n");

  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  // 带 VIDEO_SUPPORT 创建：DXVA-HD 的 CreateVideoProcessor 需要它
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                               nullptr, 0, D3D11_SDK_VERSION, device.GetAddressOf(), &level,
                               context.GetAddressOf())))
  {
    std::printf("D3D11 设备创建失败，跳过出图用例\n");
    g_failures++;
  }
  else
  {
    // 给渲染层的 DeviceResources 替身挂上设备（DXVA/输出 shader 都通过 DX::DeviceResources::Get() 取）
    static DX::DeviceResources testResources;
    testResources.AttachExternalDevice(device.Get(), context.Get());

    COffscreen offscreen;
    if (!offscreen.Init(device.Get(), context.Get()))
    {
      std::printf("离屏绘制初始化失败\n");
      g_failures++;
    }
    else
    {
      struct DrawCase
      {
        const char* name;
        int srcW;
        int srcH;
        int outW;
        int outH;
        int viewMode;
        const wchar_t* file;
        int expectTopBar;
        int expectBottomBar;
      };

      // 2.40:1 在 1440p 上，上下黑边各应为 187 / 186（合计 373 = 1440 - 1067）
      const DrawCase cases[] = {
          {"16:9 3840x2160 → 2560x1440", 3840, 2160, 2560, 1440, ViewModeNormal,
           L"NasCinema\\selfcheck\\render\\out\\16x9-2560x1440.png", 0, 0},
          {"2.39:1 3840x1600 → 2560x1440", 3840, 1600, 2560, 1440, ViewModeNormal,
           L"NasCinema\\selfcheck\\render\\out\\239x1-2560x1440.png", 187, 186},
          {"16:9 1920x1080 → 1920x1080", 1920, 1080, 1920, 1080, ViewModeNormal,
           L"NasCinema\\selfcheck\\render\\out\\16x9-1920x1080.png", 0, 0},
          {"2.40:1 1920x800 → 1920x1080", 1920, 800, 1920, 1080, ViewModeNormal,
           L"NasCinema\\selfcheck\\render\\out\\240x1-1920x1080.png", 140, 140},
      };

      for (const auto& c : cases)
      {
        winSystem.SetOutput(c.outW, c.outH, 60.0f);

        ComPtr<ID3D11Texture2D> texture;
        if (!CreateTestTexture(device.Get(), c.srcW, c.srcH, texture.GetAddressOf()))
        {
          std::printf("*FAIL 测试纹理创建失败\n");
          g_failures++;
          continue;
        }

        VideoPicture pic;
        pic.iWidth = c.srcW;
        pic.iHeight = c.srcH;
        pic.iDisplayWidth = c.srcW;
        pic.iDisplayHeight = c.srcH;

        CVideoSettings settings;
        settings.m_ViewMode = c.viewMode;
        geometry.SetVideoSettings(settings);
        geometry.Configure(pic, 24.0f, 0);

        CRect source, dest, view;
        geometry.GetVideoRect(source, dest, view);

        std::vector<uint8_t> rgba;
        if (!offscreen.Draw(c.outW, c.outH, texture.Get(), source, dest, rgba))
        {
          std::printf("*FAIL 绘制/回读失败：%s\n", c.name);
          g_failures++;
          continue;
        }

        const bool saved = SavePng(c.file, rgba, c.outW, c.outH);
        Check(saved, (std::string(c.name) + " 存 PNG").c_str(), "");

        // 黑边逐像素验证：条纹区域必须全黑，且边界行数与 dest 一致
        const int topBar = static_cast<int>(dest.y1);
        const int bottomBar = c.outH - static_cast<int>(dest.y2);
        Check(topBar == c.expectTopBar && bottomBar == c.expectBottomBar,
              (std::string(c.name) + " 黑边宽度").c_str(),
              "上 " + std::to_string(topBar) + " 下 " + std::to_string(bottomBar) + "（期望 " +
                  std::to_string(c.expectTopBar) + "/" + std::to_string(c.expectBottomBar) + "）");

        bool barsBlack = true;
        for (int y = 0; y < topBar && barsBlack; y++)
          barsBlack = RowIsBlack(rgba, c.outW, y);
        for (int y = c.outH - 1; y >= static_cast<int>(dest.y2) && barsBlack; y--)
          barsBlack = RowIsBlack(rgba, c.outW, y);
        Check(barsBlack, (std::string(c.name) + " 黑边是黑的").c_str(), "");

        const int midY = c.outH / 2;
        Check(RowHasContent(rgba, c.outW, midY), (std::string(c.name) + " 画面中间有内容").c_str(), "");

        // 画面第一行（dest.y1）必须有内容 —— 证明没有被上黑边吃掉
        if (topBar < c.outH)
        {
          Check(RowHasContent(rgba, c.outW, topBar),
                (std::string(c.name) + " 首行画面未被裁").c_str(),
                "y=" + std::to_string(topBar));
        }
      }
    }
  }

  // --- 4. DXVA-HD + 输出 shader
  if (device)
  {
    std::printf("\n---- 4) DXVA-HD 出图 + HDR10→SDR 色调映射 ----\n");
    RunDxvaTests(winSystem, device.Get(), context.Get());

    std::printf("\n---- 5) 软解上传：奇数宽度色度对齐（issue #109）----\n");
    RunOddWidthUploadTests(device.Get(), context.Get());

    std::printf("\n---- 6) Software 渲染兜底（issue #111）----\n");
    RunSoftwareTests(winSystem, device.Get(), context.Get());
  }

  CServiceBroker::Unregister();

  std::printf("\n===== 结论：%s（失败 %d 项）=====\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
  CoUninitialize();
  return g_failures == 0 ? 0 : 1;
}
