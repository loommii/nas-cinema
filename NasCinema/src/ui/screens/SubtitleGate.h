// SPDX-License-Identifier: AGPL-3.0-or-later
//
// 选轨能力闸门的纯函数部分（无屏状态依赖），供播放页与桌面自测共用。
//
// 为什么单独成头：判据要在没有播放器、没有服务端的情况下被自测直接验证；
// 放在 PlayerScreen 的私有静态方法里测不到（它会拖进整个屏与 WinRT 依赖）。
#pragma once

#include <cctype>
#include <string>

namespace ui
{

// 外挂格式白名单：只认外挂解析器真实支持的格式（`DVDFactorySubtitle` 的嗅探表 + WebVTT）。
// `format` 为空时按内容嗅探，不拦（服务端没给格式名时不能凭猜测拒绝）。
inline bool IsSupportedTextSubtitleFormat(std::string const& format)
{
  if (format.empty()) return true;
  std::string ext = format;
  for (char& c : ext)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  static constexpr char const* kSupported[] = {"srt", "ass",  "ssa", "sub",  "mpl2",
                                               "vplayer", "smi", "sami", "vtt"};
  for (char const* s : kSupported)
    if (ext == s) return true;
  return false;
}

} // namespace ui
