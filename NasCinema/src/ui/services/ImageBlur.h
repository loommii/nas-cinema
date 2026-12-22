// SPDX-License-Identifier: AGPL-3.0-or-later
// CPU 侧高斯近似模糊：给简介弹窗背景用（官方 `BgCoverView` 走 Glide + BlurTransformation）。
//
// 官方参数是 `C2293sb(sampling=3)` 先把 1920×1080 下采样 3 倍（640×360），再用 RenderScript
// `ScriptIntrinsicBlur.setRadius(25)` 模糊。这里在同一量级的小图上做可分离的三次盒式模糊，
// sigma 按 RenderScript 的口径 sigma = 0.4 * radius + 0.6；三次盒式（宽 w）的方差和为
// 3*(w²-1)/12，反解 w = round(sqrt(4*sigma² + 1))。边缘 clamp（同 RenderScript 边界处理）。
#pragma once

#include "ui/contracts/UiTypes.h"

namespace ui::services
{

class ImageBlur
{
public:
  // 原地模糊 BGRA 直色像素（逐通道独立处理，stride >= width*4）。
  // radius <= 0、宽高不足、像素不完整时原样返回（不报错、不崩）。
  static void Blur(ui::ImageBuffer& image, int radius);
};

} // namespace ui::services
