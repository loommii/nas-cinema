// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDCodecs/DVDCodecs.h，归类 a（原样复制）。
//
// 解码器选项：`Open()` 把这里的键值对逐个 av_opt_set 到 AVCodecContext。
// 当前没有调用方传非空选项（Kodi 只在 EDL/去隔行调参时用），接口签名仍与上游对齐。
#pragma once

#include <string>
#include <vector>

// 对应 Kodi DVDStreamInfo.h:19-20 的两个 codecOptions 位。
// 契约的 CDVDStreamInfo 保留了 codecOptions 字段但没有这两个宏，所以在 codec 模块补上。
// CODEC_FORCE_SOFTWARE：禁止硬解（解码器 Open 时据此决定线程模型与 get_format 分支）
// CODEC_ALLOW_FALLBACK：硬解失败允许回落软解（我们恒允许，见 DVDVideoCodecFFmpeg.cpp）
#define CODEC_FORCE_SOFTWARE 0x01
#define CODEC_ALLOW_FALLBACK 0x02

class CDVDCodecOption
{
public:
  CDVDCodecOption(const std::string& name, const std::string& value) : m_name(name), m_value(value) {}
  std::string m_name;
  std::string m_value;
};

class CDVDCodecOptions
{
public:
  std::vector<CDVDCodecOption> m_keys;
};
