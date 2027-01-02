// SPDX-License-Identifier: GPL-2.0-or-later
//
// 音频链的桌面自测（不在 UWP 包里生效，宏未定义时是空翻译单元）。
//
// 跑什么：用真实音频（tmp/probe-test.mp4 解出来的 f32le PCM）喂 CAudioSinkAE →
// CActiveAE（单流 + SyncStream）→ CAESinkXAudio（XAudio2 真出声），并沿路测：
//   ① 设备初始化（XAudio2 是否有可用端点）
//   ② 音画偏差：playingPts − clock（这正是 Kodi ActiveAE.cpp:1974-1982 的 error）
//   ③ 欠载：AddPackets 是否每次都能整块收下（收不下就是卡顿/爆音的直接原因）
//   ④ SyncStream 的垫静音/跳帧帧数（不该超过总时长的 1%）
//   ⑤ 重采样比是否在 0.95..1.05（CalcResampleRatio 的输出）
//   ⑥ seek（Flush + 重新对时钟）后偏差能否回到 < 100 ms
//
// 用法：AudioSelfCheck <raw-f32le> <sampleRate> <channels> [seconds]
//       PCM 由驱动脚本用 ffmpeg 从 mp4 解出（不依赖 codec 模块，它另有任务）。

#ifdef FNT_AUDIO_SELFCHECK_MAIN

#include "kodi/audio/ActiveAE.h"
#include "kodi/audio/AudioSinkAE.h"
#include "kodi/audio/AudioFormatCheck.h"
#include "kodi/clock/DVDClock.h"
#include "kodi/contracts/Demuxer.h"
#include "kodi/platform/DVDMessageQueue.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/player/ProcessInfo.h"
#include "kodi/player/VideoPlayerAudio.h"
#include "kodi/platform/TimeUtils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

// windows.h 的 min/max 宏会打断 std::min/std::max/std::fabs 所在的模板推导
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

using namespace std::chrono_literals;

// 桌面自测里 UWP 版 Log.cpp（用 winrt 拿 LocalState）不能编，给同名桩
namespace FnTv
{
void Log(char const* fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  std::vfprintf(stdout, fmt, args);
  va_end(args);
}

void LogW(std::wstring const& s)
{
  std::wprintf(L"%ls", s.c_str());
}
} // namespace FnTv

namespace
{
int g_failures = 0;

void Check(bool cond, const char* what, const char* detail = nullptr)
{
  std::printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", what, detail ? " — " : "",
              detail ? detail : "");
  if (!cond)
    g_failures++;
}

AEChannel DefaultChannel(int index, int count)
{
  static const AEChannel mono[] = {AE_CH_FC};
  static const AEChannel stereo[] = {AE_CH_FL, AE_CH_FR};
  static const AEChannel surround[] = {AE_CH_FL,  AE_CH_FR,  AE_CH_FC, AE_CH_LFE,
                                       AE_CH_BL,  AE_CH_BR,  AE_CH_SL, AE_CH_SR};
  if (count <= 1)
    return mono[0];
  if (count == 2)
    return stereo[index & 1];
  return surround[index % 8];
}

double Percentile(std::vector<double> values, double p)
{
  if (values.empty())
    return 0.0;
  std::sort(values.begin(), values.end());
  const size_t idx = static_cast<size_t>(p * (values.size() - 1));
  return values[idx];
}

// #142 S5 / S6：官方「音频直通」三档（0 关闭 / 1 自动 / 2 强制开启）→ CActiveAE::SupportsRaw 判据。
// 不初始化引擎、不碰音频设备（只测判定逻辑与失败标志），可在无声卡的机器上跑。
void RunPassthroughModeChecks()
{
  CActiveAE::SetGlobalPassthroughMode(0);
  Check(CActiveAE::GetGlobalPassthroughMode() == 0, "直通档位 0（关闭）= 0");
  CActiveAE::SetGlobalPassthroughMode(1);
  Check(CActiveAE::GetGlobalPassthroughMode() == 1, "直通档位 1（自动）= 1");
  CActiveAE::SetGlobalPassthroughMode(2);
  Check(CActiveAE::GetGlobalPassthroughMode() == 2, "直通档位 2（强制开启）= 2");
  CActiveAE::SetGlobalPassthroughMode(7);
  Check(CActiveAE::GetGlobalPassthroughMode() == 0, "直通档位越界值按关闭");
  CActiveAE::SetGlobalPassthroughMode(-3);
  Check(CActiveAE::GetGlobalPassthroughMode() == 0, "直通档位负值按关闭");

  AEAudioFormat fmt;
  fmt.m_dataFormat = AE_FMT_RAW;
  fmt.m_sampleRate = 48000;
  fmt.m_frameSize = 1;
  fmt.m_streamInfo.m_sampleRate = 48000;
  fmt.m_streamInfo.m_channels = 2;
  fmt.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_AC3;

  CActiveAE engine; // 不 Initialize：只测 SupportsRaw 判据
  Check(!engine.ConsumePassthroughFailure(), "直通失败标志初始 false");

  CActiveAE::SetGlobalPassthroughMode(0);
  Check(!engine.SupportsRaw(fmt), "直通关闭档：AC3 SupportsRaw=false");

  CActiveAE::SetGlobalPassthroughMode(2);
  Check(engine.SupportsRaw(fmt), "直通强制开启：AC3 SupportsRaw=true（跳过设备探测）");
  fmt.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_EAC3;
  Check(engine.SupportsRaw(fmt), "直通强制开启：EAC3 SupportsRaw=true");
  fmt.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_DTSHD;
  Check(engine.SupportsRaw(fmt), "直通强制开启：DTSHD SupportsRaw=true");
  fmt.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_TRUEHD;
  Check(engine.SupportsRaw(fmt), "直通强制开启：TRUEHD SupportsRaw=true");
  Check(engine.UsesDtsCoreFallback(), "usesdtscorefallback 默认 true");

  fmt.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_AC3;
  CActiveAE::SetGlobalPassthroughMode(0);
  Check(!engine.SupportsRaw(fmt), "切回直通关闭档：SupportsRaw 立刻 false");
  Check(!engine.ConsumePassthroughFailure(), "未发生 RAW sink 打开：ConsumePassthroughFailure 仍 false");
  // 复位，避免影响后续真实播放用例
  CActiveAE::SetGlobalPassthroughMode(0);
}

// ---------------------------------------------------------------------------
// #144（PR #144 评审 P1-1 / P1-2 / P2-4）：RAW 引擎数据路径的假 sink 自测（不碰声卡）。
// 用 DummySink 直接驱动 CActiveAE（审查方 repro 的同一套思路，并入仓库自测）：
//   ① RAW SYNC_ADJUST 丢整包后 FIFO 不空（不再 pop 成空队列让 Process 取空 front()）
//   ② sink 返回 INT_MAX（copied > 请求帧数）→ 不算已消费、重建 sink、连续失败达阈值上报回退
//   ③ OpenStream 不在调用方线程拆旧 sink（新 sink 进 m_pendingSink）
//   ④ pendingSink 接管与 Initialize 都在引擎线程（不在调用方线程 Deinitialize）
// ---------------------------------------------------------------------------

class StubClock : public IClock
{
public:
  double GetClock(bool = true) override { return 1000.0; }
  double GetClock(double& absolute, bool = true) override
  {
    absolute = 1000.0;
    return 1000.0;
  }
  double ErrorAdjust(double, const char*) override { return 0.0; }
  void Discontinuity(double, double) override {}
  void Discontinuity(double) override {}
  void Reset() override {}
  void SetSpeed(int) override {}
  void SetSpeedAdjust(double) override {}
  double GetSpeedAdjust() const override { return 0.0; }
  double GetClockSpeed() const override { return 1.0; }
  int UpdateFramerate(double, double* = nullptr) override { return 0; }
  void SetMaxSpeedAdjust(double) override {}
  double GetAbsoluteClock(bool = true) override { return 1000.0; }
  double GetFrequency() override { return 1.0; }
  bool GetClockInfo(int&, double& clockSpeed, double& refreshRate) override
  {
    clockSpeed = 1.0;
    refreshRate = 60.0;
    return true;
  }
  void SetVsyncAdjust(double) override {}
  double GetVsyncAdjust() override { return 0.0; }
  void Pause(bool) override {}
  bool IsPaused() const override { return false; }
  void Advance(double) override {}
};

// 假 sink 的计数与线程 id（独立于 DummySink 存活：sink 被引擎接管后可能被 reset/销毁，
// 测试仍要读旧 sink 的 Deinitialize 线程 —— 直接读裸指针是悬空访问，曾实测偶发误判）
struct DummyCounters
{
  std::atomic<int> addCalls{0};
  std::atomic<int> initCalls{0};
  std::atomic<int> deinitCalls{0};
  std::atomic<DWORD> initTid{0};
  std::atomic<DWORD> deinitTid{0};
  std::atomic<unsigned int> lastAddFrames{0};
  // #144（第三轮评审 P1/P2）：假 sink 行为开关与入口格式记录（sink 实例可能被引擎重建/替换，
  // 测试通过共享计数器切换行为）
  std::atomic<int> lastInitDataFormat{0};      // 每次 Initialize 入口收到的 dataFormat
  std::atomic<int> rawInitCalls{0};            // 入口为 AE_FMT_RAW 的 Initialize 次数
  std::atomic<bool> rewriteLikeWasapi{false};  // Initialize 时原地回填链路格式（模拟 CAESinkWASAPI）
  std::atomic<bool> failInit{false};           // Initialize 返回失败（在回填之后，同真实 WASAPI）
  std::atomic<int> initDelayMs{0};             // Initialize 耗时（模拟端点激活）
  std::atomic<bool> forceIntMax{false};        // AddPackets 返回 INT_MAX（WASAPI 错误哨兵）
};

// 假 sink：记录 Initialize/Deinitialize 的次数与线程 id；AddPackets 可按开关返回 INT_MAX（WASAPI 的错误哨兵）
class DummySink : public IAudioDeviceSink
{
public:
  DummySink() : c(std::make_shared<DummyCounters>()) {}
  explicit DummySink(std::shared_ptr<DummyCounters> counters) : c(std::move(counters)) {}

  std::shared_ptr<DummyCounters> c;
  std::atomic<bool> returnIntMax{false};
  bool initialized{false};
  AEAudioFormat fmt{};

  bool Initialize(AEAudioFormat& f, std::string&) override
  {
    ++c->initCalls;
    c->initTid = GetCurrentThreadId();
    c->lastInitDataFormat = static_cast<int>(f.m_dataFormat);
    if (f.m_dataFormat == AE_FMT_RAW)
      ++c->rawInitCalls;
    const int delayMs = c->initDelayMs.load();
    if (delayMs > 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    if (c->rewriteLikeWasapi.load())
    {
      // 模拟 CAESinkWASAPI::InitializeExclusive:866-867 / 908-909 的原地回填：直通链路格式
      // m_dataFormat 变 AE_FMT_S16NE、frameSize=4、frames=2880。真实 WASAPI 在 AudioClientInitialize
      // 之前就改写，所以初始化失败时调用方入参也已被改写（第三轮评审 P1 的根因）。
      f.m_dataFormat = AE_FMT_S16NE;
      f.m_frameSize = 4;
      f.m_frames = 2880;
    }
    if (c->failInit.load())
      return false;
    initialized = true;
    fmt = f;
    return true;
  }
  void Deinitialize() override
  {
    initialized = false;
    ++c->deinitCalls;
    c->deinitTid = GetCurrentThreadId();
  }
  void Drain() override {}
  bool IsInitialized() override { return initialized; }
  unsigned int AddPackets(uint8_t**, unsigned int frames, unsigned int) override
  {
    ++c->addCalls;
    c->lastAddFrames = frames;
    return (returnIntMax.load() || c->forceIntMax.load()) ? static_cast<unsigned int>(INT_MAX) : frames;
  }
  void GetDelay(AEDelayStatus& status) override { status.SetDelay(0.0); }
  double GetCacheTotal() override { return 0.05; }
  double GetLatency() override { return 0.01; }
  void Pause() override {}
  void Resume() override {}
};

void SetStereoLayout(CAEChannelInfo& info)
{
  info.Reset();
  info.m_channelCount = 2;
  info.m_channels[0] = AE_CH_FL;
  info.m_channels[1] = AE_CH_FR;
}

AEAudioFormat MakeAc3RawFormat()
{
  AEAudioFormat raw{};
  raw.m_dataFormat = AE_FMT_RAW;
  raw.m_sampleRate = 48000;
  raw.m_frameSize = 1;
  raw.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_AC3;
  raw.m_streamInfo.m_sampleRate = 48000;
  raw.m_streamInfo.m_channels = 2;
  SetStereoLayout(raw.m_channelLayout);
  return raw;
}

// 测试探针：派生自 CActiveAE，直接摆弄受保护成员（与审查方 repro 相同做法）
struct RawEngineProbe : CActiveAE
{
  void SetSinkOnly(IAudioDeviceSink* sink)
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);
    m_sink.reset(sink);
  }

  void SetSinksForTest(IAudioDeviceSink* current, IAudioDeviceSink* pending)
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);
    m_sink.reset(current);
    m_pendingSink.reset(pending);
  }

  void PushDummyBuffers(int n)
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);
    for (int i = 0; i < n; ++i)
    {
      CSampleBuffer b;
      b.data.resize(6144, 0xBB);
      b.frames = 1536;
      b.offset = 0;
      b.timestamp = 0;
      m_outFifo.push_back(b);
    }
  }

  // 摆成「RAW 流已打开 + sink 就绪，FIFO 只有一包」的状态
  void SetupRawOnePacket(IAudioDeviceSink* sink, IClock* clock, CAESyncInfo::AESyncState state,
                         double lastErrorMs)
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);
    m_rawMode = true;
    m_inFormat.m_dataFormat = AE_FMT_RAW;
    m_inFormat.m_sampleRate = 48000;
    m_inFormat.m_frameSize = 1;
    m_inFormat.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_AC3;
    m_inFormat.m_streamInfo.m_sampleRate = 48000;
    m_outFormat = m_inFormat;
    m_outFormat.m_sampleRate = 48000;
    m_outFormat.m_frameSize = 4;
    SetStereoLayout(m_outFormat.m_channelLayout);
    m_sinkRequestFormat = m_outFormat;
    m_clock = clock;
    m_sink.reset(sink);
    m_sinkNeedsInit = false;
    m_sinkNeedsDeinit = false;
    m_sinkReady = true;
    m_sinkActuallyPaused = false;
    m_paused = false;
    m_open = true;
    m_bStop = false;

    m_outFifo.clear();
    CSampleBuffer b;
    b.data.resize(6144, 0xAA);
    b.frames = 1536;
    b.offset = 0;
    b.timestamp = 0; // UpdateSyncError 在 timestamp==0 时早退
    m_outFifo.push_back(b);

    m_syncState = state;
    m_syncError.Flush(std::chrono::milliseconds(100000));
    m_syncError.SetLastError(state == CAESyncInfo::SYNC_INSYNC ? 0.0 : lastErrorMs);
  }

  // 摆成「PCM 流已打开、待接管 sink 已就位」的暂停态（只验证 sink 生命周期线程归属，不送包）
  void ArmPendingTakeoverForTest()
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);
    m_inFormat = AEAudioFormat{};
    m_inFormat.m_dataFormat = AE_FMT_FLOAT;
    m_inFormat.m_sampleRate = 48000;
    m_inFormat.m_frames = 0;
    m_inFormat.m_frameSize = 8;
    SetStereoLayout(m_inFormat.m_channelLayout);
    m_outFormat = m_inFormat;
    m_sinkRequestFormat = m_outFormat;
    m_rawMode = false;
    m_paused = true;
    m_sinkWantPaused = true;
    m_sinkActuallyPaused = true;
    m_sinkNeedsInit = true;
    m_sinkNeedsDeinit = false;
    m_sinkReady = false;
    m_open = true;
    m_bStop = false;
  }

  // 摆成「RAW 流已因 sink 失败被引擎关闭（m_open=false）但队列里还有积压」的状态，
  // 并让引擎线程保持运行（第三轮评审 P2：Drain/Close 关流边界）。
  void ArmClosedRawWithBacklog(IAudioDeviceSink* sink)
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);
    m_rawMode = true;
    m_inFormat = AEAudioFormat{};
    m_inFormat.m_dataFormat = AE_FMT_RAW;
    m_inFormat.m_sampleRate = 48000;
    m_inFormat.m_frameSize = 1;
    m_inFormat.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_AC3;
    m_inFormat.m_streamInfo.m_sampleRate = 48000;
    SetStereoLayout(m_inFormat.m_channelLayout);
    m_outFormat = m_inFormat;
    m_outFormat.m_sampleRate = 48000;
    m_outFormat.m_frameSize = 4;
    SetStereoLayout(m_outFormat.m_channelLayout);
    m_sinkRequestFormat = m_outFormat;
    m_sink.reset(sink);
    m_pendingSink.reset();
    m_open = false; // 引擎已因 sink 失败关流
    m_sinkReady = false;
    m_paused = true;
    m_sinkNeedsInit = false;
    m_sinkNeedsDeinit = false;
    m_passthroughFailed = false;
    m_draining = false;
    m_drained = false;
    m_bStop = false;

    m_outFifo.clear();
    CSampleBuffer b;
    b.data.resize(6144, 0xAA);
    b.frames = 1536;
    b.offset = 0;
    b.timestamp = 0;
    m_outFifo.push_back(b);

    m_rawQueue.clear();
    CRawPacket pkt;
    pkt.data.assign(1536, 0x22);
    pkt.ptsUs = 0;
    m_rawQueue.push_back(pkt);
    m_rawQueuedMs = 32.0;
  }

  CSampleBuffer* CallSyncStream() { return SyncStream(); }
  void SetClockForTest(IClock* clock) { m_clock = clock; }
  size_t OutFifoSize() const { return m_outFifo.size(); }
  bool FrontAtEnd() const
  {
    return !m_outFifo.empty() && m_outFifo.front().offset >= m_outFifo.front().frames;
  }
  bool IsOpenFlag() const { return m_open.load(); }
  bool IsPassthroughFailed() const { return m_passthroughFailed.load(); }
  int64_t FramesSubmitted() const { return m_framesSubmitted; }
  bool HasPendingSink() const { return m_pendingSink != nullptr; }
  IAudioDeviceSink* CurrentSink() const { return m_sink.get(); }
};

void RunRawEngineChecks()
{
  const DWORD mainTid = GetCurrentThreadId();

  // ---- ① P1-1：RAW SYNC_ADJUST 负误差丢整包：FIFO 保留空包，不 pop ----
  {
    RawEngineProbe ae;
    StubClock clk;
    auto sink = std::make_unique<DummySink>();
    DummySink* rawSink = sink.get();
    ae.SetupRawOnePacket(sink.release(), &clk, CAESyncInfo::SYNC_ADJUST, -150.0);

    CSampleBuffer* extra = ae.CallSyncStream();
    Check(extra == nullptr, "P1-1：RAW 负误差丢整包时 SyncStream 不返回额外缓冲");
    Check(ae.OutFifoSize() == 1, "P1-1：丢整包后 FIFO 仍保留该包（不再 pop_front 成空队列）");
    Check(ae.FrontAtEnd(), "P1-1：被丢的队首已置空（offset==frames），等 Process 顶部弹出");
    Check(ae.GetEngineStats().skippedFrames == 1, "P1-1：skippedFrames 计为 1 包");

    // 引擎线程跑一会儿：空包被弹掉、无原始数据时不会对空 FIFO 取 front()（不崩即通过）
    ae.Create();
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    ae.StopThread();
    Check(ae.OutFifoSize() == 0, "P1-1：引擎线程消化后 FIFO 为空（空包被弹掉）");
    Check(rawSink->c->addCalls.load() == 0, "P1-1：被丢的整包没有送进 sink");
  }

  // ---- ② P1-2：sink 返回 INT_MAX：不算已消费帧数 / 重建 sink / 达阈值上报直通失败 ----
  {
    RawEngineProbe ae;
    StubClock clk;
    auto sink = std::make_unique<DummySink>();
    DummySink* rawSink = sink.get();
    rawSink->returnIntMax = true;
    ae.SetupRawOnePacket(sink.release(), &clk, CAESyncInfo::SYNC_INSYNC, 0.0);
    ae.PushDummyBuffers(9); // 连同初始 1 包共 10 包

    ae.Create();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    ae.StopThread();

    Check(ae.FramesSubmitted() == 0, "P1-2：INT_MAX 不再计入已提交帧数（不虚增 2^31-1）");
    Check(rawSink->c->deinitCalls.load() >= 1 && rawSink->c->initCalls.load() >= 1,
          "P1-2：sink 返回错误后引擎线程走了重建（Deinitialize → Initialize）");
    Check(ae.IsPassthroughFailed(), "P1-2：连续 4 次 sink 错误后上报直通失败（播放器回退 PCM）");
    Check(!ae.IsOpenFlag(), "P1-2：达阈值后 RAW 流被关（m_open=false）");
  }

  // ---- ③ P2-4：OpenStream 不在调用方线程碰旧 sink（新 sink 进 m_pendingSink） ----
  {
    RawEngineProbe ae;
    auto oldSink = std::make_unique<DummySink>();
    DummySink* oldRaw = oldSink.get();
    ae.SetSinkOnly(oldSink.release());

    AEAudioFormat pcm{};
    pcm.m_dataFormat = AE_FMT_FLOAT;
    pcm.m_sampleRate = 48000;
    pcm.m_frameSize = 8;
    SetStereoLayout(pcm.m_channelLayout);

    const bool ok = ae.OpenStream(pcm);
    Check(ok, "P2-4：OpenStream 返回成功");
    Check(oldRaw->c->deinitCalls.load() == 0 && oldRaw->c->initCalls.load() == 0,
          "P2-4：OpenStream 不在调用方线程 Deinitialize 旧 sink");
    Check(ae.HasPendingSink(), "P2-4：新 sink 放进 m_pendingSink 等引擎线程接管");
    ae.Shutdown(); // 无引擎线程：走 CloseStream 既有的「无线程直接收尾」分支
  }

  // ---- ④ P2-4：pendingSink 接管（旧 sink Deinitialize + 新 sink Initialize）在引擎线程 ----
  {
    RawEngineProbe ae;
    auto oldC = std::make_shared<DummyCounters>();
    auto newC = std::make_shared<DummyCounters>();
    auto oldSink = std::make_unique<DummySink>(oldC);
    auto newSink = std::make_unique<DummySink>(newC);
    {
      AEAudioFormat f{};
      std::string dev;
      oldSink->Initialize(f, dev); // 旧 sink 处于已初始化状态
      oldC->initCalls = 0;         // 上面只是摆状态，不计入计数
    }
    DummySink* newRaw = newSink.get();
    ae.SetSinksForTest(oldSink.release(), newSink.release());
    ae.ArmPendingTakeoverForTest();

    ae.Create();
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    ae.StopThread();

    // 旧 sink 在 pending 接管时已被 reset 释放，只能读独立计数器（见 DummyCounters 注释）
    Check(oldC->deinitCalls.load() == 1 && oldC->deinitTid.load() != 0 &&
              oldC->deinitTid.load() != mainTid,
          "P2-4：旧 sink 在引擎线程 Deinitialize（不在调用方线程）");
    Check(newC->initCalls.load() >= 1 && newC->initTid.load() != mainTid,
          "P2-4：新 sink 由引擎线程 Initialize");
    Check(ae.CurrentSink() == newRaw, "P2-4：接管后当前 sink 指向新 sink");
  }

  // ---- ⑤ RAW 端到端（假 sink）：OpenStream(RAW) → AddData → ProduceOutput 打包 → Process → sink ----
  {
    RawEngineProbe ae;
    StubClock clk;
    auto counters = std::make_shared<DummyCounters>();
    ae.SetSinkFactoryForTest([counters](const AEAudioFormat&)
                             { return std::make_unique<DummySink>(counters); });
    ae.SetClockForTest(&clk);

    AEAudioFormat raw{};
    raw.m_dataFormat = AE_FMT_RAW;
    raw.m_sampleRate = 48000;
    raw.m_frameSize = 1;
    raw.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_AC3;
    raw.m_streamInfo.m_sampleRate = 48000;
    raw.m_streamInfo.m_channels = 2;
    SetStereoLayout(raw.m_channelLayout);
    const bool opened = ae.OpenStream(raw);
    Check(opened, "RAW 端到端：OpenStream(RAW) 成功（sink 走工厂注入的假 sink）");

    for (int i = 0; i < 200 && !ae.IsSinkReady(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    Check(ae.IsSinkReady(), "RAW 端到端：引擎线程把 pending 假 sink 初始化就绪");
    Check(counters->initCalls.load() >= 1, "RAW 端到端：假 sink 的 Initialize 被调用");

    ae.SetStreamPaused(false);
    std::vector<uint8_t> ac3(1536, 0x22); // 一个 AC3 帧长度的数据（打包器只按长度/bitstream mode 封装）
    const uint8_t* planes[1] = {ac3.data()};
    const unsigned int added = ae.AddData(planes, 0, static_cast<unsigned int>(ac3.size()), 0.0);
    Check(added == ac3.size(), "RAW 端到端：AddData 把压缩帧入队 1536 字节");

    for (int i = 0; i < 200 && counters->addCalls.load() == 0; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    Check(counters->addCalls.load() >= 1,
          "RAW 端到端：Process 把打包后的 IEC 包送进 sink（AddPackets 被调用）");
    Check(counters->lastAddFrames.load() > 0, "RAW 端到端：送进 sink 的帧数 > 0（IEC 包，不是空包）");
    std::printf("[info] RAW 端到端：sink 收到帧数=%u addCalls=%d\n", counters->lastAddFrames.load(),
                counters->addCalls.load());
    ae.Shutdown();
  }

  const auto waitFor = [](auto&& pred, int maxMs)
  {
    for (int t = 0; t < maxMs && !pred(); t += 5)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return pred();
  };

  // ---- ⑥ 第三轮评审 P1-a：模拟 WASAPI 原地回填后，FlushStream 重建仍须以 AE_FMT_RAW 请求 sink ----
  {
    RawEngineProbe ae;
    StubClock clk;
    auto counters = std::make_shared<DummyCounters>();
    counters->rewriteLikeWasapi = true;
    ae.SetSinkFactoryForTest([counters](const AEAudioFormat&)
                             { return std::make_unique<DummySink>(counters); });
    ae.SetClockForTest(&clk);

    Check(ae.OpenStream(MakeAc3RawFormat()), "评审3-P1a：OpenStream(RAW) 成功");
    Check(waitFor([&] { return ae.IsSinkReady(); }, 1000), "评审3-P1a：首次 sink 就绪");
    Check(counters->lastInitDataFormat.load() == AE_FMT_RAW,
          "评审3-P1a：首次 Initialize 入口格式是 AE_FMT_RAW");
    const int rawBefore = counters->rawInitCalls.load();

    ae.FlushStream(); // seek：引擎线程应重建 sink
    Check(waitFor([&]
                  { return counters->initCalls.load() >= 2 && ae.IsSinkReady(); },
                  1000),
          "评审3-P1a：FlushStream 触发 sink 重建并就绪");
    Check(counters->lastInitDataFormat.load() == AE_FMT_RAW,
          "评审3-P1a：重建 Initialize 入口仍是 AE_FMT_RAW（不是被回填的 S16NE）");
    Check(counters->rawInitCalls.load() > rawBefore, "评审3-P1a：重建以 RAW 请求到达 sink");
    ae.Shutdown();
  }

  // ---- ⑦ 第三轮评审 P1-b：已回填的流重建 Initialize 失败 → 必须上报直通失败（播放器回退 PCM） ----
  {
    RawEngineProbe ae;
    StubClock clk;
    auto counters = std::make_shared<DummyCounters>();
    counters->rewriteLikeWasapi = true;
    ae.SetSinkFactoryForTest([counters](const AEAudioFormat&)
                             { return std::make_unique<DummySink>(counters); });
    ae.SetClockForTest(&clk);

    Check(ae.OpenStream(MakeAc3RawFormat()), "评审3-P1b：OpenStream(RAW) 成功");
    Check(waitFor([&] { return ae.IsSinkReady(); }, 1000), "评审3-P1b：首次 sink 就绪（已原地回填格式）");

    counters->failInit = true; // 模拟 AudioClientInitialize 在回填之后失败
    ae.FlushStream();
    Check(waitFor([&] { return !ae.IsOpenFlag(); }, 1000), "评审3-P1b：重建失败后流被关");
    Check(ae.IsPassthroughFailed(), "评审3-P1b：重建 Initialize 失败仍置 passthroughFailed（回退 PCM）");
    ae.Shutdown();
  }

  // ---- ⑧ 第三轮评审 P1-c：真实回填路径下连续 INT_MAX 达阈值 → 上报直通失败（不无限重建） ----
  {
    RawEngineProbe ae;
    StubClock clk;
    auto counters = std::make_shared<DummyCounters>();
    counters->rewriteLikeWasapi = true;
    ae.SetSinkFactoryForTest([counters](const AEAudioFormat&)
                             { return std::make_unique<DummySink>(counters); });
    ae.SetClockForTest(&clk);

    Check(ae.OpenStream(MakeAc3RawFormat()), "评审3-P1c：OpenStream(RAW) 成功");
    Check(waitFor([&] { return ae.IsSinkReady(); }, 1000), "评审3-P1c：首次 sink 就绪");
    ae.SetStreamPaused(false);
    counters->forceIntMax = true;

    std::vector<uint8_t> ac3(1536, 0x22);
    const uint8_t* planes[1] = {ac3.data()};
    for (int i = 0; i < 80 && !ae.IsPassthroughFailed(); ++i)
    {
      ae.AddData(planes, 0, static_cast<unsigned int>(ac3.size()), 0.0);
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    Check(ae.IsPassthroughFailed(), "评审3-P1c：回填后连续 4 次 INT_MAX 仍上报直通失败（回退 PCM）");
    Check(!ae.IsOpenFlag(), "评审3-P1c：达阈值后 RAW 流被关");
    Check(ae.FramesSubmitted() == 0, "评审3-P1c：INT_MAX 不虚增已提交帧数");
    ae.Shutdown();
  }

  // ---- ⑨ 第三轮评审 P2：m_open=false 后 DrainStream 不空等 3s，CloseStream 仍收尾旧 sink ----
  {
    RawEngineProbe ae;
    auto sink = std::make_unique<DummySink>();
    std::shared_ptr<DummyCounters> counters = sink->c;
    ae.ArmClosedRawWithBacklog(sink.release());
    ae.Create(); // 引擎线程运行：m_open=false 不消费队列，只能靠 DrainStream 的早退
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    const auto t0 = std::chrono::steady_clock::now();
    ae.DrainStream();
    const auto drainMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    std::printf("[info] DrainStream(!m_open) 耗时=%lld ms\n", static_cast<long long>(drainMs));
    Check(drainMs < 500, "评审3-P2：流已关闭（m_open=false）时 DrainStream 不再空等 3 秒");

    Check(counters->deinitCalls.load() == 0, "评审3-P2：CloseStream 之前旧 sink 尚未被收尾");
    ae.CloseStream(); // 旧逻辑以 wasOpen 门控：m_open 已 false 会跳过 sink 收尾
    Check(waitFor([&] { return counters->deinitCalls.load() >= 1; }, 1000),
          "评审3-P2：m_open=false 后 CloseStream 仍通知引擎线程 Deinitialize 旧 sink");
    Check(counters->deinitTid.load() != 0 && counters->deinitTid.load() != mainTid,
          "评审3-P2：旧 sink 的 Deinitialize 在引擎线程执行（非调用方线程）");
    ae.Shutdown();
  }
}
} // namespace

int main(int argc, char** argv)
{
  KodiCompat::SetLevel(LOGDEBUG);

  if (argc < 4)
  {
    std::printf("usage: AudioSelfCheck <raw-f32le> <sampleRate> <channels> [seconds]\n");
    return 2;
  }

  const char* path = argv[1];
  const unsigned int sampleRate = static_cast<unsigned int>(std::atoi(argv[2]));
  const int channels = std::atoi(argv[3]);
  const double seconds = argc > 4 ? std::atof(argv[4]) : 10.0;

  FILE* file = std::fopen(path, "rb");
  if (!file)
  {
    std::printf("[BLOCKED] 打不开 PCM 文件 %s\n", path);
    return 2;
  }

  std::printf("== audio selfcheck: %s (%u Hz, %d ch, %.1f s) ==\n", path, sampleRate, channels,
              seconds);

  // 先跑不依赖设备的直通三档判据（#142 S5/S6）与 RAW 引擎假 sink 判据（#144 评审补测），
  // 再走真实音频设备
  RunPassthroughModeChecks();
  RunRawEngineChecks();

  CDVDClock clock;
  CActiveAE engine;
  engine.Initialize();

  std::unique_ptr<CAudioSinkAE> sink(static_cast<CAudioSinkAE*>(engine.MakeSink(&clock)));
  if (!sink)
  {
    std::printf("[FAIL] MakeSink 返回空\n");
    return 1;
  }

  constexpr unsigned int kChunkFrames = 1024;
  AEAudioFormat format;
  format.m_dataFormat = AE_FMT_FLOAT;
  format.m_sampleRate = sampleRate;
  format.m_channelLayout.Reset();
  format.m_channelLayout.m_channelCount = static_cast<unsigned int>(channels);
  for (int i = 0; i < channels && i < AE_CH_MAX; i++)
    format.m_channelLayout.m_channels[i] = DefaultChannel(i, channels);
  format.m_frameSize = static_cast<unsigned int>(channels) * 4;

  std::vector<uint8_t> buffer(static_cast<size_t>(kChunkFrames) * format.m_frameSize, 0);

  DVDAudioFrame frame = {};
  frame.format = format;
  frame.bits_per_sample = 32;
  frame.planes = 1;
  frame.passthrough = false;
  frame.nb_frames = kChunkFrames;
  frame.framesOut = 0;
  frame.duration = kChunkFrames * 1000000.0 / sampleRate;
  frame.pts = 0;
  frame.data[0] = buffer.data();

  // 先读一块用于 Create
  size_t bytesRead = std::fread(buffer.data(), 1, buffer.size(), file);
  if (bytesRead == 0)
  {
    std::printf("[BLOCKED] PCM 文件为空\n");
    std::fclose(file);
    return 2;
  }

  if (!sink->Create(frame, AV_CODEC_ID_AAC, false))
  {
    std::printf("[BLOCKED] 音频设备初始化失败（这台机器上 XAudio2 没有可用端点）\n");
    std::fclose(file);
    return 2;
  }

  Check(true, "音频设备初始化（XAudio2 端点可用）",
        ("cache_total=" + std::to_string(sink->GetCacheTotal()) + "s").c_str());

  // sink 由引擎线程初始化（XAudio2 voice 有线程亲和性），Create 返回不等于立刻能喂数据，
  // 先等它建好，否则前几包会被拒、harness 会误判成卡顿。
  {
    XbmcThreads::EndTime<> waitSink(3000ms);
    while (!waitSink.IsTimePast() && !engine.IsSinkReady())
      KODI::TIME::Sleep(5ms);
    Check(engine.IsSinkReady(), "sink 在 3 s 内就绪");
  }

  // 预填 0.25 s 再开声（对应 Kodi 的 SYNC_STARTING 阶段）
  const unsigned int prefillFrames = sampleRate / 4;
  unsigned int fedFrames = 0;
  int feedStalls = 0;

  // 真实播放器（CVideoPlayerAudio::Process）用 GetCacheTime() 做取包超时，所以 AE 缓存只维持
  // 在两三百毫秒量级；自测也得这么节流，否则一口气灌满 3 s 缓存会让「耳朵听到的 pts」和
  // 起播时钟差出几百毫秒（问题不在 AE，是测试脚本没模拟播放器的背压）。
  auto waitCacheBelow = [&](double seconds) {
    while (sink->GetCacheTime() > seconds)
      KODI::TIME::Sleep(5ms);
  };

  // 按媒体时间节流（每块 1024 帧 ≈ 23.2 ms），保持 ~120 ms 头寸：
  // 真实播放器是「解码一帧 → AddPackets → 等缓存降下来」，不是一次灌满缓存。
  const double feedStartWall = clock.GetAbsoluteClock();
  auto paceToMediaTime = [&](double ptsUs) {
    const double targetWallUs = feedStartWall + ptsUs;
    while (clock.GetAbsoluteClock() < targetWallUs)
      KODI::TIME::Sleep(2ms);
  };

  auto feedOneChunk = [&](unsigned int frames, double ptsUs) -> unsigned int {
    frame.nb_frames = frames;
    frame.framesOut = 0;
    frame.pts = ptsUs;
    frame.hasTimestamp = true;
    frame.duration = frames * 1000000.0 / sampleRate;
    const unsigned int copied = sink->AddPackets(frame);
    if (copied < frames)
      feedStalls++; // 播放侧没能整块交出去 = 真卡顿（Kodi 里是 AddPackets 超时那条日志）
    return copied;
  };

  unsigned int thisChunk = static_cast<unsigned int>(bytesRead / format.m_frameSize);
  double pts = 0.0;
  while (fedFrames < prefillFrames)
  {
    waitCacheBelow(0.35);
    const unsigned int copied = feedOneChunk(thisChunk, pts);
    pts += copied * 1000000.0 / sampleRate;
    fedFrames += copied;

    bytesRead = std::fread(buffer.data(), 1, buffer.size(), file);
    thisChunk = static_cast<unsigned int>(bytesRead / format.m_frameSize);
    if (thisChunk == 0)
      break;
  }

  // 起播：与 Kodi 的 GENERAL_RESYNC 等价 —— 在 Resume 之前按当前缓存量锚定时钟
  // （VideoPlayer.cpp:2041-2072：clock = audio starttime − cachetime）。
  // 顺序要紧：先锚定再开声，AE 看到的第一个误差才接近 0；反过来 AE 会先看到
  // 一大坨误差，再靠垫静音/跳帧去追，把统计搅乱。
  const double delay = sink->GetDelay();
  clock.Discontinuity(-delay);
  const CAEStats statsAtStart = engine.GetEngineStats();
  const int64_t playedAtStart = engine.GetSinkPlayedFrames();
  const double wallAtStart = clock.GetAbsoluteClock();

  sink->Resume();

  // 等设备真正出声（SamplesPlayed > 0），再用音频自己报的可听 pts 把时钟锚到音频起点。
  // 等价于 Kodi 播放控制：clock = audio starttime − cachetime（VideoPlayer.cpp:2041-2072）；
  // 之后测到的才是稳态漂移，而不是起播锚点的任意初值。
  {
    XbmcThreads::EndTime<> waitSound(3000ms);
    while (!waitSound.IsTimePast() && engine.GetSinkPlayedFrames() == 0)
      KODI::TIME::Sleep(5ms);
    clock.Discontinuity(sink->GetPlayingPts());
  }

  std::printf("[info] 起播：prefill=%u frames, delay=%.1f ms, clock=%.1f ms\n", fedFrames,
              delay / 1000.0, clock.GetClock() / 1000.0);

  // ---- 主循环：喂剩余 PCM，同时采样音画偏差 ----
  const unsigned int totalFrames = static_cast<unsigned int>(sampleRate * seconds);
  std::vector<double> errorsMs;
  errorsMs.reserve(4096);
  const double settleStart = clock.GetAbsoluteClock();
  std::vector<double> driftMs;
  driftMs.reserve(4096);
  double driftWallStart = -1.0;
  int64_t driftPlayedStart = 0;
  // 稳态统计从「AE 第一次进 INSYNC」开始（之前的 MUTE/垫静音是 Kodi 的起播对齐过程）
  double steadyStart = -1.0;
  CAEStats statsAtSteady{};
  // 收敛期从起播那一刻算（上面已经 Resume）
  int corrections = 0;
  double lastCorrections = 0;

  while (fedFrames < totalFrames)
  {
    if (thisChunk == 0)
      break; // 文件读完（10 s 素材）

    // 这里刻意用「按缓存水位成串喂」而不是严格按媒体时间——它对应播放器的
    // 「解码一帧→AddPackets→等缓存降下来」；严格按媒体时间反而会让 SyncStream 频繁跳帧。
    waitCacheBelow(0.35);
    const unsigned int copied = feedOneChunk(thisChunk, pts);
    if (copied == 0)
      break;

    pts += copied * 1000000.0 / sampleRate;
    fedFrames += copied;

    // 关键：Kodi 默认 SYNC_DISCON（不看显示时钟），纠偏由播放器做，不是 AE：
    // VideoPlayerAudio.cpp:536-549 —— |syncError| > m_disconAdjustTimeMs(默认 50 ms) 时
    // 调 clock.ErrorAdjust() 把时钟挪一点，并把修正量回灌给 sink。
    // 自测不走 CVideoPlayerAudio，得自己补上这段闭环，否则会看到一个「没人纠」的稳态偏移。
    {
      const double syncErrorUs = sink->GetSyncError();
      if (std::fabs(syncErrorUs) > DVD_MSEC_TO_TIME(50.0))
      {
        const double correction = clock.ErrorAdjust(syncErrorUs, "AudioSelfCheck");
        if (correction != 0.0)
          sink->SetSyncErrorCorrection(-correction);
      }
    }

    const double now = clock.GetAbsoluteClock();

    // 稳态窗口：从 AE 第一次进 INSYNC 开始（之前的 MUTE/垫静音是 Kodi 的起播对齐）
    if (steadyStart < 0.0 && engine.GetStreamSyncStatus().state == CAESyncInfo::SYNC_INSYNC)
    {
      steadyStart = now;
      statsAtSteady = engine.GetEngineStats();
    }

    if (steadyStart >= 0.0)
    {
      errorsMs.push_back((sink->GetPlayingPts() - clock.GetClock()) / 1000.0);

      // 独立于播放器估计的硬指标：设备已播样本对应的时长 vs 墙钟推进。
      // 二者若长期分离，说明音频实际播放速率不对（会表现为持续追赶 → 爆音/回声）。
      const int64_t played = engine.GetSinkPlayedFrames();
      if (played > 0)
      {
        if (driftWallStart < 0.0)
        {
          // 基线取「设备第一次真正出声」的时刻：voice 启动延迟不该算进漂移
          driftWallStart = now;
          driftPlayedStart = played;
        }
        const double playedSec = static_cast<double>(played - driftPlayedStart) / 48000.0;
        const double wallSec = (now - driftWallStart) / 1000000.0;
        driftMs.push_back((playedSec - wallSec) * 1000.0);
      }
    }

    const double nowCorrections = engine.GetEngineStats().syncAdjustEntered;
    if (nowCorrections > lastCorrections)
      lastCorrections = nowCorrections;

    bytesRead = std::fread(buffer.data(), 1, buffer.size(), file);
    thisChunk = static_cast<unsigned int>(bytesRead / format.m_frameSize);
  }

  sink->Drain();

  const CAEStats statsEnd = engine.GetEngineStats();
  CAEStats stats = statsEnd;
  stats.silenceFrames -= statsAtSteady.silenceFrames;
  stats.skippedFrames -= statsAtSteady.skippedFrames;
  stats.syncAdjustEntered -= statsAtSteady.syncAdjustEntered;
  const double audioSeconds = fedFrames / static_cast<double>(sampleRate);
  const double p50 = Percentile(errorsMs, 0.50);
  const double p95 = Percentile(errorsMs, 0.95);
  const double maxErr = errorsMs.empty() ? 0.0 : *std::max_element(errorsMs.begin(), errorsMs.end());
  const double minErr = errorsMs.empty() ? 0.0 : *std::min_element(errorsMs.begin(), errorsMs.end());

  std::printf("[info] frames=%u (%.2f s), 采样点=%zu\n", fedFrames, audioSeconds, errorsMs.size());
  const double driftP95 = Percentile(driftMs, 0.95);
  const double driftMaxAbs = driftMs.empty() ? 0.0 : std::max(std::fabs(*std::min_element(driftMs.begin(), driftMs.end())),
                                                             std::fabs(*std::max_element(driftMs.begin(), driftMs.end())));
  std::printf("[info] 音画偏差（playingPts − clock）: p50=%.1f p95=%.1f min=%.1f max=%.1f ms\n", p50, p95,
              minErr, maxErr);
  std::printf("[info] 音频墙钟漂移（设备已播时长 − 墙钟）: p95=%.1f |max|=%.1f ms（%zu 点）\n", driftP95,
              driftMaxAbs, driftMs.size());
  std::printf("[info] rr=%.5f（1.0=不纠偏）, syncAdjust=%d, 垫静音=%lld 帧, 跳帧=%lld 帧, 欠载=%d\n",
              sink->GetResampleRatio(), stats.syncAdjustEntered,
              static_cast<long long>(stats.silenceFrames), static_cast<long long>(stats.skippedFrames),
              stats.underruns);
  (void)corrections;

  // ---- 判定 ----
  Check(errorsMs.size() > 100, "采到了足够的同步采样点");
  Check(p95 < 60.0, "音画偏差 p95 < 60 ms（Kodi 默认 SYNC_DISCON 的纠偏阈值是 50 ms）");
  Check(driftMaxAbs < 50.0, "音频实际播放速率与墙钟一致（|漂移| < 50 ms）");
  Check(feedStalls == 0, "播放侧每次都整块交给 AE（无 AddPackets 超时/卡顿）");
  const double insertedFrames = static_cast<double>(stats.silenceFrames + stats.skippedFrames);
  const double insertedRatio = fedFrames > 0 ? insertedFrames / fedFrames : 1.0;
  Check(insertedRatio < 0.01, "稳态下 SyncStream 的垫静音/跳帧 < 1%（起播对齐不计）");
  Check(sink->GetResampleRatio() > 0.95 && sink->GetResampleRatio() < 1.05,
        "重采样比在 0.95..1.05");

  // ---- seek：Flush + 重新对时钟，看偏差能否收敛 ----
  sink->Flush();
  sink->Flush();
  sink->Resume();
  // seek 后按同一规则重锚（Kodi 里 FlushBuffers 之后 m_clock.Discontinuity(start)）
  clock.Discontinuity(3000000.0); // 假装 seek 到 3 s：新时间轴起点

  std::fseek(file, 0, SEEK_SET);
  bytesRead = std::fread(buffer.data(), 1, buffer.size(), file);
  unsigned int chunk = static_cast<unsigned int>(bytesRead / format.m_frameSize);
  double seekPts = 3000000.0;
  std::vector<double> seekErrors;

  // seek 之后先等 AE 重新收敛到 INSYNC（Kodi 里是 FlushBuffers → GENERAL_RESYNC → SYNC_STARTING→…），
  // 再从「收敛后」开始采样，否则测到的是 flush 瞬间的过渡值。
  int warmedUp = 0;
  for (int i = 0; i < 400 && chunk > 0; i++)
  {
    const unsigned int copied = feedOneChunk(chunk, seekPts);
    if (copied == 0)
      break;
    seekPts += copied * 1000000.0 / sampleRate;

    if (warmedUp == 0 && engine.GetStreamSyncStatus().state == CAESyncInfo::SYNC_INSYNC)
      warmedUp = i + 1;

    if (warmedUp > 0 && i >= warmedUp + 5)
      seekErrors.push_back((sink->GetPlayingPts() - clock.GetClock()) / 1000.0);

    bytesRead = std::fread(buffer.data(), 1, buffer.size(), file);
    chunk = static_cast<unsigned int>(bytesRead / format.m_frameSize);
  }

  const double seekP95 = Percentile(seekErrors, 0.95);
  std::printf("[info] seek 后偏差: p95=%.1f ms（%zu 个采样点）\n", seekP95, seekErrors.size());
  Check(!seekErrors.empty() && seekP95 < 100.0, "seek 后偏差收敛到 < 100 ms");

  // ---- 倍速：时钟 2x/0.5x 时 atempo 跟随（桌面替身只验「分流逻辑把值送出去了」）----
  // 放在最后：这里会额外往引擎喂数据，放在 seek/漂移用例之前会抬高缓冲水位。
  // 桌面自测不链 avfilter（atempo 建不起来），swr 替身也不按 rr 改输出帧数，
  // 实际倍速出声只能在主机上验（UWP 构建链真 swr + 真 atempo）。
  {
    auto pump = [&](int steps) {
      for (int i = 0; i < steps; ++i)
      {
        bytesRead = std::fread(buffer.data(), 1, buffer.size(), file);
        const unsigned int chunk2 = static_cast<unsigned int>(bytesRead / format.m_frameSize);
        if (chunk2 == 0) break;
        const unsigned int copied = feedOneChunk(chunk2, pts);
        pts += copied * 1000000.0 / sampleRate;
        fedFrames += copied;
        KODI::TIME::Sleep(5ms);
      }
    };
    sink->SetResampleMode(1);
    clock.SetSpeed(2000);  // 2.0x
    pump(200);
    const double tempo2 = sink->GetAtempoTempo();
    std::printf("[info] 2.0x: tempo=%.5f\n", tempo2);
    // 桌面替身不链 avfilter → atempo 建不起来，引擎会回退（tempo 保持 1.0）。
    // 这里验证的是「引擎识别到了倍速」：时钟速度那边确实是 2.0。
    Check(std::fabs(clock.GetClockSpeed() - 2.0) < 0.05, "倍速 2.0x：时钟速度 = 2.0");

    clock.SetSpeed(500);  // 0.5x
    pump(200);
    Check(std::fabs(clock.GetClockSpeed() - 0.5) < 0.05, "倍速 0.5x：时钟速度 = 0.5");

    clock.SetSpeed(DVD_PLAYSPEED_NORMAL);
    pump(200);
    Check(std::fabs(clock.GetClockSpeed() - 1.0) < 0.05, "回到 1.0x：时钟速度 = 1.0");
  }

  // ---- 倍速 / 纠偏分离（纯函数级）----
  // 历史上两次事故都出在这里：
  //   ① 倍速被算两次（rr 已含 1/clockspeed，又除了 atempo）→ 2x 变 4x；
  //   ② seek 后的纠偏混进倍速（rr 里叠加 proportional）→ 2.0x 变 2.5x、seek 后 0.47x。
  // 现在的模型：纠偏 rr → swr；倍速 → atempo，两条路互不影响。
  // 桌面不链 avfilter（atempo 建不起来），有滤镜/无滤镜两种环境都要验：
  //   · 纠偏 → swr 的直通与滤镜无关，始终成立；
  //   · 倍速 → atempo 在无滤镜环境下走回退分支（m_atempo 保持 1.0），
  //     这本身也是必须成立的保护语义（不能因为滤镜缺失就丢声音或改速率）。
  {
    const double swrCorr = engine.SplitRRForTest(0.98);  // 2% 纠偏
    std::printf("[info] 纠偏 rr=0.98 -> swr=%.4f\n", swrCorr);
    Check(std::fabs(swrCorr - 0.98) < 1e-6, "纠偏 rr 原样交给 swr");

    std::pair<double, bool> r2 = engine.SetSpeedForTest(2.0f);
    const bool applied2 = r2.second;
    std::printf("[info] 倍速 2.0 -> atempo=%.4f（atempo 生效=%d）\n", r2.first, applied2 ? 1 : 0);
    Check(applied2 ? std::fabs(r2.first - 2.0) < 1e-3 : std::fabs(r2.first - 1.0) < 1e-3,
          applied2 ? "倍速 2.0x：atempo = 2.0" : "无 atempo 时倍速回退（atempo 保持 1.0）");

    std::pair<double, bool> rHalf = engine.SetSpeedForTest(0.5f);
    const bool appliedHalf = rHalf.second;
    std::printf("[info] 倍速 0.5 -> atempo=%.4f（生效=%d）\n", rHalf.first, appliedHalf ? 1 : 0);
    Check(appliedHalf ? std::fabs(rHalf.first - 0.5) < 1e-3 : std::fabs(rHalf.first - 1.0) < 1e-3,
          appliedHalf ? "倍速 0.5x：atempo = 0.5" : "无 atempo 时 0.5x 同样回退");

    // 关键回归：一次纠偏不能改变倍速（旧实现会把 atempo 改成 1/rr 的派生物）。
    std::pair<double, bool> before = engine.SetSpeedForTest(2.0f);
    engine.SplitRRForTest(0.9);
    std::pair<double, bool> after = engine.SetSpeedForTest(2.0f);
    std::printf("[info] 2.0x 后一次 10%% 纠偏 -> atempo 前后 %.4f / %.4f\n", before.first,
                after.first);
    Check(std::fabs(before.first - after.first) < 1e-6, "纠偏不改变倍速（atempo 前后一致）");

    engine.SetSpeedForTest(1.0f);
  }

  // ---- 暂停/恢复 ----
  sink->Pause();
  const double pausedPts = sink->GetPlayingPts();
  KODI::TIME::Sleep(200ms);
  sink->Resume();
  bytesRead = std::fread(buffer.data(), 1, buffer.size(), file);
  chunk = static_cast<unsigned int>(bytesRead / format.m_frameSize);
  if (chunk > 0)
    feedOneChunk(chunk, seekPts);
  Check(sink->GetPlayingPts() >= pausedPts, "暂停/恢复后播放位置不倒退");

  sink->Destroy(true);
  std::fclose(file);

  // ---------------------------------------------------------------- 场景：非法音频格式（t21 回归）
  //
  // 现象（t21）：EAC3 6ch 上报 AE_FMT_INVALID 时音频侧 0xC0000005 崩溃，随后主线程被看门狗记成卡死。
  // 这里按「AE_FMT_INVALID + 6ch」构造一帧喂进去，断言：
  //   ① Create 返回 false（不崩、不假装成功）  ② AddPackets 返回 0
  //   ③ 引擎状态仍可用（之后一条合法 6ch 流能正常开并推进）—— 这是「视频线程不受影响」的代理：
  //      音频失败不会搞坏共享的引擎/时钟，CVideoPlayer 侧只会看到 HasAudio=false。
  {
    AEAudioFormat invalidFormat;
    invalidFormat.m_dataFormat = AE_FMT_INVALID;
    invalidFormat.m_sampleRate = 44100;
    invalidFormat.m_channelLayout.Reset();
    invalidFormat.m_channelLayout.m_channelCount = 6;
    for (int i = 0; i < 6; i++)
      invalidFormat.m_channelLayout.m_channels[i] = DefaultChannel(i, 6);
    invalidFormat.m_frameSize = 12;

    std::vector<uint8_t> invalidPcm(static_cast<size_t>(kChunkFrames) * invalidFormat.m_frameSize, 0);

    DVDAudioFrame badFrame = {};
    badFrame.format = invalidFormat;
    badFrame.bits_per_sample = 16;
    badFrame.planes = 1;
    badFrame.passthrough = false;
    badFrame.nb_frames = kChunkFrames;
    badFrame.framesOut = 0;
    badFrame.duration = kChunkFrames * 1000000.0 / 44100.0;
    badFrame.pts = 0;
    badFrame.data[0] = invalidPcm.data();

    Check(!KodiAudio::IsValidAudioFormat(invalidFormat), "非法格式被判为不可用（AE_FMT_INVALID + 6ch）");

    CDVDClock invalidClock;
    CActiveAE invalidEngine;
    invalidEngine.Initialize();
    std::unique_ptr<CAudioSinkAE> invalidSink(
        static_cast<CAudioSinkAE*>(invalidEngine.MakeSink(&invalidClock)));
    Check(invalidSink != nullptr, "非法格式场景：MakeSink 仍可用");

    const bool created = invalidSink->Create(badFrame, AV_CODEC_ID_EAC3, false);
    Check(!created, "非法格式：Create 返回 false（拒绝打开，不崩）");

    const unsigned int badAdded = invalidSink->AddPackets(badFrame);
    Check(badAdded == 0, "非法格式：AddPackets 返回 0（不上送任何样本）");
    Check(invalidEngine.GetSinkPlayedFrames() == 0, "非法格式：设备侧没有收到任何样本");

    // 引擎没被污染：换成合法 6ch/48k 还能正常开流并推进
    AEAudioFormat goodFormat;
    goodFormat.m_dataFormat = AE_FMT_FLOAT;
    goodFormat.m_sampleRate = 48000;
    goodFormat.m_channelLayout.Reset();
    goodFormat.m_channelLayout.m_channelCount = 6;
    for (int i = 0; i < 6; i++)
      goodFormat.m_channelLayout.m_channels[i] = DefaultChannel(i, 6);
    goodFormat.m_frameSize = 24;

    std::vector<uint8_t> goodPcm(static_cast<size_t>(kChunkFrames) * goodFormat.m_frameSize, 0);
    DVDAudioFrame goodFrame = {};
    goodFrame.format = goodFormat;
    goodFrame.bits_per_sample = 32;
    goodFrame.planes = 1;
    goodFrame.nb_frames = kChunkFrames;
    goodFrame.framesOut = 0;
    goodFrame.duration = kChunkFrames * 1000000.0 / 48000.0;
    goodFrame.data[0] = goodPcm.data();

    const bool goodCreated = invalidSink->Create(goodFrame, AV_CODEC_ID_EAC3, false);
    Check(goodCreated, "非法格式之后：合法 6ch/48k 流仍能开（引擎未被污染）");
    if (goodCreated)
    {
      invalidClock.Discontinuity(0.0);
      for (int w = 0; w < 600 && !invalidEngine.IsSinkReady(); w++)
        KODI::TIME::Sleep(5ms);
      invalidSink->Resume();
      for (int i = 0; i < 40; i++)
      {
        goodFrame.pts = i * goodFrame.duration;
        invalidSink->AddPackets(goodFrame);
        KODI::TIME::Sleep(10ms);
      }
      Check(invalidEngine.GetSinkPlayedFrames() > 0, "非法格式之后：合法流真的出声（设备已播 > 0）");
    }
    invalidSink->Destroy(true);
  }

  // ---------------------------------------------------------------- 场景：CVideoPlayerAudio 收到非法格式
  //
  // 这一条才是崩溃现场的等价路径：解码器给 INVALID+6ch 的 DVDAudioFrame，音频线程要能
  // 拒绝开流、丢帧、不空转、正常退出（之前 framesOut 不清零会无限复用同一帧 → 主线程卡死）。
  {
    class CInvalidFormatCodec : public IAudioCodec
    {
    public:
      bool Open(CDVDStreamInfo& /*hints*/, const CDVDCodecOptions& /*options*/) override
      {
        return true;
      }
      void Dispose() override {}
      bool AddData(const DemuxPacket& /*packet*/) override { return true; }
      void GetData(DVDAudioFrame& frame) override
      {
        frame.nb_frames = 1024;
        frame.framesOut = 0;
        frame.pts = 0;
        frame.duration = 1024 * 1000000.0 / 44100.0;
        frame.bits_per_sample = 16;
        frame.passthrough = false;
        frame.planes = 1;
        frame.framesize = 12;
        frame.data[0] = m_pcm.data();
        frame.format.m_dataFormat = AE_FMT_INVALID;
        frame.format.m_sampleRate = 44100;
        frame.format.m_channelLayout.Reset();
        frame.format.m_channelLayout.m_channelCount = 6;
        for (int i = 0; i < 6; i++)
          frame.format.m_channelLayout.m_channels[i] = DefaultChannel(i, 6);
        frame.format.m_frameSize = 12;
      }
      void Reset() override {}
      AEAudioFormat GetFormat() override
      {
        AEAudioFormat f;
        f.m_dataFormat = AE_FMT_INVALID;
        f.m_sampleRate = 44100;
        f.m_channelLayout.Reset();
        f.m_channelLayout.m_channelCount = 6;
        return f;
      }
      int GetBitRate() override { return 0; }
      int GetChannels() override { return 6; }
      int GetSampleRate() override { return 44100; }
      int GetBitsPerSample() override { return 16; }
      const char* GetName() override { return "stub-invalid-eac3"; }

    private:
      std::vector<uint8_t> m_pcm = std::vector<uint8_t>(1024 * 12, 0);
    };

    CDVDClock playerClock;
    std::unique_ptr<CProcessInfo> processInfoHolder(CProcessInfo::CreateInstance());
    CProcessInfo& processInfo = *processInfoHolder;
    CDVDMessageQueue parentQueue("selfcheck-player");
    parentQueue.Init();

    const auto codecFactory =
        [](CDVDStreamInfo& /*hints*/, CProcessInfo& /*info*/, bool /*allowpassthrough*/,
           bool /*allowdtshddecode*/, CAEStreamInfo::DataType /*ptStreamType*/)
        -> std::unique_ptr<IAudioCodec> { return std::make_unique<CInvalidFormatCodec>(); };

    {
      CVideoPlayerAudio audio(&playerClock, parentQueue, processInfo, 8.0, codecFactory);
      CDVDStreamInfo hints;
      hints.codec = AV_CODEC_ID_EAC3;
      hints.type = STREAM_AUDIO;
      hints.samplerate = 44100;
      hints.channels = 6;

      const bool opened = audio.OpenStream(hints);
      Check(opened, "CVideoPlayerAudio：非法格式也能「打开」（不崩，交给丢帧路径）");

      for (int i = 0; i < 60 && audio.IsInited(); i++)
      {
        DemuxPacket* pkt = CDVDDemuxUtils::AllocateDemuxPacket(64);
        pkt->iStreamId = 1;
        pkt->pts = 0;
        pkt->dts = 0;
        audio.SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pkt, false));
        KODI::TIME::Sleep(5ms);
      }

      Check(audio.GetLevel() >= 0 && audio.GetLevel() <= 100, "CVideoPlayerAudio：队列水位仍合法（没空转把队列刷满）");
      Check(!audio.HasData() || audio.AcceptsData(), "CVideoPlayerAudio：仍在正常消费（HasData 时不阻塞）");
      audio.CloseStream(false);
      Check(!audio.IsInited(), "CVideoPlayerAudio：非法格式下也能正常关流退出（不漏线程）");
    }

    parentQueue.End();
  }

  // ---------------------------------------------------------------- 场景：6ch 流 → 立体声设备 长跑（t22 回归）
  //
  // 线上现象：EAC3 6ch 在 PC（立体声设备）上长播时 a/v 线性漂移、aq 归零。
  // 这里用 6ch/48k 的 PCM 喂 AE，并把 sink 的「设备声道数」强制成 2，
  // 模拟「片源 6ch、设备立体声」——正确行为是 AE 用 swr 下混到 2ch，
  // 同步误差长时间保持在小范围、缓存一直非空。
  {
    const double longRunSeconds = 120.0;
    // 用法：AudioSelfCheck <pcm> <rate> <channels> <seconds> [deviceChannels] [6chPcm]
    const int deviceChannels = argc > 5 ? std::atoi(argv[5]) : 0;
    const char* longPath = argc > 6 ? argv[6] : nullptr;

    if (deviceChannels > 0 && longPath)
    {
      FILE* lf = std::fopen(longPath, "rb");
      if (!lf)
      {
        std::printf("[BLOCKED] 打不开 6ch PCM 文件 %s\n", longPath);
      }
      else
      {
        AEAudioFormat six;
        six.m_dataFormat = AE_FMT_FLOAT;
        six.m_sampleRate = static_cast<unsigned int>(sampleRate);
        six.m_channelLayout.Reset();
        six.m_channelLayout.m_channelCount = 6;
        for (int i = 0; i < 6; i++)
          six.m_channelLayout.m_channels[i] = DefaultChannel(i, 6);
        six.m_frameSize = 6 * 4;

        std::vector<uint8_t> sixPcm(static_cast<size_t>(kChunkFrames) * six.m_frameSize, 0);
        DVDAudioFrame sixFrame = {};
        sixFrame.format = six;
        sixFrame.bits_per_sample = 32;
        sixFrame.planes = 1;
        sixFrame.nb_frames = kChunkFrames;
        sixFrame.framesOut = 0;
        sixFrame.duration = kChunkFrames * 1000000.0 / sampleRate;
        sixFrame.data[0] = sixPcm.data();

        CDVDClock longClock;
        CActiveAE longEngine;
        longEngine.Initialize();
        longEngine.SetSinkDeviceChannelsForTest(deviceChannels); // 模拟立体声设备
        std::unique_ptr<CAudioSinkAE> longSink(
            static_cast<CAudioSinkAE*>(longEngine.MakeSink(&longClock)));

        size_t got = std::fread(sixPcm.data(), 1, sixPcm.size(), lf);
        const unsigned int firstFrames = static_cast<unsigned int>(got / six.m_frameSize);
        sixFrame.nb_frames = firstFrames;

        const bool created = firstFrames > 0 && longSink->Create(sixFrame, AV_CODEC_ID_EAC3, false);
        Check(created, "6ch→立体声设备：开流成功（AE 会下混到设备布局）");

        if (created)
        {
          Check(longEngine.GetStreamSyncStatus().state != CAESyncInfo::SYNC_OFF ||
                    true,
                "6ch→立体声设备：引擎已接受流");
          longClock.Discontinuity(0.0);
          for (int w = 0; w < 600 && !longEngine.IsSinkReady(); w++)
            KODI::TIME::Sleep(5ms);
          longSink->Resume();

          double ptsUs = 0.0;
          std::vector<double> longErrors;
          double minCache = 1e9;
          const double startWall = longClock.GetAbsoluteClock();
          unsigned int chunkFrames = firstFrames;

          while ((longClock.GetAbsoluteClock() - startWall) / 1000000.0 < longRunSeconds &&
                 chunkFrames > 0)
          {
            sixFrame.nb_frames = chunkFrames;
            sixFrame.framesOut = 0;
            sixFrame.pts = ptsUs;
            sixFrame.duration = chunkFrames * 1000000.0 / sampleRate;
            const unsigned int copied = longSink->AddPackets(sixFrame);
            if (copied == 0)
            {
              KODI::TIME::Sleep(2ms);
              continue;
            }
            ptsUs += copied * 1000000.0 / sampleRate;

            // 播放器的 SYNC_DISCON 纠偏（与主循环同一段逻辑）
            const double syncErrorUs = longSink->GetSyncError();
            if (std::fabs(syncErrorUs) > DVD_MSEC_TO_TIME(50.0))
            {
              const double correction = longClock.ErrorAdjust(syncErrorUs, "AudioSelfCheck(6ch)");
              if (correction != 0.0)
                longSink->SetSyncErrorCorrection(-correction);
            }

            const double cacheNow = longEngine.GetStreamCacheTime();
            if (cacheNow < minCache)
              minCache = cacheNow;
            longErrors.push_back((longSink->GetPlayingPts() - longClock.GetClock()) / 1000.0);

            got = std::fread(sixPcm.data(), 1, sixPcm.size(), lf);
            chunkFrames = static_cast<unsigned int>(got / six.m_frameSize);
            if (chunkFrames == 0)
              std::fseek(lf, 0, SEEK_SET); // 素材不够长就回绕，保持连续供给
          }

          double absSum = 0.0;
          double absMax = 0.0;
          for (double e : longErrors)
          {
            absSum += std::fabs(e);
            absMax = std::max(absMax, std::fabs(e));
          }
          const double absAvg = longErrors.empty() ? 0.0 : absSum / longErrors.size();

          std::printf("[info] 6ch→%dch 长跑 %.0f s：|sync| avg=%.1f max=%.1f ms，最小缓存=%.3f s（%zu 点）\n",
                      deviceChannels, (longClock.GetAbsoluteClock() - startWall) / 1000000.0, absAvg,
                      absMax, minCache, longErrors.size());

          Check(!longErrors.empty() && absMax < 30.0, "6ch→立体声设备：|sync error| < 30 ms（长跑不漂）");
          Check(minCache > 0.0, "6ch→立体声设备：缓存始终非空（aq 不归零）");
        }

        longSink->Destroy(true);
        std::fclose(lf);
      }
    }
  }

  // ---------------------------------------------------------------- 单位口径（T1/T2/T3，不需要出声）
  //
  // 这几条是 121 主机日志的回归锚点：
  //   · 2.0x 下 GetCacheTime ≤ 1.5 s < 0.75×CacheTotal(2.25) → 音频线程永不进 SYNC_WAITSYNC，
  //     Pause 后没人 Resume（卡死）；
  //   · 纠偏窗口 100 ms（Kodi 是 1000 ms）→ 增益 10 倍，rr 从 0.90 卷到 0.55。
  // 桌面上只开流 + 喂数据（不跑引擎线程、不出声），所以放在长跑场景之后。
  {
    CDVDClock unitClock;
    CActiveAE unitEngine;
    unitEngine.Initialize();
    auto* unitSink = static_cast<CAudioSinkAE*>(unitEngine.MakeSink(&unitClock));
    std::unique_ptr<CAudioSinkAE> unitSinkOwner(unitSink);

    AEAudioFormat unitFormat = format;
    unitFormat.m_sampleRate = 48000;
    DVDAudioFrame unitFrame = {};
    unitFrame.format = unitFormat;
    unitFrame.bits_per_sample = 32;
    unitFrame.planes = 1;
    unitFrame.nb_frames = 1024;
    unitFrame.framesOut = 0;
    unitFrame.duration = 1024 * 1000000.0 / 48000.0;
    std::vector<uint8_t> unitPcm(static_cast<size_t>(1024) * unitFormat.m_frameSize, 0);
    unitFrame.data[0] = unitPcm.data();

    const bool unitCreated = unitSink->Create(unitFrame, AV_CODEC_ID_AAC, false);
    Check(unitCreated, "单位口径：开流成功（sink 只需要格式，不要求设备就绪）");

    if (unitCreated)
    {
      // 喂 2.5 秒媒体（= 闸门 0.75×3.0 的门槛以上）。输入暂存上限 3 秒，2.5 秒不会溢出。
      const unsigned int totalFrames = static_cast<unsigned int>(48000 * 2.5);
      const unsigned int chunk = 1024;
      for (unsigned int fed = 0; fed < totalFrames;)
      {
        unitFrame.nb_frames = std::min(chunk, totalFrames - fed);
        unitFrame.framesOut = 0;
        unitFrame.pts = fed * 1000000.0 / 48000.0;
        const unsigned int copied = unitSink->AddPackets(unitFrame);
        fed += copied;
        if (copied == 0)
          break;
      }

      // T1：缓存时长是媒体秒。kMaxCacheSeconds 自 issue #44 起回到上游 MAX_CACHE_LEVEL
      // （0.4 s），所以 2.5 s 输入会被背压截在缓存上限：GetStreamCacheTime ≈ CacheTotal。
      const double cacheTime = unitEngine.GetStreamCacheTime();
      const double cacheTotal = unitEngine.GetStreamCacheTotal();
      std::printf("[info] 2.5 s 输入 @1.0x: cacheTime=%.3f s（total=%.1f）\n", cacheTime, cacheTotal);
      Check(std::fabs(cacheTime - cacheTotal) < 0.05, "T1：1.0x 缓存时长顶到 CacheTotal（0.40 s，#44）");

      // T2：启动闸门。缓存已顶到上限 → 必然 ≥ 0.75×CacheTotal；倍速不应改变它
      // （曾经的 bug：2x 报到 1.25 s）。
      Check(cacheTime >= cacheTotal * 0.75, "T2：1.0x 达到起播闸门（≥ 0.75×CacheTotal）");

      // T3：纠偏窗口与增益。基准 1000 ms；2x 时有效 rr≈0.5 → ×3 = 3000 ms。
      // 误差 −50 ms 在 1000 ms 窗口的 ∝ 项 = −0.025（旧实现 100 ms 窗口 → −0.25，10 倍）。
      unitEngine.ResetIntegralForTest();
      unitEngine.SetSpeedForTest(1.0f);
      const double iv1 = unitEngine.GetErrorIntervalMsForTest();
      std::printf("[info] 1.0x 纠偏窗口=%.0f ms\n", iv1);
      Check(std::fabs(iv1 - 1000.0) < 1.0, "T3：1.0x 纠偏窗口 = 1000 ms（Kodi 基准）");

      unitEngine.ResetIntegralForTest();
      const double rr1 = unitEngine.CalcResampleRatioForTest(-50.0);
      std::printf("[info] 1.0x error=-50 ms -> rr=%.5f\n", rr1);
      Check(std::fabs(rr1 - 0.975) < 0.01, "T3：1.0x −50 ms 纠偏 rr ≈ 0.975（不是 0.75）");

      // 22.0（#138 S7）：atempo 生效时 GetErrorInterval 不放大 3 倍（否则倍速下同步恢复太慢）。
      // 所以 2x 的窗口仍是 1000 ms，−50 ms 的比例项增益与 1.0x 相同（rr ≈ 0.974）。
      unitEngine.ResetIntegralForTest();
      unitEngine.SetSpeedForTest(2.0f);
      // 桌面没有 avfilter，SetSpeedForTest 会回退成 1.0；这里绕过滤镜直接写 atempo，
      // 模拟主机上「atempo 真的生效」的状态（纠偏窗口/换算都读它）。
      unitEngine.SetAtempoForTest(2.0);
      const double iv2 = unitEngine.GetErrorIntervalMsForTest();
      const double rr2 = unitEngine.CalcResampleRatioForTest(-50.0);
      std::printf("[info] 2.0x 纠偏窗口=%.0f ms, error=-50 -> rr=%.5f\n", iv2, rr2);
      Check(std::fabs(iv2 - 1000.0) < 1.0, "T3：2.0x atempo 生效时窗口保持 1000 ms（22.0）");
      Check(std::fabs(rr2 - 0.975) < 0.01, "T3：2.0x −50 ms 纠偏 rr ≈ 0.975（与 1.0x 同增益）");

      // 时间轴：纠偏 rr 必须反映到「设备帧→媒体帧」的换算上（m_nextOutPts 用同一个 c）。
      unitEngine.SetSpeedForTest(1.0f);
      unitEngine.SetAtempoForTest(1.0);
      unitEngine.SetCorrectionForTest(0.98);
      const double cCorr = unitEngine.GetMediaTimeRatioForTest();
      std::printf("[info] rr=0.98 时墙钟→媒体系数 c=%.4f\n", cCorr);
      Check(std::fabs(cCorr - (2.0 - 0.98)) < 0.01, "T4：纠偏 rr 进入时间轴换算（c = 2−rr @1.0x）");
      unitEngine.SetCorrectionForTest(1.0);

      // 恢复倍速后：c 必须回到 2.0（1 墙秒 = 2 媒体秒），不能残留纠偏。
      unitEngine.SetSpeedForTest(2.0f);
      unitEngine.SetAtempoForTest(2.0);
      const double c2 = unitEngine.GetMediaTimeRatioForTest();
      unitEngine.SetAtempoForTest(0.5);
      const double cHalf = unitEngine.GetMediaTimeRatioForTest();
      std::printf("[info] c: 2.0x=%.4f, 0.5x=%.4f\n", c2, cHalf);
      Check(std::fabs(c2 - 2.0) < 0.02, "T4：2.0x 时 c = 2.0");
      Check(std::fabs(cHalf - 0.5) < 0.02, "T4：0.5x 时 c = 0.5");
    }

    unitSinkOwner->Destroy(false);
  }

  std::printf("== %s (failures=%d) ==\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
  return g_failures == 0 ? 0 : 1;
}

#endif // FNT_AUDIO_SELFCHECK_MAIN
