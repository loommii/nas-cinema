// SPDX-License-Identifier: AGPL-3.0-or-later
// mDNS 发现 `_trim_media._tcp.local` 的报文构造/解析（纯字节处理，可在桌面自测）。
//
// 不用 Windows.Networking.ServiceDiscovery.Dnssd：那套 API 只能注册/发布本机服务，
// 不能浏览局域网其他设备（C# 版 ServerDiscovery.cs:22-25 的结论）。
// 这里照 C# 版的做法：往 224.0.0.251:5353 发 PTR 查询，收回应答后解析 PTR/SRV/A。
#pragma once

#include "ui/contracts/IUiServices.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ui::services
{

inline constexpr char kMdnsServiceType[] = "_trim_media._tcp.local";
inline constexpr char kMdnsGroup[] = "224.0.0.251";
inline constexpr uint16_t kMdnsPort = 5353;

// 一条 PTR 查询（`_trim_media._tcp.local` IN PTR）；ID=0、flags=0、QDCOUNT=1。
std::vector<uint8_t> BuildMdnsPtrQuery(std::string_view serviceType = kMdnsServiceType);

// 解析一个 mDNS 响应报文，把「PTR 实例名 + SRV 端口/目标 + A 地址」拼成服务器列表。
// 只合并同一报文内的记录（C# 版同样是单报文内先收集再拼装）；解析失败返回空。
std::vector<ui::DiscoveredServer> ParseMdnsResponse(std::string_view packet);

// 服务名是 Base64 编码的服务器名（官方 VideoServerModel.getRealServerName()）；
// 解不出可读文本时原样返回。
std::string DecodeMdnsServerName(std::string_view serviceName);

} // namespace ui::services
