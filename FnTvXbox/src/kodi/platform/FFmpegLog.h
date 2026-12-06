// SPDX-License-Identifier: AGPL-3.0-or-later
// 把 ffmpeg 的 av_log 接进 playback.log。
//
// 为什么必须接（t110 实机教训）：HLS 的失败几乎都在 libavformat 内部发生
// （parse_playlist / open_input / av_probe_input_buffer），不接这条线，
// 日志里只剩我们自己的 NestedIoOpen/NestedIoRead，看不到 hls 说了什么 ——
// 表现就是「读到主清单之后静默卡死 30 秒」，完全无法定位。
//
// 级别映射：ffmpeg 的 AV_LOG_PANIC..ERROR → LOGERROR，WARNING → LOGWARNING，
// 其余（INFO/VERBOSE/DEBUG）→ LOGDEBUG（DEBUG 级别才输出，避免刷屏）。
#pragma once

namespace KodiCompat
{
// 幂等；由 App 在播放层初始化时调一次。调用后 libav* 的所有日志都会进 playback.log。
void InstallFFmpegLogBridge();
} // namespace KodiCompat
