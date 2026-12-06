// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 对应 Kodi xbmc/cores/VideoPlayer/DVDMessage.h:20-333，归类 b（复制 + 最小补丁）。
//
// 类定义在契约（kodi/contracts/Platform.h）里；本头只补实现侧的入口与说明：
//   · CDVDMsgType<T> 及其 typedef（CDVDMsgBool/Int/Double）是头内模板，契约里已给全
//   · CDVDMsgGeneralSynchronize / CDVDMsgDemuxerPacket / CDVDMsgPlayerSeek 的实现在 DVDMessage.cpp
//
// 限制（与契约一致）：消息枚举只到播放控制需要的那些；未移植的类型是占位，
// 需要时按 Kodi 同名同值追加（枚举值必须与 Kodi 相同，见 contracts/README.md 规则 5）。

#include "kodi/contracts/Platform.h"

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Demuxer.h"

// CDVDMsgDemuxerPacket 的析构会用 CDVDDemuxUtils::FreeDemuxPacket（实现见 DemuxPacketUtils.cpp）
