// SPDX-License-Identifier: AGPL-3.0-or-later
// HLS WebVTT 字幕旁路。见 HlsSubtitleSource.h。

#include "kodi/player/subtitles/hls/HlsSubtitleSource.h"

#include "kodi/contracts/Demuxer.h"
#include "kodi/demux/HlsPlaylistStrip.h"
#include "kodi/input/Url.h"
#include "kodi/player/subtitles/webvtt/WebVTTHandler.h"
#include "kodi/platform/KodiLog.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace KodiSubtitles
{
namespace
{
constexpr int64_t kDefaultSegmentUs = 2000000; // 2 s（服务端每段 2 s）
constexpr int kMaxBackoffMs = 8000;
constexpr int kInitialBackoffMs = 2000;
constexpr int kPollMs = 50;
constexpr int kMaxPlaylistAttempts = 5;

std::string Trim(const std::string& s)
{
  size_t b = 0;
  size_t e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b])))
    ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
    --e;
  return s.substr(b, e - b);
}

// 读整条输入流（一小段 .vtt / 清单，几十 KB 量级）。中止或失败返回 false。
bool ReadAll(IInputStream& stream, std::string& out)
{
  uint8_t buf[16 * 1024];
  out.clear();
  while (true)
  {
    const int got = stream.Read(buf, static_cast<int>(sizeof(buf)));
    if (got < 0)
      return false;
    if (got == 0)
      break;
    out.append(reinterpret_cast<const char*>(buf), static_cast<size_t>(got));
    if (out.size() > 8 * 1024 * 1024) // 防呆：字幕分片不该这么大
      return false;
  }
  return true;
}

int64_t NowMs()
{
  return static_cast<int64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

// 与 CWebVTTHandler::CheckSignature 同一判据：允许 UTF-8 BOM；签名后必须是
// 换行/空白或文本结束，避免把 "WEBVTTxxx" 之类的非 WebVTT 响应当成合法分片。
bool HasWebVttSignature(const std::string& data)
{
  auto check = [&data](const char* sig) {
    const size_t len = std::strlen(sig);
    if (data.size() <= len)
      return false;
    if (data.compare(0, len, sig) != 0)
      return false;
    const char c = data[len];
    return c == '\n' || c == '\r' || c == ' ' || c == '\t';
  };
  return check("\xEF\xBB\xBFWEBVTT") || check("WEBVTT");
}
} // namespace

std::vector<HlsSubtitleSegment> ParseHlsSubtitlePlaylist(const std::string& playlistText,
                                                         const std::string& playlistUrl)
{
  std::vector<HlsSubtitleSegment> segments;
  if (!IsHlsPlaylist(playlistText))
    return segments;

  // 带 BOM 的清单：BOM 不是空白，不剥掉会把首行当成 URI 生成一个假分片，整片偏移。
  size_t textStart = 0;
  if (playlistText.size() >= 3 && static_cast<unsigned char>(playlistText[0]) == 0xEF &&
      static_cast<unsigned char>(playlistText[1]) == 0xBB &&
      static_cast<unsigned char>(playlistText[2]) == 0xBF)
    textStart = 3;

  int64_t accumUs = 0;
  int64_t pendingDurUs = 0;
  size_t start = textStart;
  while (start < playlistText.size())
  {
    const size_t nl = playlistText.find('\n', start);
    const std::string line =
        nl == std::string::npos ? playlistText.substr(start) : playlistText.substr(start, nl - start);
    start = nl == std::string::npos ? playlistText.size() : nl + 1;
    const std::string trimmed = Trim(line);
    if (trimmed.empty())
      continue;
    if (trimmed.rfind("#EXTINF:", 0) == 0)
    {
      // "#EXTINF:2.000000," 或 "#EXTINF:2,title"
      const char* num = trimmed.c_str() + std::strlen("#EXTINF:");
      char* end = nullptr;
      const double seconds = std::strtod(num, &end);
      if (end != num && seconds >= 0)
        pendingDurUs = static_cast<int64_t>(seconds * 1e6);
      continue;
    }
    if (trimmed[0] == '#')
      continue;

    HlsSubtitleSegment seg;
    seg.url = ResolveHlsUri(playlistUrl, trimmed);
    seg.startUs = accumUs;
    seg.durationUs = pendingDurUs > 0 ? pendingDurUs : kDefaultSegmentUs;
    accumUs += seg.durationUs;
    pendingDurUs = 0;
    segments.push_back(std::move(seg));
  }
  return segments;
}

int HlsSubtitleSegmentForPosition(const std::vector<HlsSubtitleSegment>& segments, int64_t posUs)
{
  if (posUs < 0 || segments.empty())
    return -1;
  // 段数可能有几千，二分找 startUs <= pos < startUs + durationUs 的那段。
  size_t lo = 0;
  size_t hi = segments.size();
  while (lo < hi)
  {
    const size_t mid = lo + (hi - lo) / 2;
    const HlsSubtitleSegment& seg = segments[mid];
    if (posUs < seg.startUs)
      hi = mid;
    else if (posUs >= seg.startUs + seg.durationUs)
      lo = mid + 1;
    else
      return static_cast<int>(mid);
  }
  return -1;
}

bool ParseHlsVttText(const std::string& vttText, double containerStartUs,
                     std::vector<HlsVttCue>& out, double mediaRefRawUs)
{
  out.clear();
  if (vttText.empty())
    return false;
  CWebVTTHandler handler;
  if (!handler.Initialize())
    return false;
  if (!handler.CheckSignature(vttText.substr(0, std::min<size_t>(vttText.size(), 10))))
    return false;
  handler.Reset();
  if (mediaRefRawUs < 0.0)
    mediaRefRawUs = containerStartUs;
  handler.SetTimestampMapAlignment(containerStartUs, mediaRefRawUs);

  std::vector<subtitleData> subs;
  std::string line;
  size_t start = 0;
  while (start <= vttText.size())
  {
    size_t pos = start;
    while (pos < vttText.size() && vttText[pos] != '\n' && vttText[pos] != '\r')
      ++pos;
    line = vttText.substr(start, pos - start);
    if (pos >= vttText.size())
    {
      start = vttText.size() + 1;
    }
    else
    {
      start = pos + 1;
      if (vttText[pos] == '\r' && start < vttText.size() && vttText[start] == '\n')
        ++start;
    }
    handler.DecodeLine(line, &subs);
  }
  handler.DecodeLine("", &subs);

  out.reserve(subs.size());
  for (auto& sd : subs)
  {
    HlsVttCue cue;
    cue.text = std::move(sd.text);
    cue.startTime = sd.startTime;
    cue.stopTime = sd.stopTime;
    cue.useMargins = sd.useMargins;
    cue.marginLeft = sd.marginLeft;
    cue.marginRight = sd.marginRight;
    cue.marginVertical = sd.marginVertical;
    out.push_back(std::move(cue));
  }
  return true;
}

struct CHlsSubtitleSource::Impl
{
  enum class FetchResult
  {
    Ok,
    Failed,
    Stale, // 被 Invalidate 作废（或 abort）：调用方不能把它当「已取到/失败」记账
  };

  std::string playlistUrl;
  StreamFactory factory;

  std::atomic<int64_t> positionUs{0};
  std::atomic<int> requestedSeq{-1};
  std::atomic<uint64_t> generation{0};
  std::atomic<bool> abortRequested{false};
  std::atomic<int> fetchCount{0};
  std::atomic<int> fetchFailures{0};
  std::atomic<int> playlistState{static_cast<int>(HlsPlaylistState::Loading)};

  std::thread worker;
  // 清单段表：worker 解析后发布，SetPosition 读它算当前段（换段即失效）。
  mutable std::mutex segmentsMutex;
  std::shared_ptr<const std::vector<HlsSubtitleSegment>> segments;

  // 待播放线程处理的 .vtt 原文（每次分片一份）。解析在播放线程里做，保证与实时
  // WebVTT 路径（COverlayCodecWebVTT）同一套时间行 / X-TIMESTAMP-MAP 处理。
  std::vector<std::string> pendingVtt;
  mutable std::mutex pendingMutex;

  // 在途子流：Invalidate()/Stop() 从别的线程 Abort() 它，卡在慢 404 的请求才能立刻退出。
  std::mutex currentMutex;
  std::shared_ptr<IInputStream> current;

  std::mutex lifecycleMutex;

  FetchResult FetchUrl(const std::string& url, std::string& out, uint64_t gen);
  void AbortCurrent();
  bool WaitInterruptible(int milliseconds);
  void Run();
};

CHlsSubtitleSource::Impl::FetchResult CHlsSubtitleSource::Impl::FetchUrl(const std::string& url,
                                                                        std::string& out,
                                                                        uint64_t gen)
{
  if (abortRequested.load())
    return FetchResult::Failed;
  if (generation.load() != gen)
    return FetchResult::Stale;
  std::shared_ptr<IInputStream> stream;
  try
  {
    stream = factory(url);
  }
  catch (...)
  {
    return FetchResult::Failed;
  }
  if (!stream)
    return FetchResult::Failed;
  {
    std::lock_guard<std::mutex> lock(currentMutex);
    current = stream;
  }
  if (abortRequested.load() || generation.load() != gen)
  {
    { std::lock_guard<std::mutex> lock(currentMutex); if (current == stream) current.reset(); }
    stream->Close();
    return abortRequested.load() ? FetchResult::Failed : FetchResult::Stale;
  }
  bool ok = false;
  if (stream->Open())
    ok = ReadAll(*stream, out);
  // 先在 currentMutex 下摘除再 Close：Invalidate() 可能正从播放线程 AbortCurrent()
  // 拿到同一条流，不能一边 Close 一边 Abort。
  {
    std::lock_guard<std::mutex> lock(currentMutex);
    if (current == stream)
      current.reset();
  }
  stream->Close();
  if (abortRequested.load())
    return FetchResult::Failed;
  if (generation.load() != gen)
    return FetchResult::Stale;
  return ok ? FetchResult::Ok : FetchResult::Failed;
}

void CHlsSubtitleSource::Impl::AbortCurrent()
{
  std::shared_ptr<IInputStream> cur;
  {
    std::lock_guard<std::mutex> lock(currentMutex);
    cur = current;
  }
  if (cur)
    cur->Abort(); // 打断卡在慢 404 / 超时的请求
}

bool CHlsSubtitleSource::Impl::WaitInterruptible(int milliseconds)
{
  constexpr int kStepMs = 50;
  int waited = 0;
  while (waited < milliseconds)
  {
    if (abortRequested.load())
      return false;
    const int step = std::min(kStepMs, milliseconds - waited);
    std::this_thread::sleep_for(std::chrono::milliseconds(step));
    waited += step;
  }
  return !abortRequested.load();
}

void CHlsSubtitleSource::Impl::Run()
{
  // 1) 清单：有限次重试（受 abort 控制）。一次瞬态 404/超时不能让本次会话的字幕永久缺失。
  std::shared_ptr<const std::vector<HlsSubtitleSegment>> parsedSegments;
  int playlistAttempts = 0;
  int playlistBackoffMs = 0;
  while (!abortRequested.load())
  {
    std::string raw;
    const uint64_t gen = generation.load();
    const FetchResult r = FetchUrl(playlistUrl, raw, gen);
    if (abortRequested.load())
      return;
    if (r == FetchResult::Stale)
      continue; // 被作废（seek/flush），立即重来，不记失败
    bool ok = false;
    if (r == FetchResult::Ok)
    {
      auto parsed = ParseHlsSubtitlePlaylist(raw, playlistUrl);
      if (!parsed.empty())
      {
        parsedSegments =
            std::make_shared<const std::vector<HlsSubtitleSegment>>(std::move(parsed));
        ok = true;
      }
    }
    if (ok)
      break;
    ++playlistAttempts;
    if (r == FetchResult::Ok)
      CLog::Log(LOGDEBUG, "HLS 字幕旁路：清单无分段或格式不对（第 {} 次）", playlistAttempts);
    else
      CLog::Log(LOGDEBUG, "HLS 字幕旁路：清单取失败（第 {} 次，源：{}）", playlistAttempts,
                KodiInput::RedactUrl(playlistUrl));
    if (playlistAttempts >= kMaxPlaylistAttempts)
    {
      CLog::Log(LOGWARNING, "HLS 字幕旁路：无法读取清单（源：{}），已重试 {} 次放弃",
                KodiInput::RedactUrl(playlistUrl), playlistAttempts);
      playlistState.store(static_cast<int>(HlsPlaylistState::Failed));
      return;
    }
    playlistBackoffMs =
        playlistBackoffMs == 0 ? kInitialBackoffMs : std::min(playlistBackoffMs * 2, kMaxBackoffMs);
    if (!WaitInterruptible(playlistBackoffMs))
      return;
  }
  if (!parsedSegments || abortRequested.load())
  {
    if (!abortRequested.load())
      playlistState.store(static_cast<int>(HlsPlaylistState::Failed));
    return;
  }

  {
    std::lock_guard<std::mutex> lock(segmentsMutex);
    segments = parsedSegments;
  }
  playlistState.store(static_cast<int>(HlsPlaylistState::Ready));
  // 不在这里写 requestedSeq：SetPosition（播放线程每帧调）会在段表发布后算当前段。
  CLog::Log(LOGINFO, "HLS 字幕旁路：清单 {} 段", static_cast<int>(parsedSegments->size()));

  int loadedSeq = -1; // 已成功取到（含空分片）的段
  int failedSeq = -1; // 失败退避中的段
  int64_t nextAttemptAtMs = 0;
  int backoffMs = 0;
  uint64_t seenGeneration = generation.load();

  while (!abortRequested.load())
  {
    // Invalidate（flush/seek/换段）：丢掉旧状态，按当前位置重拉当前分片（同段也重拉）。
    if (generation.load() != seenGeneration)
    {
      seenGeneration = generation.load();
      loadedSeq = -1;
      failedSeq = -1;
      nextAttemptAtMs = 0;
      backoffMs = 0;
    }
    const int seq = requestedSeq.load();
    if (seq < 0)
    {
      if (!WaitInterruptible(kPollMs))
        break;
      continue;
    }
    // 已取到过（成功或空分片）就等位置换段；失败过的段按退避时间重试。
    if (seq == loadedSeq)
    {
      if (!WaitInterruptible(kPollMs))
        break;
      continue;
    }
    if (seq == failedSeq && NowMs() < nextAttemptAtMs)
    {
      if (!WaitInterruptible(kPollMs))
        break;
      continue;
    }
    if (seq != failedSeq)
      backoffMs = 0;

    const HlsSubtitleSegment& seg = (*parsedSegments)[static_cast<size_t>(seq)];
    const uint64_t fetchGen = seenGeneration;
    fetchCount.fetch_add(1);
    std::string vtt;
    const FetchResult r = FetchUrl(seg.url, vtt, fetchGen);
    if (abortRequested.load())
      break;
    if (r == FetchResult::Stale || generation.load() != fetchGen)
      continue; // 位置已换或被作废：结果丢弃，下一轮按新位置重拉

    // 校验通过之前不能记成 loaded：0 字节/截断/代理返回的 HTML/JSON 都按失败退避。
    if (r != FetchResult::Ok || !HasWebVttSignature(vtt))
    {
      fetchFailures.fetch_add(1);
      if (r == FetchResult::Ok)
        CLog::Log(LOGDEBUG, "HLS 字幕旁路：段 {} 响应不是 WebVTT，按失败退避（{} 字节）", seq,
                  static_cast<int>(vtt.size()));
      else
        CLog::Log(LOGDEBUG, "HLS 字幕旁路：段 {} 取片失败，退避 {} ms", seq,
                  backoffMs == 0 ? kInitialBackoffMs : std::min(backoffMs * 2, kMaxBackoffMs));
      failedSeq = seq;
      backoffMs = backoffMs == 0 ? kInitialBackoffMs : std::min(backoffMs * 2, kMaxBackoffMs);
      nextAttemptAtMs = NowMs() + backoffMs;
      continue;
    }
    backoffMs = 0;
    failedSeq = -1;
    loadedSeq = seq;
    CLog::Log(LOGDEBUG, "HLS 字幕旁路：段 {} 已取（{} 字节）", seq,
              static_cast<int>(vtt.size()));
    {
      std::lock_guard<std::mutex> lock(pendingMutex);
      if (generation.load() == fetchGen)
        pendingVtt.push_back(std::move(vtt));
    }
  }
}

CHlsSubtitleSource::CHlsSubtitleSource(std::string playlistUrl, StreamFactory factory)
  : m_impl(std::make_unique<Impl>())
{
  m_impl->playlistUrl = std::move(playlistUrl);
  m_impl->factory = std::move(factory);
}

CHlsSubtitleSource::~CHlsSubtitleSource()
{
  Stop();
}

void CHlsSubtitleSource::Start()
{
  std::lock_guard<std::mutex> lock(m_impl->lifecycleMutex);
  if (m_impl->worker.joinable())
    return;
  m_impl->abortRequested.store(false);
  m_impl->playlistState.store(static_cast<int>(HlsPlaylistState::Loading));
  m_impl->worker = std::thread([impl = m_impl.get()]() { impl->Run(); });
}

void CHlsSubtitleSource::Stop()
{
  {
    std::lock_guard<std::mutex> lock(m_impl->lifecycleMutex);
    m_impl->abortRequested.store(true);
    m_impl->AbortCurrent();
    if (m_impl->worker.joinable())
      m_impl->worker.join();
    {
      std::lock_guard<std::mutex> lock2(m_impl->pendingMutex);
      m_impl->pendingVtt.clear();
    }
    {
      std::lock_guard<std::mutex> lock2(m_impl->segmentsMutex);
      m_impl->segments.reset();
    }
    m_impl->requestedSeq.store(-1);
  }
}

void CHlsSubtitleSource::SetPosition(int64_t posUs)
{
  m_impl->positionUs.store(posUs);
  std::shared_ptr<const std::vector<HlsSubtitleSegment>> segs;
  {
    std::lock_guard<std::mutex> lock(m_impl->segmentsMutex);
    segs = m_impl->segments;
  }
  if (!segs)
    return;
  const int seq = HlsSubtitleSegmentForPosition(*segs, posUs);
  const int prev = m_impl->requestedSeq.exchange(seq);
  if (prev != seq)
    Invalidate(); // 换段：在途旧片作废并打断，按新段重拉
}

void CHlsSubtitleSource::Invalidate()
{
  m_impl->generation.fetch_add(1);
  {
    std::lock_guard<std::mutex> lock(m_impl->pendingMutex);
    m_impl->pendingVtt.clear();
  }
  m_impl->AbortCurrent();
}

HlsPlaylistState CHlsSubtitleSource::GetPlaylistState() const
{
  return static_cast<HlsPlaylistState>(m_impl->playlistState.load());
}

bool CHlsSubtitleSource::TakeVtt(std::vector<std::string>& out)
{
  std::lock_guard<std::mutex> lock(m_impl->pendingMutex);
  if (m_impl->pendingVtt.empty())
    return false;
  out.swap(m_impl->pendingVtt);
  return true;
}

bool CHlsSubtitleSource::HasPending() const
{
  std::lock_guard<std::mutex> lock(m_impl->pendingMutex);
  return !m_impl->pendingVtt.empty();
}

int CHlsSubtitleSource::GetFetchCount() const
{
  return m_impl->fetchCount.load();
}

int CHlsSubtitleSource::GetFetchFailures() const
{
  return m_impl->fetchFailures.load();
}
} // namespace KodiSubtitles
