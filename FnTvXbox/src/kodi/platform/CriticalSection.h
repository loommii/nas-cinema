// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 对应 Kodi xbmc/threads/CriticalSection.h:16-23，归类 b。
//
// 类定义在契约（kodi/contracts/Platform.h）里，这里只补使用说明 + 实现（CriticalSection.cpp）。
//
// Kodi 用 CountingLockable<std::recursive_mutex>（多带一个只给调试看的 lock 计数）；
// 我们只要语义：递归锁，且能被 std::unique_lock 使用。
// 递归是硬要求——播放层存在同一线程重入（例如 RenderManager::Configure 期间回调渲染器）。

#include "kodi/contracts/Platform.h"
