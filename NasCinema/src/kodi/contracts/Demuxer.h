// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。仅声明，无实现。
#pragma once

// demux 的两个边界：
//   1) IInputStream —— 字节流（我们的实现是「HTTP + 每请求 Authx 签名」）。
//      对应 Kodi DVDInputStreams/DVDInputStream.h:50-215。
//   2) IDemuxer —— 包流。对应 DVDInputStreams/DVDInputStream.h:131-153（IDemux）
//      + DVDDemuxers/DVDDemux.h（CDVDDemux 的其余方法）。
//
// 【为什么这层是硬约束】fnOS 的媒体接口每个请求都要一份 nonce+timestamp+sign。
// 把签名做在 AVIOContext 的 read/seek 回调里是唯一正确位置：
// 这样 ffmpeg 每次 Range 请求都会拿到新鲜签名（对应 Kodi 的 dvd_file_read/dvd_file_seek，
// DVDDemuxFFmpeg.cpp:349-365）。把签名塞进一次性的 http header 一定会在 seek/重连时 401。

#include "DemuxPacket.h"
#include "PlaybackTypes.h"
#include "kodi/filesystem/IFileTypes.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// DVDInputStream.h:37-41（22.0 起把 SEEK_POSSIBLE 改名为 DVDSTREAM_SEEK_POSSIBLE，避免与 POSIX 名冲突）
#define DVDSTREAM_SEEK_POSSIBLE 0x10 // 用于检测协议是否支持 seek（DVDDemuxFFmpeg.cpp:352）
#define DVDSTREAM_BLOCK_SIZE_FILE (2048 * 16)

enum DVDStreamType
{
  DVDSTREAM_TYPE_NONE = 0,
  DVDSTREAM_TYPE_FILE,
  DVDSTREAM_TYPE_DVD,
  DVDSTREAM_TYPE_HTTP,
  DVDSTREAM_TYPE_FFMPEG, // 允许 avformat 自己打开（我们用不到：不能逐请求带 Authx）
  DVDSTREAM_TYPE_ADDON = 14
};

// 对应 CDVDInputStream（只保留播放需要的成员）
class IInputStream
{
public:
  virtual ~IInputStream() = default;

  virtual bool Open() = 0;
  virtual void Close() = 0;

  // 返回实际读到的字节数；<=0 视为 EOF/错误（Kodi 语义：0=EOF，<0=错误）
  virtual int Read(uint8_t* buf, int buf_size) = 0;
  // whence 用 SEEK_SET/SEEK_CUR/SEEK_END 或 DVDSTREAM_SEEK_POSSIBLE；返回新位置，
  // DVDSTREAM_SEEK_POSSIBLE 返回非 0 表示可 seek
  virtual int64_t Seek(int64_t offset, int whence) = 0;
  virtual int64_t GetLength() = 0;

  virtual std::string& GetContent() = 0; // 服务器给的 Content-Type，用于 format 提示
  virtual std::string GetFileName() = 0;

  virtual bool IsEOF() = 0;
  virtual void Abort() = 0;
  virtual int GetBlockSize() = 0;   // ffmpeg AVIOContext 的 buffer 尺寸来源
  virtual bool IsRealtime() = 0;    // 直播/边下边播：影响起播时钟（VideoPlayer.cpp:2041-2046）

  // 嵌套 URL 支持（HLS 用，additive、带默认实现）。
  //
  // 背景：主播放列表只能走 AVIOContext（每请求签 Authx），但 hls 解复用器会自己
  // 打开子播放列表、分片、init 段与密钥（ffmpeg `hls.c` 的 `open_url` 走
  // `AVFormatContext::io_open`），这些 URL 同样要签名。解封装器把 io_open 落到
  // 输入层，由输入层为每个绝对子 URL 新建一条流（ffmpeg 传进来的 URL 已由
  // `ff_make_absolute_url` 展开）。
  //
  // 返回 nullptr = 本输入不支持嵌套 URL（解封装器记一条 ERROR 并拒绝该流，
  // 不会静默退回到 ffmpeg 自带的 http 协议 —— 那条路没有 Authx，必然 401）。
  virtual std::shared_ptr<IInputStream> CreateNested(const std::string& /*absoluteUrl*/)
  {
    return nullptr;
  }
  virtual bool SupportsNested() { return false; }

  // 缓存状态 / 限速（#99，additive、带默认实现）：Kodi 的 CDVDInputStreamFile 经
  // XFILE::SCacheStatus 把 FileCache 的已缓存字节与速率给 CVideoPlayer::GetCachingTimes，
  // 并在 OpenDemuxStream 里调 SetReadRate(源码率) 让后台缓存线程按 1.1x 限速。
  // 不套缓存的输入流（本地文件/内存/未启用缓存的 HTTP）沿用默认实现即可（旧实现无需改动）。
  virtual bool GetCacheStatus(XFILE::SCacheStatus* /*status*/) { return false; }
  virtual void SetReadRate(uint32_t /*rate*/) {}

  // 浏览器/HTTP 层本次打开/读取中收到的首个「链接失效」类状态码（additive、带默认实现，0 = 无）。
  // 官方 `IjkVideoView` 把 HTTP 4xx（408/416 除外）当致命错误：410 → 「链接失效」错误页并重试
  // 重新建会话，其它 4xx 归成 404。我们原先只把它们当 permanent 返回 -1，ffmpeg hls 解复用器
  // 会一个段一个段跳过、读完整张清单后返回 EOF，播放器误判为自然播完（「播到一半变播放结束」）。
  // 429 例外：它按瞬时错误退避重试，不记致命（否则已恢复的播放会被 Aborted() 打断）。
  // 首次写入为准（后续分片不覆盖先到的码）；解封装器据此终止并上报。
  virtual int GetFatalHttpStatus() const { return 0; }

  // 22.0（additive、带默认实现）：输入层是否属于「流式源」。上游 CDVDInputStream::IsStreaming()
  // （DVDInputStream.cpp:306-309）只在流类型为 ADDON / FFMPEG 时返回 true —— 文件与 HTTP
  // （CDVDInputStreamFile）都算 false，所以我们的 HTTP / 文件 / 内存输入同样保持 false；
  // HLS 等流式容器由解封装器按容器名（DVDDemuxFFmpeg::IsStreaming）兜底判定。
  // 需要更精确语义的输入实现可覆写（CCachedInputStream 透传给内层）。
  virtual bool IsStreaming() const { return false; }
};

// 对应 IDemux + CDVDDemux
class IDemuxer
{
public:
  virtual ~IDemuxer() = default;

  // 打开（内部用 IInputStream 建 AVIOContext，见 DVDDemuxFFmpeg.cpp:272-365）
  virtual bool Open(const std::shared_ptr<IInputStream>& input, bool fileinfo) = 0;
  virtual void Dispose() = 0;

  virtual bool Reset() = 0;
  virtual void Flush() = 0;
  virtual void Abort() = 0;

  // 返回的包由调用方 FreeDemuxPacket；返回 nullptr = 暂时无包（不是 EOF）
  virtual DemuxPacket* Read() = 0;
  virtual bool SeekTime(double time, bool backwards, double* startpts) = 0;
  virtual bool SeekByte(int64_t pos) = 0;

  virtual int GetStreamLength() = 0;
  virtual CDemuxStream* GetStream(int iStreamId) const = 0;
  virtual std::vector<CDemuxStream*> GetStreams() const = 0;
  virtual int GetNrOfStreams() const = 0;

  virtual void SetSpeed(int iSpeed) = 0;
  virtual void FillBuffer(bool mode) = 0; // 缓冲水位提示（VideoPlayer.cpp:1426-1442）
  virtual std::string GetFileName() = 0;
  // issue #95/#98（additive、带默认实现）：解封装器探测到的容器格式名（ffmpeg `iformat->name`，
  // 可能逗号分隔多个别名，如 "hls,applehttp"）。播放信息面板的 STRM 元数据补全用它判断 HLS。
  virtual std::string GetContainerFormat() const { return std::string(); }

  // HLS 字幕旁路（issue #48，additive、带默认实现）：
  // 主清单的字幕 rendition 被剥离后，demuxer 会合成一条 STREAM_SUBTITLE 占位流（无 demux 包）；
  // 传入该流的 uniqueId，返回对应 subtitle.m3u8 的绝对地址，播放层据此开旁路取片。
  // 不是合成流 / 没有剥离过字幕 rendition 时返回空串。
  virtual std::string GetHlsSubtitlePlaylistUrl(int /*uniqueId*/) const { return std::string(); }
  // HLS 字幕旁路时间轴（additive、带默认实现）：容器起始 PTS（微秒），与解封装
  // ConvertTimestamp 从每个包减掉的 start_time 同值；X-TIMESTAMP-MAP 的 MPEGTS 要减掉它
  // 才能落到播放时钟（从片内 0 开始）。没有/不支持返回 0。
  virtual double GetStartTimeUs() const { return 0.0; }

  // 致命错误（additive、带默认实现）：读流期间任何一条 HTTP 子请求收到 4xx（408/416 与按瞬时
  // 错误重试的 429 除外；字幕旁路的 VTT 请求除外）时置位，返回首个状态码（0 = 正常）。官方
  // `IjkVideoView` 收到回放原生回调的 HTTP 码后立即 `onError` 中断播放，由 UI 弹「链接失效」
  // 错误页；我们由解封装器读每个嵌套流后检查、并同时让 `Aborted()` 返回 true 把 ffmpeg hls
  // 的逐段跳过打断。
  virtual int GetFatalError() const { return 0; }

  // 22.0（DVDDemux.h:377，additive、默认 false）：解封装器当前是否是流式源
  // （输入层 IsStreaming 或容器名 hls/applehttp/dash/rtsp/live_flv）。
  virtual bool IsStreaming() const { return false; }
};

// DemuxPacket 的分配/释放（对应 CDVDDemuxUtils，cores/VideoPlayer/DVDDemuxUtils.cpp）
// 关键：尾部必须留 AV_INPUT_BUFFER_PADDING_SIZE 并清零。
namespace CDVDDemuxUtils
{
DemuxPacket* AllocateDemuxPacket(int iDataSize);
DemuxPacket* AllocateDemuxPacket(int iDataSize, int iSideDataElems);
void FreeDemuxPacket(DemuxPacket* pPacket);
} // namespace CDVDDemuxUtils
