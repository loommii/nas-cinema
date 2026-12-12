// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDDemuxers/DVDDemuxUtils.cpp（StoreSideData）、
//     xbmc/cores/FFmpeg.cpp:216-340（GetPacketExtradata）。归类 b。
//
// 补丁（相对上游）：
//   1. `AllocateDemuxPacket`/`FreeDemuxPacket` 不在这里：t3 已落在
//      platform/DemuxPacketUtils.cpp，重复实现会 LNK2004。本文件只放其余工具。
//   2. `FFmpegExtraData` 换成契约的 `std::shared_ptr<uint8_t[]>` + 长度
//      （见 contracts/README.md 规则二的偏离 2），GetPacketExtradata 的签名随之改。
//   3. 去掉 `CURL::GetRedacted`、`strerror(errno)` 之类平台相关日志参数。
#pragma once

#include "kodi/contracts/DemuxPacket.h"

#include <cstdint>
#include <memory>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
}

namespace CDVDDemuxUtils
{
// 对应 DVDDemuxUtils.cpp:89-111。
// 把 AVPacket 的 side data（HDR 元数据、DOVI 配置等）存进 DemuxPacket。
// ffmpeg 分配的 side_data 只能由 ffmpeg 释放，而 DemuxPacket 的 pSideData 是裸指针；
// Kodi 的做法是临时造一个 AVPacket 承载指针，交给 FreeDemuxPacket 去释放。
void StoreSideData(DemuxPacket* pkt, AVPacket* src);

// 对应 FFmpeg.cpp:216-340 的 GetPacketExtradata：从码流里抽 extradata
// （mpegts/ts 流没有容器级 extradata，只能从第一帧里取）。
// 返回 false = 没抽到（不是错误）。
bool GetPacketExtradata(const AVPacket* pkt, const AVCodecParameters* codecPar,
                        std::shared_ptr<uint8_t[]>& outData, int& outSize);
} // namespace CDVDDemuxUtils
