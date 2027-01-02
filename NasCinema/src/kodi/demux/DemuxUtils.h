// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDDemuxers/DVDDemuxUtils.cpp（StoreSideData）、
//     xbmc/cores/FFmpeg.cpp:216-340（GetPacketExtradata）。归类 b。
// 22.0 新增（#138 S4）：SnapMsQuantisedFrameRate / FrameRateFromStatistics（AddStream 的 mkv 帧率修正）。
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
#include <string>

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

// 22.0（DVDDemuxUtils.h:44-57）：把「整毫秒量化」的容器帧率（如 42ms → 500/21）按统计帧率
// 吸附到标准帧率（23.976/24/25/30/50/60 等）。成功改写 fpsRate/fpsScale 并返回 true。
bool SnapMsQuantisedFrameRate(int& fpsRate, int& fpsScale, double hintFps);

// 22.0（DVDDemuxUtils.h:58）：从 Matroska 的 NUMBER_OF_FRAMES / DURATION 统计 tag 算平均帧率
// （格式非法返回 0.0）。
double FrameRateFromStatistics(const std::string& frames, const std::string& duration);
} // namespace CDVDDemuxUtils
