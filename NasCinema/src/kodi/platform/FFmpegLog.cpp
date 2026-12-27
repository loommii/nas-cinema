// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kodi/platform/FFmpegLog.h"

#include "kodi/contracts/Platform.h"
#include "kodi/platform/KodiLog.h"

#include <atomic>
#include <cstdio>
#include <string>

extern "C" {
#include <libavutil/log.h>
}

namespace KodiCompat
{
namespace
{
std::atomic<bool> g_installed{false};

int MapLevel(int avLevel)
{
  // 与 FFmpegLog.h 的注释一致（代码评审 P1-5）：ffmpeg 的 INFO 及以下一律落到 LOGDEBUG。
  // 理由：libavformat 每个 HLS 分片都有几条 INFO（"Opening '...' for reading" 之类），
  // 映射成 LOGINFO 会把 20 MB 的轮转预算在长播中挤掉关键业务日志。
  // 只有 WARNING/ERROR 才值得在默认 INFO 级别下进 playback.log。
  if (avLevel <= AV_LOG_ERROR)
    return LOGERROR;
  if (avLevel <= AV_LOG_WARNING)
    return LOGWARNING;
  return LOGDEBUG;
}

// av_log 回调可能在任意线程（解封装线程 / hls 内部）触发，CLog 本身是线程安全的。
void FFmpegLogCallback(void* /*avcl*/, int level, const char* fmt, va_list vl)
{
  if (!fmt)
    return;
  // 自定义回调不走 av_vlog 的默认级别过滤（`level > av_log_level` 只在 av_log_default_callback
  // 里），这里必须自己按 av_log_get_level() 限级。否则 AV_LOG_TRACE 的逐 sample 表项
  // （mov 的 stts/ctts 动辄几万行）会在 debug 级别下把解封装拖过 30 s 打开超时。
  if (level > av_log_get_level())
    return;
  // 先量长度再格式化：av_log 的 format 不支持我们的 Format.h 规格，
  // 只能用 vsnprintf 走一遍（ffmpeg 用 %s/%d/%lld/%d64 这类 C 风格）。
  va_list copy;
  va_copy(copy, vl);
  const int need = std::vsnprintf(nullptr, 0, fmt, copy);
  va_end(copy);
  if (need <= 0)
    return;

  std::string text(static_cast<size_t>(need) + 1, '\0');
  std::vsnprintf(text.data(), text.size(), fmt, vl);
  text.resize(static_cast<size_t>(need));

  // ffmpeg 的消息常以换行结尾，去掉避免日志里出现空行。
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.pop_back();
  if (text.empty())
    return;

  // 预固定 [ffmpeg] 前缀：与我们的模块日志区分开，便于 grep。
  CLog::Log(MapLevel(level), "[ffmpeg] {}", text);
}
} // namespace

void InstallFFmpegLogBridge()
{
  if (g_installed.exchange(true))
    return;
  // AV_LOG_DEBUG：hls 的段级日志都在这一档；回调入口会按 av_log_get_level() 过滤，
  // CLog 自己的级别门控会再过滤一次（默认 INFO 级别下，调试期要看的段级线索需要
  // dev-loglevel.txt 开 debug）。
  // 不降到 VERBOSE：hls 的 `Opening '...' for reading`、探测候选格式这些都在 VERBOSE，
  // 是 t110 定位「主清单读完后静默 30 秒」的关键证据，必须保留在 DEBUG 档可达。
  av_log_set_level(AV_LOG_DEBUG);
  av_log_set_callback(&FFmpegLogCallback);
  CLog::Log(LOGINFO, "ffmpeg 日志桥已接通（av_log → playback.log）");
}
} // namespace KodiCompat
