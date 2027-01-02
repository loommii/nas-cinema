// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDDemuxers/DVDDemuxFFmpeg.h，归类 b。
// 22.0 对齐（#138 S4a）：IsStreaming、ProbedStream（m_probedStreams）与 Save/Restore/Clear
// ProbedStreamParameters。未移植：章节（m_chapters，上游 22.0 GetChapter* 改用 ChapterFFmpeg）、
// CLanguageTag（我们仍用 std::string 语言码，见 .cpp 顶注释）。
//
// 补丁（相对上游）：
//   1. `CDVDDemux`（含 StreamType/StreamSource/CDemuxStream*）改由契约
//      `kodi/contracts/DemuxPacket.h` 提供 —— 契约是这些类型的唯一定义
//      （contracts/README.md 规则三），本头不再重复声明。
//   2. `std::shared_ptr<CDVDInputStream>` → `std::shared_ptr<IInputStream>`（契约接口）。
//   3. 删 `CDemuxStreamSubtitleFFmpeg` / `CDemuxStreamTeletext` / `ProgramInfo` /
//      `HLSSelectProgram` / `GetPrograms` / `SetProgram` / `SeekChapter` 系列
//      （不做节目切换、不做章节）。
//   4. 删 `#include "threads/CriticalSection.h"` 与 `threads/SystemClock.h`，
//      改用契约的 `CCriticalSection` 与 `platform/TimeUtils.h` 的 `EndTime`。
//   5. `m_parsers` 的 value 用 `std::unique_ptr<CDemuxParserFFmpeg>`（同上游）。
//   6. `m_pkt.pkt` 仍是 `AVPacket` 值，但初始化为 `{}` 而不是 memset。
//   7. `XbmcThreads::EndTime` 在契约里只有「构造 + 判到期」，没有上游的 `Set()/SetInfinite()`，
//      故加两个私有 helper（SetTimeout/SetTimeoutInfinite）就地重建对象，语义与上游一致。
//   8. 加 `m_demuxerId`（上游在 CDVDDemux 基类里用 NewGuid() 生成，契约的 IDemuxer 没有该成员，
//      但 DemuxPacket::demuxerId 要填）。
//   9. 契约的 CDemuxStream 没有 `flags`（上游的 StreamFlags）与 CDemuxStreamAudio 的
//      `iChannelLayout`/`m_channelLayoutName`：前者不设，后者用 `strAudioCodecName` 承载声道布局名。
#pragma once

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Demuxer.h"

#include "kodi/demux/HlsPlaylistStrip.h"
#include "kodi/platform/CriticalSection.h"
#include "kodi/platform/TimeUtils.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

enum class TRANSPORT_STREAM_STATE
{
  NONE,
  READY,
  NOTREADY,
};

// 对应 DVDDemuxFFmpeg.h:32-41 / :43-53
// 只留 video/audio 两种：字幕流不建 CDemuxStream 子类（AddStream 里落到基类）。
class CDemuxStreamVideoFFmpeg : public CDemuxStreamVideo
{
public:
  explicit CDemuxStreamVideoFFmpeg(AVStream* stream) : m_stream(stream) {}
  std::string GetStreamName() override;

  std::string m_description;

protected:
  AVStream* m_stream = nullptr;
};

class CDemuxStreamAudioFFmpeg : public CDemuxStreamAudio
{
public:
  explicit CDemuxStreamAudioFFmpeg(AVStream* stream) : m_stream(stream) {}
  std::string GetStreamName() override;

  std::string m_description;

protected:
  AVStream* m_stream = nullptr;
};

// 对应 DVDDemuxFFmpeg.h:68-74：mpegts 的码流解析器（从第一帧里补 extradata）
class CDemuxParserFFmpeg
{
public:
  ~CDemuxParserFFmpeg();
  AVCodecParserContext* m_parserCtx = nullptr;
  AVCodecContext* m_codecCtx = nullptr;
};

struct StereoModeConversionMap;

// 对应 DVDDemuxFFmpeg.h:80-180
class CDVDDemuxFFmpeg : public IDemuxer
{
public:
  CDVDDemuxFFmpeg();
  ~CDVDDemuxFFmpeg() override;

  CDVDDemuxFFmpeg(const CDVDDemuxFFmpeg&) = delete;
  CDVDDemuxFFmpeg& operator=(const CDVDDemuxFFmpeg&) = delete;

  // --- IDemuxer ---
  bool Open(const std::shared_ptr<IInputStream>& input, bool fileinfo) override;
  void Dispose() override;
  bool Reset() override;
  void Flush() override;
  void Abort() override;
  DemuxPacket* Read() override;
  bool SeekTime(double time, bool backwards, double* startpts) override;
  bool SeekByte(int64_t pos) override;
  int GetStreamLength() override;
  CDemuxStream* GetStream(int iStreamId) const override;
  std::vector<CDemuxStream*> GetStreams() const override;
  int GetNrOfStreams() const override;
  void SetSpeed(int iSpeed) override;
  void FillBuffer(bool mode) override { m_fillBuffer = mode; }
  std::string GetFileName() override;
  std::string GetContainerFormat() const override;
  // 致命 HTTP 错误（additive）：任一子流/主输入收到 4xx（408/416/VTT 除外）后非 0，
  // 见 contracts/Demuxer.h 的 IDemuxer::GetFatalError。
  int GetFatalError() const override;

  // 对应 DVDDemuxFFmpeg.h:95：seek 之后要保留「下一帧是关键帧」的标记，
  // Read() 会把它翻成 DemuxPacket::recoveryPoint（h264 的 IDR 判定靠它）
  DemuxPacket* ReadInternal(bool keep);
  bool Aborted();
  std::string GetStreamCodecName(int iStreamId);

  AVFormatContext* m_pFormatContext{nullptr};
  std::shared_ptr<IInputStream> m_pInput;

  // 主清单剥离后的内存副本（只有 HLS 主清单带 SUBTITLES rendition 时才非空）。
  // 副输入不换 m_pInput：嵌套子请求仍要经原输入的 CreateNested 走每请求 Authx。
  std::shared_ptr<IInputStream> m_playlistInput;

  // 被剥掉的字幕 rendition（绝对 URL），字幕旁路按它去拉 subtitle.m3u8。
  const std::vector<HlsSubtitleRendition>& GetHlsSubtitleRenditions() const
  {
    return m_hlsSubtitleRenditions;
  }
  // 合成旁路字幕流的 uniqueId 基准（避开真实 AVStream 的 index；服务端字幕轨号也远小于此）。
  static constexpr int kHlsSubtitleStreamBase = 9000;
  // 合成字幕流对应哪个 subtitle.m3u8；找不到返回空串（覆盖 IDemuxer 的默认实现）。
  std::string GetHlsSubtitlePlaylistUrl(int uniqueId) const override;
  // 容器起始 PTS（微秒，与 ConvertTimestamp 减掉的 start_time 同值）。
  double GetStartTimeUs() const override;
  // 22.0：流式源判定（输入层 IsStreaming 或容器名 hls/applehttp/dash/rtsp/live_flv）
  bool IsStreaming() const override;

protected:
  friend class CDemuxStreamAudioFFmpeg;
  friend class CDemuxStreamVideoFFmpeg;

  CDemuxStream* AddStream(int streamIdx);
  void AddStream(int streamIdx, CDemuxStream* stream);
  void CreateStreams(unsigned int program = UINT_MAX);
  void DisposeStreams();
  void ParsePacket(AVPacket* pkt);
  // 22.0：mpegts 重开时绕开 avformat_find_stream_info()，用它把首次探测到的流参数存下/放回
  void SaveProbedStreamParameters();
  void RestoreProbedStreamParameters();
  void ClearProbedStreamParameters();
  TRANSPORT_STREAM_STATE TransportStreamAudioState();
  TRANSPORT_STREAM_STATE TransportStreamVideoState();
  bool IsTransportStreamReady();
  void ResetVideoStreams();
  void TryStripHlsSubtitleRenditions();
  double ConvertTimestamp(int64_t pts, int den, int num);
  bool IsProgramChange();

  std::string GetStereoModeFromMetadata(AVDictionary* pMetadata);
  std::string ConvertCodecToInternalStereoMode(const std::string& mode,
                                               const StereoModeConversionMap* conversionMap);

  void GetL16Parameters(int& channels, int& samplerate);
  double SelectAspect(AVStream* st, bool& forced);

  StreamHdrType DetermineHdrType(AVStream* pStream);

  // 契约的 EndTime 只暴露「构造 + 判到期」，上游的 Set()/SetInfinite() 在这里等价重建。
  // 无限等待用一个显式标志表示：0ms 的 EndTime 会立刻到期，不能拿它当无限。
  void SetTimeout(std::chrono::milliseconds duration)
  {
    m_timeout = XbmcThreads::EndTime<>(duration);
    m_timeoutInfinite = false;
  }
  void SetTimeoutInfinite() { m_timeoutInfinite = true; }

  // ---- HLS 嵌套请求 ----
  // hls 解复用器自己开子播放列表 / 分片 / init 段 / 密钥（ffmpeg hls.c 的 open_url
  // 走 AVFormatContext::io_open）。这些 URL 同样要每请求签 Authx，所以把 io_open
  // 落到输入层（IInputStream::CreateNested），而不是 ffmpeg 自带的 http 协议。
  // 回调拿到的 AVFormatContext 是 hls 的外层上下文，其 opaque 就是本对象。
  struct NestedIo
  {
    std::shared_ptr<IInputStream> input;
    AVIOContext* pb{nullptr};
    // 回调里没有 AVFormatContext 可拿（opaque 是我们的 NestedIo 而不是 self），
    // 读之前要看一眼 abort 就必须自带这条回指。
    CDVDDemuxFFmpeg* owner{nullptr};
    // 子 URL（判断是否字幕旁路的 subtitle.m3u8 / .vtt：那些 4xx 不算主视频致命）。
    std::string url;
    // 前几次读取留痕（t110 排查：分片到底有没有被读、读到多少字节）。
    int loggedReads{0};
    int64_t totalRead{0};
  };
  static int NestedIoOpen(AVFormatContext* s, AVIOContext** pb, const char* url, int flags,
                          AVDictionary** options);
  static int NestedIoClose(AVFormatContext* s, AVIOContext* pb);
  static int NestedIoRead(void* opaque, uint8_t* buf, int size);
  static int64_t NestedIoSeek(void* opaque, int64_t offset, int whence);
  void CloseNestedIoIf(NestedIo* entry);
  void CloseNestedIo();

  std::vector<std::unique_ptr<NestedIo>> m_nestedIo;
  std::mutex m_nestedMutex; // Abort() 在别的线程遍历；开/关只在解封装线程
  bool m_bHls{false};
  // 致命 HTTP 状态码汇总：主输入或任一 HLS 嵌套流（分片/子清单）收到的首个 4xx
  // （408/416 与 .vtt 字幕请求除外）。只记音频/视频流，字幕旁路（subtitle.m3u8 / .vtt）
  // 的 4xx 不记（字幕失败不能打断主视频）。读在播放线程、写在网络线程，用 atomic。
  std::atomic<int> m_fatalHttpStatus{0};
  void NoteFatalStatus(int status, std::string const& url);

  CCriticalSection m_critSection;
  std::map<int, CDemuxStream*> m_streams;
  std::map<int, std::unique_ptr<CDemuxParserFFmpeg>> m_parsers;

  AVIOContext* m_ioContext{nullptr};

  double m_currentPts{DVD_NOPTS_VALUE}; // 用于估算流的实际长度
  bool m_bMatroska{false};
  bool m_bAVI{false};
  bool m_bSup{false};
  int m_speed{DVD_PLAYSPEED_NORMAL};
  unsigned int m_program{UINT_MAX};
  unsigned int m_streamsInProgram{0};
  unsigned int m_newProgram{UINT_MAX};
  unsigned int m_initialProgramNumber{UINT_MAX};
  int m_seekStream{0};

  XbmcThreads::EndTime<> m_timeout{std::chrono::milliseconds(0)};
  bool m_timeoutInfinite{true};

  // ffmpeg 只能在「拿到包」时才知道节目变了，所以把那个包存下来，
  // 下一轮 Read 先发 STREAMCHANGE（对应上游注释）
  struct
  {
    AVPacket pkt{};
    int result{-1}; // av_read_frame 的返回值
  } m_pkt;

  struct AVCodecParametersDeleter
  {
    void operator()(AVCodecParameters* codecpar) const { avcodec_parameters_free(&codecpar); }
  };

  struct ProbedStream
  {
    std::unique_ptr<AVCodecParameters, AVCodecParametersDeleter> codecpar;
    AVRational rFrameRate{0, 0};
    AVRational avgFrameRate{0, 0};
    AVRational sampleAspectRatio{0, 0};
  };
  // What avformat_find_stream_info() established, kept across the transport stream re-open.
  std::map<int, ProbedStream> m_probedStreams;

  bool m_streaminfo{true};
  bool m_reopen{false};
  bool m_checkTransportStream{false};
  bool m_fillBuffer{false};
  int m_displayTime{0};
  double m_dtsAtDisplayTime{DVD_NOPTS_VALUE};
  bool m_seekToKeyFrame{false};
  double m_startTime{0};
  int64_t m_demuxerId{-1};
  std::vector<HlsSubtitleRendition> m_hlsSubtitleRenditions;
};
