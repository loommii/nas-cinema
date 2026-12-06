// SPDX-License-Identifier: AGPL-3.0-or-later
// 服务层的文本/哈希/编码工具。
//
// 自己写 MD5/SHA-256 是为了服务层能在 cl 直编的控制台自测里跑：UWP 的
// Windows.Security.Cryptography 依赖 winrt 公寓，而 CNG/BCrypt 在桌面与 UWP 的可用面不同。
// 两个算法都只处理字节串，不碰本地化。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ui::services
{

// 小写十六进制（无前缀）。C# 侧 `b.ToString("x2")`。
std::string HexLower(const uint8_t* data, size_t size);
std::string HexLower(std::string_view bytes);

// MD5 / SHA-256，输入按字节原样计算（调用方负责把文本转成 UTF-8 字节）。
std::string Md5Hex(std::string_view bytes);
std::string Sha256Hex(std::string_view bytes);

// 标准 Base64（带 '=' 填充、不换行）。二维码深链用它。
std::string Base64Encode(std::string_view bytes);
bool Base64Decode(std::string_view text, std::string& out); // 失败返回 false

// 与 .NET `Uri.UnescapeDataString` 对齐：%XX 逐字节解码（UTF-8 原样保留），
// '+' 不转空格；非法 % 序列原样保留。
std::string PercentDecode(std::string_view text);

// 与 .NET `Uri.EscapeDataString` 对齐：unreserved = A-Z a-z 0-9 - . _ ~，
// 其余字节（含 UTF-8 多字节）按 %XX 大写十六进制转义；空格是 %20。
std::string UrlEncode(std::string_view text);

// 把 UTF-8 文本按 JSON 字符串规则转义（不含两侧引号）。
// 非 ASCII 原样输出（服务端按字节解析，不需要 \uXXXX）。
std::string JsonEscape(std::string_view text);

// UTF-8 校验（JSON 的 \uXXXX 代理对换算用）。空串视为合法。
bool IsValidUtf8(std::string_view text);

// U+XXXX → UTF-8 追加；代理区（D800-DFFF）按 REPLACEMENT 处理由调用方决定。
void AppendUtf8(uint32_t codePoint, std::string& out);

} // namespace ui::services
