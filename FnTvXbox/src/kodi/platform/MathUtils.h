// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 对应 Kodi xbmc/utils/MathUtils.h，归类 b（复制 + 最小补丁：只保留播放层用到的成员）。
//
// 用到的地方：BaseRenderer.cpp:199-202 的 round_int（输出矩形取整）、
// Resolution.cpp:142/176/215 的 FloatEquals（刷新率匹配容差）。

#include <cmath>

namespace MathUtils
{
// Kodi 的实现是「四舍五入到最近的整数」（不是 std::round 的远离零舍入）
inline int round_int(double x)
{
  return static_cast<int>(x > 0.0 ? x + 0.5 : x - 0.5);
}

inline bool FloatEquals(float a, float b, float epsilon = 1e-5f)
{
  return a == b || std::fabs(a - b) < epsilon;
}

template<typename T>
inline T abs(T a)
{
  return a > T(0) ? a : -a;
}
} // namespace MathUtils
