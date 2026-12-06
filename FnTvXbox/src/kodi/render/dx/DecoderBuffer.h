// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 转发头：IHardwareVideoBuffer 已按 captain 决策移进契约（t16），定义在 kodi/contracts/VideoBuffer.h。
// 保留本文件只为 include 路径兼容（decode 侧可能已经 include 这个路径）。
//
// 新代码请直接 include 契约：
//     #include "kodi/contracts/VideoBuffer.h"
//
// 本文件不得再定义任何类型，否则会与契约重复（C2011）。

#include "kodi/contracts/VideoBuffer.h"
