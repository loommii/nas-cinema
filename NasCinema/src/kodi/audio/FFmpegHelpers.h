// SPDX-License-Identifier: GPL-2.0-or-later
// 对应 Kodi cores/FFmpeg.h 里 FFMPEG_HELP_TOOLS::{FFMpegException, FFMpegErrorToString} 的最小子集。
// 只给 audio/AEEncoderFFmpeg 用（#142）；Kodi 原头还含 ffmpeg 日志桥/编码器工具，本项目不需要。
#pragma once

#include "kodi/platform/StringUtils.h"

#include <exception>
#include <string>
#include <utility>

extern "C" {
#include <libavutil/error.h>
}

namespace FFMPEG_HELP_TOOLS
{
struct FFMpegException : public std::exception
{
  std::string s;
  template<typename... Args>
  FFMpegException(const std::string& fmt, Args&&... args)
    : s(StringUtils::Format(fmt.c_str(), std::forward<Args>(args)...))
  {
  }
  const char* what() const noexcept override { return s.c_str(); }
};

inline std::string FFMpegErrorToString(int err)
{
  char buf[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(err, buf, sizeof(buf));
  return buf;
}
} // namespace FFMPEG_HELP_TOOLS
