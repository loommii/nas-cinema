// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/Buffers/VideoBuffer.cpp:23-56（CVideoBuffer 的成员实现），
// 归类 b（复制 + 只留契约声明过的成员）。
//
// 补丁（相对上游）：
//   1. 只实现 CVideoBuffer 的成员与三个 Copy*Picture 静态函数。上游同一文件里的
//      CVideoBufferSysMem / CVideoBufferPoolSysMem / CVideoBufferManager 池工厂不移植：
//      软解帧的池由 codec 模块自己持有（Kodi 的 CVideoBufferPoolFFmpeg 就在
//      DVDVideoCodecFFmpeg.cpp 里，结构与 DXVA 的池一致）。
//   2. 契约的 CVideoBufferManager 与 CVideoBufferPoolTyped<T> 只有声明、没有数据成员，
//      无法承载池表（上游靠 CVideoBufferPool 基类存 m_views/m_out/m_freeOut）。
//      当前没有任何调用点（CProcessInfo 也不持有 manager，见 player/ProcessInfo.h 顶部），
//      故不实现，等契约补齐成员后再落（属于契约缺口，见 t5 汇报）。
//
// 【引用计数是整套缓冲策略的地基】Release() 归零时把缓冲还回池，这是
// 「解码 surface 不泄漏」的唯一出口；渲染缓冲持有一份引用，ReleaseBuffer 时归还。

#include "kodi/contracts/VideoBuffer.h"

#include <cstring>
#include <utility>

// ---------------------------------------------------------------- CVideoBuffer

CVideoBuffer::CVideoBuffer(int id)
{
  m_id = id;
  m_refCount = 0;
}

void CVideoBuffer::Acquire()
{
  m_refCount++;
}

void CVideoBuffer::Acquire(std::shared_ptr<IVideoBufferPool> pool)
{
  m_refCount++;
  m_pool = std::move(pool);
}

void CVideoBuffer::Release()
{
  if (--m_refCount <= 0 && m_pool)
  {
    // 先拷出池指针再清空成员：Return() 可能回调到本对象的析构路径
    std::shared_ptr<IVideoBufferPool> pool = m_pool->GetPtr();
    m_pool = nullptr;
    pool->Return(m_id);
  }
}

AVPixelFormat CVideoBuffer::GetFormat()
{
  return m_pixFormat;
}

bool CVideoBuffer::CopyPicture(YuvImage* pDst, YuvImage* pSrc)
{
  uint8_t* s = pSrc->plane[0];
  uint8_t* d = pDst->plane[0];
  int w = static_cast<int>(pDst->width * pDst->bpp);
  int h = static_cast<int>(pDst->height);
  if ((w == pSrc->stride[0]) && (pSrc->stride[0] == pDst->stride[0]))
  {
    memcpy(d, s, static_cast<size_t>(w) * h);
  }
  else
  {
    for (int y = 0; y < h; y++)
    {
      memcpy(d, s, static_cast<size_t>(w));
      s += pSrc->stride[0];
      d += pDst->stride[0];
    }
  }

  s = pSrc->plane[1];
  d = pDst->plane[1];
  w = static_cast<int>((pDst->width >> pDst->cshift_x) * pDst->bpp);
  h = static_cast<int>(pDst->height >> pDst->cshift_y);
  if ((w == pSrc->stride[1]) && (pSrc->stride[1] == pDst->stride[1]))
  {
    memcpy(d, s, static_cast<size_t>(w) * h);
  }
  else
  {
    for (int y = 0; y < h; y++)
    {
      memcpy(d, s, static_cast<size_t>(w));
      s += pSrc->stride[1];
      d += pDst->stride[1];
    }
  }

  s = pSrc->plane[2];
  d = pDst->plane[2];
  if ((w == pSrc->stride[2]) && (pSrc->stride[2] == pDst->stride[2]))
  {
    memcpy(d, s, static_cast<size_t>(w) * h);
  }
  else
  {
    for (int y = 0; y < h; y++)
    {
      memcpy(d, s, static_cast<size_t>(w));
      s += pSrc->stride[2];
      d += pDst->stride[2];
    }
  }
  return true;
}

bool CVideoBuffer::CopyNV12Picture(YuvImage* pDst, YuvImage* pSrc)
{
  uint8_t* s = pSrc->plane[0];
  uint8_t* d = pDst->plane[0];
  int w = static_cast<int>(pDst->width);
  int h = static_cast<int>(pDst->height);
  // Y 平面
  if ((w == pSrc->stride[0]) && (pSrc->stride[0] == pDst->stride[0]))
  {
    memcpy(d, s, static_cast<size_t>(w) * h);
  }
  else
  {
    for (int y = 0; y < h; y++)
    {
      memcpy(d, s, static_cast<size_t>(w));
      s += pSrc->stride[0];
      d += pDst->stride[0];
    }
  }

  s = pSrc->plane[1];
  d = pDst->plane[1];
  w = static_cast<int>(pDst->width);
  h = static_cast<int>(pDst->height >> 1);
  // 交织的 UV（宽度与 Y 相同，U 和 V 各占一半）
  if ((w == pSrc->stride[1]) && (pSrc->stride[1] == pDst->stride[1]))
  {
    memcpy(d, s, static_cast<size_t>(w) * h);
  }
  else
  {
    for (int y = 0; y < h; y++)
    {
      memcpy(d, s, static_cast<size_t>(w));
      s += pSrc->stride[1];
      d += pDst->stride[1];
    }
  }

  return true;
}

bool CVideoBuffer::CopyYUV422PackedPicture(YuvImage* pDst, YuvImage* pSrc)
{
  uint8_t* s = pSrc->plane[0];
  uint8_t* d = pDst->plane[0];
  int w = static_cast<int>(pDst->width);
  int h = static_cast<int>(pDst->height);

  // 交织的 YUYV：每像素 2 字节
  if ((w * 2 == pSrc->stride[0]) && (pSrc->stride[0] == pDst->stride[0]))
  {
    memcpy(d, s, static_cast<size_t>(w) * h * 2);
  }
  else
  {
    for (int y = 0; y < h; y++)
    {
      memcpy(d, s, static_cast<size_t>(w) * 2);
      s += pSrc->stride[0];
      d += pDst->stride[0];
    }
  }

  return true;
}
