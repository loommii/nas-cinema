// SPDX-License-Identifier: AGPL-3.0-or-later
// 服务端海报 WebP → BGRA 解码（libavcodec 的 ff_webp_decoder）。
//
// 走 libavcodec 而不引 libwebp：`tmp/ffmpeg-uwp-9.0.2/lib/avcodec.lib` 里有
// `ff_webp_decoder`（ffmpeg 9.0.2 / Lavc63），海报解码不必再加一个二进制依赖。
// 同一份库里没有 PNG 解码器（`ff_png_decoder` 0 命中），需要 PNG 时走 WIC，别假设有。
//
// 解码在工作线程执行；本类无状态、可并发（每次调用自建 AVCodecContext）。
// 输出用契约的 ui::ImageBuffer（B,G,R,A / 自上而下 / stride 字节）。
#pragma once

#include "ui/contracts/UiTypes.h"

#include <string>
#include <string_view>

namespace ui::services
{

class WebpDecoder
{
public:
  // maxWidth/maxHeight 为 0 或比原图大时按原尺寸；只做等比缩小，不放大。
  // 失败返回 false，error 里给一行原因（日志用，不抛异常）。
  static bool Decode(std::string_view bytes, int maxWidth, int maxHeight, ui::ImageBuffer& out,
                     std::string* error = nullptr);

  // 供自测用：返回 libavcodec 是否编入 WebP 解码器。
  static bool Available();
};

} // namespace ui::services
