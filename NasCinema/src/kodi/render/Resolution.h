// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）windowing/Resolution.{h,cpp} 的播放子集。
// 归类 b（复制 + 补丁）：只移植「给播放挑显示模式」这一半，界面校准/立体/HDR 设置都不在这。
#pragma once

// 【4K 片源在 2K 显示器上会不会切显示模式，由这里决定】。
// Xbox 上模式表来自 HdmiDisplayInformation（WinSystem.cpp 的 UpdateResolutions），
// 挑法就是 Kodi 的白名单四级匹配：精确分辨率+精确刷新率 → 2 倍刷新率 → 3:2 pulldown
// → 桌面分辨率+精确刷新率。全不中就不切，原地播放，靠 RenderManager 的 vsync 追随。

#include "kodi/contracts/PlaybackTypes.h"

#include <string>

#define SETTING_VIDEOSCREEN_WHITELIST_DOUBLEREFRESHRATE "videoscreen.whitelist.doubleresolution"
#define SETTING_VIDEOSCREEN_WHITELIST_PULLDOWN "videoscreen.whitelist.pulldown"

class CResolutionUtils
{
public:
  // 返回挑中的模式；挑不中返回当前模式（调用方据此判断「要不要切」）
  static RESOLUTION ChooseBestResolution(float fps, int width, int height, bool is3D);
  static bool HasWhitelist();

private:
  static void FindResolutionFromWhitelist(float fps, int width, int height, bool is3D,
                                          RESOLUTION& resolution);
  static bool FindResolutionFromOverride(float fps, int width, bool is3D, RESOLUTION& resolution,
                                        float& weight, bool fallback);
  static float RefreshWeight(float refresh, float fps);
};
