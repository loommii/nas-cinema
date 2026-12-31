// SPDX-License-Identifier: AGPL-3.0-or-later
// mDNS 发现 `_trim_media._tcp.local` 的报文构造/解析（纯字节处理，可在桌面自测）。
//
// 微软 UWP 没有可用的 mDNS 浏览 API：DnssdServiceWatcher 官方标注不支持（isn't supported），
// DnssdServiceInstance 只能注册本机服务（issue #133 / Which networking technology? 文档）。
// 唯一受支持路线是 DatagramSocket 自建报文：往 224.0.0.251:5353 发 PTR 查询（QU 位要求
// 单播回源端口），收回应答后解析 PTR/SRV/A。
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
// QCLASS=0x8001：IN + QU（unicast-response），让 NAS 把应答单播回查询源端口 ——
// 绑临时端口时 QU=0 收不到任何回包（2026-12-31 本机实测）。
std::vector<uint8_t> BuildMdnsPtrQuery(std::string_view serviceType = kMdnsServiceType);

// 解析一个 mDNS 响应报文，把「PTR 实例名 + SRV 端口/目标 + A 地址」拼成服务器列表。
// 只合并同一报文内的记录；TXT 等其它记录忽略，多实例/多端口都保留；解析失败返回空。
std::vector<ui::DiscoveredServer> ParseMdnsResponse(std::string_view packet);

// 服务名是 Base64 编码的服务器名（官方 VideoServerModel.getRealServerName()）；
// 解不出可读文本时返回空串（页面显示「未命名服务器」）。
std::string DecodeMdnsServerName(std::string_view serviceName);

} // namespace ui::services
