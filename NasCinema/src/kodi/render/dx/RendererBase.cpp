// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）VideoRenderers/windows/RendererBase.cpp。
// 补丁见头文件；本文件另含 COutputShader 的最小实现（补丁 3）。

#include "kodi/render/dx/RendererBase.h"

#include "kodi/render/BaseRenderer.h" // NUM_BUFFERS

#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/render/dx/DecoderBuffer.h"
#include "kodi/render/dx/DeviceResources.h"
#include "kodi/render/dx/DirectXHelper.h"
#include "kodi/render/dx/DolbyVisionEffect.h"
#include "kodi/render/dx/RenderContext.h"
#include "kodi/render/WinSystem.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

using namespace Microsoft::WRL;

namespace
{
// ---- #143：Dolby Vision 辅助（22.0rc2 RendererBase.cpp:31-50 / RendererShaders.cpp:26-62）----

// 22.0rc2 RendererBase.cpp:31-40：allowedhdrformats 含 DOLBY_VISION && 显示能力支持 DV。
// 本仓无 Kodi 设置框架：用进程级「图像显示」四档（0 自动 / 1 SDR / 2 HDR / 3 杜比视界）等价——
// 自动与杜比视界档允许 DV（是否真启用仍由显示能力 SupportsDolbyVision 决定），SDR/HDR 档不启用。
bool CanRenderDolbyVision()
{
  const int mode = GetVideoDisplayMode();
  if (mode != 0 && mode != 3)
    return false;

  auto* winSystem = DX::Windowing();
  return winSystem && winSystem->GetDisplayHDRCapabilities().SupportsDolbyVision();
}

// 22.0rc2 RendererBase.cpp:42-50：没有 DV 输出时，DV 流按它的基底层（HDR10/SDR）对待
bool IsHdrStream(const VideoPicture& picture, bool canRenderDolbyVision)
{
  if (picture.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION && canRenderDolbyVision)
    return true;

  return picture.color_primaries == AVCOL_PRI_BT2020 &&
         (picture.color_transfer == AVCOL_TRC_SMPTE2084 ||
          picture.color_transfer == AVCOL_TRC_ARIB_STD_B67);
}

// 22.0rc2 RendererShaders.cpp:34-37：effect 能吃的输入格式（解码器纹理或软解 YUV420P10）
bool IsDolbyVisionEffectFormat(AVPixelFormat format)
{
  return format == AV_PIX_FMT_D3D11VA_VLD || format == AV_PIX_FMT_YUV420P10;
}

// 22.0rc2 RendererShaders.cpp:39-56
CDolbyVisionEffect::StreamInfo GetStreamInfo(const DoviRpu& rpu,
                                             AVColorSpace colorSpace,
                                             AVColorTransferCharacteristic colorTransfer,
                                             bool fullRange,
                                             bool hasDisplayMetadata,
                                             const AVMasteringDisplayMetadata& displayMetadata)
{
  CDolbyVisionEffect::StreamInfo stream;
  stream.profile = rpu.profile;
  stream.compatibilityId = rpu.compatibilityId;
  stream.colorSpace = colorSpace;
  stream.colorTransfer = colorTransfer;
  stream.fullRange = fullRange;
  if (hasDisplayMetadata && displayMetadata.has_luminance)
    stream.maxMasteringLuminance =
        static_cast<unsigned>(std::lround(av_q2d(displayMetadata.max_luminance)));
  return stream;
}

// 22.0rc2 RendererShaders.cpp:58-66
std::unique_ptr<CDolbyVisionEffect> OpenEffect(bool hdr,
                                               float fps,
                                               const CDolbyVisionEffect::StreamInfo& stream)
{
  auto effect = std::make_unique<CDolbyVisionEffect>();
  if (!effect->Open(hdr, fps, stream))
    return nullptr;
  return effect;
}

// 上游 RendererShaders.cpp:341 的 convert_yuv420_p01x（platform/win32/utils/memcpy_sse2.h:316）
// 标量等价（SSE2 版未移植；与 RendererDXVA.cpp 的上传实现同逻辑）。bpp=10：P010 左对齐 << (16-10)。
void ConvertYuv420P01x(const uint8_t* const src[],
                       const int srcStride[],
                       int height,
                       int width,
                       uint8_t* const dst[],
                       const int dstStride[],
                       uint8_t bpp)
{
  const uint8_t shift = static_cast<uint8_t>(16 - bpp);

  // Luma（上游 copy_plane(src[0], srcStride[0], height, width, dst[0], dstStride[0], bpp)）
  {
    size_t samples = static_cast<size_t>(width);
    if (srcStride[0] > 0)
      samples = std::min(samples, static_cast<size_t>(srcStride[0]) / 2);
    if (dstStride[0] > 0)
      samples = std::min(samples, static_cast<size_t>(dstStride[0]) / 2);
    for (int y = 0; y < height; y++)
    {
      const uint16_t* s =
          reinterpret_cast<const uint16_t*>(src[0] + static_cast<size_t>(y) * srcStride[0]);
      uint16_t* d =
          reinterpret_cast<uint16_t*>(dst[0] + static_cast<size_t>(y) * dstStride[0]);
      for (size_t x = 0; x < samples; x++)
        d[x] = static_cast<uint16_t>(s[x] << shift);
    }
  }

  // Chroma（上游 convert_yuv420_p01x_chrome：U/V 交织进 dst[1]）
  {
    const size_t chromaWidth = static_cast<size_t>((width + 1) >> 1);
    const size_t chromaHeight = static_cast<size_t>((height + 1) >> 1);
    size_t samples = chromaWidth;
    if (srcStride[1] > 0)
      samples = std::min(samples, static_cast<size_t>(srcStride[1]) / 2);
    if (srcStride[2] > 0)
      samples = std::min(samples, static_cast<size_t>(srcStride[2]) / 2);
    if (dstStride[1] > 0)
      samples = std::min(samples, static_cast<size_t>(dstStride[1]) / 4);
    for (size_t y = 0; y < chromaHeight; y++)
    {
      const uint16_t* u =
          reinterpret_cast<const uint16_t*>(src[1] + static_cast<size_t>(y) * srcStride[1]);
      const uint16_t* v =
          reinterpret_cast<const uint16_t*>(src[2] + static_cast<size_t>(y) * srcStride[2]);
      uint16_t* out =
          reinterpret_cast<uint16_t*>(dst[1] + static_cast<size_t>(y) * dstStride[1]);
      for (size_t x = 0; x < samples; x++)
      {
        out[x * 2] = static_cast<uint16_t>(u[x] << shift);
        out[x * 2 + 1] = static_cast<uint16_t>(v[x] << shift);
      }
    }
  }
}
} // namespace

// ---------------------------------------------------------------- CRenderBuffer

void CRenderBuffer::AppendPicture(const VideoPicture& picture)
{
  videoBuffer = picture.videoBuffer;
  if (videoBuffer)
    videoBuffer->Acquire();

  pictureFlags = picture.iFlags;
  m_originalPrimaries = picture.m_originalColorPrimaries;
  primaries = picture.color_primaries;
  color_space = picture.color_space;
  color_transfer = picture.color_transfer;
  hdrType = picture.hdrType;
  full_range = picture.color_range == 1;
  bits = picture.colorBits;
  stereoMode = picture.stereoMode;
  pixelFormat = picture.pixelFormat;
  doviRpu = picture.doviRpu;

  hasDisplayMetadata = picture.hasDisplayMetadata;
  displayMetadata = picture.displayMetadata;
  lightMetadata = picture.lightMetadata;
  hasLightMetadata = picture.hasLightMetadata && picture.lightMetadata.MaxCLL;
  if (hasDisplayMetadata && displayMetadata.has_luminance && !displayMetadata.max_luminance.num)
    displayMetadata.has_luminance = 0;
}

void CRenderBuffer::ReleasePicture()
{
  if (videoBuffer)
    videoBuffer->Release();
  videoBuffer = nullptr;
  doviRpu.reset();
  m_bLoaded = false;
}

CRenderBuffer::CRenderBuffer(AVPixelFormat av_pix_format, unsigned width, unsigned height)
  : av_format(av_pix_format), m_width(width), m_height(height), m_widthTex(width), m_heightTex(height)
{
}

HRESULT CRenderBuffer::GetResource(ID3D11Resource** ppResource, unsigned* index) const
{
  if (!ppResource || !index)
    return E_POINTER;

  // 具体解码缓冲（DXVA::CVideoBuffer，含 GetResource/GetIdx）在 codec 模块，
  // 由 RendererDXVA 的缓冲子类实现（补丁 4）。
  return E_NOT_SET;
}

void CRenderBuffer::QueueCopyFromGPU()
{
  if (!videoBuffer)
    return;

  unsigned index = 0;
  ComPtr<ID3D11Resource> resource;
  const HRESULT hr = GetResource(&resource, &index);
  if (FAILED(hr))
  {
    CLog::LogF(LOGERROR, "unable to open d3d11va resource.");
    return;
  }

  auto* resources = DX::DeviceResources::Get();
  if (!resources || !resources->GetD3DDevice())
    return;

  if (!m_staging)
  {
    ComPtr<ID3D11Texture2D> surface;
    if (SUCCEEDED(resource.As(&surface)))
    {
      D3D11_TEXTURE2D_DESC tDesc = {};
      surface->GetDesc(&tDesc);

      CD3D11_TEXTURE2D_DESC sDesc(tDesc);
      sDesc.ArraySize = 1;
      sDesc.Usage = D3D11_USAGE_STAGING;
      sDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      sDesc.BindFlags = 0;
      sDesc.MiscFlags = 0;

      if (SUCCEEDED(resources->GetD3DDevice()->CreateTexture2D(&sDesc, nullptr, m_staging.GetAddressOf())))
        m_sDesc = sDesc;
      else
        CLog::LogF(LOGERROR, "unable to create texture {}", DX::DXGIFormatToString(sDesc.Format));
    }
  }

  if (m_staging)
  {
    // 排队从解码纹理拷到 staging，真正读取在渲染前做
    resources->GetD3DContext()->CopySubresourceRegion(m_staging.Get(), D3D11CalcSubresource(0, 0, 1), 0, 0, 0,
                                                     resource.Get(), D3D11CalcSubresource(0, index, 1),
                                                     nullptr);
    m_bPending = true;
  }
}

// ---------------------------------------------------------------- CRendererBase

CRendererBase::CRendererBase(CVideoSettings& videoSettings) : m_videoSettings(videoSettings)
{
}

CRendererBase::~CRendererBase()
{
  auto* winSystem = DX::Windowing();

  // #143（22.0rc2 RendererBase.cpp:173-176）：停播时若仍在 Dolby Vision 输出，先切回原 HDR 状态。
  // （上游此处会走 SetDolbyVisionOutput(false) 的显示模式切换；仅 m_DolbyVisionOutput 为真才触发。）
  if (winSystem && m_DolbyVisionOutput)
    winSystem->SetDolbyVisionOutput(false);

  // 播放结束把 Windows 的 HDR 状态恢复成进入播放前的样子。AutoSwitchHDR 关闭时
  // 交换链不会被重建，所以只需要把色空间设回去。
  // t53：析构里不做同步的显示模式切换 —— ToggleHDR 要枚举模式并等异步操作（上限 10 s），
  // 压在 dtor 里会拖住关流/退出。这里只设交换链色空间（纯 DXGI 调用，不阻塞），
  // 也不会留下未配对的 SetAlteringWindow。恢复显示模式改到「停止播放」路径（Phase 2）。
  // 待验证：应用退出后系统是否自行恢复显示模式（接 HDR 屏那轮观察一次）。
  if (winSystem)
  {
    if (m_AutoSwitchHDR && m_initialHdrEnabled != winSystem->IsHDROutput())
    {
      CLog::LogF(LOGINFO,
                 "播放结束：保持当前显示模式（不在析构里同步切 HDR，避免阻塞退出）；"
                 "色空间恢复为 {}",
                 m_initialHdrEnabled ? "HDR10/PQ" : "SDR/G22");
    }

    if (winSystem->IsHDROutput())
      winSystem->SetHdrColorSpace(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    else
      winSystem->SetHdrColorSpace(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
  }

  Flush(false);
}

CRenderInfo CRendererBase::GetRenderInfo()
{
  CRenderInfo info;
  info.formats = {
      AV_PIX_FMT_D3D11VA_VLD, AV_PIX_FMT_NV12,  AV_PIX_FMT_P010,     AV_PIX_FMT_P016,
      AV_PIX_FMT_YUV420P,     AV_PIX_FMT_YUV420P10, AV_PIX_FMT_YUV420P16,
  };
  info.max_buffer_size = NUM_BUFFERS;
  return info;
}

bool CRendererBase::Configure(const VideoPicture& picture, float fps, unsigned orientation)
{
  m_iNumBuffers = 0;
  m_iBufferIndex = 0;

  m_sourceWidth = picture.iWidth;
  m_sourceHeight = picture.iHeight;
  m_fps = fps;
  m_renderOrientation = orientation;

  auto* winSystem = DX::Windowing();
  if (!winSystem)
  {
    CLog::LogF(LOGERROR, "CRendererBase::Configure - 窗口系统未注册");
    return false;
  }

  std::tie(m_useDithering, m_ditherDepth) = winSystem->GetDitherSettings();
  // 22.0：DX 还不支持自动抖动，0 当作 8bit（旧默认值）
  if (m_ditherDepth == 0)
    m_ditherDepth = 8;

  m_lastHdr10 = {};
  m_HdrType = HDR_TYPE::HDR_INVALID;
  m_useHLGtoPQ = false;
  m_forceSdr = (GetVideoDisplayMode() == 1);
  m_AutoSwitchHDR = !m_forceSdr && winSystem->IsHDRDisplaySettingEnabled();
  m_hdrToggleAttempted = false;
  // 22.0rc2 RendererBase.cpp:228-238：DV 能力探测只在 Configure 做（枚举 HDMI 显示模式太慢）
  m_canRenderDolbyVision = CanRenderDolbyVision();

  if (m_forceSdr)
  {
    // issue #130 图像显示=SDR：不向 HDR 切换。若当前输出仍是 HDR（系统 HDR 或上一会话
    // 残留），先切回 SDR 输出，否则 HDR 光栅上画 SDR 会偏色。
    m_initialHdrEnabled = winSystem->IsHDROutput();
    if (m_initialHdrEnabled)
    {
      m_hdrToggleAttempted = true;
      if (winSystem->ToggleHDR() == HDR_STATUS::HDR_TOGGLE_FAILED || winSystem->IsHDROutput())
      {
        // 显示模式切不回 SDR（桌面 UWP 没有 HdmiDisplayInformation、Xbox 找不到同分辨率
        // 非 2084 模式）：按普通 SDR 分支的做法把交换链色空间设回 G22，SDR 像素与输出
        // 色空间一致；G22 也设不进去就退回自动路径，不能在 PQ 输出上继续强制 SDR（评审发现 1）。
        winSystem->SetHdrColorSpace(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        if (winSystem->IsTransferPQ())
        {
          m_forceSdr = false;
          m_AutoSwitchHDR = winSystem->IsHDRDisplaySettingEnabled();
          // 同一会话内让 IntendToRenderAsHDR 也按自动档判断（下次重开/进会话由 UI 重发用户偏好）。
          ::SetVideoDisplayMode(0);
          CLog::LogF(LOGWARNING, "图像显示=SDR：关闭 HDR 输出失败且色空间回退 G22 未生效，退回自动路径");
        }
        else
        {
          CLog::LogF(LOGWARNING, "图像显示=SDR：关闭 HDR 输出失败，色空间回退 G22 后继续按 SDR 渲染");
        }
      }
    }
    if (m_forceSdr)
      CLog::LogF(LOGINFO, "图像显示=SDR：强制 SDR 输出（不切 HDR）");
  }
  // 只有「系统支持 HDR 且设置里允许自动切换」时才动显示模式
  else if (m_AutoSwitchHDR)
  {
    m_initialHdrEnabled = winSystem->IsHDROutput();
    CLog::LogF(LOGDEBUG, "Storing Windows HDR state: {}", m_initialHdrEnabled ? "ON" : "OFF");

    const bool streamIsHDR = IsHdrStream(picture, m_canRenderDolbyVision);

    if (streamIsHDR != winSystem->IsHDROutput())
    {
      // t53：一台显示器只试一次，失败就永久退出自动切换（IsHDRDisplaySettingEnabled 为 false
      // 时根本不会进来），让 CheckVideoParameters 走 SDR + tone mapping。
      m_hdrToggleAttempted = true;
      if (winSystem->ToggleHDR() == HDR_STATUS::HDR_TOGGLE_FAILED)
      {
        m_AutoSwitchHDR = false;
        CLog::LogF(LOGWARNING, "HDR 切换失败，保持 SDR 输出（HDR 片源走输出 shader 的 tone mapping）");
      }
    }
  }

  // #143（22.0rc2 RendererShaders.cpp:158-182）：Dolby Vision effect 初始化。
  // 本仓没有 RendererShaders，这段原本在 CRendererShaders::Configure（__super::Configure 之后），
  // 现在放在基类 Configure 末尾 —— 子类 Configure 随后建立中间目标时用 CurrentIntermediateFormat()。
  m_dvEffect.reset();
  m_dvOutput = nullptr;
  m_dvFrameIdx = UINT64_MAX;
  m_dvUpload.Release();
  m_dolbyVisionEffect =
      picture.videoBuffer && picture.doviRpu &&
      IsDolbyVisionEffectFormat(picture.videoBuffer->GetFormat());
  if (m_dolbyVisionEffect)
  {
    // opened before the first ProcessHDR(), which only switches to Dolby Vision output for a
    // working effect
    m_dvEffect = OpenEffect(IntendToRenderAsHDR(picture), m_fps,
                            GetStreamInfo(*picture.doviRpu, picture.color_space,
                                          picture.color_transfer, picture.color_range == 1,
                                          picture.hasDisplayMetadata, picture.displayMetadata));
    m_dvEffectDolbyVisionOutput = m_DolbyVisionOutput;
    if (!m_dvEffect)
      DisableDolbyVisionEffect("Unable to open the Dolby Vision effect");
  }

  return true;
}

void CRendererBase::AddVideoPicture(const VideoPicture& picture, int index)
{
  auto it = m_renderBuffers.find(index);
  if (it != m_renderBuffers.end() && it->second)
  {
    it->second->AppendPicture(picture);
    it->second->frameIdx = m_frameIdx;
    m_frameIdx += 2;
  }
}

void CRendererBase::Render(int index,
                           int index2,
                           CD3DTexture& target,
                           const CRect& sourceRect,
                           const CRect& destRect,
                           const CRect& viewRect,
                           unsigned flags)
{
  m_iBufferIndex = index;
  ManageTextures();
  Render(target, sourceRect, destRect, viewRect, flags);
}

void CRendererBase::Render(CD3DTexture& target,
                           const CRect& sourceRect,
                           const CRect& destRect,
                           const CRect& viewRect,
                           unsigned flags)
{
  if (m_iNumBuffers == 0)
    return;

  auto it = m_renderBuffers.find(m_iBufferIndex);
  if (it == m_renderBuffers.end() || !it->second)
    return;

  CRenderBuffer* buf = it->second;
  if (!buf->IsLoaded())
  {
    if (!buf->UploadBuffer())
      return;
  }

  ProcessHDR(buf);

  // R6：m_viewWidth/Height 必须在渲染前更新（中间目标随后在 CheckVideoParameters 里重建），
  // 顺序反了会有一帧用旧尺寸渲染 → 画面拉丝。
  if (m_viewWidth != static_cast<unsigned>(viewRect.Width()) ||
      m_viewHeight != static_cast<unsigned>(viewRect.Height()))
  {
    m_viewWidth = static_cast<unsigned>(viewRect.Width());
    m_viewHeight = static_cast<unsigned>(viewRect.Height());

    OnViewSizeChanged();
  }

  CheckVideoParameters();

  // 元数据/参数先给 shader，再建它 —— Create 里要打一行「toneMap 开/关/方法/峰值亮度」，
  // 那一行要带上真实峰值（t11 的 V3 比对基准）。
  if (m_outputShader)
  {
    m_outputShader->SetDisplayMetadata(buf->hasDisplayMetadata, buf->displayMetadata,
                                       buf->hasLightMetadata, buf->lightMetadata);
    // 契约里 m_ToneMapParam 是字符串（Kodi 是 float），这里解析；空/非法用 1.0（Kodi 默认）
    const float toneMapParam = ParseToneMapParam(m_videoSettings.m_ToneMapParam);
    m_outputShader->SetToneMapParam(static_cast<ETONEMAPMETHOD>(m_toneMapMethod), toneMapParam);
  }

  UpdateVideoFilters();

  CPoint dest[4];
  CRect source = sourceRect;      // 可能被 RenderImpl 改（裁剪）
  CRect(destRect).GetQuad(&dest[0]);  // 可能被 RenderImpl 改（旋转）

  // #143（22.0rc2 RendererShaders.cpp:208-214）：DV 帧先走系统 DV effect，成功则把 effect
  // 输出的 display-referred RGB 直接拷进中间目标并跳过 RenderImpl；否则走常规渲染路径。
  if (RenderDolbyVision(m_IntermediateTarget, buf))
  {
    // 上游：DV 路径无 HQ scaler（本仓恒无）→ 直接旋转四边形（等价 RendererShaders :211）
    ReorderDrawPoints(CRect(dest[0].x, dest[0].y, dest[2].x, dest[2].y), dest);
  }
  else
  {
    RenderImpl(m_IntermediateTarget, source, dest, flags);
  }

  FinalOutput(m_IntermediateTarget, target, source, dest);

  auto* winSystem = DX::Windowing();
  if (winSystem)
  {
    winSystem->RestoreViewPort();
    winSystem->ApplyStateBlock();
  }
}

void CRendererBase::FinalOutput(CD3DTexture& source,
                               CD3DTexture& target,
                               const CRect& src,
                               const CPoint (&destPoints)[4])
{
  if (m_outputShader)
  {
    m_outputShader->Render(source, src, destPoints, target);
    return;
  }

  // m_outputShader 缺失 = 中间目标到不了后缓冲，这是整屏黑的直接原因，必须可见（第八类）。
  // 1 Hz 节流，避免每帧刷屏。
  const auto now = std::chrono::steady_clock::now();
  if (m_lastOutputMissingLog.time_since_epoch().count() == 0 ||
      now - m_lastOutputMissingLog >= std::chrono::seconds(1))
  {
    m_lastOutputMissingLog = now;
    CLog::LogF(LOGERROR, "FinalOutput: output shader 缺失，本帧不上屏（画面会黑）");
  }
}

void CRendererBase::ManageTextures()
{
  if (m_iNumBuffers < m_iBuffersRequired)
  {
    for (int i = m_iNumBuffers; i < m_iBuffersRequired; i++)
      CreateRenderBuffer(i);

    m_iNumBuffers = m_iBuffersRequired;
  }
  else if (m_iNumBuffers > m_iBuffersRequired)
  {
    // 多了就删 —— 「主动回收」的落点，不能改成只增不减
    for (int i = m_iNumBuffers - 1; i >= m_iBuffersRequired; i--)
      DeleteRenderBuffer(i);

    m_iNumBuffers = m_iBuffersRequired;
    if (m_iNumBuffers > 0)
      m_iBufferIndex = m_iBufferIndex % m_iNumBuffers;
  }
}

int CRendererBase::NextBuffer() const
{
  if (m_iNumBuffers)
    return (m_iBufferIndex + 1) % m_iNumBuffers;
  return -1;
}

void CRendererBase::ReleaseBuffer(int idx)
{
  auto it = m_renderBuffers.find(idx);
  if (it != m_renderBuffers.end() && it->second)
    it->second->ReleasePicture();
}

bool CRendererBase::Flush(bool saveBuffers)
{
  if (!saveBuffers)
  {
    // seek / 分辨率变化后全部销毁，避免带着旧分辨率/旧格式的纹理
    for (int i = 0; i < NUM_BUFFERS; i++)
      DeleteRenderBuffer(i);

    m_iBufferIndex = 0;
    m_iNumBuffers = 0;
  }
  return true;
}

bool CRendererBase::CreateRenderBuffer(int index)
{
  m_renderBuffers.insert(std::make_pair(index, CreateBuffer()));
  return true;
}

void CRendererBase::DeleteRenderBuffer(int index)
{
  auto it = m_renderBuffers.find(index);
  if (it != m_renderBuffers.end())
  {
    delete it->second;
    m_renderBuffers.erase(it);
  }
}

bool CRendererBase::CreateIntermediateTarget(unsigned width,
                                            unsigned height,
                                            bool dynamic,
                                            DXGI_FORMAT format)
{
  auto* winSystem = DX::Windowing();
  if (!winSystem)
    return false;

  if (format == DXGI_FORMAT_UNKNOWN)
    format = winSystem->GetBackBuffer().GetFormat();

  // 尺寸与格式都没变就复用（中间目标恰好 1 张）
  if (m_IntermediateTarget.Get() && m_IntermediateTarget.GetFormat() == format &&
      m_IntermediateTarget.GetWidth() == width && m_IntermediateTarget.GetHeight() == height)
    return true;

  if (m_IntermediateTarget.Get())
    m_IntermediateTarget.Release();

  // 与 kodi.log 对行的一行
  CLog::LogF(LOGDEBUG, "creating intermediate target {}x{} format {}.", width, height,
             DX::DXGIFormatToString(format));

  if (!m_IntermediateTarget.Create(width, height, 1,
                                   dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT, format))
  {
    CLog::LogF(LOGERROR, "intermediate target creation failed.");
    return false;
  }
  return true;
}

// 与 CBaseRenderer::ReorderDrawPoints 同源（这里按 m_renderOrientation 旋转四边形）
void CRendererBase::ReorderDrawPoints(const CRect& destRect, CPoint (&rotatedPoints)[4]) const
{
  float origMat[4][2] = {{destRect.x1, destRect.y1},
                         {destRect.x2, destRect.y1},
                         {destRect.x2, destRect.y2},
                         {destRect.x1, destRect.y2}};

  const int pointOffset = static_cast<int>(m_renderOrientation / 90);

  for (int destIdx = 0, srcIdx = pointOffset; destIdx < 4; destIdx++)
  {
    rotatedPoints[destIdx].x = origMat[srcIdx][0];
    rotatedPoints[destIdx].y = origMat[srcIdx][1];

    srcIdx++;
    srcIdx = srcIdx % 4;
  }
}

void CRendererBase::UpdateVideoFilters()
{
  if (!m_outputShader)
  {
    m_outputShader = std::make_shared<COutputShader>();
    if (!m_outputShader->Create(m_useDithering, m_ditherDepth, m_toneMapping,
                                static_cast<ETONEMAPMETHOD>(m_toneMapMethod), m_useHLGtoPQ))
    {
      // 必须是 ERROR：Create 失败 → FinalOutput 什么都不画 → 整屏黑（ 第八类：
      // 静默失败会让「画面停在上一帧」被误判成解码/时钟问题）。INFO 级下主机看不到 DEBUG。
      CLog::LogF(LOGERROR,
                 "unable to create output shader —— 本帧起 FinalOutput 无输出，画面会全黑"
                 "（检查 shader 字节码与设备特性等级）");
      m_outputShader.reset();
    }
  }
}

// CVideoSettings::m_ToneMapParam 在契约里是 std::string（Kodi 是 float）。
// 空串或解析失败都用 Kodi 的默认 1.0，避免把 tonemap 参数变成 0 导致画面全黑。
float CRendererBase::ParseToneMapParam(const std::string& param)
{
  if (param.empty())
    return 1.0f;

  char* end = nullptr;
  const float value = std::strtof(param.c_str(), &end);
  if (end == param.c_str() || !(value > 0.0f))
    return 1.0f;
  return value;
}

void CRendererBase::CheckVideoParameters()
{
  auto it = m_renderBuffers.find(m_iBufferIndex);
  if (it == m_renderBuffers.end() || !it->second)
    return;
  CRenderBuffer* buf = it->second;

  const int method = m_videoSettings.m_ToneMapMethod;
  const bool isHDRPQ = (buf->color_transfer == AVCOL_TRC_SMPTE2084 && buf->primaries == AVCOL_PRI_BT2020);
  // 22.0rc2 RendererBase.cpp:504：DV effect 输出已是 display-referred，不能再做 tone mapping
  const bool toneMap = (isHDRPQ && m_HdrType == HDR_TYPE::HDR_NONE_SDR && method != 0 && !m_dolbyVisionEffect);
  const bool hlg = (m_HdrType == HDR_TYPE::HDR_HLG);
  // 上游另有 `cms = m_colorManager->IsEnabled() && !m_dolbyVisionEffect`（:510）；本仓 CMS 未移植
  //（m_cmsOn 恒 false），故不参与判定。

  if (toneMap != m_toneMapping || hlg != m_useHLGtoPQ || method != m_toneMapMethod)
  {
    m_toneMapping = toneMap;
    m_useHLGtoPQ = hlg;
    m_toneMapMethod = method;

    m_outputShader.reset();
    OnOutputReset();
  }
}

DXGI_FORMAT CRendererBase::GetDXGIFormat(const VideoPicture& picture)
{
  // D3D11VA 缓冲的 DXGI 格式由解码器给出；软解走 AVFormat 分支（GetAVFormat）
  if (picture.videoBuffer && picture.videoBuffer->GetFormat() == AV_PIX_FMT_D3D11VA_VLD)
    return GetDXGIFormat(picture.videoBuffer);

  return DXGI_FORMAT_UNKNOWN;
}

DXGI_FORMAT CRendererBase::GetDXGIFormat(CVideoBuffer* videoBuffer)
{
  if (!videoBuffer)
    return DXGI_FORMAT_UNKNOWN;

  // 硬解缓冲自己知道纹理格式（DXVA::CVideoBuffer::format）；我们只认能力接口
  // （见 dx/DecoderBuffer.h 的说明：不继承也能跑，只是界面上拿不到格式）
  if (auto* hardware = dynamic_cast<IHardwareVideoBuffer*>(videoBuffer))
    return hardware->GetDXGIFormat();

  return DXGI_FORMAT_UNKNOWN;
}

AVPixelFormat CRendererBase::GetAVFormat(DXGI_FORMAT dxgi_format)
{
  switch (dxgi_format)
  {
    case DXGI_FORMAT_NV12:
      return AV_PIX_FMT_NV12;
    case DXGI_FORMAT_P010:
      return AV_PIX_FMT_P010;
    case DXGI_FORMAT_P016:
      return AV_PIX_FMT_P016;
    default:
      return AV_PIX_FMT_NONE;
  }
}

DXGI_HDR_METADATA_HDR10 CRendererBase::GetDXGIHDR10MetaData(CRenderBuffer* rb)
{
  DXGI_HDR_METADATA_HDR10 hdr = {};

  constexpr int FACTOR_1 = 50000;
  constexpr int FACTOR_2 = 10000;

  if (rb->hasDisplayMetadata && rb->displayMetadata.has_primaries)
  {
    if (rb->displayMetadata.display_primaries[0][0].den == FACTOR_1 &&
        rb->displayMetadata.white_point[0].den == FACTOR_1)
    {
      // 已经是 1/50000 定点，直接取 num
      hdr.RedPrimary[0] = static_cast<uint16_t>(rb->displayMetadata.display_primaries[0][0].num);
      hdr.RedPrimary[1] = static_cast<uint16_t>(rb->displayMetadata.display_primaries[0][1].num);
      hdr.GreenPrimary[0] = static_cast<uint16_t>(rb->displayMetadata.display_primaries[1][0].num);
      hdr.GreenPrimary[1] = static_cast<uint16_t>(rb->displayMetadata.display_primaries[1][1].num);
      hdr.BluePrimary[0] = static_cast<uint16_t>(rb->displayMetadata.display_primaries[2][0].num);
      hdr.BluePrimary[1] = static_cast<uint16_t>(rb->displayMetadata.display_primaries[2][1].num);
      hdr.WhitePoint[0] = static_cast<uint16_t>(rb->displayMetadata.white_point[0].num);
      hdr.WhitePoint[1] = static_cast<uint16_t>(rb->displayMetadata.white_point[1].num);
    }
    else
    {
      hdr.RedPrimary[0] = static_cast<uint16_t>(FACTOR_1 * av_q2d(rb->displayMetadata.display_primaries[0][0]));
      hdr.RedPrimary[1] = static_cast<uint16_t>(FACTOR_1 * av_q2d(rb->displayMetadata.display_primaries[0][1]));
      hdr.GreenPrimary[0] = static_cast<uint16_t>(FACTOR_1 * av_q2d(rb->displayMetadata.display_primaries[1][0]));
      hdr.GreenPrimary[1] = static_cast<uint16_t>(FACTOR_1 * av_q2d(rb->displayMetadata.display_primaries[1][1]));
      hdr.BluePrimary[0] = static_cast<uint16_t>(FACTOR_1 * av_q2d(rb->displayMetadata.display_primaries[2][0]));
      hdr.BluePrimary[1] = static_cast<uint16_t>(FACTOR_1 * av_q2d(rb->displayMetadata.display_primaries[2][1]));
      hdr.WhitePoint[0] = static_cast<uint16_t>(FACTOR_1 * av_q2d(rb->displayMetadata.white_point[0]));
      hdr.WhitePoint[1] = static_cast<uint16_t>(FACTOR_1 * av_q2d(rb->displayMetadata.white_point[1]));
    }
  }

  if (rb->hasDisplayMetadata && rb->displayMetadata.has_luminance)
  {
    if (rb->displayMetadata.max_luminance.den == FACTOR_2 &&
        rb->displayMetadata.min_luminance.den == FACTOR_2)
    {
      hdr.MaxMasteringLuminance = static_cast<uint32_t>(rb->displayMetadata.max_luminance.num);
      hdr.MinMasteringLuminance = static_cast<uint32_t>(rb->displayMetadata.min_luminance.num);
    }
    else
    {
      hdr.MaxMasteringLuminance = static_cast<uint32_t>(FACTOR_2 * av_q2d(rb->displayMetadata.max_luminance));
      hdr.MinMasteringLuminance = static_cast<uint32_t>(FACTOR_2 * av_q2d(rb->displayMetadata.min_luminance));
    }
  }

  if (rb->hasLightMetadata)
  {
    hdr.MaxContentLightLevel = static_cast<uint16_t>(rb->lightMetadata.MaxCLL);
    hdr.MaxFrameAverageLightLevel = static_cast<uint16_t>(rb->lightMetadata.MaxFALL);
  }

  return hdr;
}

void CRendererBase::ProcessHDR(CRenderBuffer* rb)
{
  auto* winSystem = DX::Windowing();
  if (!winSystem)
    return;

  // issue #130 图像显示=SDR：无论片源/输出状态都按 SDR 处理；HDR 片源的 tone mapping
  // 由 CheckVideoParameters 依据 HDR_NONE_SDR 打开。
  if (m_forceSdr)
  {
    // 本仓 SDR 强制档位（上游无）：若仍在 DV 输出先退出（恢复原 HDR 状态）
    if (m_DolbyVisionOutput)
    {
      winSystem->SetDolbyVisionOutput(false);
      m_DolbyVisionOutput = false;
    }
    if (m_HdrType != HDR_TYPE::HDR_NONE_SDR)
    {
      m_HdrType = HDR_TYPE::HDR_NONE_SDR;
      m_lastHdr10 = {};
    }
    return;
  }

  // #143（22.0rc2 RendererBase.cpp:645-656）：只有经 DV effect 整形的帧才输出 Dolby Vision，
  // 且显示要支持 DV（m_canRenderDolbyVision）、允许自动切 HDR 或当前已是 HDR 输出。
  const bool useDolbyVision = rb->hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
                              m_dolbyVisionEffect && rb->doviRpu && m_canRenderDolbyVision &&
                              (m_AutoSwitchHDR || winSystem->IsHDROutput());
  if (useDolbyVision != m_DolbyVisionOutput &&
      winSystem->SetDolbyVisionOutput(useDolbyVision))
    m_DolbyVisionOutput = useDolbyVision;

  // 流是 HDR 但输出还是 SDR：如果允许自动切换，就把显示切到 HDR。
  // t53：Render() 每帧都会调到这里，而 ToggleHDR 失败时 IsHDROutput() 永远为 false →
  // 无能力显示器上会每帧重试一次「枚举模式 + 等异步操作」，把渲染线程拖垮（实测 60 次/秒、全丢帧）。
  // 所以按渲染器实例只试一次，失败就永久退回 SDR 输出（tone mapping 由 CheckVideoParameters 打开）。
  // 22.0：DV 输出已开（DV 帧，profile 5 的 color_transfer 不是 PQ）同样要触发自动开 HDR。
  const bool streamIsDolbyVision =
      m_DolbyVisionOutput && rb->hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION;
  if (m_AutoSwitchHDR && !m_hdrToggleAttempted &&
      (streamIsDolbyVision ||
       (rb->primaries == AVCOL_PRI_BT2020 &&
        (rb->color_transfer == AVCOL_TRC_SMPTE2084 ||
         rb->color_transfer == AVCOL_TRC_ARIB_STD_B67))) &&
      !winSystem->IsHDROutput())
  {
    m_hdrToggleAttempted = true;
    if (winSystem->ToggleHDR() == HDR_STATUS::HDR_TOGGLE_FAILED)
    {
      m_AutoSwitchHDR = false;
      CLog::LogF(LOGWARNING, "HDR 切换失败，保持 SDR 输出（HDR 片源走输出 shader 的 tone mapping）");
    }
  }

  if (!winSystem->IsHDROutput())
  {
    if (m_HdrType != HDR_TYPE::HDR_NONE_SDR)
    {
      m_HdrType = HDR_TYPE::HDR_NONE_SDR;
      m_lastHdr10 = {};
    }
    return;
  }

  // Dolby Vision（22.0rc2 RendererBase.cpp:675-711）
  if (m_DolbyVisionOutput && rb->hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
  {
    DXGI_HDR_METADATA_HDR10 hdr10 = GetDXGIHDR10MetaData(rb);
    if (m_HdrType == HDR_TYPE::HDR_DOLBYVISION)
    {
      // Set HDR10 metadata only if it differs from previous
      if (0 != std::memcmp(&hdr10, &m_lastHdr10, sizeof(hdr10)))
      {
        winSystem->SetHdrMetaData(hdr10);
        m_lastHdr10 = hdr10;
      }
    }
    else
    {
      if (rb->hasDisplayMetadata || rb->hasLightMetadata)
      {
        CLog::LogF(LOGDEBUG,
                   "Dolby Vision: submitting available HDR10 static metadata (mastering: {}, "
                   "content light: {})",
                   rb->hasDisplayMetadata, rb->hasLightMetadata);
        winSystem->SetHdrMetaData(hdr10);
        m_lastHdr10 = hdr10;
      }
      else
      {
        CLog::LogF(LOGDEBUG, "Dolby Vision: no HDR10 static metadata is present");
      }
      winSystem->SetHdrColorSpace(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
      m_HdrType = HDR_TYPE::HDR_DOLBYVISION;
    }
  }
  // HDR10
  else if (rb->color_transfer == AVCOL_TRC_SMPTE2084 && rb->primaries == AVCOL_PRI_BT2020)
  {
    DXGI_HDR_METADATA_HDR10 hdr10 = GetDXGIHDR10MetaData(rb);
    if (m_HdrType == HDR_TYPE::HDR_HDR10)
    {
      // 只在变化时下发，避免每帧一次 DXGI 调用
      if (0 != std::memcmp(&hdr10, &m_lastHdr10, sizeof(hdr10)))
      {
        winSystem->SetHdrMetaData(hdr10);
        m_lastHdr10 = hdr10;
      }
    }
    else
    {
      winSystem->SetHdrMetaData(hdr10);
      CLog::LogF(LOGINFO, "Switching to HDR rendering");
      winSystem->SetHdrColorSpace(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
      m_HdrType = HDR_TYPE::HDR_HDR10;
      m_lastHdr10 = hdr10;
    }
  }
  else if (rb->color_transfer == AVCOL_TRC_ARIB_STD_B67 && rb->primaries == AVCOL_PRI_BT2020)
  {
    // Windows 不支持 HLG 直通：用 HDR10 + 参考元数据 + shader 把 HLG 转 PQ（按 BT.2100）
    if (m_HdrType != HDR_TYPE::HDR_HLG)
    {
      DXGI_HDR_METADATA_HDR10 hdr10 = {};
      hdr10.RedPrimary[0] = 34000; // Display P3
      hdr10.RedPrimary[1] = 16000;
      hdr10.GreenPrimary[0] = 13250;
      hdr10.GreenPrimary[1] = 34500;
      hdr10.BluePrimary[0] = 7500;
      hdr10.BluePrimary[1] = 3000;
      hdr10.WhitePoint[0] = 15635;
      hdr10.WhitePoint[1] = 16450;
      hdr10.MaxMasteringLuminance = 1000 * 10000; // 1000 nits
      hdr10.MinMasteringLuminance = 50;           // 0.005 nits
      winSystem->SetHdrMetaData(hdr10);
      CLog::LogF(LOGINFO, "Switching to HDR rendering");
      winSystem->SetHdrColorSpace(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
      m_HdrType = HDR_TYPE::HDR_HLG;
      m_lastHdr10 = hdr10;
    }
  }
  else
  {
    if (m_HdrType != HDR_TYPE::HDR_NONE_SDR)
    {
      CLog::LogF(LOGINFO, "Switching to SDR rendering");
      if (m_AutoSwitchHDR)
      {
        if (winSystem->IsHDROutput())
          winSystem->ToggleHDR();
      }
      else
      {
        winSystem->SetHdrColorSpace(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
      }
      m_HdrType = HDR_TYPE::HDR_NONE_SDR;
      m_lastHdr10 = {};
    }
  }
}

bool CRendererBase::IntendToRenderAsHDR(const VideoPicture& picture)
{
  // issue #130 图像显示=SDR：硬解转换链也不要选 HDR 目标格式。
  if (GetVideoDisplayMode() == 1)
    return false;

  // 22.0rc2 RendererBase.cpp:872-880：DV 流在可渲染 DV 时按 HDR 对待
  const bool streamIsHDR = IsHdrStream(picture, CanRenderDolbyVision());

  auto* winSystem = DX::Windowing();
  const bool canDisplayHDR =
      winSystem && (winSystem->IsHDROutput() || winSystem->IsHDRDisplaySettingEnabled());

  return streamIsHDR && canDisplayHDR;
}

// ---- #143：Dolby Vision 输出实现（22.0rc2 RendererBase.cpp:629-640 + RendererShaders.cpp:226-345）----

void CRendererBase::StopDolbyVisionOutput(CRenderBuffer* rb)
{
  if (!m_DolbyVisionOutput)
    return;

  auto* winSystem = DX::Windowing();
  if (!winSystem)
    return;

  winSystem->SetDolbyVisionOutput(false);
  m_DolbyVisionOutput = false;
  // reapply the HDR10/SDR state for the frame being rendered
  m_HdrType = HDR_TYPE::HDR_INVALID;
  ProcessHDR(rb);
}

DXGI_FORMAT CRendererBase::CurrentIntermediateFormat() const
{
  if (IsDolbyVisionActive())
    return m_dvEffect->GetOutputFormat();
  return GetIntermediateTargetFormat();
}

void CRendererBase::ResetIntermediateTarget()
{
  // 默认：source 尺寸 + 子类给的默认格式（非 DV 路径由子类按自己的渲染结构覆盖）
  CreateIntermediateTarget(m_sourceWidth, m_sourceHeight, false, GetIntermediateTargetFormat());
}

void CRendererBase::DisableDolbyVisionEffect(const char* reason)
{
  // 22.0rc2 RendererShaders.cpp:226-238：Not retried until the next Configure(): ProcessHDR()
  // would otherwise switch the HDMI output in and out of Dolby Vision mode.
  CLog::LogF(LOGERROR, "{}, Dolby Vision effect disabled for this stream", reason);
  m_dvEffect.reset();
  m_dvOutput = nullptr;
  m_dvFrameIdx = UINT64_MAX;
  m_dolbyVisionEffect = false;
  ResetIntermediateTarget();
  auto it = m_renderBuffers.find(m_iBufferIndex);
  if (m_iNumBuffers && it != m_renderBuffers.end() && it->second)
    StopDolbyVisionOutput(it->second);
}

bool CRendererBase::RenderDolbyVision(CD3DTexture& target, CRenderBuffer* buf)
{
  // 22.0rc2 RendererShaders.cpp:240-318：ProcessHDR() keeps Dolby Vision output off for a frame
  // without an RPU, which the P010 shader draws instead
  if (!m_dolbyVisionEffect || !buf->doviRpu || !buf->videoBuffer)
    return false;

  // The display reports its own colour volume only once it is in Dolby Vision mode, so the
  // effect is reopened when that changes.
  const bool hdr = ActualRenderAsHDR();
  if (!m_dvEffect || m_dvEffect->IsHdrOutput() != hdr ||
      m_dvEffectDolbyVisionOutput != m_DolbyVisionOutput)
  {
    m_dvEffectDolbyVisionOutput = m_DolbyVisionOutput;
    m_dvOutput = nullptr;
    m_dvFrameIdx = UINT64_MAX;
    m_dvEffect =
        OpenEffect(hdr, m_fps,
                   GetStreamInfo(*buf->doviRpu, buf->color_space, buf->color_transfer,
                                 buf->full_range, buf->hasDisplayMetadata, buf->displayMetadata));
    if (!m_dvEffect)
    {
      DisableDolbyVisionEffect("Unable to reopen the Dolby Vision effect");
      return false;
    }
    CreateIntermediateTarget(m_sourceWidth, m_sourceHeight, false, m_dvEffect->GetOutputFormat());
  }

  // a frame shown more than once must not be fed to the effect again
  if (buf->frameIdx != m_dvFrameIdx)
  {
    ComPtr<ID3D11Resource> resource;
    unsigned index = 0;
    if (buf->videoBuffer->GetFormat() == AV_PIX_FMT_D3D11VA_VLD)
    {
      if (FAILED(buf->GetResource(&resource, &index)))
      {
        DisableDolbyVisionEffect("Unable to open the decoder texture");
        return false;
      }
    }
    else
    {
      if (!UploadDolbyVisionFrame(buf))
      {
        DisableDolbyVisionEffect("Unable to upload the frame");
        return false;
      }
      resource = m_dvUpload.Get();
    }

    const LONGLONG time =
        m_fps > 0.0f ? static_cast<LONGLONG>(buf->frameIdx / 2 * 10000000.0 / m_fps) : 0;
    ID3D11Texture2D* output = nullptr;
    const HRESULT hr =
        m_dvEffect->Process(resource.Get(), index, buf->doviRpu->data, time, &output);
    m_dvFrameIdx = buf->frameIdx;
    if (FAILED(hr))
    {
      DisableDolbyVisionEffect("Dolby Vision effect processing failed");
      return false;
    }
    // without new output the target keeps showing the previous one
    if (output)
      m_dvOutput = output;
  }

  if (!m_dvOutput)
    return false;

  D3D11_TEXTURE2D_DESC desc;
  m_dvOutput->GetDesc(&desc);
  const D3D11_BOX box{
      0, 0, 0, std::min(desc.Width, target.GetWidth()), std::min(desc.Height, target.GetHeight()),
      1};
  DX::DeviceResources::Get()->GetD3DContext()->CopySubresourceRegion(target.Get(), 0, 0, 0, 0,
                                                                     m_dvOutput, 0, &box);
  return true;
}

bool CRendererBase::UploadDolbyVisionFrame(CRenderBuffer* buf)
{
  // 22.0rc2 RendererShaders.cpp:320-345；FFALIGN(x, 2) 写作 (x + 1) & ~1
  if (!m_dvUpload.Get() &&
      !m_dvUpload.Create((m_sourceWidth + 1) & ~1u, (m_sourceHeight + 1) & ~1u, 1,
                         D3D11_USAGE_DYNAMIC, DXGI_FORMAT_P010))
  {
    CLog::LogF(LOGERROR, "Unable to create the Dolby Vision upload texture");
    return false;
  }

  D3D11_MAPPED_SUBRESOURCE map;
  if (!m_dvUpload.LockRect(0, &map, D3D11_MAP_WRITE_DISCARD))
    return false;

  uint8_t* src[3] = {};
  int srcStrides[3] = {};
  buf->videoBuffer->GetPlanes(src);
  buf->videoBuffer->GetStrides(srcStrides);

  auto* data = static_cast<uint8_t*>(map.pData);
  uint8_t* dst[] = {data, data + static_cast<size_t>(m_dvUpload.GetHeight()) * map.RowPitch};
  const int dstStrides[] = {static_cast<int>(map.RowPitch), static_cast<int>(map.RowPitch)};
  ConvertYuv420P01x(src, srcStrides, m_sourceHeight, m_sourceWidth, dst, dstStrides, 10);

  return m_dvUpload.UnlockRect(0);
}

bool CRendererBase::Supports(ERENDERFEATURE feature) const
{
  switch (feature)
  {
    case RENDERFEATURE_BRIGHTNESS:
    case RENDERFEATURE_CONTRAST:
    case RENDERFEATURE_STRETCH:
    case RENDERFEATURE_NONLINSTRETCH:
    case RENDERFEATURE_ZOOM:
    case RENDERFEATURE_VERTICAL_SHIFT:
    case RENDERFEATURE_PIXEL_RATIO:
    case RENDERFEATURE_ROTATION:
    case RENDERFEATURE_POSTPROCESS:
    case RENDERFEATURE_TONEMAP:
      return true;
    default:
      return false;
  }
}
