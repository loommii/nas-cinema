// SPDX-License-Identifier: AGPL-3.0-or-later
// PNG → BGRA 解码（Windows.Graphics.Imaging，底层就是 WIC）。
//
// 不走 libavcodec：`libavcodec.a` 里没有 png 解码器（`ff_png_decoder` 0 命中，t67 已核实），
// 而 WIC 原生支持 PNG，也不新增第三方依赖。
#pragma once

#include "ui/contracts/UiTypes.h"

#include <string>

namespace ui::services
{

// 失败返回 false 并写 detail（含 HRESULT），不抛异常。
bool DecodePngToImage(std::string const& bytes, ui::ImageBuffer& out, std::string& detail);

} // namespace ui::services
