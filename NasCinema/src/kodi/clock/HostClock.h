// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（utils/TimeUtils.h 的 CurrentHostCounter/CurrentHostFrequency）。
#pragma once

// 高精度系统 tick（QPC）。UWP 可用，App.cpp 已经在用同一对 API。
//
// 放在 clock/ 而不是 platform/：platform 层只收录了 Sleep/EndTime，
// 这两个函数目前只有时钟模块消费。platform 补上同名函数后删掉本文件即可。

#include <cstdint>
#include <windows.h>

inline int64_t CurrentHostCounter()
{
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  return counter.QuadPart;
}

inline int64_t CurrentHostFrequency()
{
  LARGE_INTEGER frequency;
  QueryPerformanceFrequency(&frequency);
  return frequency.QuadPart;
}
