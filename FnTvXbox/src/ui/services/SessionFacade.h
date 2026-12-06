// SPDX-License-Identifier: AGPL-3.0-or-later
// IVodApi.h 的会话/簿记门面实现（ISession / IServerBook / IAccountBook / ISearchHistory）。
//
// 存储语义照 C# 版（SessionStore/ServerStore/AccountStore/SearchHistory）：
//   · 键名与分隔符见 Stores.h；
//   · ClearToken 只删 token、保留 host/user（回归问题 N2）；
//   · host 在 LocalSettings 里保持 C# 的「带 scheme」形态，契约面对外（ISession::Host /
//     ServerEntry::host）统一去掉 scheme（IVodApi.h 注明 host 不含 scheme）。
#pragma once

#include "ui/contracts/IVodApi.h"
#include "ui/contracts/IUiServices.h"

#include <memory>
#include <string>
#include <string_view>

namespace ui::services
{

// "http://192.168.1.10:45346" → "192.168.1.10:45346"；没有 scheme 时原样返回。
std::string StripScheme(std::string_view host);
// "192.168.1.10:45346" → "http://192.168.1.10:45346"；已带 scheme 时原样返回。
std::string ToBaseUrl(std::string_view host);
// 拆 host[:port]；port 缺省为 0。
void SplitHostPort(std::string_view hostWithoutScheme, std::string& host, uint16_t& port);
// 拼回 host[:port]。
std::string JoinHostPort(std::string_view host, uint16_t port);

} // namespace ui::services
