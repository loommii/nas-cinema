// SPDX-License-Identifier: AGPL-3.0-or-later
// 输入层的 HTTP 实现：IInputStream + 每请求 Authx 签名，归类 c（重写）。
//
// 对应 Kodi DVDInputStreams/DVDInputStreamHttp.cpp（它把工作交给 CCurlFile）。
// 我们用 UWP 的 Windows::Web::Http::HttpClient，只因为 AppContainer 里
// WinHTTP/WinInet 的桌面 API 被 WINAPI_FAMILY 裁掉，而 ffmpeg 自带的 http 协议
// 又拿不到每请求签名。
//
// 硬约束：每个 Range 请求都必须重新算一次 Authx（含探测读与 seek 后的请求）。
// 签名只在 Fill() 里生成，不缓存到成员上。
//
// 缓冲模型：Read 直接读进调用方的缓冲（WinRT 的 ReadAsync 支持就地填），
// 我们只保留一个「本次最多读多少」的上限 m_chunkBuffer.size()，不做二级缓存 ——
// ffmpeg 自己已有 AVIOContext 缓冲，再叠一层会让 seek 后的失效逻辑变复杂（曾因此崩过）。
// Seek 只改 m_position 并把 body 置空，真正的 Range 请求推迟到下一次 Read。
#pragma once

#include "kodi/contracts/Demuxer.h"
#include "kodi/input/Authx.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace KodiInput
{
// DEVHOOKS 专用故障注入（主机验证「瞬时 5xx 能自愈」用）。
//
// 用法：由 App 在 DEVHOOKS 构建里填好（见 integration-engineer 的接入点），
// 生产构建恒为默认值（不注入）。
//
// 语义：对起始偏移落在 offset 上的 Range 请求，前 syntheticFailureCount 次
// 直接返回合成的 500（不发真实请求），第 N+1 次起正常放行 —— 这样主机上能
// 看到「合成 500 → 退避重试 → 继续播放不 EOF」的完整链路。
//
// 按偏移而不是按请求序号匹配：播到一半的 5xx 一定发生在某个确定的文件偏移上
// （日志里是 `http 500 at 6511998808`），按偏移才复现得准；按序号在 seek 后会错位。
struct HttpFaultInjection
{
  int64_t offset{-1};             // 命中偏移；< 0 = 不注入
  int syntheticFailureCount{0};   // 该偏移上前几次返回合成 500
  int syntheticStatus{500};       // 合成状态码（5xx / 429 都算瞬时）
};

struct HttpOptions
{
  AuthxCredentials credentials; // 为空 = 不发 Authx（本机自测/无鉴权源）
  std::string token;            // Authorization 头的值；为空不发
  std::vector<std::pair<std::string, std::string>> extraHeaders;
  // issue #95/#97：云盘直连外链（第三方网盘地址，不是本服务端）。置真时只发 extraHeaders：
  // 不发 Cookie `mode=relay`、不签 Authx、不发 token —— 这些凭据不能泄给外链域名。
  // HLS 子请求经 CreateNested 复制同一份 options，自动继承。
  bool directLink{false};

  // 每个 Range 请求的字节数。太小则请求数（=签名次数）暴涨；太大则 seek 后浪费带宽。
  // 256 KB 约等于 4K 高码率下 1 秒的数据量。
  int chunkSize{256 * 1024};

  // 单次请求的等待上限。ffmpeg 的中断回调只在它自己的调用间隙生效，
  // 卡在 socket 上的那次等待只能靠这个超时兜住（20 s 读超时）。
  int requestTimeoutMs{20000};

  // 瞬时错误重试。总预算与退避阶梯做成可配置只为自测缩短耗时，
  // 生产路径用默认值。
  int retryBudgetMs{30000};
  bool retryEnabled{true};

  // #99 方案 2 + 并发：额外的缓存下载器打开时只要建好 HttpClient，不要立刻发探测 Range
  // （省掉一次从 0 开始的 256 KB 请求；第一次 Seek+Read 时才 Fill）。
  bool deferFirstFill{false};

  HttpFaultInjection faultInjection;
};

class CHttpInputStream : public IInputStream
{
public:
  CHttpInputStream(std::string url, HttpOptions options);
  ~CHttpInputStream() override;

  CHttpInputStream(const CHttpInputStream&) = delete;
  CHttpInputStream& operator=(const CHttpInputStream&) = delete;

  bool Open() override;
  void Close() override;

  int Read(uint8_t* buf, int buf_size) override;
  int64_t Seek(int64_t offset, int whence) override;
  int64_t GetLength() override;

  std::string& GetContent() override { return m_content; }
  std::string GetFileName() override { return m_url; }

  bool IsEOF() override;
  void Abort() override;
  int GetBlockSize() override { return m_options.chunkSize; }
  bool IsRealtime() override { return !m_rangeSupported; }

  // HLS 的每个子请求（子播放列表 / 分片 / init 段 / 密钥）都复用本类，
  // 同样每请求签一次 Authx。ffmpeg 传进来的 URL 已展开成绝对地址。
  std::shared_ptr<IInputStream> CreateNested(const std::string& absoluteUrl) override;
  bool SupportsNested() override { return true; }

  // 诊断：至今一共发过多少个 HTTP 请求（= Authx 签名次数）
  int GetRequestCount() const { return m_requestCount; }
  // 诊断：因瞬时错误而重试的次数（合成 500 的验证就看它）
  int GetRetryCount() const { return m_retryCount; }
  // 服务端是否支持 Range（206）
  bool IsRangeSupported() const { return m_rangeSupported; }
  // #99 方案 2 + 并发：额外下载器要复用同一份选项（凭据/头/超时）
  const HttpOptions& GetOptions() const { return m_options; }
  // 最近一次失败原因（自测用；正常路径为空）
  const std::string& GetLastError() const { return m_lastError; }

  // 致命 HTTP 状态码（additive，见 contracts/Demuxer.h 的 IInputStream::GetFatalHttpStatus）：
  // 4xx（408/416 与按瞬时错误重试的 429 除外；字幕 .vtt 请求豁免）记入，0 = 未遇到。
  // 每条流各记各的，由解封装器在嵌套流打开/读取后汇总（见 DVDDemuxFFmpeg::NestedIoOpen/NestedIoRead）。
  int GetFatalHttpStatus() const override
  {
    return m_fatalStatus.load(std::memory_order_relaxed);
  }
  // 官方 `IjkVideoView.lambda$new$8`：HTTP 4xx（408/416 豁免）当致命错误。
  // 429 例外：它同时是 IsTransientHttpStatus 的退避重试对象，且首次写入为准——如果记成致命，
  // 退避后恢复成功的播放也会被解封装器的 Aborted() 永久打断。所以 429 只走重试、不记致命。
  static bool IsFatalHttpStatus(int status)
  {
    return status >= 400 && status <= 499 && status != 408 && status != 416 && status != 429;
  }
  // 字幕旁路的 VTT 请求（`.vtt` 结尾）按官方 `VideoUtil.isSubstringVtt` 豁免：
  // 字幕分片由服务端按进度懒生成，404/410 只说明这一段还没出，不能打断主视频。
  static bool IsSubtitleVttUrl(std::string const& url);
  // 录制致命状态码的入口（自测可单测：`RecordFatalStatus(410)` 后再读）。
  void RecordFatalStatus(int status);

  // ---------------------------------------------------------------- 自测可断言的纯函数
  // 暴露出来是为了能不起应用就验证重试策略本身（PC 上不允许跑播放器）。
  static bool IsTransientHttpStatus(int status);
  static bool IsTransientHResult(int32_t code);
  // 第 attempt 次重试的退避时长（attempt 从 0 起）；超出阶梯则封顶
  static int RetryBackoffMs(int attempt);

  // 故障注入命中判定：本次请求的字节区间 [from, from+requestLen) 是否覆盖 offset。
  //
  // 不用「起点相等」：起点只在恰好对齐时才等于注入偏移，而
  // `ReadAsync(..., Partial)` 可能少给字节（m_position 按实得量推进）、ffmpeg
  // 打开阶段还会 seek 到非对齐位置，起点相等在真机上基本不可达。
  // 抽成静态函数是为了能单测（真机验证靠一次长跑，代价太高）。
  static bool FaultInjectionHits(int64_t from, int64_t requestLen, int64_t offset);

private:
  struct Impl;

  // 发一次 Range 请求（含签名）并把响应体挂到 m_impl->body。
  // 返回三态，让调用方决定是否重试 —— 见 .cpp 里的 FillResult。
  enum class FillResult
  {
    Ok,         // 拿到响应体，可以读
    Eof,        // 416 / 越过末尾，正常结束
    Permanent,  // 401/403/404 之类，重试没意义
    Transient,  // 5xx/429/连接重置/超时，值得退避重试
  };

  FillResult FillOnce();
  // 带退避重试的 Fill：FillOnce 返回 Transient 时按阶梯重试同一个 Range
  bool Fill();
  // 可被 Abort 打断的睡眠；返回 false = 期间被中止
  bool InterruptibleSleep(int milliseconds);

  // 可被 Abort() 打断的异步等待。
  //
  // op.get() 是不可打断的阻塞等待，而且 Cancel() 对不响应取消的传输层操作无效：
  // 实测 body.ReadAsync 被 Cancel 后状态仍停在 Started，get() 里的
  // wait_for_completed(INFINITE) 永不返回。此时主线程 CloseFile() → StopThread()
  // 等播放线程会永久卡住，桥的 worker 线程随之堵死（2026-12-23 黑屏取证）。
  //
  // 做法：自己挂 Completed 回调，等待方用条件变量做有界等待（轮询 100 ms），
  // 超时或 m_aborted 置位就放弃等待并按取消异常返回；Abort() 仍通过 Impl 里的
  // 取消器调 op.Cancel()，让能响应该取消的操作尽早收尾。
  // 模板实现在 .cpp（只在那个编译单元实例化，不需要暴露 Impl）。
  template<typename TOp>
  auto AwaitCancelable(TOp const& op, int timeoutMs) -> decltype(op.get());

  std::string m_url;
  HttpOptions m_options;
  std::string m_content;
  std::string m_lastError;

  int64_t m_position{0};
  int64_t m_length{-1};
  // Close()/Abort() 可能在别的线程改这些标志，Read/Seek/IsEOF 在 worker 线程读。
  std::atomic<bool> m_eof{false};
  std::atomic<bool> m_opened{false};
  std::atomic<bool> m_rangeSupported{true};
  int m_requestCount{0};
  int m_retryCount{0};

  // 中止标志：Abort() 置位，退避睡眠与重试循环据此立即退出，
  // 关闭不能卡在 30 s 预算上。对单条流是粘滞的：Open() 不清外部已请求的取消。
  std::atomic<bool> m_aborted{false};

  // 致命 HTTP 状态码：本次打开/读取中收到的首个致命 4xx（408/416/429/VTT 豁免；首次写入为准，
  // 后续分片不覆盖先到的码）。单实例，不跨流共享 —— 字幕旁路的 .vtt / subtitle.m3u8 失败不能打断主视频。
  std::atomic<int> m_fatalStatus{0};

  std::unique_ptr<Impl> m_impl;
};
} // namespace KodiInput
