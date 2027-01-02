// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/AudioEngine/Engines/ActiveAE/ActiveAE.{h,cpp} 与
// ActiveAEStream.{h,cpp}（GPL-2.0-or-later），归类 b（大幅剪裁的「单流」引擎）。
#pragma once

// B 方案：单流、无混音的简化 AE（PCM 与 RAW 直通两条路径）。
// 2.1.0（#142）按上游 22.0 接回直通：RAW（IEC61937）→ CAESinkWASAPI，携带 CAEBitstreamPacker 打包与
// SyncStream 直通分支；PCM 仍走 CAESinkXAudio。MODE_TRANSCODE（EAC3 转码）上游默认关，本仓不启用
// （AEEncoderFFmpeg 已移植备用）。
//
// 与上游逐项一致的部分：
//   · A/V 误差 = playingPts − clock，其中 playingPts = buf.timestamp − delay（ActiveAE.cpp:1974-1982）
//   · SyncStream 状态机 SYNC_START→MUTE→ADJUST→INSYNC（:2372-2563）与 30ms/100ms 阈值
//   · 垫静音/跳帧（:2440-2519）；RAW 直通按整包 pause/丢包（:2650-2733）
//   · CalcResampleRatio（ActiveAEStream.cpp:179-205）+ SetRR → swr_set_compensation；atempo（AETempoFilter）
//   · 直通判据 SupportsRaw / SupportsFormat（:3034-3068 / ActiveAESink.cpp:100-160）
// 剪掉：多流混音、sounds、音量淡入淡出、限幅器、MODE_TRANSCODE、
//       多设备切换/完整设备枚举（只按流格式在 XAudio2 / WASAPI 之间选 sink）。
//
// 时钟关系：主时钟是 IClock（CDVDClock），AE 只读它，sink 只提供延迟。

#include "kodi/audio/AEDeviceInfo.h"
#include "kodi/audio/AEResampler.h"
#include "kodi/audio/AETempoFilter.h"
#include "kodi/contracts/Audio.h"
#include "kodi/contracts/Clock.h"
#include "kodi/platform/CriticalSection.h"
#include "kodi/platform/Event.h"
#include "kodi/platform/Thread.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

class CAESinkXAudio;
class CAESinkWASAPI;
class CAEBitstreamPacker;

// 一帧待输出的 PCM（对应 Kodi CSampleBuffer 的最小子集）
struct CSampleBuffer
{
  std::vector<uint8_t> data;
  unsigned int frames{0};  // 本缓冲总帧数
  unsigned int offset{0};  // 已经送给 sink 的帧数
  int64_t timestamp{0};    // µs（DVD_TIME_BASE），0 = 未知
  // #142 S4c（RAW 直通）：静音/延迟突发（上游 CSampleBuffer::pkt->pause_burst_ms）；
  // Process 送 sink 前经 m_packer->PackPause 打成 IEC61937 包
  bool rawPause{false};
  double rawPauseMs{0.0};
};

// #142 S4c：RAW 直通输入包（一个压缩帧 = 一份；字节数 = m_inFormat 的 frames，frameSize=1）
struct CRawPacket
{
  std::vector<uint8_t> data;
  double ptsUs{0.0};
};

// 同步状态快照（Kodi CAESyncInfo 的内部字段；契约里的 CAESyncInfo 只有枚举）
struct CAESyncStatus
{
  int state{0}; // CAESyncInfo::AESyncState
  double error{0.0};      // ms
  unsigned int errorTime{0};
  double rr{1.0};         // 重采样比（1.0 = 不纠偏）
  double delay{0.0};      // s
  double tempo{1.0};      // atempo 变速比（1.0 = 原速；倍速播放时 = 时钟速度）
};

// 对应 Kodi ActiveAEStream.h:25-95 的 CSyncError：按时间窗口对误差取平均
class CSyncError
{
public:
  void Add(double error)
  {
    m_buffer += error;
    m_count++;
  }

  void Flush(std::chrono::milliseconds interval = std::chrono::milliseconds(100))
  {
    m_buffer = 0.0;
    m_lastError = 0.0;
    m_count = 0;
    m_start = std::chrono::steady_clock::now();
    m_timer = m_start + interval;
  }

  void SetErrorInterval(std::chrono::milliseconds interval = std::chrono::milliseconds(100))
  {
    m_buffer = 0.0;
    m_count = 0;
    m_start = std::chrono::steady_clock::now();
    m_timer = m_start + interval;
  }

  bool Get(double& error, std::chrono::milliseconds interval = std::chrono::milliseconds(100))
  {
    if (std::chrono::steady_clock::now() >= m_timer)
    {
      error = Get();
      Flush(interval);
      m_lastError = error;
      return true;
    }

    error = m_lastError;
    return false;
  }

  double GetLastError() const { return m_lastError; }

  // 22.0（ActiveAEStream.h:69-77）：本轮窗口还没到点时的当前平均误差。
  // SyncStream 用它判断「还在取平均、但已注定不会被跳掉的样本」是否应继续保持可闻。
  bool GetSoFar(double& error) const
  {
    if (m_count == 0)
      return false;

    error = Get();
    return true;
  }

  // Kodi `CSyncError::GetLastError(unsigned int& time)`（ActiveAEStream.h:69-73）：
  // time 输出本轮误差窗口的起点（m_timer 的设定时刻）。CAudioSinkAE 靠「值变了」判断有新误差，
  // 变了才把 error/rr 写进 sink（AudioSinkAE.cpp:98-108）。
  // 移植时漏了这个字段（恒 0），rr 永远传不出引擎，倍速/纠偏都不生效。
  double GetLastError(unsigned int& time) const
  {
    // Kodi 用 m_timer.GetStartTime()，起点每次 Flush / SetErrorInterval 都会刷新。
    time = static_cast<unsigned int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(m_start.time_since_epoch()).count());
    return m_lastError;
  }

  void Correction(double correction) { m_buffer += correction; }

  // 直接写「上报给 sink 的最近一次误差」（GetLastError 的返回值）。
  // 22.0 late-start 移交路径用：上游在 Flush 后调 Correction(error)（它的 Correction 是
  // m_lastError += correction），本工程 Correction 改的是当前窗口累计 m_buffer（见 SetStreamSyncAdjust
  // 注释），此处用 SetLastError 达到同一效果，不动既有纠偏语义。
  void SetLastError(double error) { m_lastError = error; }

private:
  double Get() const { return m_count > 0 ? m_buffer / m_count : 0.0; }

  double m_buffer{0.0};
  double m_lastError{0.0};
  int m_count{0};
  std::chrono::steady_clock::time_point m_start{std::chrono::steady_clock::now()};
  std::chrono::steady_clock::time_point m_timer{std::chrono::steady_clock::now()};
};

// 自测/诊断用的引擎计数（Kodi 里这些数字散在 CEngineStats 与日志里）
struct CAEStats
{
  int64_t silenceFrames{0}; // SyncStream 垫静音的帧数
  int64_t skippedFrames{0}; // SyncStream 跳帧的帧数
  int underruns{0};         // 想送 sink 但没有空间/没数据的次数
  int syncAdjustEntered{0}; // 进入 SYNC_ADJUST 的次数
  double lastError{0.0};    // 最近一次平均误差（ms）
};

class CActiveAE : public CThread, public IAudioEngine
{
public:
  CActiveAE();
  ~CActiveAE() override;

  // --- IAudioEngine
  bool Initialize() override;
  void Shutdown() override;
  bool IsSuspended() override;
  IAudioSink* MakeSink(IClock* clock) override;
  void KeepConfiguration(unsigned int millis) override;

  // --- 单流接口（对应 IAEStream 的子集，由 CAudioSinkAE 调用）
  bool OpenStream(const AEAudioFormat& inputFormat);
  void CloseStream();
  unsigned int AddData(const uint8_t* const* data,
                       unsigned int offset,
                       unsigned int frames,
                       double ptsUs);
  void FlushStream();
  void DrainStream();
  void SetStreamPaused(bool paused);
  // 用户选的倍速（1.0 = 原速）。atempo 只跟它走，纠偏（rr）只给 swr。
  // Kodi 没有这个入口，它把 1/clockspeed 混在 rr 里传；本工程显式拆开，
  // 否则 seek 后的纠偏会被当成倍速（实测 2.0x → 2.5x、seek 后 → 0.47x）。
  void SetStreamSpeed(float speed);
  void SetResampleMode(int mode);
  void SetStreamVolume(float volume);
  void SetStreamAmplification(float amplification);
  void SetStreamSyncAdjust(double adjustMs);

  double GetStreamDelay();     // s：sink 延迟 + 本引擎内部缓冲
  double GetStreamCacheTime(); // s
  double GetStreamCacheTotal();// s
  double GetStreamMaxDelay();  // s
  CAESyncStatus GetStreamSyncStatus();
  bool IsStreamDrained();
  bool IsStreamOpen() const { return m_open; }

  // sink 只在引擎线程里操作：XAudio2 的 voice 有线程亲和性，Kodi 也是单开 sink 线程；
  // 我们把它并进引擎线程（B 方案），所以建/停/暂停/取延迟全由 Process() 执行，
  // 其它线程只改标志位、只读缓存下来的延迟值。
  CAEStats GetEngineStats();
  // 自测/诊断用：设备已播帧数（0 = sink 未就绪）
  int64_t GetSinkPlayedFrames();

  // 自测用：在 sink 建 voice 之前指定「设备声道数」（模拟立体声设备）。
  // 生产路径不会调用（sink 自己按设备默认声道数协商）。
  void SetSinkDeviceChannelsForTest(int channels);

  // 自测用（#144 评审补测）：替换 CreateSinkFor 的产物（假 sink），用于 RAW 端到端假 sink 用例
  // （OpenStream(RAW) → AddData → ProduceOutput → Process → sink）。生产路径不调用。
  void SetSinkFactoryForTest(
      std::function<std::unique_ptr<IAudioDeviceSink>(const AEAudioFormat&)> factory);

  // 自测用：sink 是否已建好（sink 由引擎线程初始化，调用方不能假设 OpenStream 后立刻可用）
  bool IsSinkReady() const { return m_sinkReady; }

  // #142（22.0 ActiveAE.cpp:3034-3073）：CAudioSinkAE::GetPassthroughStreamType 问「该直通格式能不能开」。
  // 判据 = 全局直通档位（官方三档）+ 该类型允许（m_settings）+ WASAPI 设备能力
  // （CAESinkWASAPI::EnumerateDevicesEx 缓存；仅「自动」档查）。
  bool SupportsRaw(AEAudioFormat& format);
  bool UsesDtsCoreFallback();

  // #142 S5：官方「音频直通」三档（对齐官方 `PlayerAudioPassSwitchModel`）：
  //   0 = 关闭（默认） / 1 = 自动（按设备能力探测） / 2 = 强制开启（跳过设备能力探测，
  //   sink 打开失败由播放器回退 PCM）。
  // 进程级全局设置（与 CAESinkXAudio::SetPreferredChannels 同模式：桥写、引擎读）；
  // 本仓同一时刻只有一个播放器实例，不需要 Kodi 的 CSettings 全局框架。
  static void SetGlobalPassthroughMode(int mode);
  static int GetGlobalPassthroughMode();
  // #142 S5：RAW sink 打开失败的上报（播放器取走后回退 PCM，官方 1206 fallback 等价）。
  bool ConsumePassthroughFailure();

protected:
  void Process() override;

  bool ProduceOutput();
  void UpdateSyncError();
  void WarnLargeError(double error);
  CSampleBuffer* SyncStream();
  // rr 是有效重采样比（Kodi `CActiveAEStreamBuffers::GetRR` 的语义：swrRR / tempo）。
  // 实际怎么分给 swr 与 atempo 由 ApplyResampleRatio 决定。
  void SetRR(double rr) { ApplyResampleRatio(rr); }
  double GetRR() const { return m_resampleRatio; }
  double CalcResampleRatio(double error);
  // 纠偏 rr（SyncStream 算出的误差补偿）→ 全部交给 swr。
  // 倍速不经过这里：它由 SetStreamSpeed 记录、UpdateAtempo 施加到 atempo。
  void ApplyResampleRatio(double rr);
  // 按用户选的倍速（m_nominalSpeed）设置 atempo；只在倍速变化时重建滤镜。
  void UpdateAtempo();

public:
  // 自测用：纠偏 rr → swr 的直通（倍速不参与），返回 swrRR。
  double SplitRRForTest(double rr)
  {
    ApplyResampleRatio(rr);
    return m_swrRR;
  }

  // 自测用：设置用户倍速并立即让 atempo 跟上，返回 (atempo, 是否真的施加了滤镜)。
  // 「倍速被算两次」那类错误（2x 变 4x / seek 后 0.47x）在这里能离线捕获。
  // 第二项表示 atempo 真的生效：对象存在不等于滤镜可用，桌面自测的 avfilter 是 stub，
  // SetTempo 会失败并走回退。
  std::pair<double, bool> SetSpeedForTest(float speed)
  {
    m_nominalSpeed = speed;
    UpdateAtempo();
    return {m_atempo, std::fabs(m_atempo - 1.0) > 1e-4};
  }

  // 自测用：单位口径（墙钟/媒体/设备帧的换算）与纠偏窗口的只读观察口。
  // 不启动引擎线程、不加锁，调用方必须先停喂（自测在 OpenStream 后直接调）。
  void SetCorrectionForTest(double rr) { ApplyResampleRatio(rr); }
  double GetMediaTimeRatioForTest() const { return MediaTimeRatio(); }
  double GetCacheTimeForTest() const { return GetStreamBufferedTime(); }
  double GetCacheTotalForTest() { return GetStreamCacheTotal(); }
  double GetQueueAheadForTest() { return GetQueueAheadOfFront(); }
  double GetErrorIntervalMsForTest() { return static_cast<double>(GetErrorInterval().count()); }
  double GetEffectiveRRForTest() const
  {
    return m_resampleRatio / (m_atempo > 0.01 ? m_atempo : 1.0);
  }
  double CalcResampleRatioForTest(double error) { return CalcResampleRatio(error); }
  void ResetIntegralForTest() { m_resampleIntegral = 0.0; }
  // 自测用：直接写 m_atempo（桌面不链 avfilter，SetSpeedForTest 会回退到 1.0）。
  // 用来模拟主机上「atempo 真的生效」时的换算与纠偏窗口。
  void SetAtempoForTest(double tempo) { m_atempo = tempo; }

protected:
  std::chrono::milliseconds GetErrorInterval();
  // #142 S4b：按输出格式选 sink（RAW → WASAPI；PCM → XAudio2）
  std::unique_ptr<IAudioDeviceSink> CreateSinkFor(const AEAudioFormat& format);
  CAESinkXAudio* XAudioSink(); // 自测/诊断钩子用；当前 sink 不是 XAudio 时返回 nullptr
  // 上游 ActiveAESink::SupportsFormat(device, format)：设备能力表判断（#142 S4b）
  bool SupportsFormat(const std::string& device, AEAudioFormat& format);
  // 上游 ActiveAE.cpp:2556-2560：RAW 且 TrueHD 直通（SyncStream 的时钟跟随判定用）
  bool IsTrueHDPassthrough() const;
  double GetStreamBufferedTime() const; // s：输出 FIFO + 输入暂存 + 重采样器内部（队尾之前的所有音频）
  // 墙钟 → 媒体时间的换算系数（= 用户倍速）。延迟必须按媒体时间报告给播放器。
  double MediaTimeRatio() const;
  // 引擎算 A/V 误差时用的延迟：只有队首输出缓冲之前的量（sink 里已提交的 + 输出 FIFO），
  // 不含输入暂存与重采样器内部——那些是队首之后的数据。对应 Kodi RunStages 用的
  // CEngineStats::GetDelay(status)（不带 stream 的重载），而 CAudioSinkAE 用的是带 stream 的重载。
  double GetQueueAheadOfFront() const;
  void ResetPipeline();

  // #142 S4b：PCM（XAudio2）/ 直通（WASAPI）两套 sink，按流格式在 OpenStream 选择
  std::unique_ptr<IAudioDeviceSink> m_sink;
  // #144（评审 P2-4）：OpenStream 选好的新 sink 先放这里，由引擎线程在 Process() 里完成
  // 「旧 sink 收尾 → 新 sink 接管 → Initialize」。sink 的 Deinitialize/销毁不能在调用方线程做
  // （XAudio2 voice 线程亲和性 / CoUninitialize 线程约束，见 CloseStream 注释）。
  std::unique_ptr<IAudioDeviceSink> m_pendingSink;
  // 自测用（#144）：非空时 CreateSinkFor 改用它（假 sink 注入；生产为 null）
  std::function<std::unique_ptr<IAudioDeviceSink>(const AEAudioFormat&)> m_sinkFactoryForTest;
  IClock* m_clock{nullptr};

  // ---- #142 S4c：RAW（直通）路径 ----
  bool m_rawMode{false};          // 当前流是 AE_FMT_RAW（直通）
  bool m_needIecPack{true};       // RAW 是否由引擎打 IEC61937 包（本仓 WASAPI 设备 m_wantsIECPassthrough=true）
  std::unique_ptr<CAEBitstreamPacker> m_packer;
  std::deque<CRawPacket> m_rawQueue;
  double m_rawQueuedMs{0.0};      // m_rawQueue 的总时长（ms，按 CAEStreamInfo::GetDuration）

  // 音频输出设置（上游 CSettings 的直通子集；开/关由 SetGlobalPassthroughMode 三档控制）
  struct AudioOutSettings
  {
    bool ac3passthrough{true};
    bool eac3passthrough{true};
    bool dtspassthrough{true};
    bool truehdpassthrough{true};
    bool dtshdpassthrough{true};
    bool usesdtscorefallback{true}; // audiooutput.usesdtscorefallback（Kodi 默认 true）
    std::string passthroughdevice{"default"};
  };
  AudioOutSettings m_settings;
  // WASAPI 设备能力缓存（SupportsFormat 用；首次 SupportsRaw 成功进入时才枚举，避免无谓的 WinRT/COM 探测）
  bool m_wasapiDevicesEnumerated{false};
  AEDeviceInfoList m_wasapiDevices;

  AEAudioFormat m_inFormat;
  AEAudioFormat m_outFormat;
  // #144（第三轮评审 P1）：最后一次交给 sink 的「请求格式」（上游 CActiveAESink::m_requestedFormat
  // 的等价物）。sink 会把传入的 AEAudioFormat& 原地回填成链路格式：CAESinkWASAPI::InitializeExclusive
  // 对直通会把 m_dataFormat 改成 AE_FMT_S16NE 并改写 sampleRate/frameSize/channelLayout，且改写发生
  // 在 AudioClientInitialize 之前（失败返回时调用方入参也已被改写）。m_outFormat 保存回填后的结果；
  // 重建 sink（Flush / 错误重建）必须以本成员为入口重新发起请求，不能拿被回填过的 m_outFormat，
  // 否则直通会被当作 PCM 打开（IEC 字节灌进 PCM 流），RAW 判据（失败回退 / 错误阈值）也会失效。
  AEAudioFormat m_sinkRequestFormat;
  std::unique_ptr<CAEResampler> m_resampler;

  // 倍速（保持音调）：时钟速度偏离 1 超过 1% 时，变速交给 atempo 滤镜，swr 驻 1.0 只做纠偏。
  // 规则照 `CActiveAEStreamBuffers::SetRR`（ActiveAEStream.cpp:718-731）：
  //   |rr−1| < atempoThreshold → swr 承担 rr，atempo 直通；
  //   否则                     → swr 驻 1.0，atempo 承担 1/rr。
  // rr 有两个来源：① 时钟速度（倍速，大偏差）；② SyncStream 的纠偏（千分级小偏差）。
  // 上游用同一个 rr 通道表达两者，靠阈值分流；我们保持同一条规则，只是把倍速
  // 显式地乘进 rr（上游的 CDVDClock::GetClockSpeed 已含倍速，CalcResampleRatio 的
  // 1/clockspeed 项就是它）。
  std::unique_ptr<CAETempoFilter> m_tempoFilter;
  double m_atempo = 1.0;   // 当前 atempo（1.0 = 直通）
  std::atomic<float> m_nominalSpeed{1.0f};  // 用户选的倍速（atempo 的唯一来源）
  double m_swrRR = 1.0;    // 实际喂给 swr 的补偿比（|rr−1|<1% 时等于 rr，否则恒 1.0）
  double m_lastLoggedRR = -1.0;  // 日志去重：只在有效 rr 变化时打一条

  // 输入暂存：AddData 拷进来，引擎线程消费
  std::vector<uint8_t> m_inData; // 交织 PCM
  unsigned int m_inFrames{0};
  std::atomic<int64_t> m_nextOutPts{0}; // 下一个输出块的 pts（µs）

  bool m_needPtsBase{true};             // flush / 开流后：下一块数据的 pts 无条件作为时间轴基准

  std::deque<CSampleBuffer> m_outFifo;
  CSampleBuffer m_silence; // SyncStream 垫静音复用

  mutable CCriticalSection m_critSection;

  std::atomic<bool> m_open{false};
  std::atomic<bool> m_passthroughFailed{false}; // #142 S5：RAW sink Initialize 失败（等播放器取走）
  std::atomic<bool> m_paused{true};
  std::atomic<bool> m_draining{false};
  std::atomic<bool> m_drained{false};
  std::atomic<bool> m_dataAvailable{false};

  // 同步状态机（Kodi ActiveAEStream 的成员）
  int m_syncState{CAESyncInfo::SYNC_OFF};
  int m_resampleMode{0};
  double m_resampleRatio{1.0};
  double m_resampleIntegral{0.0};
  double m_lastSyncError{0.0};
  double m_clockSpeed{1.0};
  std::chrono::milliseconds m_errorInterval{1000};
  CSyncError m_syncError;
  // 22.0（ActiveAEStream.h:259-260）：晚起步的音频已交给播放器时钟后置位；
  // 下一次平均误差只在被明确处理后才重新生效（见 SyncStream 的 lateStartHandedOver 分支）。
  bool m_lateStartHandedOver{false};

  float m_volume{1.0f};
  float m_amplification{1.0f};
  double m_syncAdjustMs{0.0}; // CAudioSinkAE::SetSyncErrorCorrection 的累计修正

  int64_t m_framesSubmitted{0};

  CEvent m_dataEvent; // AddData / 暂停切换时唤醒引擎线程
  // sink 生命周期（只在引擎线程里动手）
  std::atomic<bool> m_sinkNeedsInit{false};
  // #144（评审 P1-2）：AddPackets 返回错误（copied > 请求帧数，如 WASAPI 的 INT_MAX）的连续次数。
  // 上游 ActiveAESink.cpp:1167-1177 的 `written > maxFrames` → m_extError 的等价物：
  // 每次错误丢弃当前输出包并重建 sink；连续失败达上限时直通上报失败（播放器回退 PCM）。
  unsigned int m_sinkErrorCount{0};
  // sink 的 voice 只能在引擎线程销毁（线程亲和性 + CoUninitialize 必须回同一线程）。
  // CloseStream 由播放线程调用，所以只置标志，由 Process() 真正 Deinitialize。
  std::atomic<bool> m_sinkNeedsDeinit{false};
  std::atomic<bool> m_sinkReady{false};
  std::atomic<bool> m_sinkWantPaused{true};
  std::atomic<bool> m_sinkActuallyPaused{true};
  double m_sinkDelay{0.0};       // 引擎线程每轮更新（s）
  double m_sinkCacheTotal{0.0};  // sink 能缓多久（s）
  double m_sinkLatency{0.0};     // sink 输出延迟（s）
  std::string m_device;

  CAEStats m_stats;
  std::chrono::steady_clock::time_point m_lastErrorWarn{};
  std::chrono::steady_clock::time_point m_lastStatusLog{};
};
