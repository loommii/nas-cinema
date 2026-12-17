// SPDX-License-Identifier: AGPL-3.0-or-later
// HLS WebVTT 字幕旁路（自研，c 类）。
//
// 为什么需要它（issue #48）：转码档的 subtitle.m3u8 列全片，但 .vtt 由服务端按转码
// 进度惰性生成——进度内是只有头的空分片，进度外挂约 30 s 才 404。FFmpeg hls demuxer
// 把字幕当同步流读，会把音视频主流拖死，所以主清单已剥离字幕 rendition（见
// demux/HlsPlaylistStrip.h）。这里按「当前播放位置只取覆盖它的那一个分片」独立取字幕，
// 失败/空片只影响字幕自己，不碰主流。
#pragma once

#include "kodi/contracts/Platform.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class IInputStream;

namespace KodiSubtitles
{
// subtitle.m3u8 里的一段。
struct HlsSubtitleSegment
{
  std::string url;        // 绝对地址
  int64_t startUs{0};     // 相对片头的起点（微秒，按前面各段 EXTINF 累加）
  int64_t durationUs{0};  // EXTINF 时长（微秒）
};

// 清单加载的终态。只有 Ready 才表示字幕源真的能按新清单工作；Failed 是重试耗尽。
enum class HlsPlaylistState
{
  Loading = 0,
  Ready,
  Failed,
};

// 解析 subtitle.m3u8（VOD 全量媒体清单）。相对 URI 按 playlistUrl 的目录展开。
// 解析失败/无段返回空。输入允许 UTF-8 BOM。
std::vector<HlsSubtitleSegment> ParseHlsSubtitlePlaylist(const std::string& playlistText,
                                                         const std::string& playlistUrl);

// 给定媒体位置（微秒），返回覆盖它的段下标；pos < 0 或超出总时长返回 -1。
int HlsSubtitleSegmentForPosition(const std::vector<HlsSubtitleSegment>& segments, int64_t posUs);

// 把完整 .vtt 文本解析成 cue 列表（复用 CWebVTTHandler：时间行 + X-TIMESTAMP-MAP）。
// cue 的 startTime/stopTime 是绝对媒体微秒（DVD_TIME_BASE 单位）。
//
// 时间轴与 FFmpeg 补丁的 unwrap_cue_pts 对齐：X-TIMESTAMP-MAP 的 MPEGTS 在 33 位 PES 时钟上，
// 放到离 mediaRefRawUs（媒体原始 PTS 参照点，同是 33 位时钟刻度、微秒）最近的那个周期，
// 再减去 containerStartUs（容器 start_time，微秒；播放时钟从片内 0 开始）。
// 没有 X-TIMESTAMP-MAP 的分片保持 LOCAL/相对时间原样。
struct HlsVttCue
{
  std::string text;
  double startTime{0};
  double stopTime{0};
  bool useMargins{false};
  int marginLeft{0};
  int marginRight{0};
  int marginVertical{0};
};
// containerStartUs：容器起始偏移（微秒）。mediaRefRawUs < 0 表示用 containerStartUs
// 作参照（无额外信息时）。畸形 cue 丢弃而不抛异常。
bool ParseHlsVttText(const std::string& vttText, double containerStartUs,
                     std::vector<HlsVttCue>& out, double mediaRefRawUs = -1.0);

// 旁路取片线程。线程只做「拉清单 → 按位置取一个 .vtt → 校验 → 放待处理」，
// 结果放进 pending 由播放线程在 Process() 里取走（libass 事件表只由播放线程写，
// 避免跨线程碰 libass）。
//
// 失效与重拉：Flush/seek 由播放线程调 Invalidate()（推进 generation、清 pending、
// 中断在途请求），后台线程发现 generation 变了就丢弃旧响应并按新位置重拉当前分片。
class CHlsSubtitleSource
{
public:
  using StreamFactory = std::function<std::shared_ptr<IInputStream>(const std::string& url)>;

  CHlsSubtitleSource(std::string playlistUrl, StreamFactory factory);
  ~CHlsSubtitleSource();

  CHlsSubtitleSource(const CHlsSubtitleSource&) = delete;
  CHlsSubtitleSource& operator=(const CHlsSubtitleSource&) = delete;

  void Start();
  void Stop();                       // 置 abort、打断在途请求并 Join；可重复调用
  void Abort() { Stop(); }           // 与 Stop 同义（关闭路径用它）
  void SetPosition(int64_t posUs);   // 播放线程每帧更新；线程据此决定取哪段
  // seek/flush：丢弃待处理与在途的旧分片，按当前位置重拉（同段也重拉）。
  void Invalidate();
  HlsPlaylistState GetPlaylistState() const;

  // 播放线程取走待处理的 .vtt 原文批次（每次分片一份）。没有则返回 false。
  // 播放线程拿到后交给 COverlayCodecWebVTT 解析（时间行 + X-TIMESTAMP-MAP 与实时路径同源）。
  bool TakeVtt(std::vector<std::string>& out);
  bool HasPending() const;

  // 诊断（自测用）：已请求的 .vtt 次数、失败次数。
  int GetFetchCount() const;
  int GetFetchFailures() const;

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};
} // namespace KodiSubtitles
