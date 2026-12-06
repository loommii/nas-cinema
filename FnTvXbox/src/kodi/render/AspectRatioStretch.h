// SPDX-License-Identifier: GPL-2.0-or-later
//
// 画面比例「拉伸」几何：把官方 APK 的 MeasureHelper 语义翻译成 Kodi 的 pixelRatio。
//
// 官方（MeasureHelper.doMeasure 的 4/5/6 分支）把视频视图本身量成目标比例
// （16:9 屏上选 4:3 → 1440×1080 的 Surface），解码帧被 IJK 拉满整个 Surface。
// 官方语义是「强制显示宽高比」：内容变形铺满目标比例框，不是等比 letterbox。
//
// Kodi 侧的等价表达是 ViewModeCustom 的 pixelRatio：CalcDestRect 里
// outputFrameRatio = inputFrameRatio × pixelRatio，即把内容的显示宽高比直接改成目标比例，
// 再按屏幕 fit（框外部分由渲染器裁掉/留黑，与官方 Surface 尺寸一致）。
//
// 本函数只做纯几何，不碰播放层状态，自测可以直接覆盖边界。

#pragma once

#include <cmath>

// contentAspect：片源显示宽高比；targetAspect：目标显示比例（4/3、16/9、21/9）。
// 返回值 = pixelRatio，使 contentAspect × pixelRatio == targetAspect。
// 参数非法（任一比例 ≤ 0）时返回 1，不改变画面。
inline float ComputeAspectStretchPixelRatio(float contentAspect, float targetAspect)
{
  if (!(contentAspect > 0.0f) || !(targetAspect > 0.0f))
    return 1.0f;
  const float ratio = targetAspect / contentAspect;
  if (!std::isfinite(ratio) || ratio <= 0.0f)
    return 1.0f;
  return ratio;
}
