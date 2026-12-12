// SPDX-License-Identifier: GPL-2.0-or-later
// 对应 Kodi xbmc/cores/VideoPlayer/DVDDemuxers/DVDDemuxUtils.cpp:19-87，归类 b。
//
// 只实现播放链真正需要的两个函数：分配/释放 DemuxPacket。
// Kodi 原文件里的其余工具（StoreSideData 等）归 demux 模块，落地时不要再实现这两个，
// 否则会与这里重复定义（归属说明）。
//
// 关键约束（ffmpeg 的硬性要求，别改）：pData 末尾必须多分配 AV_INPUT_BUFFER_PADDING_SIZE
// 并清零 —— 优化过的码流读取器会一次读 32/64 位，越界读到脏数据会花屏甚至崩。

#include "kodi/contracts/Demuxer.h"

#include "kodi/platform/KodiLog.h"

#include <cstdlib>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
}

namespace
{
// 对应 KODI::MEMORY::AlignedMalloc(16) / AlignedFree
void* AlignedMalloc(size_t size, size_t alignment)
{
  return _aligned_malloc(size, alignment);
}

void AlignedFree(void* ptr)
{
  _aligned_free(ptr);
}
} // namespace

namespace CDVDDemuxUtils
{
DemuxPacket* AllocateDemuxPacket(int iDataSize)
{
  auto* packet = new DemuxPacket();

  if (iDataSize > 0)
  {
    packet->pData = static_cast<uint8_t*>(
        AlignedMalloc(static_cast<size_t>(iDataSize) + AV_INPUT_BUFFER_PADDING_SIZE, 16));
    if (!packet->pData)
    {
      FreeDemuxPacket(packet);
      return nullptr;
    }
    std::memset(packet->pData + iDataSize, 0, AV_INPUT_BUFFER_PADDING_SIZE);
  }

  return packet;
}

DemuxPacket* AllocateDemuxPacket(int iDataSize, int iSideDataElems)
{
  DemuxPacket* packet = AllocateDemuxPacket(iDataSize);
  if (packet && iSideDataElems > 0)
  {
    // 契约没有 DemuxCryptoInfo；side data 只记元素个数，内容由 demux 模块填
    packet->iSideDataElems = iSideDataElems;
  }
  return packet;
}

void FreeDemuxPacket(DemuxPacket* pPacket)
{
  if (!pPacket)
    return;

  if (pPacket->pData)
    AlignedFree(pPacket->pData);

  if (pPacket->iSideDataElems)
  {
    // 与 Kodi 相同的做法：借 AVPacket 释放 ffmpeg 分配的 side data
    AVPacket* avPkt = av_packet_alloc();
    if (avPkt)
    {
      avPkt->side_data = static_cast<AVPacketSideData*>(pPacket->pSideData);
      avPkt->side_data_elems = pPacket->iSideDataElems;
      av_packet_free(&avPkt);
    }
    else
    {
      CLog::Log(LOGERROR, "CDVDDemuxUtils::FreeDemuxPacket - av_packet_alloc failed");
    }
  }

  delete pPacket;
}
} // namespace CDVDDemuxUtils
