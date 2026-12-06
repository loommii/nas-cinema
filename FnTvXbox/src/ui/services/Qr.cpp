// SPDX-License-Identifier: AGPL-3.0-or-later
// 二维码生成实现（Nayuki 单文件编码器 + 扫码深链拼装）。

#include "ui/services/Qr.h"

#include "ui/services/TextUtil.h"
#include "ui/services/third_party/QrCodeGen.hpp"

#include <exception>

namespace ui::services
{
namespace
{

qrcodegen::QrCode::Ecc MapEcc(int ecl)
{
  switch (ecl)
  {
  case 0:
    return qrcodegen::QrCode::Ecc::LOW;
  case 1:
    return qrcodegen::QrCode::Ecc::MEDIUM;
  case 2:
    return qrcodegen::QrCode::Ecc::QUARTILE;
  case 3:
  default:
    return qrcodegen::QrCode::Ecc::HIGH;
  }
}

} // namespace

ui::QrMatrix QrEncoder::Encode(std::string_view utf8Text) { return EncodeWithOptions(utf8Text, 3); }

ui::QrMatrix QrEncoder::EncodeWithOptions(std::string_view utf8Text, int ecl, int minVersion,
                                      int maxVersion, int mask)
{
  ui::QrMatrix matrix;
  if (utf8Text.empty())
    return matrix;

  try
  {
    // Nayuki 的接口收 const char*（以 NUL 结尾）；二维码内容不含 NUL，先复制成 string。
    // boostEcl=false：显式指定的纠错级别就是最终级别（Nayuki 默认会在放得下时升到更高
    // 级别；C# 的 ZXing 不做这个提升，要跟 ZXing/规范样例逐位对照就必须关掉）。
    const std::string text(utf8Text);
    const qrcodegen::QrCode code = qrcodegen::QrCode::encodeSegments(
        qrcodegen::QrSegment::makeSegments(text.c_str()), MapEcc(ecl), minVersion, maxVersion,
        mask, /*boostEcl=*/false);
    matrix.size = code.getSize();
    matrix.modules.resize(static_cast<size_t>(matrix.size) * matrix.size);
    for (int y = 0; y < matrix.size; ++y)
    {
      for (int x = 0; x < matrix.size; ++x)
        matrix.modules[static_cast<size_t>(y) * matrix.size + x] =
            code.getModule(x, y) ? 1 : 0;
    }
  }
  catch (std::exception const&)
  {
    matrix = ui::QrMatrix{};
  }
  return matrix;
}

std::string BuildQrPayload(std::string_view code, std::string_view serverName)
{
  static constexpr char kPackageName[] = "com.trim.tv";
  static constexpr char kScheme[] = "trim.media-center";
  static constexpr char kClientName[] = "飞牛XBOX";
  static constexpr int kOsVersion = 34;

  std::string deepLink;
  deepLink.reserve(160);
  deepLink += "fn://";
  deepLink += kPackageName;
  deepLink += '/';
  deepLink += kScheme;
  deepLink += "?platform=AndroidTV";
  deepLink += "&osver=";
  deepLink += std::to_string(kOsVersion);
  deepLink += "&clientName=";
  deepLink += kClientName;
  deepLink += "&code=";
  deepLink += code;
  deepLink += "&event=scanLogin";
  deepLink += "&deviceName=";
  deepLink += serverName;
  return Base64Encode(deepLink);
}

} // namespace ui::services
