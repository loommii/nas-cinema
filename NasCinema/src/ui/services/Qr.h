// SPDX-License-Identifier: AGPL-3.0-or-later
// 二维码生成（模块矩阵交给绘制层画方块，不生成位图）。
//
// 编码器是第三方单文件 Nayuki QR Code generator（MIT，见 third_party/QrCodeGen.hpp），
// 替代 C# 版用的 ZXing（QrRenderer.cs:5）。纠错级别默认 H、源数据按 UTF-8 字节编码，
// 与 C# 版 `ErrorCorrectionLevel.H` 一致；quiet zone 由绘制层留白（契约规定矩阵不含）。
#pragma once

#include "ui/contracts/UiTypes.h"

#include <string>
#include <string_view>

namespace ui::services
{

class QrEncoder
{
public:
  // ECL = H（C# QrRenderer 的选择），自动选版本与掩码。
  static ui::QrMatrix Encode(std::string_view utf8Text);

  // 自测/特殊用途：ecl 0=L 1=M 2=Q 3=H；mask -1 = 自动；minVersion/maxVersion 默认全范围。
  // 纠错级别不提升（关闭 Nayuki 的 boostEcl），指定哪级就是哪级。
  static ui::QrMatrix EncodeWithOptions(std::string_view utf8Text, int ecl, int minVersion = 1,
                                        int maxVersion = 40, int mask = -1);
};

// 扫码登录二维码的内容（对齐官方 APK 的 QrPayload 构造）：
//   fn://com.trim.tv/trim.media-center?platform=AndroidTV&osver=34&clientName=NAS 影院
//        &code=<code>&event=scanLogin&deviceName=<服务器名>
// 再对整条 UTF-8 深链做标准 Base64（带 = 填充、不换行）。各段不做 URL 编码。
std::string BuildQrPayload(std::string_view code, std::string_view serverName);

} // namespace ui::services
