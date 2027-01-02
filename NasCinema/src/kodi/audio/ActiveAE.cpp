// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/AudioEngine/Engines/ActiveAE/ActiveAE.cpp 与 ActiveAEStream.cpp
// （GPL-2.0-or-later）。
// 22.0rc2 对齐（#138 S7，对应 ActiveAE.cpp / ActiveAEStream.cpp 上游 diff）：
//   · SyncStream：晚起步音频（无重采样、误差 -500..0ms）不静音/不跳帧，直接回 INSYNC 并把误差
//     立即交给播放器时钟（m_lateStartHandedOver + 平均误差丢弃 + GetSoFar 可闻判定）
//   · CalcResampleRatio：积分项限幅 ±0.04
//   · GetErrorInterval：atempo 生效时不放大 3 倍
//   · ResetPipeline（Flush）：清 m_resampleIntegral 与 m_errorInterval
// 未移植：设备切换/低延迟模式（lowLatencyMode ≈ 目标水位 ramp-up）/混音子电平 sublevel 等 ——
// 本引擎是单流固定 sink 的精简版（见 ActiveAE.h 头注释）。#142 起已移植直通数据路径（IEC61937 打包 +
// WASAPI 直通 sink）；未移植的转码路径是上游 audiooutput.ac3transcode（MODE_TRANSCODE / AEEncoderFFmpeg，
// 上游默认关，本仓不启用）。

#include "kodi/audio/ActiveAE.h"

#include "kodi/audio/AEBitstreamPacker.h"
#include "kodi/audio/AESinkWASAPI.h"
#include "kodi/audio/AESinkXAudio.h"
#include "kodi/audio/AudioFormatCheck.h"
#include "kodi/audio/AudioSinkAE.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/MathUtils.h"
#include "kodi/platform/TimeUtils.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

using namespace std::chrono_literals;

namespace
{
// 对应上游 MAX_CACHE_LEVEL（ActiveAE.cpp:36）。这个数同时决定「起播要攒多少音频」：
// CVideoPlayerAudio 的起播闸门是 cachetime >= cacheTotal * 0.75，所以 0.4 秒对应
// 0.3 秒门槛。写成 3.0 会让门槛变成 2.25 秒——从接近片尾的位置续播时永远攒不满，
// 音频线程不发 PLAYER_STARTED，视频线程就永久停在 SYNC_WAITSYNC 的 showVideo=0 上。
constexpr double kMaxCacheSeconds = 0.4;
// 对应上游 MAX_WATER_LEVEL。上游 GetMaxDelay 是 MAX_CACHE_LEVEL + MAX_WATER_LEVEL +
// sink 缓存；起播闸门只看 cacheTotal，水位不能混进来，否则门槛再被抬高一倍。
constexpr double kMaxWaterSeconds = 0.2;
constexpr size_t kMaxOutBuffers = 10;    // 输出 FIFO 上限（10 × 20ms = 200ms）
// #144（评审 P1-2）：sink AddPackets 连续返回错误（copied > 请求帧数，如 WASAPI 的 INT_MAX）时
// 丢弃该包并重建 sink；达到该次数仍失败则直通上报失败（回退 PCM）。上游 ActiveAESink 的
// m_extError 同样是「失败即弃用当前输出、由引擎重建 sink」，这里补上次数上限避免无限重试。
constexpr unsigned int kMaxSinkReopenRetries = 4;
} // namespace

CActiveAE::CActiveAE() : CThread("ActiveAE")
{
  m_silence.data.resize(0);
}

CActiveAE::~CActiveAE()
{
  Shutdown();
}

bool CActiveAE::Initialize()
{
  if (IsRunning())
    return true;

  CLog::LogF(LOGINFO, "CActiveAE::Initialize");
  return true;
}

void CActiveAE::Shutdown()
{
  if (IsRunning())
  {
    m_bStop = true;
    StopThread();
  }

  CloseStream();

  // #144（评审 P2-4）：引擎已停（StopThread 在上面），这里直接收尾是既有约定。
  m_pendingSink.reset();
  if (m_sink)
  {
    m_sink->Deinitialize();
    m_sink.reset();
  }
}

bool CActiveAE::IsSuspended()
{
  return false; // 不做挂起（UWP 焦点切换由 App 决定是否 Pause）
}

void CActiveAE::KeepConfiguration(unsigned int /*millis*/)
{
  // 没有 sink 重配置/设备切换逻辑（单设备），保留空实现以对齐接口
}

IAudioSink* CActiveAE::MakeSink(IClock* clock)
{
  // 与 Kodi 的 IAE::MakeStream 同位：AE 造流，并把「往哪读时钟」交给它
  m_clock = clock;
  if (!m_sink)
    m_sink = std::make_unique<CAESinkXAudio>();
  return new CAudioSinkAE(*this, clock);
}

bool CActiveAE::OpenStream(const AEAudioFormat& inputFormat)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  // 先做格式硬校验：非法格式（AE_FMT_INVALID / 0 声道 / 0 采样率 / 声道数超出 m_channels 容量）
  // 一律拒绝打开。Kodi 的行为是 `CDVDAudio::Create` 失败后无音频继续播视频，
  // 这里在进 swr / XAudio2 之前就挡住，避免把非法值算进 frameSize。
  // 原先非 FLOAT/DOUBLE 一律按 2 字节推 frameSize，等于给 AE_FMT_INVALID「发明」了
  // 一个每帧字节数，正是崩溃链的前半段。
  if (!KodiAudio::IsValidAudioFormat(inputFormat))
  {
    CLog::LogF(LOGERROR,
               "CActiveAE::OpenStream - invalid audio format (dataFormat={}, {} Hz, {} ch) — "
               "rejecting stream, continue video without audio",
               static_cast<int>(inputFormat.m_dataFormat), inputFormat.m_sampleRate,
               inputFormat.m_channelLayout.Count());
    m_open = false;
    return false;
  }

  m_inFormat = inputFormat;
  m_inFormat.m_frames = 0;
  if (m_inFormat.m_frameSize == 0)
  {
    m_inFormat.m_frameSize =
        m_inFormat.m_channelLayout.Count() * KodiAudio::BytesPerSample(m_inFormat.m_dataFormat);
  }

  // #142 S4c：RAW（直通）分支——上游 ActiveAE::ApplySettingsToFormat 的 MODE_RAW（ActiveAE.cpp:1807-1813）
  // 不做 PCM 重采样/atempo，格式随输入走；IEC61937 打包在 ProduceOutput 前按上游 ActiveAESink 做。
  m_rawMode = (m_inFormat.m_dataFormat == AE_FMT_RAW);
  m_outFormat = m_inFormat;
  if (!m_rawMode)
  {
    // sink 侧格式：48 kHz / float / 与片源相同声道数。
    // sink 不在这里初始化：XAudio2 的 voice 有线程亲和性，所有 sink 调用都在
    // Process()（引擎线程）里做（见头文件 m_sinkNeedsInit 的说明）。
    m_outFormat.m_dataFormat = AE_FMT_FLOAT;
    m_outFormat.m_sampleRate = 48000;
    m_outFormat.m_frames = static_cast<unsigned int>(m_outFormat.m_sampleRate * 0.02); // 20 ms，与 sink 一致
    m_outFormat.m_frameSize =
        m_outFormat.m_channelLayout.Count() * 4; // float
  }

  // #142 S4b：按输出格式选 sink（RAW 直通 → WASAPI；PCM → XAudio2）。
  // #144（评审 P2-4）：不在调用方线程拆/装旧 sink —— 旧 sink 的 Deinitialize/销毁与新 sink 的
  // 接管/Initialize 全部交给 Process（引擎线程），与 CloseStream 的线程亲和性约定一致
  // （XAudio2 voice 亲和性 / CoUninitialize 必须回原线程；在调用方线程 Deinit 曾触发 0xC0000005）。
  m_pendingSink = CreateSinkFor(m_outFormat);
  m_sinkReady = false;

  if (m_rawMode)
  {
    // 上游 CActiveAESink::OpenSink（ActiveAESink.cpp:929-945）：直通且设备要 IEC 封装时建打包器，
    // 并把「送 sink 的格式」改成 IEC61937 链路参数（GetOutputRate/GetOutputChannelMap）。
    // 本仓直通只走 WASAPI（CAESinkWASAPI 枚举出的设备恒 m_wantsIECPassthrough=true）。
    m_needIecPack = true;
    m_packer = std::make_unique<CAEBitstreamPacker>();
    m_outFormat.m_sampleRate = CAEBitstreamPacker::GetOutputRate(m_inFormat.m_streamInfo);
    m_outFormat.m_channelLayout = CAEBitstreamPacker::GetOutputChannelMap(m_inFormat.m_streamInfo);

    m_resampler.reset();
    m_tempoFilter.reset();
    m_atempo = 1.0;
    m_rawQueue.clear();
    m_rawQueuedMs = 0.0;
  }
  else
  {
    m_resampler = std::make_unique<CAEResampler>();
    if (!m_resampler->Init(m_inFormat, m_outFormat))
    {
      CLog::LogF(LOGERROR, "CActiveAE::OpenStream - resampler init failed");
      m_resampler.reset();
      return false;
    }

    // 倍速滤镜：输入/输出格式都用输出格式（48 kHz float 交织）——重采样已经由 swr
    // 在前级做完，atempo 只需要在同格式上变速。Kodi 的 atempo 缓冲池也建在 outputFormat 上
    // （`CActiveAEStreamBuffers` 的 `m_atempoBuffers(std::make_unique<CAEBufferPoolAtempo>(outputFormat))`）。
    m_tempoFilter = std::make_unique<CAETempoFilter>();
    if (!m_tempoFilter->Initialize(m_outFormat.m_dataFormat, m_outFormat.m_sampleRate,
                                   m_outFormat.m_channelLayout.Count()))
    {
      CLog::LogF(LOGWARNING, "CActiveAE::OpenStream - tempo filter 初始化失败，倍速将回退到 swr（会变调）");
      m_tempoFilter.reset();
    }
    m_atempo = 1.0;
  }

  // #144（第三轮评审 P1）：在 raw/pcm 的输出格式都定稿后记录「交给 sink 的请求格式」。
  // sink 初始化会原地回填 m_outFormat（WASAPI 直通甚至会把 m_dataFormat 改成 S16NE），
  // 重建时必须从这份未回填的请求格式重新发起（见成员注释与 Process 的 m_sinkNeedsInit 分支）。
  m_sinkRequestFormat = m_outFormat;

  ResetPipeline();

  m_syncState = CAESyncInfo::SYNC_OFF;
  m_resampleMode = 0;
  m_syncError.Flush(100ms);
  m_paused = true;
  m_draining = false;
  m_drained = false;
  m_passthroughFailed = false;
  m_sinkErrorCount = 0;
  m_open = true;
  m_sinkNeedsInit = true;
  m_sinkWantPaused = true;
  m_sinkActuallyPaused = true;

  if (!IsRunning())
    Create();

  CLog::LogF(LOGINFO, "CActiveAE::OpenStream - in {} Hz {} ch -> out {} Hz {} ch", 
             m_inFormat.m_sampleRate, m_inFormat.m_channelLayout.Count(), m_outFormat.m_sampleRate,
             m_outFormat.m_channelLayout.Count());
  return true;
}

void CActiveAE::CloseStream()
{
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);
    m_open = false;
    // 关流时必须同时清掉「待初始化」：否则引擎线程会在 CloseStream 之后把 sink 再建一次。
    // 主机日志实测：`Closing audio device` 之后又出现 `AESinkXAudio: initialized` +
    // `rebuilding resampler`，建出一个没人用的 voice。
    m_sinkNeedsInit = false;
    ResetPipeline();
    m_syncState = CAESyncInfo::SYNC_OFF;
    m_rawMode = false;
    m_packer.reset();
    m_passthroughFailed = false;
    m_sinkErrorCount = 0;
    // #144（评审 P2-4）：打开后还没被引擎线程接管的新 sink 直接丢弃（未 Initialize，无资源）；
    // 引擎线程看到 pendingSink 为空就不会再接管。
    m_pendingSink.reset();
  }

  // #144（第三轮评审 P2）：收尾不再以「打开状态（wasOpen）」为条件 —— 引擎运行期因 sink 失败
  // 自行把 m_open 置 false 时（init 失败 / 连续 INT_MAX 达阈值），旧 sink 里可能仍留着已初始化
  // 或部分初始化的资源，仍须交给引擎线程 Deinitialize 并复位 m_sinkReady。
  if (m_sink)
  {
    // XAudio2 的 voice 有线程亲和性，且 CoUninitialize 必须回到 CoInitialize 的那个线程：
    // 引擎线程还活着就交给它（置标志），否则（Shutdown 已 StopThread）在这里直接销毁。
    // 原实现无条件在调用方线程 Deinitialize，会与引擎线程的 AddPackets 竞争 → 0xC0000005
    // （自测长跑退出时必现；生产上「播着播着点返回」也走这条路径）。
    if (IsRunning() && !IsCurrentThread())
      m_sinkNeedsDeinit = true;
    else
      m_sink->Deinitialize();

    m_sinkReady = false;
  }
}

void CActiveAE::ResetPipeline()
{
  m_inData.clear();
  m_inFrames = 0;
  m_outFifo.clear();
  m_rawQueue.clear();
  m_rawQueuedMs = 0.0;
  if (m_packer)
    m_packer->Reset();
  m_nextOutPts = 0;
  m_needPtsBase = true; // seek/flush 之后时间轴由下一条数据重新建立（见 AddData）
  m_framesSubmitted = 0;
  m_drained = false;
  m_draining = false;
  if (m_resampler)
  {
    // 重建重采样器以清掉 swr 内部的历史样本（seek 后不能带着旧数据）
    m_resampler->UnInit();
    m_resampler->Init(m_inFormat, m_outFormat);
    m_resampler->SetRR(m_resampleRatio);
  }
  // atempo 也要清：滤镜内部有 WSOLA 重叠窗口，seek 后不能带着旧样本。
  // 关闭即丢弃内部积压（约一个窗口 ≈ 几十 ms），对 seek 场景可接受。
  if (m_tempoFilter) m_tempoFilter->SetTempo(1.0);
  m_atempo = 1.0;
  // 时间轴基准重建：有效 rr 与 swr 补偿都归 1（Kodi FlushStream 同样 SetRR(1.0)）。
  m_resampleRatio = 1.0;
  m_swrRR = 1.0;
  if (m_resampler) m_resampler->SetRR(1.0);
  // 22.0 SFlushStream：清伺服状态（误差积分、错误窗口），seek/换流后不沿用旧累计
  m_resampleIntegral = 0.0;
  m_errorInterval = std::chrono::milliseconds(1000);
}

unsigned int CActiveAE::AddData(const uint8_t* const* data,
                                unsigned int offset,
                                unsigned int frames,
                                double ptsUs)
{
  if (!m_open || !data || !data[0] || frames == 0)
    return 0;

  const unsigned int frameSize = m_inFormat.m_frameSize;
  if (frameSize == 0)
    return 0;

  std::unique_lock<CCriticalSection> lock(m_critSection);

  if (m_rawMode)
  {
    // #142 S4c：RAW 直通的 AddData（上游 ActiveAEStream::AddData 的 rawPktComplete 路径,
    // ActiveAEStream.cpp:295-316：每个压缩帧立即成包缓冲）。本仓 frameSize=1：frames/offset 都是字节。
    // 缓存上限按包时长（上游 m_streamFreeBuffers 按池容量，等价 MAX_WATER 级）；满了返回 0 让上层重试。
    const double durMs = std::max(1.0, m_inFormat.m_streamInfo.GetDuration());
    if (m_rawQueuedMs >= kMaxCacheSeconds * 1000.0)
      return 0;

    CRawPacket pkt;
    pkt.data.assign(data[0] + offset, data[0] + offset + frames);
    pkt.ptsUs = ptsUs;
    m_rawQueue.push_back(std::move(pkt));
    m_rawQueuedMs += durMs;

    m_dataAvailable = true;
    m_dataEvent.Set();
    return frames;
  }

  // 内部暂存上限（对应上游 m_inputBuffers 的 MAX_CACHE_LEVEL 窗口）；满了返回 0，
  // 让播放线程稍后再来（不阻塞）。它必须与 GetStreamCacheTotal 同源：起播闸门比的是
  // 「已缓冲 / 总缓存」，池子比总缓存大时闸门永远到不了 100%，起播就永远不发生。
  const unsigned int maxFrames = static_cast<unsigned int>(m_inFormat.m_sampleRate * kMaxCacheSeconds);
  if (m_inFrames >= maxFrames)
    return 0;

  const unsigned int copy = std::min(frames, maxFrames - m_inFrames);
  const size_t oldBytes = static_cast<size_t>(m_inFrames) * frameSize;
  const size_t addBytes = static_cast<size_t>(copy) * frameSize;
  m_inData.resize(oldBytes + addBytes);
  std::memcpy(m_inData.data() + oldBytes, data[0] + static_cast<size_t>(offset) * frameSize, addBytes);
  m_inFrames += copy;

  if (m_needPtsBase)
  {
    // 无条件采用：pts 可能是 0（片头）或任意 seek 目标，用 0 当哨兵会丢掉基准
    m_nextOutPts = static_cast<int64_t>(ptsUs);
    m_needPtsBase = false;
  }

  m_dataAvailable = true;
  m_dataEvent.Set();

  return copy;
}

void CActiveAE::SetStreamPaused(bool paused)
{
  m_paused = paused;
  m_sinkWantPaused = paused; // 真正的 Pause/Resume 由引擎线程执行（XAudio2 线程亲和性）
  m_dataEvent.Set();
}

void CActiveAE::SetStreamSpeed(float speed)
{
  if (speed <= 0.05f) speed = 0.05f;   // 防御：0/负值不是「倍速」，是暂停
  m_nominalSpeed = speed;
  m_dataEvent.Set();
}

void CActiveAE::SetResampleMode(int mode)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  m_resampleMode = mode;
  // Kodi ActiveAE.cpp:370-374（STREAMRESAMPLEMODE）：切模式时把积分项清零，
  // 否则上一模式累计的偏差会带着走（2x 起播直接偏到 0.4 的根因）。
  m_resampleIntegral = 0.0;
  if (!mode)
    SetRR(1.0);
}

void CActiveAE::SetStreamVolume(float volume)
{
  m_volume = volume;
}

void CActiveAE::SetStreamAmplification(float amplification)
{
  m_amplification = amplification;
}

void CActiveAE::SetStreamSyncAdjust(double adjustMs)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  // CAudioSinkAE::SetSyncErrorCorrection：把时钟侧修正量记到误差里（Kodi 同义）。
  // CSyncError::Correction 只影响当前这一轮的滑动平均，不做持久偏移；这里只记一次
  // （原实现写了两遍，误差窗口被双倍污染，SYNC_DISCON 下 rr 持续偏）。
  m_syncError.Correction(adjustMs);
  m_syncAdjustMs += adjustMs;
}

void CActiveAE::FlushStream()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  if (!m_open)
    return;

  ResetPipeline();
  m_syncError.Flush(100ms);
  // （无持久偏移需要复位）

  // 丢掉 sink 里已提交的音频（避免 seek 后还听到旧声音）：只置标志，
  // 真正的 Pause/Deinitialize/Initialize 由引擎线程做（XAudio2 线程亲和性）
  m_sinkReady = false;
  m_sinkNeedsInit = true;
  m_sinkWantPaused = m_paused.load();
  m_sinkDelay = 0.0;

  CLog::LogF(LOGDEBUG, "CActiveAE::FlushStream");
}

void CActiveAE::DrainStream()
{
  // #144（第三轮评审 P2）：流已关闭/失败终止（m_open=false）时 Process 不再消费队列
  // （见 Process 的 `if (!m_open || m_paused || !m_sinkReady)`），队列永远排不空 —— 不能按
  // 正常排空语义空等满 3s（CVideoPlayerAudio::CloseStream 的 Drain + Destroy(true) 会连调两次，
  // 持 AudioSinkAE 锁卡约 6s）。已关闭的流排空无意义，立即返回。
  if (!m_open.load())
  {
    m_drained = true;
    return;
  }

  m_draining = true;
  m_dataEvent.Set();

  bool closed = false;
  XbmcThreads::EndTime<> timeout(3000ms);
  while (!timeout.IsTimePast())
  {
    bool empty;
    {
      std::unique_lock<CCriticalSection> lock(m_critSection);
      if (!m_open)
      {
        // 等待期间引擎因 sink 失败把流关了：排队已不可能被消费，不再空等
        closed = true;
        break;
      }
      empty = m_outFifo.empty() && m_inFrames == 0 && (!m_rawMode || m_rawQueue.empty());
      if (m_rawMode && !m_outFifo.empty())
        empty = false;
    }
    if (empty)
      break;
    KODI::TIME::Sleep(5ms);
  }

  if (!closed && m_sink && m_sink->IsInitialized())
    m_sink->Drain();

  m_drained = true;
}

bool CActiveAE::IsStreamDrained()
{
  return m_drained;
}

double CActiveAE::MediaTimeRatio() const
{
  // 一个墙钟秒覆盖多少媒体秒：c = tempo × (2 − rr)。
  // 推导（swresample/resample.c:337-341）：swr_set_compensation(delta, distance) 把
  // dst_incr 设成 ideal×(1 − delta/distance)，而 delta/distance = rr−1，
  // 所以每消耗 1 个媒体帧产出 1/(2−rr) 个设备帧；atempo 再压缩 tempo 倍。
  // 合起来 设备帧/媒体帧 = 1/((2−rr)·tempo)，取倒数就是 c（采样率比在两侧抵消）。
  // 稳态 rr≈1 时 (2−rr)≈1/rr，与 Kodi 的 GetRR 口径只在 1% 内有一阶出入。
  // 用实际生效的 m_atempo（滤镜建不起来时它是 1.0），而不是用户选的名义倍速。
  const double swrRate = 2.0 - m_swrRR;
  const double c = m_atempo * (swrRate > 0.01 ? swrRate : 1.0);
  return c > 0.01 ? c : 1.0;
}

double CActiveAE::GetStreamBufferedTime() const
{
  if (m_rawMode)
  {
    // #142 S4c：RAW 没有 swr/atempo 积压；输入按包时长，输出 FIFO 是 IEC61937 帧（outRate=GetOutputRate）。
    double mediaSeconds = m_rawQueuedMs / 1000.0;
    double outFrames = 0.0;
    for (const auto& buffer : m_outFifo)
      outFrames += buffer.frames > buffer.offset ? static_cast<double>(buffer.frames - buffer.offset) : 0.0;
    mediaSeconds += outFrames / std::max(1u, m_outFormat.m_sampleRate);
    return mediaSeconds;
  }

  const unsigned int inRate = std::max(1u, m_inFormat.m_sampleRate);
  const unsigned int outRate = std::max(1u, m_outFormat.m_sampleRate);
  const double c = MediaTimeRatio();

  // 三种来源分开换算，不能先加总再统一除：
  //   · 输入暂存 + swr 积压：按输入（媒体）帧计，本来就是媒体秒；
  //   · 输出 FIFO + atempo 积压：按设备帧计，1 帧 = c/outRate 秒媒体。
  // 上游 Kodi 只除一次（buffertime/rr）是因为它的 buffertime 全按输入帧记；
  // 我们混了两种口径，必须先拆开。
  double mediaSeconds = static_cast<double>(m_inFrames) / inRate;

  if (m_resampler)
    mediaSeconds += static_cast<double>(m_resampler->GetBufferedSamples()) / inRate;

  double deviceFrames = 0.0;
  for (const auto& buffer : m_outFifo)
    deviceFrames += buffer.frames > buffer.offset ? static_cast<double>(buffer.frames - buffer.offset) : 0.0;

  // atempo 的积压 B 是它的输入帧（= swr 的输出帧 @outRate）。swr 每产出 1 帧要消耗
  // (2−rr) 个媒体帧（推导见 MediaTimeRatio），所以媒体秒 = B/outRate × (2−rr)。
  const double swrRate = 2.0 - m_swrRR;
  if (m_tempoFilter && m_tempoFilter->IsActive())
    mediaSeconds += static_cast<double>(m_tempoFilter->GetBufferedFrames()) / outRate *
                    (swrRate > 0.01 ? swrRate : 1.0);

  mediaSeconds += deviceFrames / outRate * c;
  return mediaSeconds;
}

double CActiveAE::GetQueueAheadOfFront() const
{
  double frames = 0.0;
  for (const auto& buffer : m_outFifo)
    frames += buffer.frames > buffer.offset ? static_cast<double>(buffer.frames - buffer.offset) : 0.0;

  // 实测：把 GetLatency() 加进来反而更糟（本机 CurrentLatencyInSamples 抖得厉害，
  // 自测里跳帧 110/160 帧、seek 后偏差 1.4 s）。输出延迟这一项在本机不可靠，
  // 先只用工况延迟（已提交 − 已播），留 m_sinkLatency 字段给后续按 Kodi CEngineStats 校准。
  (void)m_sinkLatency;
  // 【时间轴】sink 延迟与 FIFO 都是设备/墙钟量，换成媒体秒要乘 c
  // （媒体 = 墙钟 × c，c = atempo/swrRR；之前写成除法，2x 时少报 4 倍）。
  const double c = MediaTimeRatio();
  return m_sinkDelay * c + frames / std::max(1u, m_outFormat.m_sampleRate) * c;
}

double CActiveAE::GetStreamDelay()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  if (!m_sink || !m_sink->IsInitialized())
    return GetStreamBufferedTime();

  AEDelayStatus status;
  m_sink->GetDelay(status);
  // 不叠加 GetLatency()：XAudio2 的 CurrentLatencyInSamples 在本机实测约 250 ms，与 GetDelay
  // 里「已提交 − 已播」的度量重复；加上它会让起播时钟整体偏后（自测里偏差恒 +256 ms）。
  // Kodi 的 CEngineStats 加的是 WASAPI 端点延迟，XAudio2 这条路的延迟已在 SamplesPlayed 里。
  // sink 延迟是墙钟秒，须与 FIFO 一样乘 c 换成媒体时间再相加。
  return m_sinkDelay * MediaTimeRatio() + GetStreamBufferedTime();
}

double CActiveAE::GetStreamCacheTime()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  return GetStreamBufferedTime();
}

double CActiveAE::GetStreamCacheTotal()
{
  return kMaxCacheSeconds;
}

double CActiveAE::GetStreamMaxDelay()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  return kMaxCacheSeconds + kMaxWaterSeconds + m_sinkCacheTotal;
}

CAEStats CActiveAE::GetEngineStats()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  return m_stats;
}

void CActiveAE::SetSinkDeviceChannelsForTest(int channels)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (!XAudioSink())
    m_sink = std::make_unique<CAESinkXAudio>();
  XAudioSink()->SetDeviceChannelsForTest(channels);
}

void CActiveAE::SetSinkFactoryForTest(
    std::function<std::unique_ptr<IAudioDeviceSink>(const AEAudioFormat&)> factory)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  m_sinkFactoryForTest = std::move(factory);
}

int64_t CActiveAE::GetSinkPlayedFrames()
{
  CAESinkXAudio* x = XAudioSink();
  if (!x || !m_sinkReady)
    return 0;
  return x->GetPlayedFrames();
}

CAESyncStatus CActiveAE::GetStreamSyncStatus()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  CAESyncStatus status;
  status.state = m_syncState;
  // Kodi 的 GetSyncInfo 用带时间戳的重载（ActiveAE.cpp:191 / ActiveAEStream.h:69-73）：
  // CAudioSinkAE 只在「这个时间戳变了」时才取用 error/rr，否则会一直用旧值。
  status.error = m_syncError.GetLastError(status.errorTime);
  // rr 对外是 Kodi 的有效 rr（CActiveAEStreamBuffers::GetRR = swrRR / atempo）：
  // 2x 时约 0.5。调用方按这个语义写（GetPlayerInfo 用 1/rr 显示倍率 → 2.0）。
  // m_resampleRatio 成员本身仍只装纠偏量（SyncStream/CalcResampleRatio 用）。
  status.rr = m_resampleRatio / (m_atempo > 0.01 ? m_atempo : 1.0);
  status.tempo = m_atempo;
  status.delay = GetStreamBufferedTime();
  return status;
}

std::chrono::milliseconds CActiveAE::GetErrorInterval()
{
  // Kodi ActiveAEStream.cpp:207-213 —— 用有效 rr（= swrRR/atempo）判断是否放大窗口。
  // 我们的 m_resampleRatio 只装纠偏（≈1.0），直接拿它判断永远不放大，误差窗口就停在
  // 基准值上；基准按 Kodi 也必须是 1000 ms（ActiveAEStream.h:212）。
  std::chrono::milliseconds ret = m_errorInterval;
  // 22.0：atempo 生效时不放大检查间隔（3 倍等待只服务普通重采样的平滑，
  // 对 atempo 会让倍速下的同步恢复拖太久）。对应上游 `IsAtempoActive()`。
  if (std::fabs(m_atempo - 1.0) > 1e-4)
    return ret;

  const double effectiveRR = m_atempo > 0.01 ? m_swrRR / m_atempo : 1.0;
  if (effectiveRR > 1.02 || effectiveRR < 0.98)
    ret *= 3;
  return ret;
}

namespace
{
// Kodi `SETTING_AUDIOOUTPUT_ATEMPOTHRESHOLD` 的默认值 1%（ActiveAE.cpp:2666 `GetInt(...)/100.0`）。
// |rr−1| 小于它算「纠偏」（swr），否则算「倍速」（atempo）。
constexpr double kAtempoThreshold = 0.01;
} // namespace

double CActiveAE::CalcResampleRatio(double error)
{
  // Kodi ActiveAEStream.cpp:179-205（逐行）
  if (std::fabs(error) > 1000)
    m_resampleIntegral = 0;
  else if (std::fabs(error) > 5)
  {
    // 22.0：积分项限幅 ±0.04，防止大偏差修正后系统向反方向过冲
    constexpr double MAX_RESAMPLE_INTEGRAL = 0.04;
    m_resampleIntegral = std::clamp(m_resampleIntegral + error / 1000 / 50,
                                    -MAX_RESAMPLE_INTEGRAL, MAX_RESAMPLE_INTEGRAL);
  }

  double proportional = 0.0;
  const double proportionaldiv = 2.0;
  proportional = error / GetErrorInterval().count() / proportionaldiv;

  // 【倍速不在这里】Kodi 把 1/clockspeed 加进 rr，再按 |rr−1| 阈值分流给 atempo。
  // 本工程把倍速显式交给 atempo（SetStreamSpeed / UpdateAtempo），rr 只表示纠偏，
  // 所以这里不再除以 clockspeed。否则 seek 后的纠偏（proportional）会与倍速叠加：
  // 实测 2.0x 给出 rr=0.4 → atempo 2.5x，seek 后 rr=0.04 → 25x。
  return 1.0 + proportional + m_resampleIntegral;
}

void CActiveAE::ApplyResampleRatio(double rr)
{
  // rr 现在只表示纠偏（CalcResampleRatio 已不再除 clockspeed）。
  // 纠偏是千分级的小补偿，交给 swr；倍速由 atempo 单独承担（UpdateAtempo）。
  // Kodi 把两者混在一个 rr 里、再按 |rr−1| 阈值分流；本工程显式拆开，
  // 因为混在一起时 seek 后的纠偏会被当成倍速（实测 2.0x → 2.5x、seek 后 → 0.47x）。
  if (m_resampler) m_resampler->SetRR(rr);
  m_swrRR = rr;
  m_resampleRatio = rr;

  if (std::fabs(rr - m_lastLoggedRR) > 1e-4)
  {
    m_lastLoggedRR = rr;
    CLog::LogF(LOGDEBUG, "CActiveAE - correction rr={:.5f}（atempo {:.4f}）", rr, m_atempo);
  }
}

void CActiveAE::UpdateAtempo()
{
  // 倍速只跟用户选择（SetStreamSpeed）走，与纠偏无关。
  // 只在倍速真正变化时重建滤镜：rr 每 100ms 都在小幅变化，若跟着它重建，
  // WSOLA 积压会被反复清空（实测 atempo graph ready 每 300ms 一条 → 声音断续）。
  if (!m_tempoFilter)
    return;

  const double tempo = std::clamp(static_cast<double>(m_nominalSpeed.load()), 0.5, 2.0);
  if (std::fabs(tempo - m_atempo) < 1e-4)
    return;

  if (!m_tempoFilter->SetTempo(tempo))
  {
    CLog::LogF(LOGWARNING, "CActiveAE - atempo 不可用，倍速回退到 swr（会变调）");
    m_atempo = 1.0;
    return;
  }
  m_atempo = tempo;
  CLog::LogF(LOGDEBUG, "CActiveAE - atempo -> {:.4f}", m_atempo);
}


bool CActiveAE::ProduceOutput()
{
  if (m_rawMode)
  {
    // #142 S4c：RAW 不重采样。每个压缩包经 CAEBitstreamPacker 打 IEC61937 包后成输出缓冲
    // （对应上游 CActiveAESink::OutputSamples 的 m_needIecPack 分支, ActiveAESink.cpp:1087-1113）。
    if (m_outFifo.size() >= kMaxOutBuffers || m_rawQueue.empty() || !m_packer)
      return false;

    CRawPacket pkt = std::move(m_rawQueue.front());
    m_rawQueue.pop_front();
    m_rawQueuedMs = std::max(0.0, m_rawQueuedMs - std::max(1.0, m_inFormat.m_streamInfo.GetDuration()));

    m_packer->Reset();
    m_packer->Pack(m_outFormat.m_streamInfo, pkt.data.data(), static_cast<int>(pkt.data.size()));
    const unsigned int size = m_packer->GetSize();
    if (size == 0)
      return false;

    CSampleBuffer buffer;
    buffer.data.assign(m_packer->GetBuffer(), m_packer->GetBuffer() + size);
    buffer.frames = size / std::max(1u, m_outFormat.m_frameSize);
    buffer.offset = 0;
    buffer.timestamp = static_cast<int64_t>(pkt.ptsUs);
    m_outFifo.push_back(std::move(buffer));
    return true;
  }

  if (!m_resampler || m_inFrames == 0)
    return false;

  // 倍速（atempo）与纠偏（swr）分开推进：这里只处理用户选的倍速。
  UpdateAtempo();

  if (m_outFifo.size() >= kMaxOutBuffers)
    return false;

  const unsigned int outFrames = std::max(1u, m_outFormat.m_frames);
  const unsigned int inRate = std::max(1u, m_inFormat.m_sampleRate);
  const unsigned int outRate = std::max(1u, m_outFormat.m_sampleRate);
  const unsigned int inFrameSize = m_inFormat.m_frameSize;
  const unsigned int outFrameSize = m_outFormat.m_frameSize;

  // 输入驱动：每块按名义长度喂一次、只调一次 swr_convert，输出容量取 swr 自己的上界
  // （swr_get_out_samples，见 resample.c:418-435，已把积压与补偿算进去），所以 swr 不会被输出容量
  // 截住，喂进去的除滤波器历史（~L 帧）外全部转成输出，积压有界。
  //
  // 为什么不用「累计口径 + 循环凑满一块」：当 in ≤ out（48k→48k、44.1k→48k）时稳态
  // （已产+1）− 已喂 恒 ≤ 0 → 每轮只喂 1 帧 → ① swr_set_compensation 的 delta = inFrames·(rr−1)·out/in
  // 直接截断成 0（纠偏失效）；② m_inData.erase 从头挪 3 秒 FIFO（六声道约 3.4 MB）每秒 4.8 万次，
  // 内存带宽被吃光、整机卡顿。
  const unsigned int nominalIn =
      static_cast<unsigned int>((static_cast<uint64_t>(outFrames) * inRate + outRate - 1) / outRate);

  while (m_inFrames > 0)
  {
    const unsigned int feed = std::min(nominalIn, m_inFrames);
    const int capacity = m_resampler->GetMaxOutputFrames(static_cast<int>(feed));
    if (capacity <= 0)
    {
      CLog::LogF(LOGERROR, "CActiveAE::ProduceOutput - swr_get_out_samples failed for {} frames", feed);
      return false;
    }

    std::vector<uint8_t> out(static_cast<size_t>(capacity) * outFrameSize);

    const int got = m_resampler->Resample(out.data(), capacity, m_inData.data(),
                                         static_cast<int>(feed));
    if (got < 0)
      return false;

    // 喂进去的全部推进（swr 已把输入收下），每块只 erase 一次
    m_inData.erase(m_inData.begin(), m_inData.begin() + static_cast<size_t>(feed) * inFrameSize);
    m_inFrames -= feed;

    if (got == 0)
      continue; // 滤波器预热/输入还不够 → 继续喂，不能当成「无数据」

    // 第二级：atempo（倍速，保持音调）。Kodi 的 `CActiveAEStreamBuffers::ResampleBuffers`
    // 把 swr 的输出整块喂进 atempo，再把 atempo 的输出交给调用方（ActiveAEStream.cpp:637-653）。
    //
    // 【时间轴】输出块的标签必须按媒体帧推进，不能数输出帧：
    //   ① swr 的补偿会改变输出帧数（rr≠1 时输出 ≠ 输入），按输出帧推进会把纠偏量
    //      写进时间轴 → UpdateSyncError 测到的是标签漂移而不是真实 A/V 误差，
    //      纠偏自己制造误差、rr 单调发散（主机日志 0.90 → 0.55）。
    //   ② 正确口径：媒体帧 = got × c（c = tempo/(2−rr) = MediaTimeRatio()），见其注释。
    const double c = MediaTimeRatio();
    int64_t mediaFrames = static_cast<int64_t>(std::llround(static_cast<double>(got) * c));
    if (m_tempoFilter && m_tempoFilter->IsActive())
    {
      const int cap2 = m_tempoFilter->GetBufferedFrames() + got + static_cast<int>(outFrames);
      std::vector<uint8_t> out2(static_cast<size_t>(std::max(cap2, static_cast<int>(got))) *
                                outFrameSize);
      const int got2 = m_tempoFilter->Process(out2.data(), static_cast<int>(out2.size() / outFrameSize),
                                              out.data(), got);
      if (got2 < 0) return false;
      if (got2 == 0) continue;  // WSOLA 窗口未满：继续喂，别丢
      // atempo 输出帧代表的媒体帧同样是 got2 × c（推导见 MediaTimeRatio）。
      mediaFrames = static_cast<int64_t>(std::llround(static_cast<double>(got2) * c));
      out.assign(out2.begin(), out2.begin() + static_cast<size_t>(got2) * outFrameSize);
      // 下面的 buffer 用它
      CSampleBuffer buffer;
      buffer.data = std::move(out);
      buffer.frames = static_cast<unsigned int>(got2);
      buffer.offset = 0;
      buffer.timestamp = m_nextOutPts.load();

      m_nextOutPts = m_nextOutPts.load() + static_cast<int64_t>(std::llround(
                                               mediaFrames * 1000000.0 / outRate));

      m_outFifo.push_back(std::move(buffer));
      return true;
    }

    CSampleBuffer buffer;
    buffer.data.assign(out.begin(), out.begin() + static_cast<size_t>(got) * outFrameSize);
    buffer.frames = static_cast<unsigned int>(got);
    buffer.offset = 0;
    buffer.timestamp = m_nextOutPts.load();

    m_nextOutPts = m_nextOutPts.load() +
                   static_cast<int64_t>(std::llround(mediaFrames * 1000000.0 / outRate));

    m_outFifo.push_back(std::move(buffer));
    return true;
  }

  return false;
}
void CActiveAE::UpdateSyncError()
{
  // Kodi ActiveAE.cpp:1974-1982：playingPts = buf.timestamp − delay；error = playingPts − clock
  if (!m_clock || m_outFifo.empty())
    return;

  const CSampleBuffer& buf = m_outFifo.front();
  if (!buf.timestamp)
    return;

  // offset 是设备帧（FIFO 里已送给 sink 的量），它的媒体时长同样要乘 c。
  const double ptsMs = static_cast<double>(buf.timestamp) / 1000.0 -
                       static_cast<double>(buf.offset) * 1000.0 /
                           std::max(1u, m_outFormat.m_sampleRate) * MediaTimeRatio();
  // 只算「队首之前」的延迟：sink 里已提交的 + 输出 FIFO（Kodi RunStages 用 CEngineStats::GetDelay(status)）
  const double delayMs = GetQueueAheadOfFront() * 1000.0;
  const double playingPts = ptsMs - delayMs;

  // Kodi 的 clock 回调（CAudioSinkAE::GetClock）返回 ms，并带上 vsync 微调
  const double clockMs = (m_clock->GetClock() + m_clock->GetVsyncAdjust()) / 1000.0;

  double maxError = (m_syncState == CAESyncInfo::SYNC_INSYNC) ? 1000 : 5000;
  double error = playingPts - clockMs;

  if (error > maxError)
  {
    WarnLargeError(error);
    error = maxError;
  }
  else if (error < -maxError)
  {
    WarnLargeError(error);
    error = -maxError;
  }

  m_syncError.Add(error);
}

void CActiveAE::WarnLargeError(double error)
{
  // Kodi 每次超限都打一条；CLog 没有组件过滤，异常情况下会逐帧刷屏，这里限到 1 s 一条
  const auto now = std::chrono::steady_clock::now();
  if (now - m_lastErrorWarn < std::chrono::seconds(1))
    return;

  m_lastErrorWarn = now;
  CLog::LogF(LOGWARNING, "ActiveAE - large audio sync error: {:f}", error);
}

CSampleBuffer* CActiveAE::SyncStream()
{
  // Kodi ActiveAE.cpp:2372-2563（PCM 单流路径）
  if (!m_clock)
    return nullptr;

  if (m_syncState == CAESyncInfo::SYNC_START)
  {
    m_syncState = CAESyncInfo::SYNC_MUTE;
    m_syncError.Flush(100ms);
    SetRR(1.0);
    m_resampleIntegral = 0;
    // 22.0：起播重新开始时清掉「晚起步已交给播放器时钟」标志
    m_lateStartHandedOver = false;
    CLog::LogF(LOGDEBUG, "ActiveAE - start sync of audio stream");
  }

  double error = 0.0;
  double threshold = 100;
  if (m_resampleMode)
  {
    threshold *= 2;
    if (m_clock)
    {
      const double clockspeed = m_clock->GetClockSpeed();
      if (clockspeed >= 1.05 || clockspeed <= 0.95)
        threshold *= 5;
    }
  }

  const std::chrono::milliseconds timeout =
      (m_syncState != CAESyncInfo::SYNC_INSYNC) ? 100ms : GetErrorInterval();
  bool newerror = m_syncError.Get(error, timeout);

  // 22.0：上一次「晚起步交给播放器时钟」之后的第一份平均误差，多半是移交前就取好平均的，
  // 双方都不会按它行动，丢掉不报。
  if (newerror && m_lateStartHandedOver)
  {
    m_lateStartHandedOver = false;
    m_syncError.Flush(timeout);
    newerror = false;
    CLog::LogF(LOGDEBUG, "ActiveAE::SyncStream - average error {:f} dropped", error);
  }

  // 22.0：无重采样时播放器在误差超限后会把时钟挪向音频，因此「音频起步晚」不跳帧（跳掉会
  // 丢开头），交给播放器时钟去追；上限 500ms。TrueHD 直通时不让音频时钟跟随时钟
  // （上游 !IsTrueHDPassthrough()；#142 起本仓也有直通，TrueHD 直通时 IsTrueHDPassthrough 为 true）。
  constexpr double MAX_LATE_START_MS = 500.0;
  // #142 S4c：上游另有 !IsTrueHDPassthrough()（ActiveAE.cpp:2654）：TrueHD 直通时不让音频时钟跟随时钟
  const bool clockFollowsAudio = !m_resampleMode && !IsTrueHDPassthrough();
  const auto keepAudible = [&](double syncError)
  {
    return std::fabs(syncError) <= threshold ||
           (clockFollowsAudio && syncError < 0 && -syncError <= MAX_LATE_START_MS);
  };

  if (newerror && std::fabs(error) > threshold && m_syncState == CAESyncInfo::SYNC_INSYNC)
  {
    m_syncState = CAESyncInfo::SYNC_ADJUST;
    m_stats.syncAdjustEntered++;
    SetRR(1.0);
    m_resampleIntegral = 0;
    m_lastSyncError = error;
    CLog::LogF(LOGDEBUG, "ActiveAE::SyncStream - average error {:f} above threshold of {:f}", error,
               threshold);
  }
  else if (newerror && m_syncState == CAESyncInfo::SYNC_MUTE)
  {
    if (clockFollowsAudio && error < 0 && -error <= MAX_LATE_START_MS)
    {
      // 22.0：音频起步晚且误差在 500ms 内 → 不静音/不跳帧，直接回 INSYNC 并把误差立即上报给
      // 播放器（Flush 换了时间戳 + SetLastError 填误差，CAudioSinkAE 下一次 AddPackets 就会读到
      // 并转给 GetSyncError，由播放器把时钟挪向音频）。上游此处是 Correction(error)，
      // 因本地 Correction 语义不同改用 SetLastError（见 ActiveAE.h 注释）。
      m_syncState = CAESyncInfo::SYNC_INSYNC;
      m_syncError.Flush(1000ms);
      m_syncError.SetLastError(error);
      m_resampleIntegral = 0;
      m_lateStartHandedOver = true;
      CLog::LogF(LOGDEBUG, "ActiveAE::SyncStream - average error of {:f}, left to the player's clock",
                 error);
    }
    else
    {
      m_syncState = CAESyncInfo::SYNC_ADJUST;
      m_lastSyncError = error;
      CLog::LogF(LOGDEBUG, "ActiveAE::SyncStream - average error of {:f}, start adjusting", error);
    }
  }

  // 22.0：误差还在取平均时，那些注定不会被跳掉的样本保持可闻（静音只在将跳帧时生效）。
  // #142 S4c：RAW 直通不适用（上游 m_mode != MODE_RAW 条件；直通静音会打断接收端已锁定的码流）。
  double errorSoFar{0.0};
  const bool audible = !m_rawMode && m_syncError.GetSoFar(errorSoFar) && keepAudible(errorSoFar);
  if (m_syncState == CAESyncInfo::SYNC_MUTE && !audible)
  {
    if (!m_outFifo.empty())
    {
      CSampleBuffer& buf = m_outFifo.front();
      if (m_rawMode)
      {
        // 上游 ActiveAE.cpp:2655-2659：RAW 静音 = 把该包换成一段 pause burst（时长 = 流的一帧时长）
        buf.rawPause = true;
        buf.rawPauseMs = m_inFormat.m_streamInfo.GetDuration();
        buf.data.clear();
        buf.frames = 0;
        buf.offset = 0;
      }
      else
      {
        std::fill(buf.data.begin(), buf.data.end(), 0);
      }
    }
    return nullptr;
  }

  if (m_syncState == CAESyncInfo::SYNC_ADJUST)
  {
    if (m_rawMode)
    {
      // #142 S4c：上游 ActiveAE.cpp:2673-2733 的 MODE_RAW 分支——按整包处理：
      // 正误差（audio ahead）垫一段 pause burst（≤ 一包时长）；负误差（audio behind）跳整包。
      const double durationMs = std::max(1.0, m_inFormat.m_streamInfo.GetDuration());
      m_silence = CSampleBuffer{};
      if (error > 0)
      {
        m_silence.rawPause = true;
        m_silence.rawPauseMs = std::min(error, durationMs);
        m_syncError.Correction(-m_silence.rawPauseMs);
        error -= m_silence.rawPauseMs;
        if (m_silence.rawPauseMs <= 0.0)
          m_silence = CSampleBuffer{};
      }
      else if (!m_outFifo.empty())
      {
        if (-error > durationMs / 2)
        {
          m_syncError.Correction(durationMs);
          error += durationMs;
          // #144（评审 P1-1）：上游 ActiveAE.cpp:2705-2714 的 RAW 负误差只把该包标成空包
          // （nb_samples = 0），不把缓冲从队列里拿走。本仓 S4c 写成了 pop_front()，而 Process
          // 随后仍取 `&m_outFifo.front()` —— FIFO 只有一包时就成了空 deque 上的 front()（崩溃）。
          // 改回上游语义：把队首置空（offset = frames），由 Process 顶部「队首送完就弹出」的
          // 循环在下一轮统一弹掉。
          CSampleBuffer& buf = m_outFifo.front();
          buf.offset = buf.frames;
          m_stats.skippedFrames += 1;
        }
      }
    }
    else
    {
    // error 是媒体毫秒，垫静音/跳帧的帧数是设备帧：设备帧 = 媒体秒 / c × outRate。
    const double frameScale = static_cast<double>(m_outFormat.m_sampleRate) / MediaTimeRatio();
    if (error > 0)
    {
      // 垫静音：error 毫秒 → 帧数
      unsigned int framesToDelay = static_cast<unsigned int>(error / 1000.0 * frameScale);
      if (framesToDelay > m_outFormat.m_frames)
        framesToDelay = m_outFormat.m_frames;

      if (framesToDelay == 0)
        return nullptr;

      m_stats.silenceFrames += framesToDelay;
      m_silence.data.assign(static_cast<size_t>(framesToDelay) * m_outFormat.m_frameSize, 0);
      m_silence.frames = framesToDelay;
      m_silence.offset = 0;
      m_silence.timestamp = 0;

      m_syncError.Correction(-static_cast<double>(framesToDelay) / frameScale);
      error -= static_cast<double>(framesToDelay) / frameScale;
    }
    else
    {
      // 跳帧：把队首缓冲「尚未送出」那段的开头丢掉。
      // Kodi 直接 memmove 整个 pkt（它没有 offset 概念）；我们先把剩余区间挪到 0、offset 归零，
      // 否则 offset 会超过 frames，GetStreamBufferedTime 的无符号减法直接下溢成天文数字。
      if (!m_outFifo.empty())
      {
        CSampleBuffer& buf = m_outFifo.front();
        const unsigned int remaining = buf.frames > buf.offset ? buf.frames - buf.offset : 0;
        unsigned int framesToSkip = static_cast<unsigned int>(-error / 1000.0 * frameScale);
        framesToSkip = std::min(framesToSkip, remaining);

        if (remaining > 0)
        {
          const size_t bytesPerFrame = m_outFormat.m_frameSize;
          const size_t bytesToSkip = static_cast<size_t>(framesToSkip) * bytesPerFrame;
          uint8_t* const start = buf.data.data() + static_cast<size_t>(buf.offset) * bytesPerFrame;
          std::memmove(buf.data.data(), start + bytesToSkip,
                       static_cast<size_t>(remaining - framesToSkip) * bytesPerFrame);
          buf.frames = remaining - framesToSkip;
          buf.offset = 0;
          buf.data.resize(static_cast<size_t>(buf.frames) * bytesPerFrame);
        }

        if (framesToSkip > 0)
        {
          m_stats.skippedFrames += framesToSkip;
          // 跳掉的数据已经不播了，时间轴标签必须跟着前移：否则这块缓冲的 timestamp
          // 还指向被丢掉那段的起点，之后每一轮 UpdateSyncError 都会把这段偏差重复算进
          // 误差里（误差永远触顶 → 播放控制误以为音频落后，反复 Seeking to catch up）。
          // 单位：framesToSkip 是设备帧，1 帧 = 1000/frameScale 毫秒媒体时间。
          buf.timestamp += static_cast<int64_t>(
              std::llround(static_cast<double>(framesToSkip) / frameScale * 1000.0));
          m_syncError.Correction(static_cast<double>(framesToSkip) / frameScale);
          error += static_cast<double>(framesToSkip) / frameScale;
        }
      }
    }
    } // !m_rawMode

    if (std::fabs(error) < 30)
    {
      if (m_lastSyncError > threshold * 2)
      {
        m_syncState = CAESyncInfo::SYNC_MUTE;
        m_syncError.Flush(100ms);
        CLog::LogF(LOGDEBUG, "ActiveAE::SyncStream - average error {:f}, last average error: {:f}",
                   error, m_lastSyncError);
        m_lastSyncError = error;
      }
      else
      {
        m_syncState = CAESyncInfo::SYNC_INSYNC;
        m_syncError.Flush(1000ms);
        m_resampleIntegral = 0;
        SetRR(1.0);
        CLog::LogF(LOGDEBUG, "ActiveAE::SyncStream - average error {:f} below threshold of {:f}",
                   error, 30.0);
      }
    }

    if (m_rawMode)
      return m_silence.rawPause ? &m_silence : nullptr;
    return m_silence.frames > 0 ? &m_silence : nullptr;
  }

  if (!newerror || m_syncState != CAESyncInfo::SYNC_INSYNC)
    return nullptr;

  if (m_resampleMode)
    SetRR(CalcResampleRatio(error));
  else
    SetRR(1.0);

  m_syncError.SetErrorInterval(GetErrorInterval());

  return nullptr;
}

void CActiveAE::Process()
{
  CLog::LogF(LOGINFO, "running thread: ActiveAE");

  while (!m_bStop)
  {
    {
      std::unique_lock<CCriticalSection> lock(m_critSection);

      // --- sink 生命周期：只有本线程碰 XAudio2（voice 有线程亲和性，Kodi 也单开 sink 线程）---
      if (m_sinkNeedsDeinit && m_sink)
      {
        m_sink->Deinitialize();
        m_sinkReady = false;
        m_sinkNeedsDeinit = false;
      }

      // #144（评审 P2-4）：OpenStream 只把新 sink 放进 m_pendingSink，旧 sink 的收尾与新 sink 的
      // 接管都在这里（引擎线程）做；顺带清掉可能残留的 m_sinkNeedsDeinit —— 否则下一轮会把刚
      // 换上的新 sink 又 Deinitialize 掉（CloseStream 置标志、引擎还没来得及消费时就会发生）。
      if (m_pendingSink)
      {
        if (m_sink)
        {
          if (m_sink->IsInitialized())
            m_sink->Deinitialize();
          m_sink.reset();
        }
        m_sink = std::move(m_pendingSink);
        m_sinkNeedsDeinit = false;
        m_sinkReady = false;
        m_sinkErrorCount = 0;
      }

      // 只有流是打开状态才建 sink（CloseStream 已清标志，这里再兜一层，防止竞态下建出没人用的 voice）
      if (m_sinkNeedsInit && m_sink && m_open)
      {
        if (m_sink->IsInitialized())
          m_sink->Deinitialize();

        std::string device;
        // #142 S4b：直通（WASAPI）设备名（上游 audiooutput.passthroughdevice，默认 "default"；
        // 本仓 PCM 走 XAudio，device 仍为空串）。#144（第三轮评审 P1）：RAW 判据统一用 m_rawMode
        // （不被 sink 回填影响），不用可能被改写成 S16NE 的 m_outFormat.m_dataFormat。
        if (m_rawMode)
          device = m_settings.passthroughdevice;
        // #144（第三轮评审 P1）：每次重建都从「请求格式」（m_sinkRequestFormat，上游
        // m_requestedFormat 的等价物）重新发起 —— CAESinkWASAPI 会把直通流的 m_dataFormat 原地
        // 改成 AE_FMT_S16NE（发生在 AudioClientInitialize 之前，失败时也已生效）。拿被回填过的
        // m_outFormat 重建会按 PCM 格式打开独占流（IEC 字节灌进 PCM 流），并让下面的回退判据失真。
        AEAudioFormat sinkRequest = m_sinkRequestFormat;
        if (!m_sink->Initialize(sinkRequest, device))
        {
          CLog::LogF(LOGERROR, "CActiveAE::Process - sink init failed");
          // #142 S5：直通（RAW）sink 打开失败 → 记账，播放器据此回退 PCM（官方 1206 fallback）
          if (m_rawMode)
            m_passthroughFailed = true;
          m_open = false;
        }
        else
        {
          // sink 回填后的链路/设备格式（上游 m_sinkFormat）：PCM 的设备声道、直通的 IEC 链路参数
          m_outFormat = sinkRequest;
          m_sinkCacheTotal = m_sink->GetCacheTotal();
          m_sinkReady = true;
          // 注意：这里不清 m_sinkErrorCount —— 重建成功 ≠ 送包恢复，只有真的送出数据
          // （copied > 0）才清零；否则「错误→重建→再来一次」会让连续失败计数永远归零、
          // 达不了阈值（假 sink 自测实测到 10 次错误都只计到 1）。
          m_sink->Pause(); // 等播放控制发 Resume
          m_sinkActuallyPaused = true;

          // sink 会按设备回填声道布局（立体声设备 + 6ch 片源时这里就变成 2ch）。
          // 与 Kodi 一样：AE 负责把流格式重采样/下混到设备格式，所以布局变了要重建重采样器。
          // #142 S4c：RAW 直通不重采样（outFormat 的声道布局是 IEC61937 链路的 2ch，不是下混）。
          if (!m_rawMode &&
              m_outFormat.m_channelLayout.Count() != m_inFormat.m_channelLayout.Count())
          {
            CLog::LogF(LOGINFO,
                       "CActiveAE - device format {} ch / {} Hz (stream {} ch / {} Hz): rebuilding resampler",
                       m_outFormat.m_channelLayout.Count(), m_outFormat.m_sampleRate,
                       m_inFormat.m_channelLayout.Count(), m_inFormat.m_sampleRate);

            m_resampler = std::make_unique<CAEResampler>();
            if (!m_resampler->Init(m_inFormat, m_outFormat))
            {
              CLog::LogF(LOGERROR, "CActiveAE - resampler rebuild for device format failed");
              m_open = false;
              m_sinkReady = false;
            }
            else
            {
              m_resampler->SetRR(m_resampleRatio);
            }

            // atempo 也必须按设备格式重建：它的 abuffer/abuffersink 图在 OpenStream 时
            // 用的是片源声道数（6ch），而设备回填后 outFormat 可能变成 2ch。
            // 不重建的话 atempo 按 6ch 解释 2ch 交织缓冲 → 越界读，0xC000005（124 实机，
            // 6ch 片源 + 2ch 设备、2.0x 切上去的瞬间）。
            if (m_tempoFilter)
            {
              const double tempo = m_atempo;
              if (!m_tempoFilter->Initialize(m_outFormat.m_dataFormat, m_outFormat.m_sampleRate,
                                             m_outFormat.m_channelLayout.Count()))
              {
                CLog::LogF(LOGWARNING, "CActiveAE - tempo filter rebuild for device format failed");
                m_tempoFilter.reset();
                m_atempo = 1.0;
              }
              else if (tempo != 1.0 && !m_tempoFilter->SetTempo(tempo))
              {
                CLog::LogF(LOGWARNING, "CActiveAE - tempo filter reapply failed");
                m_atempo = 1.0;
              }
              else
              {
                m_atempo = tempo; // SetTempo(1.0) 会 Close 并保持 1.0，语义一致
              }
            }
          }
        }
        m_sinkNeedsInit = false;
      }

      if (m_sinkReady && m_sinkActuallyPaused != m_sinkWantPaused)
      {
        if (m_sinkWantPaused)
          m_sink->Pause();
        else
          m_sink->Resume();
        m_sinkActuallyPaused = m_sinkWantPaused.load();
      }

      if (m_sinkReady)
      {
        AEDelayStatus sinkDelay;
        m_sink->GetDelay(sinkDelay);
        m_sinkDelay = sinkDelay.GetDelay();
        m_sinkLatency = m_sink->GetLatency();
      }

      // 诊断：每秒一行引擎状态（自测定位用；正常播放时可下调到 DEBUG 以下）
      {
        const auto nowDiag = std::chrono::steady_clock::now();
        if (nowDiag - m_lastStatusLog > std::chrono::seconds(1))
        {
          m_lastStatusLog = nowDiag;
          const int64_t frontTs = m_outFifo.empty() ? 0 : m_outFifo.front().timestamp;
          const int64_t played =
              (m_sinkReady && XAudioSink()) ? XAudioSink()->GetPlayedFrames() : 0;
          CLog::LogF(LOGDEBUG,
                     "ActiveAE diag: sinkDelay={:.3f} fifo={} fifoFrames={} in={} buffered={:.3f} frontTs={:.1f}ms played={} clk={:.1f}ms sync={} rr={:.5f} err={:.1f} sil={} skip={}",
                     m_sinkDelay, m_outFifo.size(),
                     m_outFifo.empty() ? 0 : (m_outFifo.front().frames - m_outFifo.front().offset),
                     m_inFrames, GetQueueAheadOfFront() * 1000.0, frontTs / 1000.0, played,
                     m_clock ? m_clock->GetClock() / 1000.0 : 0.0, m_syncState, m_resampleRatio,
                     m_syncError.GetLastError(), static_cast<long long>(m_stats.silenceFrames),
                     static_cast<long long>(m_stats.skippedFrames));
        }
      }

      if (!m_open || m_paused || !m_sinkReady)
      {
        // 暂停/未开流/sink 未就绪：不喂 sink
      }
      else
      {
        if (m_outFifo.empty())
          ProduceOutput();

        // 队首可能是被 SyncStream 跳帧跳空的缓冲（frames 减到 0），直接丢掉。
        // 不丢的话 outFifo 永远非空 → 不再产出新数据 → 整条流水线卡死（自测里表现为
        // sinkDelay 恒 0、inFrames 冻结、误差一直往下漂）。
        while (!m_outFifo.empty() && m_outFifo.front().offset >= m_outFifo.front().frames)
          m_outFifo.pop_front();

        if (!m_outFifo.empty())
        {
          if (m_syncState == CAESyncInfo::SYNC_OFF)
            m_syncState = CAESyncInfo::SYNC_START;

          UpdateSyncError();

          // 缓冲水位过高时先不产出新数据（Kodi MAX_WATER_LEVEL 的等价物）
          CSampleBuffer* extra = SyncStream();
          // #144（评审 P1-1）防御：SyncStream 之后 FIFO 必须仍非空（RAW 丢整包已改为把队首置空
          // 而不 pop，见 SyncStream）；真出现「没有额外缓冲且 FIFO 已空」时本轮不送包，
          // 下一轮由 ProduceOutput 补包 —— 绝不对空 deque 取 front()。
          if (extra || !m_outFifo.empty())
          {
            CSampleBuffer* out = extra ? extra : &m_outFifo.front();

            // #142 S4c：RAW 的静音/延迟突发（rawPause）先经 PackPause 打成 IEC61937 包（上游
            // CActiveAESink::OutputSamples:1100-1108），打完以后按普通输出缓冲走下面的送包流程。
            if (out->rawPause)
            {
              if (m_packer && out->rawPauseMs > 0.0)
              {
                const bool burst = false; // 上游 m_extStreaming（直播）恒 false
                m_packer->PackPause(m_outFormat.m_streamInfo,
                                    static_cast<unsigned int>(out->rawPauseMs), burst);
                const unsigned int size = m_packer->GetSize();
                out->data.assign(m_packer->GetBuffer(), m_packer->GetBuffer() + size);
                out->frames = size / std::max(1u, m_outFormat.m_frameSize);
              }
              else
              {
                out->data.clear();
                out->frames = 0;
              }
              out->offset = 0;
              out->rawPause = false;
            }

            unsigned int copied = 0;
            const unsigned int requested = out->frames > out->offset ? out->frames - out->offset : 0;
            if (requested > 0)
            {
              uint8_t* plane = out->data.data();
              copied = m_sink->AddPackets(&plane, requested, out->offset);
            }

            // #144（评审 P1-2）：上游 ActiveAESink.cpp:1167-1177 的 `written > maxFrames` 错误分支。
            // sink 用「返回值大于请求帧数」当错误哨兵（CAESinkWASAPI 失败/超时返回 INT_MAX 并置
            // m_isDirty）。不能当已消费帧数：不累加 offset/m_framesSubmitted，丢弃当前输出包
            // （上游 framesOrPackets = frames，RAW = 1 包），让引擎线程重建 sink；连续失败达上限
            // 时直通上报失败，播放器走既有 ConsumePassthroughFailure 回退 PCM。
            if (copied > requested)
            {
              CLog::LogF(LOGERROR, "CActiveAE::Process - sink returned error ({} > {}), reopening sink",
                         copied, requested);
              m_sinkErrorCount += 1;
              if (!extra)
                m_outFifo.pop_front();
              else
                m_silence.frames = 0;
              m_sinkReady = false;
              m_sinkNeedsInit = true;
              if (m_sinkErrorCount >= kMaxSinkReopenRetries)
              {
                CLog::LogF(LOGERROR,
                           "CActiveAE::Process - too many sink errors ({}), giving up on this sink",
                           m_sinkErrorCount);
                if (m_rawMode)
                {
                  m_passthroughFailed = true;
                  m_open = false;
                }
                m_sinkErrorCount = 0; // PCM：继续重建重试（设备恢复后自愈）
              }
            }
            else
            {
              // 只有「有数据要送但 sink 收不下」才算欠载；没有输出缓冲时不算
              if (copied == 0 && requested > 0)
                m_stats.underruns++;

              if (copied > 0)
              {
                m_sinkErrorCount = 0;
                out->offset += copied;
                m_framesSubmitted += copied;
                if (out->offset >= out->frames)
                {
                  if (!extra)
                    m_outFifo.pop_front();
                  else
                    m_silence.frames = 0;
                }
              }
            }
          }
        }
      }
    }

    // 20ms 量级的等待；有数据时 AddData 会立刻 Set 事件
    m_dataEvent.Wait(5ms);
    m_dataEvent.Reset();
  }

  CLog::LogF(LOGINFO, "thread end: ActiveAE");
}

// #142 S4b（上游 ActiveAE.cpp:3034-3068）：直通判定 = 设置开启 + 该类型允许 + 设备能力支持该 RAW 格式。
// 本仓无 audiooutput.config（AE_CONFIG_FIXED）概念，跳过上游那一条；设置值在 m_settings（S5 由 UI 接）。
bool CActiveAE::IsTrueHDPassthrough() const
{
  // 上游 ActiveAE.cpp:2556-2560
  return m_rawMode && m_outFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD;
}

namespace
{
// #142 S5：官方「音频直通」三档（0 关闭 / 1 自动 / 2 强制开启；默认 0 关闭）。
// 进程级：桥通过 CActiveAE::SetGlobalPassthroughMode 写，引擎在 SupportsRaw 读。
std::atomic<int> g_passthroughMode{0};
} // namespace

void CActiveAE::SetGlobalPassthroughMode(int mode)
{
  g_passthroughMode.store(mode == 1 ? 1 : (mode == 2 ? 2 : 0));
}

int CActiveAE::GetGlobalPassthroughMode()
{
  return g_passthroughMode.load();
}

bool CActiveAE::ConsumePassthroughFailure()
{
  return m_passthroughFailed.exchange(false);
}

bool CActiveAE::SupportsRaw(AEAudioFormat& format)
{
  // 官方「音频直通」三档（#142 S5）：关闭直接否；自动按设备能力；强制开启跳过设备能力探测。
  const int passthroughMode = GetGlobalPassthroughMode();
  if (passthroughMode == 0)
    return false;

  // check if the format is enabled in settings
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_AC3 && !m_settings.ac3passthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTS_512 && !m_settings.dtspassthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTS_1024 && !m_settings.dtspassthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTS_2048 && !m_settings.dtspassthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD_CORE && !m_settings.dtspassthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_EAC3 && !m_settings.eac3passthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD && !m_settings.truehdpassthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD && !m_settings.dtshdpassthrough)
    return false;
  if (format.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD_MA && !m_settings.dtshdpassthrough)
    return false;

  // 强制开启：不信设备能力表直接尝试（打开失败由播放器收到 m_passthroughFailed 后回退 PCM）
  if (passthroughMode == 2)
    return true;

  return SupportsFormat(m_settings.passthroughdevice, format);
}

// 上游 ActiveAE.cpp:3070-3073：m_settings.usesdtscorefallback（Kodi 默认 true）。
bool CActiveAE::UsesDtsCoreFallback()
{
  return m_settings.usesdtscorefallback;
}

// #142 S4b：按输出格式选 sink（上游由 CAESinkFactory+ActiveAESink 设备列表完成；本仓只有两个 sink，
// 且直通只能走 WASAPI（XAudio m_onlyPCM）、PCM 只走 XAudio）。
std::unique_ptr<IAudioDeviceSink> CActiveAE::CreateSinkFor(const AEAudioFormat& format)
{
  // #144（评审补测）：自测注入的假 sink 优先（生产路径 m_sinkFactoryForTest 为空）
  if (m_sinkFactoryForTest)
    return m_sinkFactoryForTest(format);
  if (format.m_dataFormat == AE_FMT_RAW)
    return std::make_unique<CAESinkWASAPI>();
  return std::make_unique<CAESinkXAudio>();
}

CAESinkXAudio* CActiveAE::XAudioSink()
{
  return dynamic_cast<CAESinkXAudio*>(m_sink.get());
}

// 上游 ActiveAESink.cpp:100-160 SupportsFormat(device, format) 的判定逻辑（逐段照搬）：
// 设备串在本仓只可能是 "default" 或设备 id（没有 "WASAPI:name|friendly" 前缀）；
// 设备能力列表来自 CAESinkWASAPI::EnumerateDevicesEx（按需枚举一次后缓存）。
bool CActiveAE::SupportsFormat(const std::string& device, AEAudioFormat& format)
{
  if (!m_wasapiDevicesEnumerated)
  {
    CAESinkWASAPI::EnumerateDevicesEx(m_wasapiDevices, true);
    m_wasapiDevicesEnumerated = true;
  }

  // 上游设备串可能带 "driver:" 前缀（"WASAPI:default"）；本仓 settings.passthroughdevice 直接存设备名，
  // 兼容剥掉 "WASAPI:" 前缀的写法
  std::string devName = device;
  const std::string prefix = "WASAPI:";
  if (devName.rfind(prefix, 0) == 0)
    devName.erase(0, prefix.size());

  for (auto& info : m_wasapiDevices)
  {
    if (info.m_deviceName != devName)
      continue;

    bool isRaw = format.m_dataFormat == AE_FMT_RAW;
    bool formatExists = false;

    // PCM sample rate
    unsigned int samplerate = format.m_sampleRate;

    if (isRaw && info.m_wantsIECPassthrough)
    {
      switch (format.m_streamInfo.m_type)
      {
        case CAEStreamInfo::STREAM_TYPE_EAC3:
          samplerate = 192000;
          break;

        case CAEStreamInfo::STREAM_TYPE_TRUEHD:
          if (format.m_streamInfo.m_sampleRate == 48000 ||
              format.m_streamInfo.m_sampleRate == 96000 ||
              format.m_streamInfo.m_sampleRate == 192000)
            samplerate = 192000;
          else
            samplerate = 176400;
          break;

        case CAEStreamInfo::STREAM_TYPE_DTSHD:
        case CAEStreamInfo::STREAM_TYPE_DTSHD_MA:
          samplerate = 192000;
          break;

        default:
          break;
      }
      formatExists = std::find(info.m_streamTypes.begin(), info.m_streamTypes.end(),
                               format.m_streamInfo.m_type) != info.m_streamTypes.end();
    }
    else if (isRaw && !info.m_wantsIECPassthrough)
    {
      samplerate = 48000;
      formatExists = std::find(info.m_streamTypes.begin(), info.m_streamTypes.end(),
                               format.m_streamInfo.m_type) != info.m_streamTypes.end();
    }
    else // PCM case
    {
      formatExists = std::find(info.m_dataFormats.begin(), info.m_dataFormats.end(),
                               format.m_dataFormat) != info.m_dataFormats.end();
    }

    // check if samplerate is available
    if (formatExists)
    {
      return std::find(info.m_sampleRates.begin(), info.m_sampleRates.end(), samplerate) !=
             info.m_sampleRates.end();
    }
    return false;
  }
  return false;
}
