// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega，22.0rc2-Piers 对齐（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDCodecs/Video/DXVA.h，归类 b。
// 22.0 上游 diff 仅把 std::unique_lock<CCriticalSection> 改成 CTAD 写法，无语义变化（未跟）。
//
// 补丁（相对上游）：
//   1. CDecoder : IHardwareDecoder, ID3DResource → 只留 IHardwareDecoder。
//      ID3DResource 是「设备重建时通知解码器」的观察者，Kodi 用
//      DX::Windowing()->Register(this) 注册；我们的窗口系统没有这条通知链
//      （WinSystem 按 c 重写），不做 device lost 恢复。
//      代价：Xbox 上设备丢失后要重开播放，这条路径不覆盖该场景。
//   2. CContext::EnsureContext 里的 DX::DeviceResources::Get() 单例改成
//      构造时注入 ID3D11Device*，这样解码器能脱离窗口系统单独自测。
//   3. 删 CVideoBufferCopy（拷到共享纹理的路径）。同一台设备解码与渲染，
//      不需要跨设备共享，CVideoBufferShared 的 fence 同步也用不上。
//      代价：少了「解码用独立设备」的优化，换来的是零拷贝直通。
//   4. DXVA::CVideoBuffer 额外实现 IHardwareVideoBuffer（GetResource/GetIdx/GetDXGIFormat），
//      渲染器靠它零拷贝拿纹理切片。该接口在 contracts/VideoBuffer.h（t16）。
//   5. CVideoBufferPoolTyped<T> 改为本模块内的 CVideoBufferPoolD3D11（非模板）：
//      契约的同名模板没有数据成员，装不下 m_views/m_out/m_freeOut
//      （见 buffer/VideoBuffer.cpp 顶部）。
//   6. 删 IsL41LimitedATI 的设备 ID 表（几百行）：只按厂商 ID 判 AMD。
//   7. dxva2_modes 表只留「VLD 类 + 能在 D3D11VA 旧 API 路径上工作」的条目
//      （MPEG2×2、H.264×5、VC-1×4、HEVC×2、VP9×2、AV1×3）。上游表还有约 20 条
//      MOCOMP/IDCT/POSTPROC 老接口，profiles 全是 nullptr，D3D11VA 用不到。
//      每个 GUID 配自己那张 profile 表，不能合并（t19，见 DXVA.cpp 里的说明）。
#pragma once

#include "kodi/codec/DVDCodecs.h"
#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/VideoBuffer.h"
#include "kodi/contracts/VideoCodec.h"
#include "kodi/contracts/VideoPicture.h"
#include "kodi/platform/CriticalSection.h"

#include <windows.h>

#include <d3d11_1.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <deque>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/d3d11va.h>
}

namespace DXVA
{
class CDecoder;

// 对应 DXVA.h:33-59
class CVideoBuffer : public ::CVideoBuffer, public IHardwareVideoBuffer
{
  friend class CVideoBufferPoolD3D11;

public:
  ~CVideoBuffer() override;

  void SetRef(AVFrame* frame);
  void Unref();

  virtual void Initialize(CDecoder* decoder);

  // IHardwareVideoBuffer（渲染器零拷贝取纹理）
  HRESULT GetResource(ID3D11Resource** ppResource) override;
  unsigned GetIdx() override;
  DXGI_FORMAT GetDXGIFormat() override { return format; }

  ID3D11View* view = nullptr;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  unsigned width = 0;
  unsigned height = 0;

protected:
  explicit CVideoBuffer(int id);

private:
  AVFrame* m_pFrame{nullptr};
};

// 对应 DXVA.h:113-155（surface 池）。
// 上游用模板 CVideoBufferPoolTyped<CVideoBuffer> 派生；契约的同名模板没有成员，
// 所以这里直接实现（见头文件补丁 5）。
class CVideoBufferPoolD3D11 : public IVideoBufferPool
{
public:
  ~CVideoBufferPoolD3D11() override;

  // IVideoBufferPool
  ::CVideoBuffer* Get() override;
  void Return(int id) override;

  // surface 视图池
  void AddView(ID3D11View* view);
  bool ReturnView(ID3D11View* view);
  ID3D11View* GetView();
  bool IsValid(ID3D11View* view);
  size_t Size();
  bool HasFree();

  // 诊断用：池里当前被占用的缓冲数（自测要断言「不随帧数线性增长」）
  size_t UsedCount();

private:
  void Reset();

  CCriticalSection m_section;
  std::vector<ID3D11View*> m_views;
  std::deque<size_t> m_freeViews;
  std::vector<CVideoBuffer*> m_out;
  std::deque<size_t> m_freeOut;
};

// 对应 DXVA.h:113-155 的 CContext
class CContext
{
public:
  typedef std::shared_ptr<CContext> shared_ptr;
  typedef std::weak_ptr<CContext> weak_ptr;

  ~CContext();

  // 对应 DXVA.cpp:262-300 的 EnsureContext：进程内共享一份 D3D11 视频设备上下文。
  // 补丁：device 由调用方注入（不取 DeviceResources 单例）。
  static shared_ptr EnsureContext(CDecoder* decoder, ID3D11Device* device);

  bool GetFormatAndConfig(AVCodecContext* avctx, D3D11_VIDEO_DECODER_DESC& format,
                          D3D11_VIDEO_DECODER_CONFIG& config) const;
  bool CreateSurfaces(const D3D11_VIDEO_DECODER_DESC& format, uint32_t count, uint32_t alignment,
                      ID3D11VideoDecoderOutputView** surfaces) const;
  bool CreateDecoder(const D3D11_VIDEO_DECODER_DESC& format,
                     const D3D11_VIDEO_DECODER_CONFIG& config, ID3D11VideoDecoder** decoder,
                     ID3D11VideoContext** context);
  void Release(CDecoder* decoder);

  // 对应 DXVA.cpp:1534-1573 的两个兜底判据（t34 补）。
  //
  // 不等 Kodi 的 m_event：Kodi 的 CContext::Check 在跨设备共享时会比对 adapter
  // LUID，并在 DXVA_LOST 状态下用 m_event.Wait(2000ms) 等 ID3DResource 通知链
  // 把应用设备恢复过来。我们没有那条通知链（WinSystem 按 c 重写，ID3DResource
  // 的注册/回调未移植），所以：
  //   · Check() 退化成「上下文记的设备是不是当前设备」—— 指针比较，
  //     同设备恒等、设备重建必然不等，足以覆盖 D7 之外的所有可达路径；
  //   · 不等 2 秒，直接把决定权交回 CDecoder::Check（Close + VC_FLUSHED）。
  // 代价：设备真丢失后要靠 ffmpeg 重新送关键帧自愈，没有等待恢复的缓冲。
  bool Check() const;
  bool Reset();

  // 当前上下文绑定的设备（诊断/日志用）
  ID3D11Device* GetDevice() const { return m_device; }

private:
  explicit CContext() = default;

  void Close();
  bool CreateContext(ID3D11Device* device);
  void DestroyContext();
  void QueryCaps();
  bool IsValidDecoder(CDecoder* decoder);
  bool GetConfig(const D3D11_VIDEO_DECODER_DESC& format,
                 D3D11_VIDEO_DECODER_CONFIG& config) const;

  static weak_ptr m_context;
  static CCriticalSection m_section;

  UINT m_input_count = 0;
  GUID* m_input_list = nullptr;
  Microsoft::WRL::ComPtr<ID3D11VideoContext> m_pD3D11Context;
  Microsoft::WRL::ComPtr<ID3D11VideoDevice> m_pD3D11Device;

  // 创建本上下文时用的设备。不持有引用（ComPtr 会延长生命周期，掩盖设备重建），
  // 只做指针比较 —— 设备被释放后指针值不会被复用（D3D11 设备对象地址在进程内唯一）。
  ID3D11Device* m_device = nullptr;

  std::vector<CDecoder*> m_decoders;
};

// 对应 DXVA.h:157-235
class CDecoder : public IHardwareDecoder
{
public:
  ~CDecoder() override;

  // 对应 DXVA.cpp:1150-1163 的 Create/Register。补丁：device 显式传入。
  static IHardwareDecoder* Create(const CDVDStreamInfo& hint, CProcessInfo& processInfo,
                                  AVPixelFormat fmt);
  static bool Register();

  // IHardwareDecoder
  bool Open(AVCodecContext* avctx, AVCodecContext* mainctx, const enum AVPixelFormat) override;
  CDVDVideoCodec::VCReturn Decode(AVCodecContext* avctx, AVFrame* frame) override;
  bool GetPicture(AVCodecContext* avctx, VideoPicture* picture) override;
  CDVDVideoCodec::VCReturn Check(AVCodecContext* avctx) override;
  const std::string Name() override { return "d3d11va"; }
  unsigned GetAllowedReferences() override;
  void Reset() override;

  bool OpenDecoder();
  int GetBuffer(AVCodecContext* avctx, AVFrame* pic);
  void ReleaseBuffer(uint8_t* data);
  void Close();

  static bool Supports(enum AVPixelFormat fmt);
  static int FFGetBuffer(AVCodecContext* avctx, AVFrame* pic, int flags);
  static void FFReleaseBuffer(void* opaque, uint8_t* data);

  // 自测/诊断：池里被占用的缓冲数
  size_t GetPoolUsedCount() const;

protected:
  friend class CVideoBuffer;

  explicit CDecoder(CProcessInfo& processInfo);

  CProcessInfo& m_processInfo;
  Microsoft::WRL::ComPtr<ID3D11VideoDecoder> m_pD3D11Decoder;
  Microsoft::WRL::ComPtr<ID3D11VideoContext> m_pD3D11Context;
  std::shared_ptr<CVideoBufferPoolD3D11> m_bufferPool;
  CContext::shared_ptr m_dxvaContext;
  CVideoBuffer* m_videoBuffer = nullptr;
  struct AVD3D11VAContext* m_avD3D11Context = nullptr;
  int m_refs = 0;
  unsigned int m_shared = 0;
  unsigned int m_surface_alignment = 0;
  D3D11_VIDEO_DECODER_DESC m_format = {};

  // 诊断：get_buffer2 被调用次数 / Decode 日志节流。生产路径不依赖它们，
  // 只为定位「硬解一帧不出」这类问题。
  int m_getBufferCount = 0;
  int m_skipLogCount = 0;
};
} // namespace DXVA
