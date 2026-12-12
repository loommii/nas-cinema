// SPDX-License-Identifier: AGPL-3.0-or-later
// 自写 MD5（RFC 1321），归类 c（重写）。
//
// 为什么不用平台 API：Authx 每次请求都要算一次 md5，调用点在 demux 的 IO 线程上；
// 用 WinRT 的 HashAlgorithmProvider 会给这个热路径再加一层「线程必须先有 apartment」的
// 隐式前提（demux 线程是我们自己起的 std::thread）。这里自带实现，零平台依赖，
// 也能在桌面自测里用标准测试向量直接验证。
#pragma once

#include <string>

namespace KodiInput
{
// 输入按 UTF-8 字节处理（与 Authx 的签名串一致），返回小写十六进制。
std::string Md5Hex(const std::string& input);
} // namespace KodiInput
