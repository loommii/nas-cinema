// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers（GPL-2.0-or-later）。仅声明，无实现。
#pragma once

// 解码出来的帧的载体：CVideoBuffer（GPU 纹理池）+ 硬件缓冲的能力接口 IHardwareVideoBuffer。
// 对应 Kodi：Buffers/VideoBuffer.h:45-199；IHardwareVideoBuffer 对应 DXVA::CVideoBuffer 的
// GetResource/GetIdx/format 三个成员（DVDCodecs/Video/DXVA.h）。
// VideoPicture（帧元数据）在 VideoPicture.h —— Kodi 里它与 CVideoBuffer 分属两个头。
//
// 规矩：本头是这些类型的唯一一份定义。buffer 模块只提供 VideoBuffer.cpp，
// 不许再定义一份 VideoBuffer.h；codec 与 render 模块都 include 本文件。

#include "PlaybackTypes.h"

// IHardwareVideoBuffer 要 HRESULT/ID3D11Resource/DXGI_FORMAT
#include <d3d11_1.h>
#include <dxgi1_5.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixfmt.h>
}

struct YuvImage
{
  static const int MAX_PLANES = 3;
  uint8_t* plane[MAX_PLANES];
  int planesize[MAX_PLANES];
  int stride[MAX_PLANES];
  unsigned int width;
  unsigned int height;
  unsigned int cshift_x;
  unsigned int cshift_y;
  unsigned int bpp;
};

struct AVDRMFrameDescriptor;

class CVideoBuffer;
class IVideoBufferPool;
class CVideoBufferManager;
struct ID3D11View;

using ReadyToDispose = void (CVideoBufferManager::*)(IVideoBufferPool* pool);

// 对应 VideoBuffer.h:51-83
class IVideoBufferPool : public std::enable_shared_from_this<IVideoBufferPool>
{
public:
  virtual ~IVideoBufferPool() = default;

  virtual CVideoBuffer* Get() = 0; // 取一张空闲缓冲，引用计数置 1
  virtual void Return(int id) = 0; // 引用计数归零时由 buffer 回调
  virtual void Configure(AVPixelFormat format, int size) {}
  virtual bool IsConfigured() { return false; }
  virtual bool IsCompatible(AVPixelFormat format, int size) { return false; }
  virtual void Released(CVideoBufferManager& videoBufferManager) {}
  virtual void Discard(CVideoBufferManager* bm, ReadyToDispose cb) { (bm->*cb)(this); }

  std::shared_ptr<IVideoBufferPool> GetPtr() { return shared_from_this(); }
};

// 对应 VideoBuffer.h:85-118
// 引用计数语义是整个缓冲策略的基础：渲染缓冲持有一份引用（对应 CRenderBuffer::AppendPicture），
// 渲染完成 ReleaseBuffer 时归还。长时间占用会让解码 surface 池耗尽（解码停住）。
class CVideoBuffer
{
public:
  CVideoBuffer() = delete;
  virtual ~CVideoBuffer() = default;

  void Acquire();
  void Acquire(std::shared_ptr<IVideoBufferPool> pool);
  void Release();
  int GetId() const { return m_id; }

  virtual AVPixelFormat GetFormat();
  virtual uint8_t* GetMemPtr() { return nullptr; }
  virtual void GetPlanes(uint8_t* (&planes)[YuvImage::MAX_PLANES]) {}
  virtual void GetStrides(int (&strides)[YuvImage::MAX_PLANES]) {}
  virtual void SetPixelFormat(const AVPixelFormat pixFormat) {}
  virtual void SetDimensions(int width, int height, const int (&strides)[YuvImage::MAX_PLANES]) {}
  virtual void SetDimensions(int width,
                             int height,
                             const int (&strides)[YuvImage::MAX_PLANES],
                             const int (&planeOffsets)[YuvImage::MAX_PLANES])
  {
  }

  // Kodi 22.0 新增的缓冲能力钩子：默认空实现，平台缓冲子类（DRM/DMA）才覆写（VideoBuffer.h:111-132）。
  virtual void SyncStart() {}
  virtual void SyncEnd() {}
  virtual AVDRMFrameDescriptor* GetDescriptor() const { return nullptr; }

  static bool CopyPicture(YuvImage* pDst, YuvImage* pSrc);
  static bool CopyNV12Picture(YuvImage* pDst, YuvImage* pSrc);
  static bool CopyYUV422PackedPicture(YuvImage* pDst, YuvImage* pSrc);

protected:
  explicit CVideoBuffer(int id);
  AVPixelFormat m_pixFormat = AV_PIX_FMT_NONE;
  std::atomic_int m_refCount;
  int m_id;
  std::shared_ptr<IVideoBufferPool> m_pool;
};

// 池注册表。DXVA 的 surface 池在 codec 模块里注册、渲染器通过 buffer 指针直接用，
// 本类只负责「按格式挑池 + 释放时回调」。对应 VideoBuffer.h:179-199。
class CVideoBufferManager
{
public:
  CVideoBufferManager();
  void RegisterPool(const std::shared_ptr<IVideoBufferPool>& pool);
  void ReleasePools();
  void ReleasePool(IVideoBufferPool* pool);
  CVideoBuffer* Get(AVPixelFormat format, int size, IVideoBufferPool** pPool);
  void ReadyForDisposal(IVideoBufferPool* pool);
};

// 固定池模板：对应 VideoBuffer.h 的 CVideoBufferPoolTyped<T>（DXVA 用它管 6+ 张 surface）。
// 定义可放 buffer 模块的实现头，签名以此为准。
template<typename T>
class CVideoBufferPoolTyped : public IVideoBufferPool
{
public:
  CVideoBuffer* Get() override;
  void Return(int id) override;
  void Configure(AVPixelFormat format, int size) override;
  bool IsConfigured() override;
  bool IsCompatible(AVPixelFormat format, int size) override;
  void Discard(CVideoBufferManager* bm, ReadyToDispose cb) override;

  void AddView(ID3D11View* view);
  bool ReturnView(ID3D11View* view);
  ID3D11View* GetView();
  bool IsValid(ID3D11View* view) const;
};

// ---------------------------------------------------------------- 硬件缓冲能力接口（render ↔ codec）

// 零拷贝路径的能力接口（t16 从 src/kodi/render/dx/DecoderBuffer.h 原样移入，签名未改）。
// 解码器（codec 模块的 DXVA::CVideoBuffer）实现它，渲染器用 dynamic_cast 探测：
//   · 实现 → 直接拿 ID3D11Resource + 切片下标 + DXGI 格式，走 GPU 直通（不拷内存）
//   · 不实现 → 退回 GetPlanes 上传（4K 会多一次全帧拷贝，性能不达标）
// 对应 Kodi DVDCodecs/Video/DXVA.h 里 CVideoBuffer 的 GetResource/GetIdx/format 三个成员。
class IHardwareVideoBuffer
{
public:
  virtual ~IHardwareVideoBuffer() = default;

  // 解码器持有的纹理（D3D11VA 输出，通常是纹理数组）
  virtual HRESULT GetResource(ID3D11Resource** ppResource) = 0;
  // 纹理数组里本帧的切片下标
  virtual unsigned GetIdx() = 0;
  // 该纹理的 DXGI 格式（NV12/P010/P016）
  virtual DXGI_FORMAT GetDXGIFormat() = 0;
};
