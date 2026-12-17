// SPDX-License-Identifier: AGPL-3.0-or-later
// 极简 URL 解析 + 百分号编解码，归类 c（重写：Kodi 的 CURL 有 20 多个成员，
// 我们只要拆出 scheme/host/port/path+query，以及按 Authx 的规则重排查询串）。
//
// 不用 WinRT 的 Windows::Foundation::Uri：Authx 签名要的是未解码的原始 path 与
// 按键名升序、值已解码的查询串两样东西，Uri 会把两者都归一化（大小写、转义、
// 参数顺序），签名就对不上了。
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace KodiInput
{
struct ParsedUrl
{
  std::string scheme;  // 小写，如 "http"
  std::string host;    // 不含端口；IPv6 去掉方括号
  uint16_t port{0};    // 未写端口时按 scheme 给默认值
  std::string path;    // 以 '/' 开头，不含 query
  std::string query;   // 不含 '?'；无 query 时为空

  bool valid{false};
  bool IsHttp() const { return scheme == "http" || scheme == "https"; }
  // 签名用的路径（含 /v 前缀、不含 query）
  std::string SignPath() const { return path; }
  std::string HostHeader() const;
};

ParsedUrl ParseUrl(const std::string& url);

// 日志用的脱敏 URL：只留 scheme+host+path（去掉 query 与 userinfo）。
// 本地路径（没有 scheme://）原样返回：它不含凭据，去掉反而看不出是哪个文件。
// 不带 scheme 但带 query 的字符串也按同样规则截掉 query。
std::string RedactUrl(const std::string& url);

// 百分号解码（'+' 不转空格：签名侧服务端用的是 queryParameter，不按表单语义解）
std::string PercentDecode(const std::string& text);

// 按键名升序重排查询串（同名参数保持原有相对顺序）。
// 这是 Authx 在 GET 带 query 时的签名输入；值先做百分号解码。
std::string SortedQueryPayload(const std::string& query);

// 拆 "k=v&k=v" 为有序键值对（值保持原始转义形态，不解码）
std::vector<std::pair<std::string, std::string>> SplitQuery(const std::string& query);
} // namespace KodiInput
