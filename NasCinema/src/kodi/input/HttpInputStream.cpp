// SPDX-License-Identifier: AGPL-3.0-or-later
// 输入层的 HTTP 实现。见 HttpInputStream.h。

#include "kodi/input/HttpInputStream.h"

#include "kodi/input/Url.h"
#include "kodi/platform/KodiLog.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Headers.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

// AVSEEK_SIZE / AVSEEK_FORCE 来自 libavformat/avio.h（契约的 IInputStream 只承诺 SEEK_* 语义）
extern "C" {
#include <libavformat/avio.h>
}

using namespace winrt;
using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Web::Http;

// 不能用 `using namespace winrt::Windows::Storage::Streams`：那里也有一个 IInputStream，
// 会让契约的 KodiInput::IInputStream 产生歧义（实测 C2679）。用别名显式区分。
namespace Streams = winrt::Windows::Storage::Streams;

namespace KodiInput
{
namespace
{
// demux 线程是我们自己起的 std::thread，没有 apartment；C++/WinRT 的部分调用要求有。
// 已有 apartment 时返回 RPC_E_CHANGED_MODE，忽略即可。
void EnsureApartment()
{
  try
  {
    winrt::init_apartment(apartment_type::multi_threaded);
  }
  catch (hresult_error const&)
  {
  }
}

// 给异步操作加超时与外部取消。
//
// 不用裸 get()：AVIOInterruptCB 只在 ffmpeg 自己的调用间隙被问到，卡在 socket 上的
// 这一次读它管不到。但也不能只靠 Cancel()：op.get() 内部是 wait_for_completed(INFINITE)，
// 等的是操作自己的 Completed 事件；Cancel() 只是向传输层发请求，传输层不响应取消
// （实测 body.ReadAsync 被取消后状态停在 Started）时事件永不 Set，get() 永久挂起。
// 一旦此时另一个线程在 CloseFile → StopThread → join() 等播放线程，桥的 worker 就被
// 锁死，之后所有起播都在队列里排着不动（2026-12-23 黑屏取证：线程栈里播放线程停在
// AwaitCancelable 的 wait_get，worker 停在 CThread::StopThread）。
//
// 做法：自己挂 Completed 回调并用条件变量做「有界等待」——
//   · 完成/出错/被取消 → 回调唤醒，按结果返回或抛出与 get() 相同的异常；
//   · 超时到点、或外部 Abort() 置位（轮询间隔 100 ms）→ 放弃等待，调 op.Cancel()
//     并立刻返回取消异常。原操作即使永远不完成也不再阻塞调用方；它的回调只碰
//     本函数栈上的 shared 状态（shared_ptr 持有），函数返回后不会悬空。
// 函数体在 Impl 定义之后（要用到 m_impl->cancelMutex / cancelCurrent）。

// 退避阶梯（毫秒）。0.5 s → 1 s → 2 s → 4 s → 8 s，之后封顶 8 s。
// NAS 的瞬时 5xx 在实测里是毫秒级抖动、几十毫秒内连发，首退避 0.5 s 已足够越过；
// 封顶 8 s 是为了不把「真的挂了」拖成假死。
const int kRetryBackoffMs[] = {500, 1000, 2000, 4000, 8000};
constexpr int kRetryBackoffCount = static_cast<int>(sizeof(kRetryBackoffMs) / sizeof(int));

// 总预算 30 s（默认值在 HttpOptions::retryBudgetMs）：
// 实测抖动 1 s 内自愈，30 s 给足余量；再长就该让上层报错，而不是假装还在播。
// 阶梯 0.5+1+2+4+8+8+8 = 31.5 s，实际会被预算截断在 30 s。
} // namespace

// ---------------------------------------------------------------- 瞬时错误判定
//
// 对照：Kodi 这一层是 libcurl（CCurlFile），没有逐请求重试 —— curl 失败就一路
// 往上返。我们加这层是因为实测：NAS 在连播 11 分钟、读到 6.5 GB 偏移处
// 连续 44 ms 返回 3 次 500，之后同一 URL 同一偏移重复请求全部 206。
// 这是服务端的瞬时抖动，重试能自愈；不重试就是「播到一半莫名结束」。
// 长片源（85 GB）上这类抖动是必现的。
bool CHttpInputStream::IsTransientHttpStatus(int status)
{
  // 5xx：服务端内部错误 / 网关超时 / 服务不可用，都是「等一下可能就好」
  if (status >= 500 && status <= 599)
    return true;
  // 429 Too Many Requests：NAS 侧的限流，退避后通常恢复
  if (status == 429)
    return true;
  // 408 Request Timeout：服务端主动放弃这次请求
  if (status == 408)
    return true;
  return false;
}

// 连接层错误码：这些说明链路/服务端状态有问题，而不是请求本身不对，值得重试。
// 401/403/404 之类走 HTTP 状态码分支（见 FillOnce），不在这里。
bool CHttpInputStream::IsTransientHResult(int32_t code)
{
  switch (static_cast<uint32_t>(code))
  {
    case 0x80072EE2: // ERROR_INTERNET_TIMEOUT
    case 0x80072EFD: // ERROR_INTERNET_CANNOT_CONNECT
    case 0x80072EFE: // ERROR_INTERNET_CONNECTION_ABORTED
    case 0x80072EFF: // ERROR_INTERNET_CONNECTION_RESET
    case 0x80072F78: // ERROR_INTERNET_INVALID_OPERATION（连接被中途打断）
    case 0x80072F8F: // ERROR_INTERNET_SECURE_FAILURE
    case 0x800704CD: // ERROR_CONNECTION_ABORTED
    case 0x80072746: // WSAECONNRESET（远端强制关闭）
    case 0x800705B4: // ERROR_TIMEOUT
    case 0x8000000B: // E_BOUNDS（取消/超时常见的收敛结果）
    case 0x80004004: // E_ABORT
      return true;
    default:
      return false;
  }
}

int CHttpInputStream::RetryBackoffMs(int attempt)
{
  if (attempt < 0)
    attempt = 0;
  const int index = std::min(attempt, kRetryBackoffCount - 1);
  return kRetryBackoffMs[index];
}

bool CHttpInputStream::FaultInjectionHits(int64_t from, int64_t requestLen, int64_t offset)
{
  if (offset < 0 || requestLen <= 0)
    return false;
  // 半开区间 [from, from+requestLen) 覆盖 offset 即命中
  return from <= offset && offset < from + requestLen;
}

struct CHttpInputStream::Impl
{
  HttpClient client{nullptr};
  Streams::IInputStream body{nullptr};
  int64_t bodyStart{0};      // body 当前偏移对应的文件位置
  int faultInjectedCount{0}; // 已对该偏移注入过几次合成失败

  // 保护 client / body 的赋值与读取：worker 在读写它们的同时，Close()/Abort()
  // 可能从播放线程或字幕旁路线程进来清空并打断在途请求。锁内不做阻塞调用。
  std::mutex ioMutex;

  // 【t33】当前在途异步操作的取消器。Abort() 从别的线程调它，
  // 让卡在 op.get() 上的读立刻以取消异常返回（而不是等 20 s 超时）。
  // 用 mutex 而不是 atomic 是因为 std::function 不是原子类型；这把锁只在
  // 每次请求/读取的进出各取一次，不在热路径上。
  std::mutex cancelMutex;
  std::function<void()> cancelCurrent;
};

// 见文件上方 AwaitCancelable 的说明。定义放在 Impl 之后（要用到它的成员）。
template<typename TOp>
auto CHttpInputStream::AwaitCancelable(TOp const& op, int timeoutMs) -> decltype(op.get())
{
  struct Shared
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool completed{false};
    AsyncStatus status{AsyncStatus::Started};
  };
  auto shared = std::make_shared<Shared>();

  // 回调里只置状态，不调用 GetResults()：有结果时由等待方取（GetResults 可能在
  // Error/Canceled 状态下抛异常；回调里不能抛，WinRT 回调抛异常会终结进程）。
  op.Completed([shared](auto const&, AsyncStatus status) {
    {
      std::lock_guard<std::mutex> lock(shared->mutex);
      shared->status = status;
      shared->completed = true;
    }
    shared->cv.notify_all();
  });

  // Cancel 只对传输层「可取消」的操作有效；无效时等待方仍按超时/Abort 放弃等待。
  auto cancelOp = [&op] {
    try
    {
      op.Cancel();
    }
    catch (hresult_error const&)
    {
    }
  };

  // 把取消器登记到 Impl，Abort()/Close() 从别的线程调它。
  {
    std::lock_guard<std::mutex> lock(m_impl->cancelMutex);
    m_impl->cancelCurrent = cancelOp;
    // 登记后再复查一次中止位：Abort() 若发生在走到这里之前，已经错过了这次阻塞，
    // 这里补调 Cancel；等待循环下一轮也会看到 m_aborted。
    if (m_aborted.load(std::memory_order_relaxed))
      cancelOp();
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  constexpr auto kPollInterval = std::chrono::milliseconds(100);
  bool completed = false;
  AsyncStatus status = AsyncStatus::Started;
  {
    std::unique_lock<std::mutex> lock(shared->mutex);
    while (!shared->cv.wait_for(lock, kPollInterval, [&shared] { return shared->completed; }))
    {
      if (m_aborted.load(std::memory_order_relaxed) ||
          std::chrono::steady_clock::now() >= deadline)
        break;
    }
    completed = shared->completed;
    status = shared->status;
  }

  {
    std::lock_guard<std::mutex> lock(m_impl->cancelMutex);
    m_impl->cancelCurrent = nullptr;
  }

  if (!completed)
  {
    // 超时或外部中止：让传输层尽量收尾，但不再等它；按取消异常返回，
    // 调用方（FillOnce/Read）照「被 Abort 取消」分支处理。
    cancelOp();
    throw hresult_canceled();
  }

  if (status == AsyncStatus::Canceled)
    throw hresult_canceled();
  // Error 状态由 GetResults() 抛出原始 hresult_error，保留错误码与消息。
  return op.GetResults();
}

CHttpInputStream::CHttpInputStream(std::string url, HttpOptions options)
  : m_url(std::move(url)), m_options(std::move(options))
{
  m_impl = std::make_unique<Impl>();
}

bool CHttpInputStream::IsSubtitleVttUrl(std::string const& url)
{
  // 与官方 `VideoUtil.isSubstringVtt` 同口径：只看路径最后一个 '.' 后的扩展名，小写比较。
  const ParsedUrl parsed = ParseUrl(url);
  const std::string& path = parsed.valid ? parsed.path : url;
  const size_t dot = path.find_last_of('.');
  if (dot == std::string::npos) return false;
  std::string ext = path.substr(dot + 1);
  for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return ext == "vtt";
}

void CHttpInputStream::RecordFatalStatus(int status)
{
  if (!IsFatalHttpStatus(status)) return;
  if (IsSubtitleVttUrl(m_url)) return;
  // 第一次写入的码为准（重试/后续分片不覆盖先到的那个，410 与 404 的文案不同）。
  int expected = 0;
  m_fatalStatus.compare_exchange_strong(expected, status, std::memory_order_relaxed);
}

CHttpInputStream::~CHttpInputStream()
{
  Close();
}

void CHttpInputStream::Close()
{
  // 【t33】与 Abort() 同样的顺序：先置位 + 取消在途操作，再清指针。
  // Close 也会在「播放线程还在读」时被调用（主线程关文件），必须能打断它。
  m_aborted.store(true, std::memory_order_relaxed);

  if (m_impl)
  {
    std::lock_guard<std::mutex> lock(m_impl->cancelMutex);
    if (m_impl->cancelCurrent)
      m_impl->cancelCurrent();
  }

  if (m_impl)
  {
    // 与 worker 的读写交接用 ioMutex：Abort()/Close() 可能和 Read 并发，
    // 不能无锁清空 WinRT 句柄。
    std::lock_guard<std::mutex> lock(m_impl->ioMutex);
    m_impl->body = nullptr;
    m_impl->client = nullptr;
  }
  m_opened = false;
}

bool CHttpInputStream::Open()
{
  // 取消状态对单条流是粘滞的：Abort()/Close() 之后不允许重新 Open，
  // 否则会把外部已请求的取消清掉（issue #55 第 1 条）。
  if (m_aborted.load(std::memory_order_relaxed))
  {
    CLog::LogF(LOGDEBUG, "CHttpInputStream: open refused after abort");
    return false;
  }

  EnsureApartment();

  m_opened = true;
  m_eof = false;
  m_position = 0;
  m_length = -1;
  m_rangeSupported = true;
  m_lastError.clear();
  m_retryCount = 0;
  if (m_impl)
    m_impl->faultInjectedCount = 0;

  {
    std::lock_guard<std::mutex> lock(m_impl->ioMutex);
    m_impl->client = HttpClient();
    // 服务端要求的固定 Cookie；Authorization/Authx 每请求另发。
    // 云盘直连外链是第三方域名，不能带本服务端的 Cookie。
    if (m_impl->client && !m_options.directLink)
      m_impl->client.DefaultRequestHeaders().TryAppendWithoutValidation(L"Cookie", L"mode=relay");
  }

  if (m_options.deferFirstFill)
    return true; // 额外的缓存下载器：首次 Seek+Read 时才 Fill

  if (!Fill())
  {
    if (m_aborted.load(std::memory_order_relaxed))
      CLog::LogF(LOGDEBUG, "CHttpInputStream: open aborted");
    else
      CLog::LogF(LOGERROR, "CHttpInputStream: open failed for {}", ParseUrl(m_url).SignPath());
    return false;
  }
  return true;
}

// 发一次 Range 请求。返回三态，让 Fill() 决定要不要退避重试。
CHttpInputStream::FillResult CHttpInputStream::FillOnce()
{
  // 持锁只做句柄快照，不在锁内发起异步请求。
  HttpClient client{nullptr};
  if (m_impl)
  {
    std::lock_guard<std::mutex> lock(m_impl->ioMutex);
    client = m_impl->client;
  }
  if (!client)
    return FillResult::Permanent;

  // 【t33 第 3 条】Abort 之后不再发新 Range 请求，哪怕签名还没过期。
  // 判 Permanent 让上层立刻收敛（Transient 会进重试循环，白等）。
  if (m_aborted.load(std::memory_order_relaxed))
  {
    m_lastError = "aborted";
    return FillResult::Permanent;
  }

  EnsureApartment();

  const ParsedUrl parsed = ParseUrl(m_url);
  if (!parsed.valid)
  {
    m_lastError = "bad url";
    return FillResult::Permanent;
  }

  {
    std::lock_guard<std::mutex> lock(m_impl->ioMutex);
    m_impl->body = nullptr;
  }

  const int64_t from = m_position;
  const int64_t to = m_length > 0
                         ? std::min<int64_t>(from + m_options.chunkSize - 1, m_length - 1)
                         : from + m_options.chunkSize - 1;

  // ---------------------------------------------------------------- 故障注入
  // DEVHOOKS 用：命中位置的前 N 次直接返回合成状态码，不发真实请求。
  // 放在签名之前 —— 合成失败不该消耗一次真实签名（也更接近请求没到服务端的形态）。
  //
  // 【判据是区间覆盖，不是起点相等】长跑实测 16 分钟 0 次命中：Range 起点只在
  // 恰好对齐时才等于注入偏移，而 `ReadAsync(..., Partial)` 可能少给字节
  // （m_position 按实得量推进）、ffmpeg 打开阶段还会 seek 到非对齐位置，
  // 起点相等在真机上基本不可达，等于从来没验过瞬时 500 恢复（t60）。
  // 现在只要本次请求的字节区间覆盖 offset 就算命中。区间长度取 to - from + 1，
  // 与下面拼 Range 头用的是同一对 from/to（含 m_length 钳位），两者完全一致。
  const HttpFaultInjection& fault = m_options.faultInjection;
  const int64_t requestLen = to - from + 1;
  if (FaultInjectionHits(from, requestLen, fault.offset) && fault.syntheticStatus >= 400 &&
      m_impl->faultInjectedCount < fault.syntheticFailureCount)
  {
    ++m_impl->faultInjectedCount;
    ++m_requestCount; // 计入请求数，便于与真实请求一起统计
    m_lastError = "http " + std::to_string(fault.syntheticStatus);
    RecordFatalStatus(fault.syntheticStatus);
    // at 打实际请求起点（不是 offset）：日后核对「是哪次请求覆盖了它」
    CLog::LogF(LOGINFO,
               "CHttpInputStream: [fault-injection] synthetic {} at {} range=[{},{}) hitOffset={} "
               "({}/{})",
               fault.syntheticStatus, from, from, from + requestLen, fault.offset,
               m_impl->faultInjectedCount, fault.syntheticFailureCount);
    return IsTransientHttpStatus(fault.syntheticStatus) ? FillResult::Transient
                                                        : FillResult::Permanent;
  }

  HttpRequestMessage request(HttpMethod::Get(), Uri(to_hstring(m_url)));
  request.Headers().TryAppendWithoutValidation(
      L"Range", to_hstring("bytes=" + std::to_string(from) + "-" + std::to_string(to)));

  // 关键：每次请求各签一次，绝不缓存到成员上。
  // 重试路径也走这里 —— 签名带时间戳，复用旧签名在服务端一定过期。
  // 云盘直连外链不带本服务端的 Authx / Authorization（见 HttpOptions::directLink）。
  const CAuthx authx(m_options.directLink ? AuthxCredentials{} : m_options.credentials);
  if (authx.IsValid())
  {
    const std::string pathAndQuery =
        parsed.query.empty() ? parsed.path : parsed.path + "?" + parsed.query;
    request.Headers().TryAppendWithoutValidation(L"Authx", to_hstring(authx.Header(pathAndQuery)));
  }
  if (!m_options.directLink && !m_options.token.empty())
    request.Headers().TryAppendWithoutValidation(L"Authorization", to_hstring(m_options.token));
  for (const auto& header : m_options.extraHeaders)
    request.Headers().TryAppendWithoutValidation(to_hstring(header.first),
                                                 to_hstring(header.second));

  ++m_requestCount;

  HttpResponseMessage response{nullptr};
  try
  {
    response = AwaitCancelable(
        client.SendRequestAsync(request, HttpCompletionOption::ResponseHeadersRead),
        m_options.requestTimeoutMs);
  }
  catch (hresult_error const& e)
  {
    m_lastError = "request failed";

    // 【t33 第 4 条】被 Abort/Close 取消是正常关闭路径，只打 DEBUG。
    // 否则关闭播放会在日志里留下 ERROR 0x80004004 (E_ABORT) 之类的吓人行。
    if (m_aborted.load(std::memory_order_relaxed))
    {
      CLog::LogF(LOGDEBUG, "CHttpInputStream: request aborted at {}", from);
      return FillResult::Permanent;
    }

    const bool transient = IsTransientHResult(static_cast<int32_t>(e.code()));
    CLog::LogF(transient ? LOGDEBUG : LOGERROR, "CHttpInputStream: request failed 0x{:x} at {}",
               static_cast<unsigned>(e.code()), from);
    return transient ? FillResult::Transient : FillResult::Permanent;
  }

  const int status = static_cast<int>(response.StatusCode());
  if (status == 416)
  {
    // 越过末尾：当作 EOF（ffmpeg 探测尾块时会问到）
    m_eof = true;
    return FillResult::Eof;
  }
  if (status != 200 && status != 206)
  {
    m_lastError = "http " + std::to_string(status);
    // 官方 `IjkVideoView` 把媒体请求的 4xx（408/416 与 VTT 字幕豁免）当致命错误、立即 onError：
    // 我们只记账，由解封装器读完之后判（ffmpeg hls 不会因单段失败停下，见 Demuxer.h 该条）。
    RecordFatalStatus(status);
    const bool transient = IsTransientHttpStatus(status);
    // 瞬时错误降级成 DEBUG：真正要报错时由 Fill() 在预算耗尽后打 ERROR，
    // 否则一次抖动会在日志里留下三条吓人的 ERROR（正是 t24 的起因）。
    CLog::LogF(transient ? LOGDEBUG : LOGERROR, "CHttpInputStream: http {} at {}", status, from);
    return transient ? FillResult::Transient : FillResult::Permanent;
  }

  if (status == 206)
  {
    if (auto range = response.Content().Headers().ContentRange(); range)
    {
      if (range.Length())
        m_length = static_cast<int64_t>(range.Length().Value());
      m_impl->bodyStart = static_cast<int64_t>(range.FirstBytePosition().Value());
    }
    else
    {
      m_impl->bodyStart = from;
    }
    m_rangeSupported = true;
  }
  else
  {
    // 200：服务端忽略 Range，整段重发。此时只能从 0 顺序读，
    // seek 退化为「重开 + 丢弃」（见 Seek）。
    m_rangeSupported = false;
    m_impl->bodyStart = 0;
    if (auto length = response.Content().Headers().ContentLength(); length)
      m_length = static_cast<int64_t>(length.Value());
    if (from != 0)
    {
      CLog::LogF(LOGWARNING, "CHttpInputStream: server ignores Range (asked {}), restart from 0",
                 from);
      m_position = 0;
      // 重开一次（不再递归，避免异常路径下的深度递归）
      return FillResult::Ok;
    }
  }

  if (auto contentType = response.Content().Headers().ContentType(); contentType)
    m_content = to_string(contentType.MediaType());

  Streams::IInputStream body{nullptr};
  try
  {
    body =
        AwaitCancelable(response.Content().ReadAsInputStreamAsync(), m_options.requestTimeoutMs);
  }
  catch (hresult_error const& e)
  {
    m_lastError = "read stream failed";
    // 被 Abort/Close 取消：正常关闭路径，只打 DEBUG（t33 第 4 条）
    if (m_aborted.load(std::memory_order_relaxed))
    {
      CLog::LogF(LOGDEBUG, "CHttpInputStream: read stream aborted at {}", from);
      return FillResult::Permanent;
    }
    const bool transient = IsTransientHResult(static_cast<int32_t>(e.code()));
    CLog::LogF(transient ? LOGDEBUG : LOGERROR, "CHttpInputStream: read stream failed 0x{:x}",
               static_cast<unsigned>(e.code()));
    return transient ? FillResult::Transient : FillResult::Permanent;
  }
  {
    // 拿到 body 后再查一次取消/清空：Close()/Abort() 可能发生在 ReadAsInputStreamAsync
    // 的等待期间，此时上面登记的那一块已经错过，不能把一条已关闭的 body 挂回成员。
    std::lock_guard<std::mutex> lock(m_impl->ioMutex);
    if (m_aborted.load(std::memory_order_relaxed))
    {
      CLog::LogF(LOGDEBUG, "CHttpInputStream: read stream aborted at {}", from);
      return FillResult::Permanent;
    }
    m_impl->body = body;
  }

  // body 起点可能早于请求位置（服务端按块对齐返回）：先把前面的字节读掉
  int64_t skip = m_position - m_impl->bodyStart;
  while (skip > 0)
  {
    const uint32_t want = static_cast<uint32_t>(std::min<int64_t>(skip, m_options.chunkSize));
    Streams::IBuffer chunk = Streams::Buffer(want);
    chunk.Length(want);
    uint32_t got = 0;
    try
    {
      auto read = AwaitCancelable(
          body.ReadAsync(chunk, want, Streams::InputStreamOptions::Partial),
          m_options.requestTimeoutMs);
      got = read.Length();
    }
    catch (hresult_error const& e)
    {
      m_lastError = "skip failed";
      // 被 Abort 取消是正常关闭路径，不打 ERROR（t33 要求）
      if (m_aborted.load(std::memory_order_relaxed))
      {
        CLog::LogF(LOGDEBUG, "CHttpInputStream: skip aborted at {}", m_position);
        return FillResult::Permanent;
      }
      const bool transient = IsTransientHResult(static_cast<int32_t>(e.code()));
      CLog::LogF(transient ? LOGDEBUG : LOGERROR, "CHttpInputStream: skip failed 0x{:x}",
                 static_cast<unsigned>(e.code()));
      return transient ? FillResult::Transient : FillResult::Permanent;
    }
    if (got == 0)
    {
      m_eof = true;
      return FillResult::Eof;
    }
    skip -= got;
    m_impl->bodyStart += got;
  }

  return FillResult::Ok;
}

// 可被 Abort() 打断的睡眠。分片轮询而不是一次 sleep 到底：
// 用户按「停止」时要立刻退出，不能让关闭卡在 30 s 预算上（t24 的硬要求）。
bool CHttpInputStream::InterruptibleSleep(int milliseconds)
{
  const int slice = 50;
  for (int waited = 0; waited < milliseconds; waited += slice)
  {
    if (m_aborted.load(std::memory_order_relaxed))
      return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(std::min(slice, milliseconds - waited)));
  }
  return !m_aborted.load(std::memory_order_relaxed);
}

// 带指数退避重试的 Fill。
//
// Kodi 没有这一层：它的 DVDInputStreamHttp 把读交给 libcurl（CCurlFile），
// 单次请求失败就往上返。这里加是因为实测 NAS 在长片源上会瞬时 5xx
// （详见 IsTransientHttpStatus 上方的注释），不重试就是播到一半莫名 EOF。
//
// 重试的语义要点：
//   1. 重试的是同一个 Range（m_position 不变），不是跳过这段 ——
//      跳过的字节会让 ffmpeg 拿到断裂的码流。
//   2. 每次重试都重新走 FillOnce()，因此重新做 Authx 签名（时间戳必须新鲜）。
//   3. 退避睡眠可被 Abort() 打断；被打断时按失败返回，让上层尽快收敛。
//   4. 预算耗尽才把最后一次的错误按 ERROR 报出去（FillOnce 内部对瞬时错误只打 DEBUG，
//      避免一次抖动在日志里留下三条 ERROR）。
bool CHttpInputStream::Fill()
{
  if (!m_impl)
    return false;
  {
    std::lock_guard<std::mutex> lock(m_impl->ioMutex);
    if (!m_impl->client)
      return false;
  }

  if (!m_options.retryEnabled || m_options.retryBudgetMs <= 0)
  {
    const FillResult result = FillOnce();
    if (result == FillResult::Ok || result == FillResult::Eof)
      return true;
    if (m_aborted.load(std::memory_order_relaxed))
    {
      CLog::LogF(LOGDEBUG, "CHttpInputStream: fill aborted at {}", m_position);
      return false;
    }
    CLog::LogF(LOGERROR, "CHttpInputStream: fill failed at {} ({})", m_position, m_lastError);
    return false;
  }

  const auto started = std::chrono::steady_clock::now();
  auto elapsedMs = [&started] {
    return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count());
  };

  int attempt = 0;           // 已重试次数
  int64_t lastAttemptMs = 0; // 上一次请求结束时的预算内耗时（算「距上次」用）

  while (true)
  {
    const FillResult result = FillOnce();
    if (result == FillResult::Ok || result == FillResult::Eof)
    {
      if (attempt > 0)
      {
        CLog::LogF(LOGINFO, "CHttpInputStream: recovered at {} after {} retries ({} ms)",
                   m_position, attempt, elapsedMs());
      }
      return true;
    }

    if (result == FillResult::Permanent)
    {
      // 被 Abort/Close 取消：正常关闭路径，只打 DEBUG（t33 第 4 条）
      if (m_aborted.load(std::memory_order_relaxed))
      {
        CLog::LogF(LOGDEBUG, "CHttpInputStream: fill aborted at {}", m_position);
        return false;
      }
      CLog::LogF(LOGERROR, "CHttpInputStream: permanent failure at {} ({})", m_position,
                 m_lastError);
      return false;
    }

    // 瞬时错误：检查预算
    if (m_aborted.load(std::memory_order_relaxed))
    {
      CLog::LogF(LOGINFO, "CHttpInputStream: aborted while retrying at {}", m_position);
      return false;
    }

    const int budgetLeft = m_options.retryBudgetMs - elapsedMs();
    if (budgetLeft <= 0)
    {
      CLog::LogF(LOGERROR,
                 "CHttpInputStream: retry budget ({} ms) exhausted at {} after {} retries, last={}",
                 m_options.retryBudgetMs, m_position, attempt, m_lastError);
      return false;
    }

    // 退避阶梯：0.5/1/2/4/8，之后封顶 8 s；且不超过剩余预算
    const int backoffMs = std::min(RetryBackoffMs(attempt), budgetLeft);

    // 每次重试一条 INFO：偏移、状态、第几次、距上次的时间（任务要求的四项）
    CLog::LogF(LOGINFO,
               "CHttpInputStream: transient '{}' at {} (retry #{} of budget {} ms, {} ms since last "
               "attempt), backing off {} ms",
               m_lastError, m_position, attempt + 1, m_options.retryBudgetMs,
               attempt == 0 ? elapsedMs() : elapsedMs() - static_cast<int>(lastAttemptMs),
               backoffMs);

    ++attempt;
    ++m_retryCount;

    if (!InterruptibleSleep(backoffMs))
    {
      CLog::LogF(LOGINFO, "CHttpInputStream: aborted during backoff at {}", m_position);
      return false;
    }

    lastAttemptMs = elapsedMs();
  }
}

int CHttpInputStream::Read(uint8_t* buf, int buf_size)
{
  if (!m_opened.load(std::memory_order_relaxed) || !m_impl)
    return 0;
  {
    std::lock_guard<std::mutex> lock(m_impl->ioMutex);
    if (!m_impl->client)
      return 0;
  }
  if (buf_size <= 0)
    return 0;

  if (m_eof.load(std::memory_order_relaxed))
    return 0;

  EnsureApartment();

  // 【循环而不是递归】递归续读时，连续多次瞬时失败会逐层加深栈。循环同样能
  // 断点续读，失败重试次数由下面的 guard 兜住（正常路径一两次就出去）。
  // guard 只是防死循环，不是重试策略 —— 真正的重试预算在 Fill() 里（t24）。
  for (int guard = 0; guard < 32; ++guard)
  {
    if (m_aborted.load(std::memory_order_relaxed))
      return -1;

    // Seek 只记目标位置并把 body 置空（惰性），真正的 Range 请求在这里发生。
    // 忘了这一步就会对空 IInputStream 调 ReadAsync —— 实测 0xC0000005。
    Streams::IInputStream body{nullptr};
    {
      std::lock_guard<std::mutex> lock(m_impl->ioMutex);
      body = m_impl->body;
    }
    if (!body)
    {
      if (!Fill())
        return -1;
      if (m_eof.load(std::memory_order_relaxed))
        return 0;
      std::lock_guard<std::mutex> lock(m_impl->ioMutex);
      body = m_impl->body;
      if (!body)
        return -1;
    }

    // 一次读不超过调用方要的量：ffmpeg 的探测读只有几 KB，不该触发整块下载
    const size_t want = std::min<size_t>(static_cast<size_t>(m_options.chunkSize),
                                         static_cast<size_t>(buf_size));
    Streams::IBuffer chunk = Streams::Buffer(static_cast<uint32_t>(want));
    chunk.Length(static_cast<uint32_t>(want));

    uint32_t got = 0;
    try
    {
      auto read = AwaitCancelable(
          body.ReadAsync(chunk, static_cast<uint32_t>(want),
                         Streams::InputStreamOptions::Partial),
          m_options.requestTimeoutMs);
      got = read.Length();
      if (got > 0)
        std::memcpy(buf, read.data(), got);
    }
    catch (hresult_error const& e)
    {
      m_lastError = "read failed";

      // 【t33】被 Abort 取消是正常关闭路径：返回 -1 但只打 DEBUG。
      // 这条分支是「关闭播放不卡 20 秒」的落点，不能在日志里留 ERROR。
      if (m_aborted.load(std::memory_order_relaxed))
      {
        CLog::LogF(LOGDEBUG, "CHttpInputStream: read aborted at {}", m_position);
        return -1;
      }

      const bool transient = IsTransientHResult(static_cast<int32_t>(e.code()));
      CLog::LogF(transient ? LOGDEBUG : LOGERROR, "CHttpInputStream: read failed 0x{:x} at {}",
                 static_cast<unsigned>(e.code()), m_position);

      if (!transient)
        return -1;

      // 读到一半连接断了：丢掉这条 body，下一轮重新发 Range（m_position 已前进，
      // 所以新请求是从断点继续，不会重复读已交给调用方的字节）。Fill() 自带退避重试。
      {
        std::lock_guard<std::mutex> lock(m_impl->ioMutex);
        if (m_impl->body == body) m_impl->body = nullptr;
      }
      continue;
    }

    if (got > 0)
    {
      m_position += got;
      m_impl->bodyStart += got;
      return static_cast<int>(got);
    }

    // 这一段 Range 读完了：还有后续就换下一段
    if (m_length > 0 && m_position < m_length)
    {
      std::lock_guard<std::mutex> lock(m_impl->ioMutex);
      if (m_impl->body == body) m_impl->body = nullptr;
      continue;
    }

    m_eof = true;
    return 0;
  }

  // 连续 32 轮都没能产出字节：当作失败（正常路径不会到这里）
  CLog::LogF(LOGWARNING, "CHttpInputStream: read gave up after 32 rounds at {}", m_position);
  return -1;
}

int64_t CHttpInputStream::Seek(int64_t offset, int whence)
{
  if (!m_impl)
    return -1;

  if (whence == DVDSTREAM_SEEK_POSSIBLE)
    return m_rangeSupported ? 1 : 0;

  if (whence == AVSEEK_SIZE)
    return m_length;

  int64_t target = 0;
  switch (whence & ~AVSEEK_FORCE)
  {
    case SEEK_SET:
      target = offset;
      break;
    case SEEK_CUR:
      target = m_position + offset;
      break;
    case SEEK_END:
      if (m_length < 0)
        return -1;
      target = m_length + offset;
      break;
    default:
      return -1;
  }

  if (target < 0)
    target = 0;
  if (m_length > 0 && target > m_length)
    target = m_length;

  if (target == m_position)
    return m_position;

  if (!m_rangeSupported.load(std::memory_order_relaxed))
  {
    // 不支持 Range：只能从 0 重来再丢弃到目标位置
    m_position = 0;
    {
      std::lock_guard<std::mutex> lock(m_impl->ioMutex);
      m_impl->body = nullptr;
    }
    m_eof = false;
    if (!Fill())
      return -1;

    while (m_position < target)
    {
      uint8_t scratch[64 * 1024];
      const int want = static_cast<int>(std::min<int64_t>(sizeof(scratch), target - m_position));
      const int n = Read(scratch, want);
      if (n <= 0)
        return -1;
    }
    return m_position;
  }

  // 支持 Range：只记目标位置，真正的请求推迟到下一次 Read（惰性）。
  // 这样 ffmpeg 的「试探 → 回退 → 重读」序列不会打出多余请求（每个请求都要签一次名）。
  m_position = target;
  m_eof = false;
  {
    std::lock_guard<std::mutex> lock(m_impl->ioMutex);
    m_impl->body = nullptr;
  }
  return m_position;
}

int64_t CHttpInputStream::GetLength()
{
  return m_length;
}

std::shared_ptr<IInputStream> CHttpInputStream::CreateNested(const std::string& absoluteUrl)
{
  // 同一份 HttpOptions（凭据 / token / 额外头 / 超时 / 重试预算）原样传给子请求：
  // 子请求同样是服务端接口，同样要每请求签名。
  //
  // 故障注入只在主 URL 上生效：子请求的偏移空间与主文件无关（分片是独立文件），
  // 把同一个 offset 套上去只会误伤。DEVHOOKS 的注入点本来就是主文件偏移。
  HttpOptions options = m_options;
  options.faultInjection = HttpFaultInjection{};
  // 子流各记各的致命状态码（不共享主输入槽位：字幕旁路的 .vtt / subtitle.m3u8 失败不能打断主视频）；
  // 解封装器在 NestedIoOpen/NestedIoRead 后把子流的码汇总到自己的 m_fatalHttpStatus
  // （DVDDemuxFFmpeg::NoteFatalStatus 过滤 subtitle.m3u8 / .vtt）。
  return std::make_shared<CHttpInputStream>(absoluteUrl, std::move(options));
}

bool CHttpInputStream::IsEOF()
{
  return m_eof;
}

void CHttpInputStream::Abort()
{
  // 【t33 核心】先置中止位，再取消在途异步操作。只置位不够：op.get() 不可打断，
  // 必须调 op.Cancel() 才能让卡在 ReadAsync/SendRequestAsync 上的线程立刻以取消
  // 异常返回，否则关闭要等 requestTimeoutMs（20 s）看门狗到点，主线程看门狗（5 s）报卡死。
  m_aborted.store(true, std::memory_order_relaxed);

  {
    std::lock_guard<std::mutex> lock(m_impl->cancelMutex);
    if (m_impl->cancelCurrent)
    {
      // 在锁内调用：cancelCurrent 内部只做 op.Cancel()，不会回调本类，
      // 不存在重入死锁。若换成「先取出再解锁调用」，反而要处理对象已析构的窗口。
      m_impl->cancelCurrent();
    }
  }

  // 打断阻塞中的读（兜底：有些 WinRT 实现 Cancel 不彻底，Close 更直接）。
  // 取副本后在锁外 Close：Close 可能阻塞，不能让 ioMutex 被它占住。
  Streams::IInputStream body{nullptr};
  {
    std::lock_guard<std::mutex> lock(m_impl->ioMutex);
    body = m_impl->body;
  }
  if (body)
  {
    try
    {
      body.Close();
    }
    catch (hresult_error const&)
    {
    }
  }
  m_eof = true;
}
} // namespace KodiInput
