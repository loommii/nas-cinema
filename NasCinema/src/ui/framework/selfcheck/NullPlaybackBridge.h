// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "ui/contracts/IPlaybackBridge.h"

#include <memory>

namespace ui
{

// 自检用空播放桥（只存在于 framework/selfcheck，不进 UWP 包）：
// t82 的真桥 FnTv::KodiBridge::CreatePlaybackBridge 依赖 kodi/ffmpeg，不拉进桌面控制台自检；
// 这里只给 host/屏一个 Idle 快照 + 一次 WARN。产品代码（App.cpp）用真桥，不 include 本文件。
std::unique_ptr<IPlaybackBridge> CreateNullPlaybackBridge();

} // namespace ui
