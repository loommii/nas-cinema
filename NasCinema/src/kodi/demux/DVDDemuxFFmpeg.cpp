// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers（GPL-2.0-or-later）。
// 22.0 对齐（#138 S4a）：IsStreaming、probe 简化、mpegts probesize=10MB、跳过 mpegts 重开优化的
// 新判据（HEVC/VVC/DTS/TrueHD/HD 音频 tag）、ProbedStream 保存/恢复、SeekTime 越过末尾跳过、
// AVFMT_NOTIMESTAMPS、ParsePacket 改 av_parser_parse2、CreateStreams changes 递增、AddStream 的
// 附件帧丢弃/BPS 码率/mkv 统计帧率吸附/声道布局直读等。
// 未移植（与上游 22.0 的差异）：章节（m_chapters / GetChapter*，我们本来就不做章节）、
// CLanguageTag（仍用 21.1 的 std::string 语言码裁剪逻辑）、program 属性的 scan_all_pmts /
// 指定节目未解析分支（我们的输入层没有 GetProperty）、tcp/mms 协议分支、bluray、addon、
// StreamUtils::GetCodecName（保留本地等价实现）、SetSpeed 的 max_smooth_ff_speed 设置项。
// 源：xbmc/cores/VideoPlayer/DVDDemuxers/DVDDemuxFFmpeg.cpp（2570 行），归类 b。
//
// 按职责拆成两个编译单元，内容与上游一一对应、不增删语义：
//   · DVDDemuxFFmpeg.cpp        —— 生命周期、Open/Dispose、Read、Seek、Flush/Abort/SetSpeed
//   · DVDDemuxFFmpegStreams.cpp —— CreateStreams/AddStream、ParsePacket、传输流状态、HDR 判定
// 补丁清单对两个文件同时生效。
//
// 补丁（相对上游）：
//  1. `CDVDInputStream` → 契约 `IInputStream`：删 `IsStreamType()`/`GetIDisplayTime()`/
//     `GetIPosTime()`/`GetProperty()`/`GetURL()`；DVD/BluRay/PVR/插件输入整段不移植。
//     所有输入一律走 AVIOContext（上游 `:349-365`），不再有 `DVDSTREAM_TYPE_FFMPEG` 分支。
//  1b. HLS 保留，与 Kodi 的 DVDSTREAM_TYPE_FFMPEG 分支等价，落点不同：
//     主播放列表仍走 AVIOContext；hls 解复用器打开子播放列表 / 分片 / init 段时会调
//     `AVFormatContext::io_open`，这里换成 `NestedIoOpen`，由输入层的
//     `IInputStream::CreateNested` 为每个子 URL 新建一条同样每请求签 Authx 的流。
//     Kodi 把整个 URL 交给 avformat 自开协议（`GetFFMpegOptionsFromInput`），
//     我们不能走那条路：ffmpeg 的 http 协议不会带 Authx。
//  2. 删 `GetFFMpegOptionsFromInput()`：它只在 avformat 自己开协议时用。我们走 AVIOContext，
//     协议与请求头（含每请求 Authx）都由 input 层负责。
//  3. 删 `HLSSelectProgram()`/`GetPrograms()`/`SetProgram()`/章节系列（`GetChapter*`/
//     `SeekChapter`）：不做节目切换与章节。HLS 的多 variant 交给 ffmpeg 的
//     默认节目选择（同上游 HLS 分支之外的通用路径）。
//  4. `CURL::GetRedacted(...)` → `RedactUrl()`：只留 scheme+host+path，去掉 query 与 userinfo。
//     日志里不能出现 token/签名（规则 8c）。
//  5. `FFmpegExtraData` → `shared_ptr<uint8_t[]>` + 长度（契约已定的偏离 2）。
//  6. `av_stream_get_side_data()` → `av_packet_side_data_get(codecpar->coded_side_data)`：
//     6.1 的解复用器写的是 codecpar 侧数据，旧 API 已标 deprecated。
//  7. 契约的 `CDemuxStream` 没有 `flags`/`iChannelLayout`/`m_channelLayoutName`/`dovi`：
//     对应赋值删掉，声道布局名改落 `strAudioCodecName`（见 Streams 文件的 AddStream）。
//  8. 删 `g_LangCodeExpander` 的 BCP-47 回退：只保留 metadata 里 language 的前三位。
//  9. 删「advancedsettings 的 `m_videoFpsDetect == 0` 就关掉 fps 探测」与
//     `m_VideoPlayerIgnoreDTSinWAV` 判断：platform 的 `CAdvancedSettings` 没有这两项，
//     默认值都等价于保持 Kodi 默认行为。
// 10. 中断/超时保持上游数值：Open 30 s（`:276`）、Read 20 s（`:1049`）、
//     `Abort` 立即置到期（`:732-735`）。中断回调挂 AVFormatContext。
// 11. `CDVDDemux` 的 `m_demuxerId`（上游基类 NewGuid()）在契约的 IDemuxer 里没有，
//     本类自带一份，用来填 `DemuxPacket::demuxerId`。

#include "kodi/demux/DVDDemuxFFmpeg.h"

#include "kodi/demux/DemuxUtils.h"

#include "kodi/input/HttpInputStream.h"
#include "kodi/input/MemoryInputStream.h"
#include "kodi/input/Url.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/StringUtils.h"
#include "kodi/platform/TimeUtils.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <memory>

extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/opt.h>
}

using namespace std::chrono_literals;

// 对应 DVDDemuxFFmpeg.cpp:66-82（wmv/asf 的立体模式映射到 matroska 的写法）
struct StereoModeConversionMap
{
  const char* name;
  const char* mode;
};

static const struct StereoModeConversionMap WmvToInternalStereoModeMap[] = {
    {"SideBySideRF", "right_left"},
    {"SideBySideLF", "left_right"},
    {"OverUnderRT", "bottom_top"},
    {"OverUnderLT", "top_bottom"},
    {},
};

namespace
{
using KodiInput::RedactUrl;

const char* SafeFormatName(const AVFormatContext* context)
{
  if (!context || !context->iformat || !context->iformat->name)
    return "<unnamed>";
  return context->iformat->name;
}
} // namespace

// 对应 DVDDemuxFFmpeg.cpp:109-137
std::string CDemuxStreamAudioFFmpeg::GetStreamName()
{
  if (!m_stream)
    return "";
  if (!m_description.empty())
    return m_description;
  return CDemuxStream::GetStreamName();
}

std::string CDemuxStreamVideoFFmpeg::GetStreamName()
{
  if (!m_stream)
    return "";
  if (!m_description.empty())
    return m_description;
  return CDemuxStream::GetStreamName();
}

static int interrupt_cb(void* ctx)
{
  auto* demuxer = static_cast<CDVDDemuxFFmpeg*>(ctx);
  if (demuxer && demuxer->Aborted())
    return 1;
  return 0;
}

// 对应 DVDDemuxFFmpeg.cpp:139-148
CDemuxParserFFmpeg::~CDemuxParserFFmpeg()
{
  if (m_codecCtx)
    avcodec_free_context(&m_codecCtx);
  if (m_parserCtx)
  {
    av_parser_close(m_parserCtx);
    m_parserCtx = nullptr;
  }
}

static int memory_read(void* h, uint8_t* buf, int size)
{
  if (interrupt_cb(h))
    return AVERROR_EXIT;
  auto demuxer = static_cast<CDVDDemuxFFmpeg*>(h);
  const int len = demuxer->m_playlistInput->Read(buf, size);
  if (len == 0)
    return AVERROR_EOF;
  return len;
}

static int64_t memory_seek(void* h, int64_t pos, int whence)
{
  if (interrupt_cb(h))
    return AVERROR_EXIT;
  auto demuxer = static_cast<CDVDDemuxFFmpeg*>(h);
  if (whence == AVSEEK_SIZE)
    return demuxer->m_playlistInput->GetLength();
  return demuxer->m_playlistInput->Seek(pos, whence & ~AVSEEK_FORCE);
}

static int dvd_file_read(void* h, uint8_t* buf, int size)
{
  if (interrupt_cb(h))
    return AVERROR_EXIT;

  auto demuxer = static_cast<CDVDDemuxFFmpeg*>(h);
  const int len = demuxer->m_pInput->Read(buf, size);
  if (len == 0)
    return AVERROR_EOF;
  return len;
}

static int64_t dvd_file_seek(void* h, int64_t pos, int whence)
{
  if (interrupt_cb(h))
    return AVERROR_EXIT;

  auto demuxer = static_cast<CDVDDemuxFFmpeg*>(h);
  if (whence == AVSEEK_SIZE)
    return demuxer->m_pInput->GetLength();
  return demuxer->m_pInput->Seek(pos, whence & ~AVSEEK_FORCE);
}

// ---------------------------------------------------------------- HLS 嵌套请求
//
// hls 解复用器对每个子 URL（子播放列表 / 分片 / init 段 / 密钥）调
// AVFormatContext::io_open。这里把它落到输入层：为每个子 URL 新建一条
// CHttpInputStream（同样每请求签 Authx），再用 avio_alloc_context 包成 AVIOContext
// 交给 hls。ffmpeg 传进来的 url 已经由 ff_make_absolute_url 展开成绝对地址。
//
// 不能放给 ffmpeg 自带的 http 协议：它不会带 Authx（签名是每请求现算的），
// 服务端一律 5000 invalid sign；ffmpeg 的协议白名单本身也拦。

// opaque 是 AVFormatContext → 本对象（avformat_open_input 前把 m_pFormatContext 的
// opaque 指过来；见 Open()）。
int CDVDDemuxFFmpeg::NestedIoRead(void* opaque, uint8_t* buf, int size)
{
  auto* nested = static_cast<NestedIo*>(opaque);
  if (!nested || !nested->input)
    return AVERROR_EOF;
  // 关流后 hls 仍可能在读子流（parse 下一段 / flush）：这里必须先看一眼 abort，
  // 否则会继续往 HTTP 层要数据，关闭只能等那次读自己超时。
  if (nested->owner && nested->owner->Aborted())
    return AVERROR_EXIT;
  const int len = nested->input->Read(buf, size);
  // 前几次读取留痕：t110 排查「分片到底有没有被读」用。
  // 只看前 3 次，避免每帧刷屏；失败一律留痕。
  if (len < 0)
    CLog::Log(LOGWARNING, "CDVDDemuxFFmpeg::NestedIoRead - read failed {} for {}", len,
              RedactUrl(nested->input->GetFileName()));
  else if (nested->loggedReads < 3)
  {
    ++nested->loggedReads;
    nested->totalRead += len;
    CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::NestedIoRead - #{} got {} (total {}) from {}",
              nested->loggedReads, len, static_cast<long long>(nested->totalRead),
              RedactUrl(nested->input->GetFileName()));
  }
  // 4xx 致命错误（410 链接失效等）汇总给解封装器：hls 会「失败太多就跳过这一段」并继续读，
  // 不在这里记下来就会一路跳到清单末尾被当成 EOF（「播到一半变播放结束」）。
  if (nested->owner)
    nested->owner->NoteFatalStatus(nested->input->GetFatalHttpStatus(), nested->url);
  // 0 在 ffmpeg 侧表示 EOF；Read 的错误（<0）原样透传，hls 会按段失败重试。
  // 【必须是 AVERROR_EOF，不能是 0】ffmpeg 的 fill_buffer 只在 read_packet 返回
  // AVERROR_EOF(-541478725) 时置 eof_reached；返回 0 会落进「正常读到 0 字节」分支，
  // buf_end 不动、eof_reached 不置位，parse_playlist 的 `while (!avio_feof(in))`
  // 就无限空转（avio_feof 每次清 eof 再 fill，fill 又得 0）—— 实机表现为主清单读完后
  // 静默卡 30 秒、一个分片都不请求（t110）。
  if (len == 0)
    return AVERROR_EOF;
  return len;
}

int64_t CDVDDemuxFFmpeg::NestedIoSeek(void* opaque, int64_t offset, int whence)
{
  auto* nested = static_cast<NestedIo*>(opaque);
  if (!nested || !nested->input)
    return AVERROR(EIO);
  if (whence == AVSEEK_SIZE)
    return nested->input->GetLength();
  return nested->input->Seek(offset, whence & ~AVSEEK_FORCE);
}

int CDVDDemuxFFmpeg::NestedIoOpen(AVFormatContext* s, AVIOContext** pb, const char* url, int flags,
                                  AVDictionary** options)
{
  (void)options;
  auto* self = static_cast<CDVDDemuxFFmpeg*>(s->opaque);
  if (!self || !self->m_pInput)
    return AVERROR(EIO);

  // 关闭中的解封装器不再接新请求：hls 会在一次 read 里连续开很多子流，
  // 关流之后继续开只会拖住 CloseFile（关闭不卡顿）。
  if (self->Aborted())
    return AVERROR_EXIT;

  // 只要读；写方向（hls 不用）直接拒绝，避免误用。
  if ((flags & AVIO_FLAG_WRITE) != 0)
    return AVERROR(EPERM);

  // AES-128 / SAMPLE-AES 的分片走 ffmpeg 的 crypto: 包装，我们的输入层不做解密，
  // 放进来只会读到密文。官方服务端的 HLS 是明文，遇到加密流明确拒绝并留痕。
  if (strncmp(url, "crypto", 6) == 0)
  {
    CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::NestedIoOpen - encrypted HLS is not supported ({})",
              RedactUrl(url));
    return AVERROR(EPERM);
  }

  std::shared_ptr<IInputStream> input = self->m_pInput->CreateNested(url);
  if (!input)
  {
    CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::NestedIoOpen - input has no nested stream for {}",
              RedactUrl(url));
    return AVERROR(EPERM);
  }

  // 先登记再 Open：Open 可能卡在 20 s 超时 + 30 s 重试预算里，这期间
  // CloseFile 调 Abort() 必须能取消它（t33 的取消链路），否则关闭会被拖住。
  NestedIo* raw = nullptr;
  {
    auto entry = std::make_unique<NestedIo>();
    entry->input = input;
    entry->owner = self;
    entry->url = url ? url : "";
    raw = entry.get();
    std::lock_guard<std::mutex> lock(self->m_nestedMutex);
    self->m_nestedIo.push_back(std::move(entry));
  }

  // 进 Open 之前打一行：成功路径末尾还有一行同名日志，两者之间就是「卡在哪里」的范围。
  CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::NestedIoOpen begin - {}", RedactUrl(url));

  if (!input->Open())
  {
    CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::NestedIoOpen - open failed for {}", RedactUrl(url));
    // Open 阶段的 4xx（410 等）同样要汇总：hls 对分片 Open 失败只跳过这一段，不汇总就会
    // 一路跳到清单末尾被当成 EOF。
    self->NoteFatalStatus(input->GetFatalHttpStatus(), raw->url);
    self->CloseNestedIoIf(raw);
    return AVERROR(EIO);
  }

  // 子流的 AVIOContext：缓冲尺寸与主输入一致（HTTP 分片很大，4 KB 会让
  // hls 的每一个 mpegts 解析动作都发一个 Range 请求）；不支持 seek 的输入
  // 把 seekable 清掉（与主输入同款：保留 seek 回调，由 ffmpeg 依 seekable 决定是否用）。
  const int blockSize = input->GetBlockSize();
  const int bufferSize = blockSize > 4096 ? blockSize : 4096;
  auto* buffer = static_cast<unsigned char*>(av_malloc(static_cast<size_t>(bufferSize)));
  if (!buffer)
  {
    self->CloseNestedIoIf(raw);
    return AVERROR(ENOMEM);
  }

  AVIOContext* context = avio_alloc_context(buffer, bufferSize, 0, raw,
                                            &CDVDDemuxFFmpeg::NestedIoRead, nullptr,
                                            &CDVDDemuxFFmpeg::NestedIoSeek);
  if (!context)
  {
    av_free(buffer);
    self->CloseNestedIoIf(raw);
    return AVERROR(ENOMEM);
  }
  if (input->Seek(0, DVDSTREAM_SEEK_POSSIBLE) == 0)
    context->seekable = 0;
  context->max_packet_size = bufferSize;
  raw->pb = context;

  // 登记后到挂 pb 之间若已被 Abort（CloseFile 并发），把这条也撤掉再返回。
  if (self->Aborted())
  {
    self->CloseNestedIoIf(raw);
    return AVERROR_EXIT;
  }

  *pb = context;
  CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::NestedIoOpen - {}", RedactUrl(url));
  return 0;
}

void CDVDDemuxFFmpeg::CloseNestedIoIf(NestedIo* target)
{
  std::unique_ptr<NestedIo> entry;
  {
    std::lock_guard<std::mutex> lock(m_nestedMutex);
    for (auto it = m_nestedIo.begin(); it != m_nestedIo.end(); ++it)
    {
      if (it->get() == target)
      {
        entry = std::move(*it);
        m_nestedIo.erase(it);
        break;
      }
    }
  }
  if (!entry)
    return;
  if (entry->input)
  {
    entry->input->Close();
    entry->input.reset();
  }
  if (entry->pb)
  {
    AVIOContext* pb = entry->pb;
    av_freep(&pb->buffer);
    avio_context_free(&pb);
    entry->pb = nullptr;
  }
}

int CDVDDemuxFFmpeg::NestedIoClose(AVFormatContext* s, AVIOContext* pb)
{
  auto* self = static_cast<CDVDDemuxFFmpeg*>(s->opaque);
  if (!self)
    return 0;

  NestedIo* raw = nullptr;
  {
    std::lock_guard<std::mutex> lock(self->m_nestedMutex);
    for (auto& entry : self->m_nestedIo)
    {
      if (entry && entry->pb == pb)
      {
        raw = entry.get();
        break;
      }
    }
  }
  if (raw)
  {
    // 锁外释放：CloseNestedIoIf 会重新取锁
    self->CloseNestedIoIf(raw);
    return 0;
  }

  // 没在跟踪表里（理论上不会发生）：仍然要释放，避免泄漏
  if (pb)
  {
    AVIOContext* owned = pb;
    av_freep(&owned->buffer);
    avio_context_free(&owned);
  }
  return 0;
}

void CDVDDemuxFFmpeg::CloseNestedIo()
{
  std::vector<std::unique_ptr<NestedIo>> entries;
  {
    std::lock_guard<std::mutex> lock(m_nestedMutex);
    entries.swap(m_nestedIo);
  }
  for (auto& entry : entries)
  {
    if (!entry)
      continue;
    if (entry->input)
    {
      entry->input->Close();
      entry->input.reset();
    }
    if (entry->pb)
    {
      AVIOContext* pb = entry->pb;
      av_freep(&pb->buffer);
      avio_context_free(&pb);
      entry->pb = nullptr;
    }
  }
}

// 对应 DVDDemuxFFmpeg.cpp:201-222
CDVDDemuxFFmpeg::CDVDDemuxFFmpeg()
{
  // 每个 demuxer 一份 id（上游 CDVDDemux 的 NewGuid()）；播放层用它区分「同一条流的新实例」
  static std::atomic<int64_t> nextId{0};
  m_demuxerId = nextId.fetch_add(1);
  m_speed = DVD_PLAYSPEED_NORMAL;
}

CDVDDemuxFFmpeg::~CDVDDemuxFFmpeg()
{
  Dispose();
}

// 对应 DVDDemuxFFmpeg.cpp:224-234
bool CDVDDemuxFFmpeg::Aborted()
{
  if (!m_timeoutInfinite && m_timeout.IsTimePast())
    return true;

  if (m_pInput && m_pInput->IsEOF() && !m_pFormatContext)
    return true;

  // issue #104 后续：任一 HTTP 分片/主输入收到致命 4xx（410 等）后立刻让 ffmpeg 中断回调返回 1，
  // 把 hls 的「失败太多就跳过这一段」循环打断（官方 IjkVideoView 同样是立即 onError）。
  if (GetFatalError() != 0)
    return true;

  return false;
}

bool CDVDDemuxFFmpeg::IsStreaming() const
{
  if (m_pInput && m_pInput->IsStreaming())
    return true;

  if (m_pFormatContext && m_pFormatContext->iformat)
  {
    auto names = StringUtils::Split(m_pFormatContext->iformat->name, ",");
    return std::any_of(names.begin(), names.end(),
                       [](const std::string& name)
                       {
                         return name == "hls" || name == "applehttp" || name == "dash" ||
                                name == "rtsp" || name == "live_flv";
                       });
  }

  return false;
}

int CDVDDemuxFFmpeg::GetFatalError() const
{
  const int fromSelf = m_fatalHttpStatus.load(std::memory_order_relaxed);
  if (fromSelf != 0) return fromSelf;
  return m_pInput ? m_pInput->GetFatalHttpStatus() : 0;
}

void CDVDDemuxFFmpeg::NoteFatalStatus(int status, std::string const& url)
{
  if (status == 0) return;
  // 字幕旁路的请求（subtitle.m3u8 / .vtt）不算主视频致命：字幕分片由服务端按进度懒生成，
  // 404/410 只说明这一段还没出（见 HttpInputStream::IsSubtitleVttUrl 的 .vtt 豁免）。
  if (url.find("subtitle.m3u8") != std::string::npos) return;
  if (KodiInput::CHttpInputStream::IsSubtitleVttUrl(url)) return;
  int expected = 0;
  m_fatalHttpStatus.compare_exchange_strong(expected, status, std::memory_order_relaxed);
}

// 主清单剥离（issue #48）。转码档 HLS 的字幕 rendition 由服务端按转码进度懒生成：
// 空分片/慢 404 会把 FFmpeg hls demuxer 的同步主读取循环拖到 eof（方案 A 在补丁里
// 加特判已回退）。这里在交给 ffmpeg 之前把 `#EXT-X-MEDIA:TYPE=SUBTITLES` 和 variant 的
// `SUBTITLES="..."` 属性剥掉，hls 就不会建字幕 rendition、不会去读 .vtt；被剥掉的
// rendition 留给独立字幕旁路（按播放位置取片、不阻塞主流）。
// 只在「输入是 HLS 主清单且带 SUBTITLES」时生效；其余路径零变化。
// 已知限制：主清单预读在 Seek(0) 失败后无法把流复位到起点（`ReadHlsPlaylistForStrip`
// 返回 false），此时这里退回原输入继续交给 ffmpeg，流位置已前进（探测多半失败）；见其注释。
void CDVDDemuxFFmpeg::TryStripHlsSubtitleRenditions()
{
  m_hlsSubtitleRenditions.clear();
  m_playlistInput.reset();
  if (!m_pInput)
    return;

  std::string original;
  if (!ReadHlsPlaylistForStrip(*m_pInput, original))
    return;

  const std::string stripped = StripSubtitleRenditions(original);
  if (stripped == original)
    return;

  std::vector<HlsSubtitleRendition> renditions;
  ParseSubtitleRenditions(original, m_pInput->GetFileName(), renditions);
  if (renditions.empty())
  {
    // 有 SUBTITLES 字样但没有可解析的 rendition（比如大小写/畸形清单）：不冒险改写，
    // 保持原清单交给 ffmpeg（旧行为，至多像以前一样慢）。
    CLog::Log(LOGWARNING,
              "CDVDDemuxFFmpeg::TryStripHlsSubtitleRenditions - playlist has SUBTITLES text but "
              "no parsable rendition, keeping original ({})",
              RedactUrl(m_pInput->GetFileName()));
    return;
  }

  m_hlsSubtitleRenditions = std::move(renditions);
  m_playlistInput =
      std::make_shared<KodiInput::CMemoryInputStream>(stripped, m_pInput->GetFileName());
  m_playlistInput->Open();
  CLog::LogF(LOGINFO,
             "CDVDDemuxFFmpeg::Open - HLS: stripped {} subtitle rendition(s) from master playlist "
             "({})",
             static_cast<int>(m_hlsSubtitleRenditions.size()),
             RedactUrl(m_pInput->GetFileName()));
}

// 对应 DVDDemuxFFmpeg.cpp:236-674
bool CDVDDemuxFFmpeg::Open(const std::shared_ptr<IInputStream>& pInput, bool fileinfo)
{
  const AVInputFormat* iformat = nullptr;
  m_streaminfo = !pInput->IsRealtime() && !m_reopen;
  m_reopen = false;
  m_currentPts = DVD_NOPTS_VALUE;
  m_speed = DVD_PLAYSPEED_NORMAL;
  m_program = UINT_MAX;
  m_seekToKeyFrame = false;
  m_fatalHttpStatus.store(0, std::memory_order_relaxed);

  const AVIOInterruptCB int_cb = {interrupt_cb, this};

  if (!pInput)
    return false;

  m_pInput = pInput;
  std::string strFile = m_pInput->GetFileName();

  // Content-Type 只能当提示用（上游 :255-269）
  if (m_pInput->GetContent().length() > 0)
  {
    std::string content = m_pInput->GetContent();
    StringUtils::ToLower(content);

    if (content.compare("video/x-vobsub") == 0)
      iformat = av_find_input_format("mpeg");
    else if (content.compare("video/x-dvd-mpeg") == 0)
      iformat = av_find_input_format("mpeg");
    else if (content.compare("video/mp2t") == 0)
      iformat = av_find_input_format("mpegts");
    else if (content.compare("multipart/x-mixed-replace") == 0)
      iformat = av_find_input_format("mjpeg");
  }

  m_pFormatContext = avformat_alloc_context();
  m_pFormatContext->interrupt_callback = int_cb;

  // 打开阶段的硬超时（上游 :276）
  SetTimeout(30s);

  std::string content;
  {
    // HLS 主清单带字幕 rendition 时：剥离后走内存输入，主读取逻辑不变。
    // v0 先只做剥离；被剥掉的字幕流由字幕旁路负责（阶段 2 起在 GetStreams 里补合成流）。
    TryStripHlsSubtitleRenditions();
    const std::shared_ptr<IInputStream>& sourceInput =
        m_playlistInput ? m_playlistInput : m_pInput;

    bool seekable = true;
    if (sourceInput->Seek(0, DVDSTREAM_SEEK_POSSIBLE) == 0)
      seekable = false;

    int bufferSize = 4096;
    const int blockSize = sourceInput->GetBlockSize();
    if (blockSize > 1 && seekable)
      bufferSize = blockSize;

    auto* buffer = static_cast<unsigned char*>(av_malloc(static_cast<size_t>(bufferSize)));
    m_ioContext = avio_alloc_context(buffer, bufferSize, 0, this,
                                     m_playlistInput ? memory_read : dvd_file_read, nullptr,
                                     m_playlistInput ? memory_seek : dvd_file_seek);

    if (blockSize > 1 && seekable)
      m_ioContext->max_packet_size = bufferSize;

    if (!seekable)
      m_ioContext->seekable = 0;

    std::string contentHint = m_pInput->GetContent();
    StringUtils::ToLower(contentHint);
    if (StringUtils::StartsWith(contentHint, "audio/l16"))
      iformat = av_find_input_format("s16be");

    if (iformat == nullptr)
    {
      // 22.0：删掉了 spdif / dts-in-wav 的二次探测（上游 :407-410 整块删除），
      // 直接让 ffmpeg 探格式。
      av_probe_input_buffer(m_ioContext, &iformat, strFile.c_str(), nullptr, 0, 0);

      if (!iformat)
      {
        std::string content2 = m_pInput->GetContent();
        if (content2.compare("audio/aacp") == 0 || content2.compare("audio/aac") == 0)
          iformat = av_find_input_format("aac");
        else if (content2.compare("video/flv") == 0 || content2.compare("video/x-flv") == 0)
          iformat = av_find_input_format("flv");
      }

      if (!iformat)
      {
        CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::Open - error probing input format, {}",
                  RedactUrl(strFile));
        return false;
      }

      CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::Open - probing detected format [{}]",
                SafeFormatName(m_pFormatContext));
    }

    m_pFormatContext->pb = m_ioContext;

    AVDictionary* options = nullptr;
    if (iformat->name && (strcmp(iformat->name, "mp3") == 0 || strcmp(iformat->name, "mp2") == 0))
    {
      CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::Open - setting usetoc to 0 for accurate VBR MP3 seek");
      av_dict_set(&options, "usetoc", "0", 0);
    }

    if (StringUtils::StartsWith(contentHint, "audio/l16"))
    {
      int channels = 2;
      int samplerate = 44100;
      GetL16Parameters(channels, samplerate);
      av_dict_set_int(&options, "channels", channels, 0);
      av_dict_set_int(&options, "sample_rate", samplerate, 0);
    }

    // HLS：主播放列表已经走 AVIOContext，但 hls 解复用器还会自己打开子播放列表、
    // 分片、init 段与密钥（ffmpeg hls.c 的 open_url 走 AVFormatContext::io_open）。
    // 那些子请求同样要每请求签 Authx，所以把 io_open/io_close2 换成落到输入层的回调；
    // 必须在 avformat_open_input 之前挂上 —— hls_read_header 在 open 内部就会
    // 拉子播放列表。回调对象是 m_pFormatContext，opaque 指向本解封装器。
    m_bHls = strcmp(iformat->name, "hls") == 0;
    if (m_bHls)
    {
      if (!m_pInput->SupportsNested())
      {
        // 不支持嵌套请求的输入（自测桩等）拿到 HLS 只会静默失败或 401，
        // 这里明确拒绝，让上层给出可读的错误。
        CLog::Log(LOGERROR,
                  "CDVDDemuxFFmpeg::Open - input does not support nested URLs, HLS unavailable");
        Dispose();
        av_dict_free(&options);
        return false;
      }
      m_pFormatContext->io_open = &CDVDDemuxFFmpeg::NestedIoOpen;
      m_pFormatContext->io_close2 = &CDVDDemuxFFmpeg::NestedIoClose;
      // 回调要从 s->opaque 拿回本对象（NestedIoOpen/Close 都是静态函数）。
      m_pFormatContext->opaque = this;
      // http_persistent 必须关掉：打开时它会让 hls 走 open_url_keepalive，
      // 那条路要求 AVIOContext 是 ffurl 建的（ffio_geturlcontext 拿得到 URLContext），
      // 我们的 AVIOContext 是 avio_alloc_context 建的，ffio_geturlcontext 返回 NULL，
      // 随后 av_assert0(uc) 直接 abort 进程（hls.c:631）。每段重新开一条流也更符合
      // 输入层「每个请求签一次名」的模型。
      av_dict_set(&options, "http_persistent", "0", 0);
      // http_seekable 默认是 -1（auto）：hls 会把它写进子上下文的 avio_opts，
      // 我们的 io_open 不消费 options，分片上下文仍按可 seek 处理，
      // 探测分片时可能走 SEEK_SET 分支 —— 而子流是逐段 Range 流，seek 语义与 ffmpeg
      // 期望的不同。关掉（=0）让它按顺序读，与 http_persistent=0 同理。
      av_dict_set(&options, "http_seekable", "0", 0);
      CLog::Log(LOGINFO, "CDVDDemuxFFmpeg::Open - HLS: nested requests go through input layer");
    }

    if (avformat_open_input(&m_pFormatContext, strFile.c_str(), iformat, &options) < 0)
    {
      CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::Open - Error, could not open file {}",
                RedactUrl(strFile));
      Dispose();
      av_dict_free(&options);
      return false;
    }
    av_dict_free(&options);
  }

  // mjpeg 起播优化（上游 :513-514）
  if (iformat && (strcmp(iformat->name, "mjpeg") == 0) && m_ioContext->seekable == 0)
    av_opt_set_int(m_pFormatContext, "analyzeduration", 500000, 0);

  // 22.0：mpegts 的 probe 窗口翻倍（上游 :495-498）
  if (iformat && strcmp(iformat->name, "mpegts") == 0)
    av_opt_set_int(m_pFormatContext, "probesize", 10000000, 0);

  bool skipCreateStreams = false;

  // 上游 :520-524 的防御性检查
  if (m_pFormatContext->nb_streams > 0 && m_pFormatContext->streams == nullptr)
    CLog::LogF(LOGERROR, "Detected number of streams is greater than zero but AVStream array is "
                         "empty. Please report this bug.");

  // 22.0（上游 :507-570）：这些编码需要完整分析 —— HEVC/VVC 重开或短 probe 会丢参数，
  // DTS/TrueHD 的声道与扩展信息在短 probe 下不可靠。命中就放弃「先不建流、重开一次」的优化。
  // 偏差：上游按 program 属性筛只查目标节目的流；我们没有 GetProperty("program")，查全部流。
  bool skipTsOptimization = false;
  bool isMpegTs = iformat && strcmp(iformat->name, "mpegts") == 0;
  bool isMpegTsWithStreams =
      isMpegTs && m_pFormatContext->nb_streams > 0 && m_pFormatContext->streams != nullptr;
  if (isMpegTsWithStreams)
  {
    static constexpr int kHdAudioStreamTypes[] = {0x82, 0x83, 0x85, 0x86, 0xA2};
    for (unsigned int idx = 0; idx < m_pFormatContext->nb_streams; idx++)
    {
      const AVCodecParameters* codecpar = m_pFormatContext->streams[idx]->codecpar;
      if (codecpar->codec_id == AV_CODEC_ID_HEVC || codecpar->codec_id == AV_CODEC_ID_VVC ||
          codecpar->codec_id == AV_CODEC_ID_DTS || codecpar->codec_id == AV_CODEC_ID_TRUEHD)
      {
        skipTsOptimization = true;
        break;
      }
      if (codecpar->codec_id == AV_CODEC_ID_NONE && codecpar->codec_type != AVMEDIA_TYPE_VIDEO &&
          std::find(std::begin(kHdAudioStreamTypes), std::end(kHdAudioStreamTypes),
                    static_cast<int>(codecpar->codec_tag)) != std::end(kHdAudioStreamTypes))
      {
        skipTsOptimization = true;
        break;
      }
    }
  }

  // Live/realtime excluded: the full probe would stall playback start by seconds.
  bool forceFullAnalysis = skipTsOptimization && !pInput->IsRealtime();

  if (isMpegTsWithStreams && !fileinfo && !forceFullAnalysis)
  {
    av_opt_set_int(m_pFormatContext, "analyzeduration", 500000, 0);
    m_checkTransportStream = true;
    skipCreateStreams = true;
  }
  else if (!isMpegTs || forceFullAnalysis)
  {
    m_streaminfo = true;
  }

  // 后面判断 AVI/Matroska/sup 的既有行为要用（上游 :543-546）
  m_bMatroska = strncmp(m_pFormatContext->iformat->name, "matroska", 8) == 0;
  m_bAVI = strcmp(m_pFormatContext->iformat->name, "avi") == 0;
  m_bSup = strcmp(m_pFormatContext->iformat->name, "sup") == 0;

  if (m_streaminfo)
  {
    CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::Open - avformat_find_stream_info starting");
    const int iErr = avformat_find_stream_info(m_pFormatContext, nullptr);
    if (iErr < 0)
    {
      CLog::Log(LOGWARNING, "could not find codec parameters for {}", RedactUrl(strFile));
      // 这些情况下我们的解码器仍能处理，不当作失败（上游 :559-566）
      if ((m_pFormatContext->nb_streams == 1 &&
           m_pFormatContext->streams[0]->codecpar->codec_id == AV_CODEC_ID_AC3) ||
          m_checkTransportStream)
      {
      }
      else
      {
        Dispose();
        return false;
      }
    }
    CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::Open - av_find_stream_info finished");

    av_dump_format(m_pFormatContext, 0, RedactUrl(strFile).c_str(), 0);

    if (m_checkTransportStream)
      ResetVideoStreams(); // 让视频从关键帧开始
  }
  else
  {
    m_program = 0;
    m_checkTransportStream = true;
    skipCreateStreams = true;
  }

  // 打开成功，取消超时（上游 :592）
  SetTimeoutInfinite();

  // 允许非阻塞读（上游 :595）
  m_pFormatContext->flags |= AVFMT_FLAG_NONBLOCK;

  m_initialProgramNumber = UINT_MAX;

  // 22.0：下面的 mpegts 重开跳过了 avformat_find_stream_info()，先把首次 probe 的流参数放回去
  RestoreProbedStreamParameters();

  // mpegts 且还没见到 pat/pmt 时推迟建流（上游 :603-649）
  if (!skipCreateStreams || m_pFormatContext->nb_programs > 0)
  {
    unsigned int nProgram = UINT_MAX;
    if (m_pFormatContext->nb_programs > 0)
    {
      // 跳过没有音视频流的节目（上游 :628-645）
      for (unsigned int i = 0; nProgram == UINT_MAX && i < m_pFormatContext->nb_programs; i++)
      {
        for (unsigned int j = 0; j < m_pFormatContext->programs[i]->nb_stream_indexes; j++)
        {
          const int idx = m_pFormatContext->programs[i]->stream_index[j];
          AVStream* st = m_pFormatContext->streams[idx];
          if ((st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
               (st->event_flags & AVSTREAM_EVENT_FLAG_NEW_PACKETS)) ||
              (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && st->codecpar->sample_rate > 0))
          {
            nProgram = i;
            break;
          }
        }
      }
    }
    CreateStreams(nProgram);
  }

  m_newProgram = m_program;

  // 允许 IsProgramChange() 返回 true（上游 :653-655）
  if (skipCreateStreams && GetNrOfStreams() == 0)
    m_program = 0;

  m_displayTime = 0;
  m_dtsAtDisplayTime = DVD_NOPTS_VALUE;
  m_startTime = 0;
  m_seekStream = -1;

  // mpegts 需要重开一次才能拿到稳定的流参数（上游 :662-671）
  if (m_checkTransportStream && m_streaminfo)
  {
    const int64_t duration = m_pFormatContext->duration;
    SaveProbedStreamParameters();
    std::shared_ptr<IInputStream> pInputStream = m_pInput;
    Dispose();
    m_reopen = true;
    const bool opened = Open(pInputStream, false);
    ClearProbedStreamParameters();
    if (!opened)
      return false;
    m_pFormatContext->duration = duration;
  }

  return true;
}

// 22.0 新增（上游 DVDDemuxFFmpeg.cpp:1683-1818）：mpegts 重开时保存/恢复首次 probe 的流参数。
// 只在重开路径上调用；Open() 里 m_streams 为空，没有可沿用的东西。

void CDVDDemuxFFmpeg::SaveProbedStreamParameters()
{
  ClearProbedStreamParameters();

  if (!m_pFormatContext)
    return;

  for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
  {
    const AVStream* st = m_pFormatContext->streams[i];
    if (!st || !st->codecpar)
      continue;

    ProbedStream probed;
    probed.codecpar.reset(avcodec_parameters_alloc());
    if (!probed.codecpar)
      continue;

    if (avcodec_parameters_copy(probed.codecpar.get(), st->codecpar) < 0)
      continue;

    probed.rFrameRate = st->r_frame_rate;
    probed.avgFrameRate = st->avg_frame_rate;
    probed.sampleAspectRatio = st->sample_aspect_ratio;
    m_probedStreams[static_cast<int>(i)] = std::move(probed);
  }
}

void CDVDDemuxFFmpeg::RestoreProbedStreamParameters()
{
  if (m_probedStreams.empty() || !m_pFormatContext)
    return;

  unsigned int restored = 0;

  for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
  {
    const auto it = m_probedStreams.find(static_cast<int>(i));
    if (it == m_probedStreams.end())
      continue;

    AVStream* st = m_pFormatContext->streams[i];
    const AVCodecParameters* probed = it->second.codecpar.get();
    if (!st || !st->codecpar || !probed)
      continue;

    if (st->codecpar->codec_type != probed->codec_type ||
        st->codecpar->codec_id != probed->codec_id)
    {
      CLog::LogF(LOGDEBUG, "stream {} changed across the re-open, keeping the current parameters",
                 i);
      continue;
    }

    if (probed->codec_type == AVMEDIA_TYPE_VIDEO && (probed->width == 0 || probed->height == 0))
    {
      CLog::LogF(LOGDEBUG, "stream {} was not fully probed, leaving it to the demuxer", i);
      continue;
    }

    // Only fill in what the re-open does not know, and never extradata or ch_layout:
    // ResetVideoStreams() clears extradata so that TransportStreamVideoState() waits for the
    // demuxer to find it again, which is what starts playback on an i-frame; a restored ch_layout
    // outlives the channel count the demuxer resets from the PMT, which IsProgramChange() then
    // reads as a change and rebuilds the streams for nothing.
    AVCodecParameters* cur = st->codecpar;

    if (cur->profile == AV_PROFILE_UNKNOWN)
      cur->profile = probed->profile;
    if (cur->level == AV_LEVEL_UNKNOWN)
      cur->level = probed->level;
    if (cur->format < 0) // AV_PIX_FMT_NONE / AV_SAMPLE_FMT_NONE
      cur->format = probed->format;
    if (cur->bit_rate == 0)
      cur->bit_rate = probed->bit_rate;
    if (cur->bits_per_coded_sample == 0)
      cur->bits_per_coded_sample = probed->bits_per_coded_sample;
    if (cur->bits_per_raw_sample == 0)
      cur->bits_per_raw_sample = probed->bits_per_raw_sample;

    if (cur->codec_type == AVMEDIA_TYPE_VIDEO)
    {
      if (cur->width == 0 || cur->height == 0)
      {
        cur->width = probed->width;
        cur->height = probed->height;
      }
      if (cur->sample_aspect_ratio.num == 0)
        cur->sample_aspect_ratio = probed->sample_aspect_ratio;
      if (cur->field_order == AV_FIELD_UNKNOWN)
        cur->field_order = probed->field_order;
      if (cur->color_range == AVCOL_RANGE_UNSPECIFIED)
        cur->color_range = probed->color_range;
      if (cur->color_primaries == AVCOL_PRI_UNSPECIFIED)
        cur->color_primaries = probed->color_primaries;
      if (cur->color_trc == AVCOL_TRC_UNSPECIFIED)
        cur->color_trc = probed->color_trc;
      if (cur->color_space == AVCOL_SPC_UNSPECIFIED)
        cur->color_space = probed->color_space;
      if (cur->chroma_location == AVCHROMA_LOC_UNSPECIFIED)
        cur->chroma_location = probed->chroma_location;

      if (st->r_frame_rate.num == 0 || st->r_frame_rate.den == 0)
        st->r_frame_rate = it->second.rFrameRate;
      if (st->avg_frame_rate.num == 0 || st->avg_frame_rate.den == 0)
        st->avg_frame_rate = it->second.avgFrameRate;
      if (st->sample_aspect_ratio.num == 0)
        st->sample_aspect_ratio = it->second.sampleAspectRatio;
    }
    else if (cur->codec_type == AVMEDIA_TYPE_AUDIO)
    {
      if (cur->sample_rate == 0)
        cur->sample_rate = probed->sample_rate;
      if (cur->block_align == 0)
        cur->block_align = probed->block_align;
      if (cur->frame_size == 0)
        cur->frame_size = probed->frame_size;
    }

    restored++;
  }

  CLog::LogF(LOGDEBUG, "restored the probed parameters of {} of {} streams after the re-open",
             restored, m_probedStreams.size());
}

void CDVDDemuxFFmpeg::ClearProbedStreamParameters()
{
  m_probedStreams.clear();
}

// 对应 DVDDemuxFFmpeg.cpp:676-704
void CDVDDemuxFFmpeg::Dispose()
{
  m_pkt.result = -1;
  av_packet_unref(&m_pkt.pkt);

  if (m_pFormatContext)
  {
    // 上游的告警：demuxer 若偷偷换掉了 pb，直接释放 m_ioContext 会漏
    if (m_ioContext && m_pFormatContext->pb && m_pFormatContext->pb != m_ioContext)
    {
      CLog::Log(LOGWARNING, "CDVDDemuxFFmpeg::Dispose - demuxer changed our byte context behind our "
                            "back, possible memleak");
      m_ioContext = m_pFormatContext->pb;
    }
    avformat_close_input(&m_pFormatContext);
  }

  // hls 正常路径会在 read_close 里归还全部子请求（走 NestedIoClose）；这里兜底
  // 清掉异常路径残留的条目，避免输入流与其 AVIOContext 泄漏。
  CloseNestedIo();
  m_bHls = false;

  if (m_ioContext)
  {
    av_free(m_ioContext->buffer);
    av_free(m_ioContext);
  }

  m_ioContext = nullptr;
  m_pFormatContext = nullptr;
  m_speed = DVD_PLAYSPEED_NORMAL;
  m_timeoutInfinite = true;

  DisposeStreams();

  m_playlistInput.reset();
  m_hlsSubtitleRenditions.clear();
  m_pInput = nullptr;
}

// 对应 DVDDemuxFFmpeg.cpp:706-711
bool CDVDDemuxFFmpeg::Reset()
{
  std::shared_ptr<IInputStream> pInputStream = m_pInput;
  Dispose();
  return Open(pInputStream, false);
}

// 对应 DVDDemuxFFmpeg.cpp:713-730
void CDVDDemuxFFmpeg::Flush()
{
  if (m_pFormatContext)
  {
    if (m_pFormatContext->pb)
      avio_flush(m_pFormatContext->pb);
    avformat_flush(m_pFormatContext);
  }

  m_currentPts = DVD_NOPTS_VALUE;

  m_pkt.result = -1;
  av_packet_unref(&m_pkt.pkt);

  m_displayTime = 0;
  m_dtsAtDisplayTime = DVD_NOPTS_VALUE;
  m_seekToKeyFrame = false;
}

// 对应 DVDDemuxFFmpeg.cpp:732-735
void CDVDDemuxFFmpeg::Abort()
{
  // 立即置到期：中断回调与 AVIO 回调都会据此返回 AVERROR_EXIT，
  // 卡在 av_read_frame 里的播放线程才能真正退出
  SetTimeout(std::chrono::milliseconds(0));

  // HLS 子请求也要一起打断：它们各自有自己的 20 s 读超时与 30 s 重试预算，
  // 不主动 Abort 的话关流要等当前分片那次读自己收尾。
  // 只遍历在途的子流，不做 Open/Close —— 解封装线程可能正持有 m_nestedMutex。
  std::lock_guard<std::mutex> lock(m_nestedMutex);
  size_t aborted = 0;
  for (auto& entry : m_nestedIo)
  {
    if (entry && entry->input)
    {
      entry->input->Abort();
      ++aborted;
    }
  }
  // 这行是 t109 排查留的取证点：切档卡死时能看到有几条子流被打断、是否为空。
  CLog::LogF(LOGDEBUG, "CDVDDemuxFFmpeg::Abort - aborted {} nested stream(s)", aborted);
}

// 对应 DVDDemuxFFmpeg.cpp:737-768
void CDVDDemuxFFmpeg::SetSpeed(int iSpeed)
{
  if (!m_pFormatContext)
    return;

  if (m_speed == iSpeed)
    return;

  if (m_speed != DVD_PLAYSPEED_PAUSE && iSpeed == DVD_PLAYSPEED_PAUSE)
    av_read_pause(m_pFormatContext);
  else if (m_speed == DVD_PLAYSPEED_PAUSE && iSpeed != DVD_PLAYSPEED_PAUSE)
    av_read_play(m_pFormatContext);
  m_speed = iSpeed;

  AVDiscard discard = AVDISCARD_NONE;
  if (m_speed > 4 * DVD_PLAYSPEED_NORMAL)
    discard = AVDISCARD_NONKEY;
  else if (m_speed > 2 * DVD_PLAYSPEED_NORMAL)
    discard = AVDISCARD_BIDIR;
  else if (m_speed < DVD_PLAYSPEED_PAUSE)
    discard = AVDISCARD_NONKEY;

  for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
  {
    if (m_pFormatContext->streams[i])
    {
      if (m_pFormatContext->streams[i]->discard != AVDISCARD_ALL)
        m_pFormatContext->streams[i]->discard = discard;
    }
  }
}

// 对应 DVDDemuxFFmpeg.cpp:994-1025
// 【不能直接把 AVPacket::pts 当微秒用】上游这里按 stream->time_base 换算，
// 再减掉容器的 start_time（start_time 是 AV_TIME_BASE 单位）。
double CDVDDemuxFFmpeg::ConvertTimestamp(int64_t pts, int den, int num)
{
  if (pts == static_cast<int64_t>(AV_NOPTS_VALUE))
    return DVD_NOPTS_VALUE;

  // 用 double 算：pts*num 在 4K 长片里会溢出 int64
  double timestamp = static_cast<double>(pts) * num / den;
  double starttime = 0.0;

  if (m_pFormatContext->start_time != static_cast<int64_t>(AV_NOPTS_VALUE))
    starttime = static_cast<double>(m_pFormatContext->start_time) / AV_TIME_BASE;

  if (m_checkTransportStream)
    starttime = m_startTime;

  if (!m_bSup)
  {
    if (timestamp > starttime || m_checkTransportStream)
      timestamp -= starttime;
    else if (timestamp + 0.5 > starttime)
      timestamp = 0; // 单个包内 pts/dts 的最大可能差值，落在窗口里就归零
  }

  return timestamp * DVD_TIME_BASE;
}

// 对应 DVDDemuxFFmpeg.cpp:1027-1253
DemuxPacket* CDVDDemuxFFmpeg::ReadInternal(bool keep)
{
  DemuxPacket* pPacket = nullptr;
  // 拿到无效包时要返回「0 长度空包」，否则播放主循环会当成流结束（上游注释）
  bool bReturnEmpty = false;
  {
    std::unique_lock<CCriticalSection> lock(m_critSection); // 开锁作用域
    if (m_pFormatContext)
    {
      // 上游假定未到 EOF
      if (m_pFormatContext->pb)
        m_pFormatContext->pb->eof_reached = 0;

      // 节目切换时上一轮存下的包要先消费掉
      if (m_pkt.result < 0)
      {
        m_pkt.pkt.size = 0;
        m_pkt.pkt.data = nullptr;

        // 单次读的超时（上游 :1049）
        SetTimeout(20s);
        m_pkt.result = av_read_frame(m_pFormatContext, &m_pkt.pkt);
        SetTimeoutInfinite();
      }

      if (m_pkt.result == AVERROR(EINTR) || m_pkt.result == AVERROR(EAGAIN))
      {
        // 超时/暂无数据：不是 EOF，返回空包
        bReturnEmpty = true;
      }
      else if (m_pkt.result == AVERROR_EOF)
      {
        // EOF：交给上层处理（返回空包）
      }
      else if (m_pkt.result < 0)
      {
        Flush();
      }
      else if (m_pkt.pkt.size < 0 || m_pkt.pkt.stream_index < 0 ||
               m_pkt.pkt.stream_index >= static_cast<int>(m_pFormatContext->nb_streams))
      {
        // ffmpeg 偶尔给出负的包长
        if (m_pFormatContext->pb && !m_pFormatContext->pb->eof_reached)
        {
          CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::Read() no valid packet");
          bReturnEmpty = true;
          Flush();
        }
        else
        {
          CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::Read() returned invalid packet and eof reached");
        }

        m_pkt.result = -1;
        av_packet_unref(&m_pkt.pkt);
      }
      else
      {
        ParsePacket(&m_pkt.pkt);

        if (IsProgramChange())
        {
          CLog::Log(LOGINFO, "CDVDDemuxFFmpeg::Read() stream change");
          av_dump_format(m_pFormatContext, 0, RedactUrl(m_pInput->GetFileName()).c_str(), 0);

          CreateStreams(m_program);

          pPacket = CDVDDemuxUtils::AllocateDemuxPacket(0);
          pPacket->iStreamId = DMX_SPECIALID_STREAMCHANGE;
          pPacket->demuxerId = m_demuxerId;

          return pPacket;
        }

        AVStream* stream = m_pFormatContext->streams[m_pkt.pkt.stream_index];

        if (IsTransportStreamReady())
        {
          if (m_program != UINT_MAX)
          {
            // 只取选中节目里的包（上游 :1107-1123）
            for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes;
                 i++)
            {
              if (m_pkt.pkt.stream_index ==
                  static_cast<int>(m_pFormatContext->programs[m_program]->stream_index[i]))
              {
                pPacket = CDVDDemuxUtils::AllocateDemuxPacket(m_pkt.pkt.size);
                break;
              }
            }

            if (!pPacket)
              bReturnEmpty = true;
          }
          else
          {
            pPacket = CDVDDemuxUtils::AllocateDemuxPacket(m_pkt.pkt.size);
          }
        }
        else
        {
          bReturnEmpty = true;
        }

        if (pPacket)
        {
          if (m_bAVI && stream->codecpar && stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
          {
            // AVI 的 pts 不可信（尤其带 AVFMT_FLAG_GENPTS 时），一律用 dts
            m_pkt.pkt.pts = AV_NOPTS_VALUE;
          }

          pPacket->iSize = m_pkt.pkt.size;

          // 拷进我们自己的包（pData 由 AllocateDemuxPacket 带 padding 分配）
          if (m_pkt.pkt.data)
            memcpy(pPacket->pData, m_pkt.pkt.data, pPacket->iSize);

          pPacket->pts =
              ConvertTimestamp(m_pkt.pkt.pts, stream->time_base.den, stream->time_base.num);
          pPacket->dts =
              ConvertTimestamp(m_pkt.pkt.dts, stream->time_base.den, stream->time_base.num);
          pPacket->duration = DVD_SEC_TO_TIME(static_cast<double>(m_pkt.pkt.duration) *
                                              stream->time_base.num / stream->time_base.den);

          CDVDDemuxUtils::StoreSideData(pPacket, &m_pkt.pkt);

          // 用 dts 增量估算流的实际长度（上游 :1174-1180）
          if (pPacket->dts != DVD_NOPTS_VALUE &&
              (pPacket->dts > m_currentPts || m_currentPts == DVD_NOPTS_VALUE))
            m_currentPts = pPacket->dts;
          else if (pPacket->pts != DVD_NOPTS_VALUE &&
                   (pPacket->pts > m_currentPts || m_currentPts == DVD_NOPTS_VALUE))
            m_currentPts = pPacket->pts;

          // 先记 ffmpeg 的 stream_index，下面再翻成 uniqueId
          pPacket->iStreamId = m_pkt.pkt.stream_index;
        }
        if (!keep)
        {
          m_pkt.result = -1;
          av_packet_unref(&m_pkt.pkt);
        }
      }
    }
  } // 结束锁作用域

  if (bReturnEmpty && !pPacket)
    pPacket = CDVDDemuxUtils::AllocateDemuxPacket(0);

  if (!pPacket)
    return nullptr;

  // 核对流信息是否变了（上游 :1200-1246）
  if (pPacket->iStreamId >= 0)
  {
    CDemuxStream* stream = GetStream(pPacket->iStreamId);
    if (!stream || stream->pPrivate != m_pFormatContext->streams[pPacket->iStreamId] ||
        stream->codec != m_pFormatContext->streams[pPacket->iStreamId]->codecpar->codec_id)
    {
      // 内容变了，或者这个流还没建过
      stream = AddStream(pPacket->iStreamId);
    }
    else if (stream->type == STREAM_AUDIO)
    {
      auto* audiostream = dynamic_cast<CDemuxStreamAudioFFmpeg*>(stream);
      const int codecparChannels =
          m_pFormatContext->streams[pPacket->iStreamId]->codecpar->ch_layout.nb_channels;
      if (audiostream && (audiostream->iChannels != codecparChannels ||
                          audiostream->iSampleRate !=
                              m_pFormatContext->streams[pPacket->iStreamId]->codecpar->sample_rate))
      {
        stream = AddStream(pPacket->iStreamId);
      }
    }
    else if (stream->type == STREAM_VIDEO)
    {
      if (static_cast<CDemuxStreamVideo*>(stream)->iWidth !=
              m_pFormatContext->streams[pPacket->iStreamId]->codecpar->width ||
          static_cast<CDemuxStreamVideo*>(stream)->iHeight !=
              m_pFormatContext->streams[pPacket->iStreamId]->codecpar->height)
      {
        stream = AddStream(pPacket->iStreamId);
      }
      if (stream && stream->codec == AV_CODEC_ID_H264)
        pPacket->recoveryPoint = m_seekToKeyFrame;
      m_seekToKeyFrame = false;
    }
    if (!stream)
    {
      CDVDDemuxUtils::FreeDemuxPacket(pPacket);
      pPacket = CDVDDemuxUtils::AllocateDemuxPacket(0);
      return pPacket;
    }

    pPacket->iStreamId = stream->uniqueId;
    pPacket->demuxerId = m_demuxerId;
  }
  return pPacket;
}

// 对应 DVDDemuxFFmpeg.cpp:1250-1253
DemuxPacket* CDVDDemuxFFmpeg::Read()
{
  return ReadInternal(false);
}

// 对应 DVDDemuxFFmpeg.cpp:1255-1399
bool CDVDDemuxFFmpeg::SeekTime(double time, bool backwards, double* startpts)
{
  bool hitEnd = false;

  if (!m_pInput)
    return false;

  if (time < 0)
  {
    time = 0;
    hitEnd = true;
  }

  m_pkt.result = -1;
  av_packet_unref(&m_pkt.pkt);

  // 输入层自称不可 seek 就直接放弃（上游 :1285-1290）。
  // HLS 例外：这里的 m_pInput 只是主播放列表的字节流（一个 m3u8 文本），
  // 当然不支持 Range seek；真正的 seek 能力在 ffmpeg 的 hls 解复用器里
  // （按分片索引跳转，av_seek_frame → hls_read_seek）。沿用上游这条检查会把
  // 转码流的 seek 全部拒掉，表现就是切档后进度回 0（t110 实机）。
  if (!m_bHls && !m_pInput->Seek(0, DVDSTREAM_SEEK_POSSIBLE))
  {
    CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::SeekTime - input stream reports it is not seekable");
    return false;
  }

  int64_t seek_pts = static_cast<int64_t>(time) * (AV_TIME_BASE / 1000);
  const bool ismp3 =
      m_pFormatContext->iformat && (strcmp(m_pFormatContext->iformat->name, "mp3") == 0);

  if (m_checkTransportStream)
  {
    XbmcThreads::EndTime<> timer(1000ms);

    // 等 PAT/PMT 就位才能按流的时基算 seek 目标（上游 :1297-1320）
    while (!IsTransportStreamReady())
    {
      DemuxPacket* pkt = Read();
      if (pkt)
        CDVDDemuxUtils::FreeDemuxPacket(pkt);
      else
        KODI::TIME::Sleep(10ms);

      m_pkt.result = -1;
      av_packet_unref(&m_pkt.pkt);

      if (timer.IsTimePast())
      {
        CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::SeekTime - Timed out waiting for video to be ready");
        return false;
      }
    }

    AVStream* st = m_pFormatContext->streams[m_seekStream];
    seek_pts = av_rescale(static_cast<int64_t>(m_startTime + time / 1000), st->time_base.den,
                          st->time_base.num);
  }
  else if (m_pFormatContext->start_time != static_cast<int64_t>(AV_NOPTS_VALUE) && !ismp3 && !m_bSup)
  {
    seek_pts += m_pFormatContext->start_time;
  }

  int ret;
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);

    // 22.0（上游 :1377-1420）：mp3 与 .sup 上面没加 start_time，阈值也不加
    int64_t starttime = (ismp3 || m_bSup) ? 0 : m_pFormatContext->start_time;
    if (m_checkTransportStream)
    {
      AVStream* st = m_pFormatContext->streams[m_seekStream];
      starttime = av_rescale(static_cast<int64_t>(m_startTime), st->time_base.num,
                             st->time_base.den);
    }

    // an unknown timing is AV_NOPTS_VALUE, i.e. INT64_MIN, and would put the threshold
    // below every possible target
    const bool timingsKnown =
        m_pFormatContext->duration > 0 && starttime != static_cast<int64_t>(AV_NOPTS_VALUE);
    const bool beyondEof = timingsKnown && seek_pts >= (m_pFormatContext->duration + starttime);

    // a duration derived from the bitrate undershoots on VBR content, so it is no boundary
    // to decide a seek on
    const bool durationIsMeasured =
        m_pFormatContext->duration_estimation_method != AVFMT_DURATION_FROM_BITRATE;

    // past the end there is no index entry to seek to, so av_seek_frame() scans the rest of
    // the file packet by packet before failing - minutes on a network source. The outcome is
    // known here, so skip it. Not for transport streams (target in ticks vs duration in
    // AV_TIME_BASE units) or realtime sources (the file may have grown past its duration).
    const bool skipSeek =
        beyondEof && durationIsMeasured && !m_checkTransportStream && !m_pInput->IsRealtime();

    if (skipSeek)
    {
      CLog::Log(LOGDEBUG,
                "CDVDDemuxFFmpeg::{} - target {} is past the end of the stream, skipping the seek",
                __FUNCTION__, seek_pts);
      ret = -1;
    }
    else
      ret = av_seek_frame(m_pFormatContext, m_seekStream, seek_pts,
                          backwards ? AVSEEK_FLAG_BACKWARD : 0);

    if (ret < 0)
    {
      // 越过末尾时 demuxer 会返回失败：非实时流直接关掉输入，等价于 EOF
      if (beyondEof)
      {
        if (!m_pInput->IsRealtime())
          m_pInput->Close();
        else
          ret = 0;
      }
      else if (m_pInput->IsEOF())
      {
        ret = 0;
      }
    }

    if (ret >= 0)
    {
      // 22.0：不再看 demuxer 是否实现 read_seek，改看格式是否声明没有时间戳
      if (!(m_pFormatContext->iformat->flags & AVFMT_NOTIMESTAMPS))
        m_seekToKeyFrame = true;
      m_currentPts = DVD_NOPTS_VALUE;
    }
  }

  // 读到一个带时间戳的包才算 seek 成功（上游 :1362-1378）
  if (ret >= 0)
  {
    XbmcThreads::EndTime<> timer(1000ms);
    while (m_currentPts == DVD_NOPTS_VALUE && !timer.IsTimePast())
    {
      m_pkt.result = -1;
      av_packet_unref(&m_pkt.pkt);

      DemuxPacket* pkt = ReadInternal(true);
      if (!pkt)
      {
        KODI::TIME::Sleep(10ms);
        continue;
      }
      CDVDDemuxUtils::FreeDemuxPacket(pkt);
    }
  }

  if (m_currentPts == DVD_NOPTS_VALUE)
    CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::SeekTime - unknown position after seek");
  else
    CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::SeekTime - seek ended up on time {}",
              static_cast<int>(m_currentPts / DVD_TIME_BASE * 1000));

  // 这种情况下「请求时间」就是起点
  if (startpts)
    *startpts = DVD_MSEC_TO_TIME(time);

  if (ret >= 0)
    return !hitEnd;

  return false;
}

// 对应 DVDDemuxFFmpeg.cpp:1401-1413
bool CDVDDemuxFFmpeg::SeekByte(int64_t pos)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  const int ret = av_seek_frame(m_pFormatContext, -1, pos, AVSEEK_FLAG_BYTE);

  if (ret >= 0)
    m_currentPts = DVD_NOPTS_VALUE;

  m_pkt.result = -1;
  av_packet_unref(&m_pkt.pkt);

  return ret >= 0;
}

// 对应 DVDDemuxFFmpeg.cpp:1415-1425
int CDVDDemuxFFmpeg::GetStreamLength()
{
  if (!m_pFormatContext)
    return 0;

  if (m_pFormatContext->duration < 0 ||
      m_pFormatContext->duration == static_cast<int64_t>(AV_NOPTS_VALUE))
    return 0;

  return static_cast<int>(m_pFormatContext->duration / (AV_TIME_BASE / 1000));
}

// 对应 DVDDemuxFFmpeg.cpp:1430-1453
CDemuxStream* CDVDDemuxFFmpeg::GetStream(int iStreamId) const
{
  auto it = m_streams.find(iStreamId);
  if (it != m_streams.end())
    return it->second;
  return nullptr;
}

std::vector<CDemuxStream*> CDVDDemuxFFmpeg::GetStreams() const
{
  std::vector<CDemuxStream*> streams;
  streams.reserve(m_streams.size());
  for (auto& iter : m_streams)
    streams.push_back(iter.second);
  return streams;
}

int CDVDDemuxFFmpeg::GetNrOfStreams() const
{
  return static_cast<int>(m_streams.size());
}

// 对应 DVDDemuxFFmpeg.cpp:2001-2007
std::string CDVDDemuxFFmpeg::GetFileName()
{
  if (m_pInput)
    return m_pInput->GetFileName();
  return "";
}

std::string CDVDDemuxFFmpeg::GetContainerFormat() const
{
  // issue #95/#98：`iformat->name` 是 ffmpeg 探测到的容器名（可能带逗号别名，如 "hls,applehttp"）。
  // 用 SafeFormatName（同一文件里已有的判空版本），空格式返回空串而不是 "<unnamed>" 给上层判断。
  if (!m_pFormatContext || !m_pFormatContext->iformat || !m_pFormatContext->iformat->name)
    return "";
  return m_pFormatContext->iformat->name;
}



