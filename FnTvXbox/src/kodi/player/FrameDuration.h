// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDCodecs/DVDCodecUtils.cpp 的 NormalizeFrameduration。
#pragma once

// 「时长→标准帧时长」归一化。Kodi 里它在 CDVDCodecUtils（codec 模块），
// 但 player 的两处热路径（VideoPlayerVideo::OpenStream、CPtsTracker::CalcFrameDuration）都要用它。
// 实现与 Kodi 逐行等价（20 微秒内吸附到 24/23.976/25/30/29.97/50/60/59.94），
// 放在 PlayerUtils 下、故意不叫 CDVDCodecUtils，避免与 codec 模块的同名符号撞车（重复定义）。

#include "kodi/contracts/PlaybackTypes.h"

#include <array>
#include <cmath>

namespace PlayerUtils
{
inline double NormalizeFrameduration(double frameduration, bool* match = nullptr)
{
  // 与常见帧时长相差 20 微秒以内就吸附过去
  constexpr std::array<double, 8> durations = {
      DVD_TIME_BASE * 1.001 / 24.0, DVD_TIME_BASE / 24.0, DVD_TIME_BASE / 25.0,
      DVD_TIME_BASE * 1.001 / 30.0, DVD_TIME_BASE / 30.0, DVD_TIME_BASE / 50.0,
      DVD_TIME_BASE * 1.001 / 60.0, DVD_TIME_BASE / 60.0};

  double lowestdiff = DVD_TIME_BASE;
  int selected = -1;
  for (size_t i = 0; i < durations.size(); i++)
  {
    double diff = std::fabs(frameduration - durations[i]);
    if (diff < DVD_MSEC_TO_TIME(0.02) && diff < lowestdiff)
    {
      selected = static_cast<int>(i);
      lowestdiff = diff;
    }
  }

  if (selected != -1)
  {
    if (match)
      *match = true;
    return durations[selected];
  }

  if (match)
    *match = false;
  return frameduration;
}
} // namespace PlayerUtils
