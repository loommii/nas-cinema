// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 对应 Kodi xbmc/cores/VideoPlayer/DVDMessageQueue.h:36-116，归类 b（复制 + 最小补丁）。
//
// 类定义在契约（kodi/contracts/Platform.h）里，实现在 DVDMessageQueue.cpp。
// 语义要点（改动前先读）：
//   · 上限按字节数（视频 128 MB / 音频 18 MB，见 VideoPlayerVideo.cpp:71、VideoPlayerAudio.cpp:65）
//   · Put 进队首、Get 从队尾取（Kodi 的 std::list 语义），priority>0 走优先队列
//   · 队列空时 Get 等 CEvent；Abort() 必须能立刻打断该等待
//
// 22.0 对齐（#138 S2）：GetLevel(bool dataLevel=false)；SetMaxTimeSize/GetTimeSize/GetMaxTimeSize 已实现
// （时间窗默认 4 秒，SetMaxTimeSize 不再 clamp 到 ≥1s；GetTimeSize 返回 double 秒）。

#include "kodi/contracts/Platform.h"

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/platform/DVDMessage.h"
