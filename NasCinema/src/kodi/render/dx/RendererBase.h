// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）VideoRenderers/windows/RendererBase.{h,cpp}。
// 归类 b（复制 + 补丁）。
#pragma once

// D3D 侧渲染器基类：渲染缓冲（CRenderBuffer）、中间目标（= view 尺寸）、HDR 元数据下发、
// 输出到后缓冲。DXVA 与 Software 具体路径都继承它（PixelShader 未移植）。
//
// 补丁（逐条）：
//   1. 删 CMS/3DLUT（CColorManager、m_pLUTView、OnCMSConfigChanged）—— 裁剪项
//   2. 删 debug info（GetDebugInfo/DEBUG_INFO_VIDEO）与 RenderCapture —— 不做 UI/调试层
//   3. COutputShader 用最小实现（RendererBase.cpp 内）：只有「采样 + 贴到后缓冲」，
//      色调映射/dithering 等 OutputShader 任务（WinVideoFilter）一起补
//   4. CRenderBuffer::GetResource 需要具体解码缓冲类型（DXVA::CVideoBuffer 在 codec 模块），
//      基类返回 E_NOT_SET，由 RendererDXVA 的子类缓冲实现
//   5. 中间目标格式/尺寸判重、ProcessHDR 的元数据常量与「只在变化时下发」逻辑一行未改
//   6. #143 Dolby Vision 输出（22.0rc2）：本仓没有 RendererShaders 分层（DXVA / Software 直接
//      继承 CRendererBase），把上游 RendererShaders.{h,cpp} 的 DV 部分（m_dvEffect 生命周期、
//      RenderDolbyVision / UploadDolbyVisionFrame / DisableDolbyVisionEffect）与 RendererBase 的
//      DV 分支（CanRenderDolbyVision / IsHdrStream / ProcessHDR DV 分支 / StopDolbyVisionOutput /
//      析构切换）合并进本类；Render() 在调用 RenderImpl 之前先试 DV 路径，成功则跳过 RenderImpl。
//      子类只需给出「中间目标默认格式 / 重置」（GetIntermediateTargetFormat / ResetIntermediateTarget）
//      —— 等价上游 CalcIntermediateTargetFormat（RendererShaders 专有）。

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/contracts/VideoBuffer.h"
#include "kodi/contracts/VideoPicture.h"
#include "kodi/render/dx/D3DResource.h"
#include "kodi/render/dx/OutputShader.h"

#include <d3d11_4.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <chrono>
#include <vector>

class CDolbyVisionEffect; // render/dx/DolbyVisionEffect.h（#143，DV effect 前向声明）

class CRenderBuffer
{
public:
  virtual ~CRenderBuffer() = default;

  unsigned GetWidth() const { return m_widthTex; }
  unsigned GetHeight() const { return m_heightTex; }
  bool IsLoaded() const { return m_bLoaded; }

  virtual void AppendPicture(const VideoPicture& picture);
  virtual void ReleasePicture();
  virtual bool UploadBuffer() { return false; }
  virtual HRESULT GetResource(ID3D11Resource** ppResource, unsigned* index) const;

  virtual bool GetDataPlanes(uint8_t* (&planes)[3], int (&strides)[3]) { return false; }
  virtual unsigned GetViewCount() const { return 0; }
  virtual ID3D11View* GetView(unsigned viewIdx) { return nullptr; }

  AVPixelFormat av_format = AV_PIX_FMT_NONE;
  CVideoBuffer* videoBuffer = nullptr;
  unsigned int pictureFlags = 0;
  AVColorPrimaries m_originalPrimaries = AVCOL_PRI_BT709;
  AVColorPrimaries primaries = AVCOL_PRI_BT709;
  AVColorSpace color_space = AVCOL_SPC_BT709;
  AVColorTransferCharacteristic color_transfer = AVCOL_TRC_BT709;
  // 22.0：HDR 类型与 Dolby Vision RPU（DoviRpu 见 contracts/VideoPicture.h）。
  // #143 起 DV 路径消费 doviRpu（RendererBase::RenderDolbyVision → CDolbyVisionEffect::Process）。
  StreamHdrType hdrType = StreamHdrType::HDR_TYPE_NONE;
  bool full_range = false;
  int bits = 8;
  uint8_t texBits = 8;
  AVPixelFormat pixelFormat = AV_PIX_FMT_NONE;
  bool hasDisplayMetadata = false;
  bool hasLightMetadata = false;
  AVMasteringDisplayMetadata displayMetadata = {};
  AVContentLightMetadata lightMetadata = {};
  std::string stereoMode;
  uint64_t frameIdx = 0;
  std::shared_ptr<const DoviRpu> doviRpu;

protected:
  CRenderBuffer(AVPixelFormat av_pix_format, unsigned width, unsigned height);
  void QueueCopyFromGPU();

  unsigned int m_width;
  unsigned int m_height;
  unsigned int m_widthTex;
  unsigned int m_heightTex;

  Microsoft::WRL::ComPtr<ID3D11Texture2D> m_staging;
  D3D11_TEXTURE2D_DESC m_sDesc{};
  bool m_bPending = false;
  bool m_bLoaded = false;
};

class CRendererBase
{
public:
  virtual ~CRendererBase();

  virtual CRenderInfo GetRenderInfo();
  virtual bool Configure(const VideoPicture& picture, float fps, unsigned int orientation);
  virtual bool Supports(ESCALINGMETHOD method) const = 0;
  virtual bool Supports(ERENDERFEATURE feature) const;

  virtual bool WantsDoublePass() { return false; }
  virtual bool NeedBuffer(int idx) { return false; }

  void AddVideoPicture(const VideoPicture& picture, int index);
  void Render(int index, int index2, CD3DTexture& target, const CRect& sourceRect,
              const CRect& destRect, const CRect& viewRect, unsigned flags);
  void Render(CD3DTexture& target, const CRect& sourceRect, const CRect& destRect,
              const CRect& viewRect, unsigned flags = 0);

  void ManageTextures();
  int NextBuffer() const;
  void ReleaseBuffer(int idx);
  bool Flush(bool saveBuffers);
  void SetBufferSize(int numBuffers) { m_iBuffersRequired = numBuffers; }

  static DXGI_FORMAT GetDXGIFormat(const VideoPicture& picture);
  static DXGI_FORMAT GetDXGIFormat(CVideoBuffer* videoBuffer);
  static AVPixelFormat GetAVFormat(DXGI_FORMAT dxgi_format);
  static DXGI_HDR_METADATA_HDR10 GetDXGIHDR10MetaData(CRenderBuffer* rb);

protected:
  explicit CRendererBase(CVideoSettings& videoSettings);

  bool CreateIntermediateTarget(unsigned int width,
                                unsigned int height,
                                bool dynamic = false,
                                DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN);
  void ReorderDrawPoints(const CRect& destRect, CPoint (&rotatedPoints)[4]) const;
  bool CreateRenderBuffer(int index);
  void DeleteRenderBuffer(int index);

  void ProcessHDR(CRenderBuffer* rb);
  static float ParseToneMapParam(const std::string& param);
  static bool IntendToRenderAsHDR(const VideoPicture& picture);
  bool ActualRenderAsHDR() const
  {
    // 22.0rc2 RendererBase.h:175-179：DV 输出（display-referred RGB）同样算「实际按 HDR 渲染」
    return m_HdrType == HDR_TYPE::HDR_HDR10 || m_HdrType == HDR_TYPE::HDR_HLG ||
           m_HdrType == HDR_TYPE::HDR_DOLBYVISION;
  }

  // ---- #143：Dolby Vision 输出（22.0rc2 RendererBase.cpp:31-50 / RendererShaders.cpp:34-345）----
  // 当前流是否处于 DV effect 路径（m_dolbyVisionEffect = Configure 判定的 DV 流；
  // m_dvEffect 打开成功才非空；失败时 DisableDolbyVisionEffect 会把 m_dolbyVisionEffect 清 false）
  bool IsDolbyVisionActive() const { return m_dolbyVisionEffect && m_dvEffect != nullptr; }
  // 中间目标当前该用的格式：DV 生效 = effect 输出格式（HDR R10G10B10A2 / SDR B8G8R8A8）；
  // 否则 = 子类默认格式（GetIntermediateTargetFormat）
  DXGI_FORMAT CurrentIntermediateFormat() const;
  // 非 DV 时子类的中间目标默认格式（等价上游 RendererShaders::CalcIntermediateTargetFormat）
  virtual DXGI_FORMAT GetIntermediateTargetFormat() const { return DXGI_FORMAT_UNKNOWN; }
  // 把中间目标恢复为非 DV 形态（DV 失效 / 关闭时调用）
  virtual void ResetIntermediateTarget();
  // 上游 RendererShaders.cpp:240-318：DV 帧渲染（effect 输出 → CopySubresourceRegion 到 target）
  bool RenderDolbyVision(CD3DTexture& target, CRenderBuffer* buf);
  // 上游 RendererShaders.cpp:226-238：本流放弃 DV（记日志、清状态、恢复中间目标与 HDR 输出）
  void DisableDolbyVisionEffect(const char* reason);
  // 上游 RendererShaders.cpp:320-345：软解帧（YUV420P10）上传 P010 给 effect
  bool UploadDolbyVisionFrame(CRenderBuffer* buf);
  // 上游 RendererBase.cpp:629-640：退出 DV 输出并重跑 ProcessHDR 重新判定 HDR10/SDR
  void StopDolbyVisionOutput(CRenderBuffer* rb);

  virtual void RenderImpl(CD3DTexture& target, CRect& sourceRect, CPoint (&destPoints)[4],
                          uint32_t flags) = 0;
  virtual void FinalOutput(CD3DTexture& source, CD3DTexture& target, const CRect& sourceRect,
                           const CPoint (&destPoints)[4]);

  virtual CRenderBuffer* CreateBuffer() = 0;
  virtual void UpdateVideoFilters();
  virtual void CheckVideoParameters();
  virtual void OnViewSizeChanged() {}
  virtual void OnOutputReset() {}
  virtual std::string GetRenderMethodDebugInfo() const { return {}; }

  bool m_toneMapping = false;
  bool m_useDithering = false;
  bool m_useHLGtoPQ = false;
  bool m_cmsOn = false; // CMS 未移植，保留字段只为与 Kodi 的成员布局/判据对齐
  int m_toneMapMethod = 0;

  int m_iBufferIndex = 0;
  int m_iNumBuffers = 0;
  int m_iBuffersRequired = 0;
  int m_ditherDepth = 0;
  unsigned m_sourceWidth = 0;
  unsigned m_sourceHeight = 0;
  unsigned m_viewWidth = 0;
  unsigned m_viewHeight = 0;
  unsigned m_renderOrientation = 0;
  float m_fps = 0.0f;
  uint64_t m_frameIdx = 0;

  AVPixelFormat m_format = AV_PIX_FMT_NONE;
  CD3DTexture m_IntermediateTarget;
  std::shared_ptr<COutputShader> m_outputShader;
  // FinalOutput 缺 shader 时的 1 Hz 诊断节流（整屏黑必须可见，见第八类）。
  std::chrono::steady_clock::time_point m_lastOutputMissingLog;
  CVideoSettings& m_videoSettings;
  std::map<int, CRenderBuffer*> m_renderBuffers;

  DXGI_HDR_METADATA_HDR10 m_lastHdr10 = {};
  HDR_TYPE m_HdrType = HDR_TYPE::HDR_INVALID;
  // t53：ToggleHDR 对一台显示器只需试一次。失败说明本机切不了 HDR，
  // 就停在 SDR 输出 + 输出 shader 的 tone mapping，之后不再重试（每次都要枚举显示模式）。
  bool m_hdrToggleAttempted = false;
  bool m_AutoSwitchHDR = false;
  // issue #130 图像显示=SDR：不切 HDR，HDR 片源一律走 SDR 输出 + tone mapping。
  bool m_forceSdr = false;
  bool m_initialHdrEnabled = false;
  std::string m_renderMethodName;

  // #143：Dolby Vision 输出（22.0rc2 RendererBase.h:224-226 + RendererShaders.h:66-75）
  bool m_DolbyVisionOutput = false;      // 当前是否处于 DV 显示输出
  bool m_canRenderDolbyVision = false;   // Configure 时探测（配置 + 显示能力）
  bool m_dolbyVisionEffect = false;      // frames are already display-referred RGB
  std::unique_ptr<CDolbyVisionEffect> m_dvEffect;
  ID3D11Texture2D* m_dvOutput = nullptr; // effect 输出池纹理（effect 持有；失效即清空）
  uint64_t m_dvFrameIdx = UINT64_MAX;    // last frame fed to the effect
  bool m_dvEffectDolbyVisionOutput = false; // m_DolbyVisionOutput when the effect was opened
  CD3DTexture m_dvUpload;                // P010 copy of a software decoded frame
};
