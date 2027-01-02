// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/VideoPlayerAudio.cpp（GPL-2.0-or-later）。
// 22.0 对齐（#138 S5b）：构造增 messageQueueTimeSize（SetMaxDataSize=18*t/8 MB、SetMaxTimeSize=t）；
// UpdatePlayerInfo 输出队列时长并把 LiveBitRate/QueueLevel/QueueDataLevel 上报 ProcessInfo。
// 未跟：unique_lock CTAD（同 S2 结论）。
//
// 补丁（相对 Kodi，逐条）：
//   1. CDVDFactoryCodec::CreateAudioCodec → m_codecFactory 注入（见 PlayerFactory.h）。
//   2. 直通（passthrough）：#142 S3 已按 22.0 恢复——allowpassthrough / GetPassthroughStreamType /
//      SwitchCodecIfNeeded / NeedPassthrough / SetSyncType(bool)（上游代码逐段），不做偏离。
//   3. downmix 矩阵与 centerMixLevel 计算删除（无混音路径，声道直出）。
//   4. GetMaxPassthroughOffSyncDuration 使用常量 50 ms（Kodi 的 advancedsettings 默认值）。
//   5. CAEUtil::GetStdChannelsString → 本地 ChannelsToString（只用于播放信息）。
//   6. CLog::Log 的 {} 占位符改用 LogF。

#include "kodi/player/VideoPlayerAudio.h"

#include "kodi/audio/AudioFormatCheck.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/MathUtils.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/platform/StringUtils.h"
#include "kodi/platform/TimeUtils.h"
#include "kodi/player/ProcessInfo.h"

#include <cmath>
#include <iomanip>
#include <mutex>
#include <sstream>

// windows.h 的 min/max 宏会打断 std::min/std::max（契约与 sink 头都会间接包含它）
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

using namespace std::chrono_literals;

namespace
{
// CAEUtil::GetStdChannelsString 的最小替身（只用于播放信息的 "2.0"/"5.1" 这类字符串）
std::string ChannelsToString(const CAEChannelInfo& layout)
{
  return std::to_string(layout.Count()) + " ch";
}

// Kodi 的 SYNC 类型（VideoPlayerAudio.cpp:598-609 的 synctypes 数组按同序）
constexpr int SYNC_DISCON = 0;
constexpr int SYNC_RESAMPLE = 1;
} // namespace

class CDVDMsgAudioCodecChange : public CDVDMsg
{
public:
  CDVDMsgAudioCodecChange(const CDVDStreamInfo& hints, std::unique_ptr<IAudioCodec> codec)
    : CDVDMsg(GENERAL_STREAMCHANGE), m_codec(std::move(codec)), m_hints(hints)
  {
  }
  ~CDVDMsgAudioCodecChange() override = default;

  std::unique_ptr<IAudioCodec> m_codec;
  CDVDStreamInfo m_hints;
};

CVideoPlayerAudio::CVideoPlayerAudio(IClock* pClock,
                                     CDVDMessageQueue& parent,
                                     CProcessInfo& processInfo,
                                     double messageQueueTimeSize,
                                     AudioCodecFactory codecFactory)
  : CThread("VideoPlayerAudio"),
    IDVDStreamPlayerAudio(processInfo),
    m_pClock(pClock),
    m_messageQueue("audio"),
    m_messageParent(parent),
    m_codecFactory(std::move(codecFactory)),
    m_engine(std::make_unique<CActiveAE>())
{
  m_audioClock = 0;
  m_speed = DVD_PLAYSPEED_NORMAL;
  m_stalled = true;
  m_paused = false;
  m_syncState = IDVDStreamPlayer::SYNC_STARTING;
  m_synctype = SYNC_DISCON;
  m_prevsynctype = -1;
  m_prevskipped = false;
  m_maxspeedadjust = 0.0;
  m_disconAdjustTimeMs = static_cast<int>(processInfo.GetMaxPassthroughOffSyncDuration());

  // 22.0：队列按时间窗换算 —— 18 * t/8 MB 装得下 18 Mbit/s（TrueHD 峰值）跑 t 秒
  //（默认 t=8.0 s → 18 MB，与 21.1 常量相同）
  m_messageQueue.SetMaxDataSize(static_cast<int>(18 * messageQueueTimeSize / 8 * 1024 * 1024));
  m_messageQueue.SetMaxTimeSize(messageQueueTimeSize);

  m_engine->Initialize();
  // 与 Kodi 一致：AE 负责造流（IAE::MakeStream），并把 IClock 交给它读
  m_audioSink.reset(static_cast<CAudioSinkAE*>(m_engine->MakeSink(m_pClock)));
}

CVideoPlayerAudio::~CVideoPlayerAudio()
{
  StopThread();
}

bool CVideoPlayerAudio::OpenStream(CDVDStreamInfo hints)
{
  CLog::LogF(LOGINFO, "Finding audio codec for: {}", static_cast<int>(hints.codec));

  if (!m_codecFactory)
  {
    CLog::LogF(LOGERROR, "CVideoPlayerAudio::OpenStream - no audio codec factory injected");
    return false;
  }

  // #142 S5：新流重新给直通一次机会（官方 fallback 只作用于当次重开）
  m_passthroughFallback = false;

  // 22.0 VideoPlayerAudio.cpp:81-94：直通可用性（sync-to-display 开启或实时流时禁用）+ 流类型探测
  bool allowpassthrough = true;
  if (auto* sc = CServiceBroker::GetSettingsComponent())
    allowpassthrough =
        !sc->GetSettings()->GetBool(CSettings::SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK);
  if (m_processInfo.IsRealtimeStream())
    allowpassthrough = false;
  // #142 S5（官方 TrimPlayerView case 22）：倍速 ≠ 1.0 强制关闭直通（暂停不算）
  if (m_speed != DVD_PLAYSPEED_NORMAL && m_speed != DVD_PLAYSPEED_PAUSE)
    allowpassthrough = false;
  CAEStreamInfo::DataType streamType =
      m_audioSink->GetPassthroughStreamType(hints.codec, hints.samplerate, hints.profile);
  std::unique_ptr<IAudioCodec> codec = m_codecFactory(
      hints, m_processInfo, allowpassthrough, m_processInfo.AllowDTSHDDecode(), streamType);
  if (!codec)
  {
    CLog::LogF(LOGERROR, "Unsupported audio codec");
    return false;
  }

  if (m_messageQueue.IsInited())
    m_messageQueue.Put(std::make_shared<CDVDMsgAudioCodecChange>(hints, std::move(codec)), 0);
  else
  {
    OpenStream(hints, std::move(codec));
    m_messageQueue.Init();
    CLog::LogF(LOGINFO, "Creating audio thread");
    Create();
  }
  return true;
}

void CVideoPlayerAudio::OpenStream(CDVDStreamInfo& hints, std::unique_ptr<IAudioCodec> codec)
{
  m_pAudioCodec = std::move(codec);

  m_processInfo.ResetAudioCodecInfo();

  // 保存流提示
  m_streaminfo.Assign(hints, true);

  // 用解码器报的格式补全 hint（有些容器不给采样率/声道数）
  const AEAudioFormat codecFormat = m_pAudioCodec->GetFormat();
  const int channelsFromCodec = static_cast<int>(codecFormat.m_channelLayout.Count());
  const int samplerateFromCodec = static_cast<int>(codecFormat.m_sampleRate);

  if (channelsFromCodec > 0)
    m_streaminfo.channels = channelsFromCodec;
  if (samplerateFromCodec > 0)
    m_streaminfo.samplerate = samplerateFromCodec;

  // 22.0 VideoPlayerAudio.cpp:126-129：只有刚拿到采样率时，之前那次 CreateAudioCodec 没法开直通 → 重选
  if (hints.samplerate != m_streaminfo.samplerate)
    SwitchCodecIfNeeded();

  m_audioClock = 0;
  m_stalled = m_messageQueue.GetPacketCount(CDVDMsg::DEMUXER_PACKET) == 0;

  m_prevsynctype = -1;
  m_synctype = SYNC_DISCON;

  // Kodi VideoPlayerAudio.cpp:135-138：用显示时钟或实时流时走重采样纠偏
  bool useDisplayAsClock = false;
  if (auto* sc = CServiceBroker::GetSettingsComponent())
    useDisplayAsClock =
        sc->GetSettings()->GetBool(CSettings::SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK);

  if (useDisplayAsClock || m_processInfo.IsRealtimeStream())
    m_synctype = SYNC_RESAMPLE;
  m_baseSynctype = m_synctype;

  if (m_synctype == SYNC_DISCON)
    CLog::LogF(LOGINFO, "Allowing max Out-Of-Sync Value of {} ms", m_disconAdjustTimeMs);

  m_prevskipped = false;
  m_maxspeedadjust = 5.0;

  m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_AVCHANGE));
  m_syncState = IDVDStreamPlayer::SYNC_STARTING;
}

void CVideoPlayerAudio::CloseStream(bool bWaitForBuffers)
{
  const bool bWait = bWaitForBuffers && m_speed > 0 && !m_engine->IsSuspended();

  if (bWait)
    m_messageQueue.WaitUntilEmpty();

  m_messageQueue.Abort();
  // 音频线程可能正卡在 CDVDAudio::AddPackets 的重试循环里（每 1 ms 一轮、最长等 ~1 s 超时）：
  // 先把它打断，StopThread 才能立刻收尾（t30 的另一半）。
  m_audioSink->AbortAddPackets();

  CLog::LogF(LOGINFO, "Waiting for audio thread to exit");

  StopThread();
  CLog::LogF(LOGDEBUG, "Audio thread exited");

  CLog::LogF(LOGINFO, "Closing audio device");
  if (bWait)
  {
    m_bStop = false;
    m_audioSink->Drain();
    m_bStop = true;
  }
  // 非等待路径不调 m_audioSink->Flush()：`CActiveAE::FlushStream()` 会把 sink 标成
  // 「需要重建」，而 18 ms 后 `Destroy(true)` 又把它拆掉 —— 主机日志实测「Closing audio device」
  // 之后紧接着出现 `AESinkXAudio: initialized` + `rebuilding resampler`，建出一个没人用的 voice
  // （t30）。已提交音频由随后的 `CloseStream`/`Deinitialize` 丢掉，不必先 Flush 一次。

  m_audioSink->Destroy(true);

  m_messageQueue.End();

  CLog::LogF(LOGINFO, "Deleting audio codec");
  if (m_pAudioCodec)
  {
    m_pAudioCodec->Dispose();
    m_pAudioCodec.reset();
  }
}

void CVideoPlayerAudio::OnStartup()
{
}

void CVideoPlayerAudio::UpdatePlayerInfo()
{
  std::ostringstream s;
  s << "aq:" << std::setw(2) << std::min(99, m_messageQueue.GetLevel());
  s << "% " << std::fixed << std::setprecision(3) << m_messageQueue.GetTimeSize();
  s << "s, Kb/s:" << std::fixed << std::setprecision(2) << m_audioStats.GetBitrate() / 1024.0;

  if (m_synctype == SYNC_DISCON)
    s << ", a/v corrections (" << m_disconAdjustTimeMs << "ms): " << m_disconAdjustCounter;
  else if (m_synctype == SYNC_RESAMPLE)
    s << ", rr:" << std::fixed << std::setprecision(5) << 1.0 / m_audioSink->GetResampleRatio();

  SInfo info;
  info.info = s.str();
  info.pts = m_audioSink->GetPlayingPts();
  info.passthrough = m_pAudioCodec && m_pAudioCodec->NeedPassthrough();

  std::unique_lock<CCriticalSection> lock(m_info_section);
  m_info = info;

  // 22.0：直播码率与队列水位上报 ProcessInfo（供状态视图/调试）
  m_processInfo.SetAudioLiveBitRate(static_cast<int>(m_audioStats.GetBitrate()));
  m_processInfo.SetAudioQueueLevel(std::min(99, m_messageQueue.GetLevel()));
  m_processInfo.SetAudioQueueDataLevel(std::min(99, m_messageQueue.GetLevel(true)));
}

void CVideoPlayerAudio::Process()
{
  CLog::LogF(LOGINFO, "running thread: CVideoPlayerAudio::Process()");

  DVDAudioFrame audioframe = {};
  audioframe.nb_frames = 0;
  audioframe.framesOut = 0;
  m_audioStats.Start();
  m_disconAdjustCounter = 0;

  bool onlyPrioMsgs = false;

  while (!m_bStop)
  {
    std::shared_ptr<CDVDMsg> pMsg;
    auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::duration<double, std::ratio<1>>(m_audioSink->GetCacheTime()));

    int priority = 1;
    // 需要新音频帧吗？
    if (m_syncState == IDVDStreamPlayer::SYNC_STARTING ||
        m_processInfo.IsTempoAllowed(static_cast<float>(m_speed) / DVD_PLAYSPEED_NORMAL) ||
        m_speed < DVD_PLAYSPEED_PAUSE ||
        (m_speed > DVD_PLAYSPEED_NORMAL && m_pClock && m_audioClock < m_pClock->GetClock()))
      priority = 0;

    if (m_syncState == IDVDStreamPlayer::SYNC_WAITSYNC)
      priority = 1;

    if (m_paused)
      priority = 1;

    if (onlyPrioMsgs)
    {
      priority = 1;
      timeout = 0ms;
    }

    MsgQueueReturnCode ret = m_messageQueue.Get(pMsg, timeout, priority);

    onlyPrioMsgs = false;

    if (MSGQ_IS_ERROR(ret))
    {
      if (!m_messageQueue.ReceivedAbortRequest())
        CLog::LogF(LOGERROR, "MSGQ_IS_ERROR returned true ({})", static_cast<int>(ret));

      break;
    }
    else if (ret == MSGQ_TIMEOUT)
    {
      if (ProcessDecoderOutput(audioframe))
      {
        onlyPrioMsgs = true;
        continue;
      }

      // 只等优先消息时，这不算 stall
      if (priority)
        continue;

      if (m_processInfo.IsTempoAllowed(static_cast<float>(m_speed) / DVD_PLAYSPEED_NORMAL) &&
          !m_stalled && m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
      {
        if (m_syncTimer.IsTimePast())
        {
          CLog::LogF(LOGINFO, "CVideoPlayerAudio::Process - stream stalled");
          m_stalled = true;
        }
      }
      if (timeout == 0ms)
        CThread::Sleep(10ms);

      continue;
    }

    // 处理消息
    if (pMsg->IsType(CDVDMsg::GENERAL_SYNCHRONIZE))
    {
      if (std::static_pointer_cast<CDVDMsgGeneralSynchronize>(pMsg)->Wait(100ms, SYNCSOURCE_AUDIO))
        CLog::LogF(LOGDEBUG, "CVideoPlayerAudio - CDVDMsg::GENERAL_SYNCHRONIZE");
      else
        m_messageQueue.Put(pMsg, 1); // 放回优先队列，先处理别的
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_RESYNC))
    {
      // 播放控制让我们按它给的时钟开始
      const double pts = std::static_pointer_cast<CDVDMsgDouble>(pMsg)->m_value;
      CLog::LogF(LOGDEBUG, "CVideoPlayerAudio - CDVDMsg::GENERAL_RESYNC({:f}), level: {}, cache: {:f}",
                 pts, m_messageQueue.GetLevel(), m_audioSink->GetDelay());

      const double delay = m_audioSink->GetDelay();
      if (pts > m_audioClock - delay + 0.5 * DVD_TIME_BASE)
      {
        m_audioSink->Flush();
      }
      m_audioClock = pts + delay;
      if (m_speed != DVD_PLAYSPEED_PAUSE)
        m_audioSink->Resume();
      m_syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_syncTimer.Set(3000ms);
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_RESET))
    {
      if (m_pAudioCodec)
        m_pAudioCodec->Reset();
      m_audioSink->Flush();
      m_stalled = true;
      m_audioClock = 0;
      audioframe.nb_frames = 0;
      m_syncState = IDVDStreamPlayer::SYNC_STARTING;
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_FLUSH))
    {
      const bool sync = std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value;
      m_audioSink->Flush();
      m_stalled = true;
      m_audioClock = 0;
      audioframe.nb_frames = 0;

      if (sync)
      {
        m_syncState = IDVDStreamPlayer::SYNC_STARTING;
        m_audioSink->Pause();
      }

      if (m_pAudioCodec)
        m_pAudioCodec->Reset();
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_EOF))
    {
      CLog::LogF(LOGDEBUG, "CVideoPlayerAudio - CDVDMsg::GENERAL_EOF");
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SETSPEED))
    {
      const double speed = std::static_pointer_cast<CDVDMsgInt>(pMsg)->m_value;

      const float rate = static_cast<float>(speed) / DVD_PLAYSPEED_NORMAL;
      const bool wasNormalSpeed = (m_speed == DVD_PLAYSPEED_NORMAL);
      if (m_processInfo.IsTempoAllowed(rate))
      {
        if (speed != m_speed)
        {
          if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
          {
            m_audioSink->Resume();
            m_stalled = false;
          }
        }
        // 倍速交给音频引擎的 atempo（保持音调）：sink 只记录「用户选的倍速」，
        // 纠偏仍走 rr → swr。两者在引擎里彻底分开（见 CActiveAE::SetStreamSpeed）。
        m_audioSink->SetSpeed(rate);
        m_speed = static_cast<int>(speed);

        // 倍速期间开 resample 纠偏（SyncStream 的 rr 只在 resampleMode 下计算）；
        // 回 1.0 时恢复开流时的原始 synctype。
        const bool wantResample =
            std::abs(rate - 1.0f) > 1e-3f || m_baseSynctype == SYNC_RESAMPLE;
        const int want = wantResample ? SYNC_RESAMPLE : SYNC_DISCON;
        // #142 S5（官方 TrimPlayerView case 22：倍速 ≠ 1.0 强制关闭直通，回 1.0 恢复）：
        // 跨过 1.0 边界时先在 synctype 落定后走 SwitchCodecIfNeeded 原地换码器
        // （直通 ↔ PCM，等价官方的 setAudioPassthrough + rePlay，不重开播放），
        // 下一帧格式变化会让 sink 重建。synctype 先算是为了回 1.0 时 SwitchCodecIfNeeded
        // 里的 `m_synctype == SYNC_RESAMPLE` 判定不残留倍速期的 RESAMPLE。
        const bool speedBoundary = (wasNormalSpeed != (m_speed == DVD_PLAYSPEED_NORMAL));
        if (m_synctype != want || speedBoundary)
        {
          if (m_synctype != want)
            m_synctype = want;
          if (speedBoundary)
          {
            // #144（评审 P3）：只有真换了码器才需要丢弃这一帧（旧帧形状与新码器不符）；
            // SwitchCodecIfNeeded 返回 false（例如本来就是 PCM）时保留当前帧，避免白丢一帧。
            if (SwitchCodecIfNeeded())
            {
              audioframe.nb_frames = 0;
              audioframe.framesOut = 0;
            }
          }
          // 换码器之后按实际码器重放一遍（直通时 RESAMPLE 要退回 SYNC_DISCON 的上游规则）
          SetSyncType(m_pAudioCodec && m_pAudioCodec->NeedPassthrough());
        }
      }
      else
      {
        m_audioSink->Pause();
        m_speed = static_cast<int>(speed);
      }
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_STREAMCHANGE))
    {
      auto msg = std::static_pointer_cast<CDVDMsgAudioCodecChange>(pMsg);
      OpenStream(msg->m_hints, std::move(msg->m_codec));
      msg->m_codec = nullptr;
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_PAUSE))
    {
      m_paused = std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value;
      CLog::LogF(LOGDEBUG, "CVideoPlayerAudio - CDVDMsg::GENERAL_PAUSE: {}", m_paused);
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_REQUEST_STATE))
    {
      SStateMsg msg;
      msg.player = VideoPlayer_AUDIO;
      msg.syncState = m_syncState;
      m_messageParent.Put(
          std::make_shared<CDVDMsgType<SStateMsg>>(CDVDMsg::PLAYER_REPORT_STATE, msg));
    }
    else if (pMsg->IsType(CDVDMsg::DEMUXER_PACKET))
    {
      DemuxPacket* pPacket = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacket();
      const bool bPacketDrop = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacketDrop();

      if (bPacketDrop)
      {
        if (m_syncState != IDVDStreamPlayer::SYNC_STARTING)
        {
          m_audioSink->Drain();
          m_audioSink->Flush();
          audioframe.nb_frames = 0;
        }
        m_syncState = IDVDStreamPlayer::SYNC_STARTING;
        continue;
      }

      if (!m_processInfo.IsTempoAllowed(static_cast<float>(m_speed) / DVD_PLAYSPEED_NORMAL) &&
          m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
      {
        continue;
      }

      if (!m_pAudioCodec->AddData(*pPacket))
      {
        m_messageQueue.PutBack(pMsg);
        onlyPrioMsgs = true;
        continue;
      }

      m_audioStats.AddSampleBytes(pPacket->iSize);
      UpdatePlayerInfo();

      if (ProcessDecoderOutput(audioframe))
      {
        onlyPrioMsgs = true;
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_DISPLAY_RESET))
    {
      m_displayReset = true;
    }
  }
}

bool CVideoPlayerAudio::ProcessDecoderOutput(DVDAudioFrame& audioframe)
{
  // #142 S5：直通 sink 打开失败（设备不支持 / 被占用）→ 本次流回退 PCM。等价官方 1206 的
  // audioPassthroughFallback 重开（IjkVideoView：setAudioPassthroughFallback(1) + rePlay）：
  // 置 fallback 标记后 SwitchCodecIfNeeded 以 allowpassthrough=false 换回 PCM 解码器，
  // 下一帧格式变化触发 sink 重建。
  if (m_pAudioCodec && m_pAudioCodec->NeedPassthrough() && m_audioSink->ConsumePassthroughFailure())
  {
    CLog::LogF(LOGWARNING, "CVideoPlayerAudio: passthrough failed - falling back to PCM");
    m_passthroughFallback = true;
    if (SwitchCodecIfNeeded())
    {
      audioframe.nb_frames = 0;
      audioframe.framesOut = 0;
      return false;
    }
  }

  if (audioframe.nb_frames <= audioframe.framesOut)
  {
    audioframe.hasDownmix = false;

    m_pAudioCodec->GetData(audioframe);

    if (audioframe.nb_frames == 0)
      return false;

    audioframe.hasTimestamp = true;
    if (audioframe.pts == DVD_NOPTS_VALUE)
    {
      audioframe.pts = m_audioClock;
      audioframe.hasTimestamp = false;
    }
    else
    {
      m_audioClock = audioframe.pts;
    }

    // 解码器可能上报非法格式（AE_FMT_INVALID，见 t20）。此时不能交给 sink / AE / XAudio2：
    // 丢掉这一帧、只记一条 ERROR，无音频继续播视频（Kodi 的 CDVDAudio::Create 失败语义）。
    // 必须把 nb_frames/framesOut 清零，否则 ProcessDecoderOutput 会一直复用这一帧
    // （audioframe.nb_frames > framesOut 恒成立）→ 播放线程空转，主线程被看门狗记成卡死。
    if (!KodiAudio::IsValidAudioFormat(audioframe.format))
    {
      if (!m_formatInvalid)
      {
        m_formatInvalid = true;
        CLog::LogF(LOGERROR,
                   "CVideoPlayerAudio - decoder reported invalid audio format (dataFormat={}, {} Hz, "
                   "{} ch) — dropping audio, video continues",
                   static_cast<int>(audioframe.format.m_dataFormat), audioframe.format.m_sampleRate,
                   static_cast<int>(audioframe.format.m_channelLayout.Count()));
      }
      audioframe.nb_frames = 0;
      audioframe.framesOut = 0;
      // 这里不设 m_stalled：m_stalled 是 CVideoPlayer::HandlePlaySpeed 的输入，会被当成
      // 「音频停摆」而触发缓存/重同步判断。格式非法不是停摆（永远不会有音频），
      // 由 m_formatInvalid 记账、让视频单独播即可。
      return false;
    }

    // The sample rate has changed or we just got it for the first time for this stream.
    // See if we should enable/disable passthrough due to it（22.0 VideoPlayerAudio.cpp:480-489）
    if (audioframe.format.m_sampleRate &&
        m_streaminfo.samplerate != static_cast<int>(audioframe.format.m_sampleRate))
    {
      m_streaminfo.samplerate = audioframe.format.m_sampleRate;
      if (SwitchCodecIfNeeded())
      {
        audioframe.nb_frames = 0;
        return false;
      }
    }

    // if stream switches to realtime, disable pass through or switch to resample（:491-501）
    if (m_processInfo.IsRealtimeStream() && m_synctype != SYNC_RESAMPLE)
    {
      m_synctype = SYNC_RESAMPLE;
      if (SwitchCodecIfNeeded())
      {
        audioframe.nb_frames = 0;
        return false;
      }
    }

    // Display reset event has occurred. See if we should enable passthrough（:503-511）
    if (m_displayReset)
    {
      if (SwitchCodecIfNeeded())
      {
        audioframe.nb_frames = 0;
        return false;
      }
    }

    // 解码出一帧：格式不匹配就重建 sink（Kodi VideoPlayerAudio.cpp:507-522）
    if (!m_audioSink->IsValidFormat(audioframe))
    {
      if (m_speed)
        m_audioSink->Drain();

      m_audioSink->Destroy(false);

      if (!m_audioSink->Create(audioframe, m_streaminfo.codec, m_synctype == SYNC_RESAMPLE))
      {
        // 建 sink 失败（设备忙 / 格式不支持）：同样吃掉这一帧，否则上层会无限重试同一帧
        CLog::LogF(LOGERROR, "{} - failed to create audio renderer", __FUNCTION__);
        audioframe.nb_frames = 0;
        audioframe.framesOut = 0;
        // 同上：不设 m_stalled（那是「音频停摆」信号，会被 HandlePlaySpeed 拿去判缓存），
        // 只吃掉这一帧，避免上层无限重试。
        return false;
      }

      m_prevsynctype = -1;

      if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
        m_audioSink->Resume();
    }

    m_audioSink->SetDynamicRangeCompression(
        static_cast<long>(m_processInfo.GetVideoSettings().m_VolumeAmplification * 100));

    SetSyncType(audioframe.passthrough);
  }

  if (m_synctype == SYNC_DISCON)
  {
    // clock feedback 路径：误差超阈值才动时钟，并把修正量交给 sink（VideoPlayerAudio.cpp:536-549）
    const double syncerror = m_audioSink->GetSyncError();

    if (std::abs(syncerror) > DVD_MSEC_TO_TIME(m_disconAdjustTimeMs))
    {
      const double correction = m_pClock->ErrorAdjust(syncerror, "CVideoPlayerAudio::OutputPacket");
      if (correction != 0)
      {
        m_audioSink->SetSyncErrorCorrection(-correction);
        m_disconAdjustCounter++;
      }
    }
  }

  const int framesOutput = static_cast<int>(m_audioSink->AddPackets(audioframe));

  // 猜下一个 pts
  if (audioframe.nb_frames > 0)
    m_audioClock += audioframe.duration * (static_cast<double>(framesOutput) / audioframe.nb_frames);

  audioframe.framesOut += framesOutput;

  // 告诉父线程：音频已经起来
  if (m_syncState == IDVDStreamPlayer::SYNC_STARTING)
  {
    const double cachetotal = m_audioSink->GetCacheTotal();
    const double cachetime = m_audioSink->GetCacheTime();
    if (cachetotal > 0.0 && cachetime >= cachetotal * 0.75)
    {
      m_syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
      m_stalled = false;
      SStartMsg msg;
      msg.player = VideoPlayer_AUDIO;
      msg.cachetotal = m_audioSink->GetMaxDelay() * DVD_TIME_BASE;
      msg.cachetime = m_audioSink->GetDelay();
      msg.timestamp = audioframe.hasTimestamp ? audioframe.pts : DVD_NOPTS_VALUE;
      m_messageParent.Put(std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED, msg));

      m_streaminfo.channels = static_cast<int>(audioframe.format.m_channelLayout.Count());
      m_processInfo.SetAudioChannels(ChannelsToString(audioframe.format.m_channelLayout));
      m_processInfo.SetAudioSampleRate(static_cast<int>(audioframe.format.m_sampleRate));
      m_processInfo.SetAudioBitsPerSample(audioframe.bits_per_sample);
      m_processInfo.SetAudioDecoderName(m_pAudioCodec->GetName());
      m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_AVCHANGE));
    }
  }

  return true;
}

void CVideoPlayerAudio::SetSyncType(bool passthrough)
{
  // 22.0 VideoPlayerAudio.cpp:595-625（#142 S3 恢复 passthrough 分支）
  if (passthrough && m_synctype == SYNC_RESAMPLE)
    m_synctype = SYNC_DISCON;

  double maxspeedadjust = 0.0;
  if (m_synctype == SYNC_RESAMPLE)
    maxspeedadjust = m_maxspeedadjust;

  if (m_pClock)
    m_pClock->SetMaxSpeedAdjust(maxspeedadjust);

  if (m_synctype != m_prevsynctype)
  {
    const char* synctypes[] = {"clock feedback", "resample", "invalid"};
    const int synctype = (m_synctype >= 0 && m_synctype <= 1) ? m_synctype : 2;
    CLog::LogF(LOGDEBUG, "CVideoPlayerAudio:: synctype set to {}: {}", m_synctype, synctypes[synctype]);
    m_prevsynctype = m_synctype;
    m_audioSink->SetResampleMode(m_synctype == SYNC_RESAMPLE ? 1 : 0);
  }
}

// 22.0 VideoPlayerAudio.cpp:650-680（#142 S3）
bool CVideoPlayerAudio::SwitchCodecIfNeeded()
{
  if (m_displayReset)
    CLog::LogF(LOGINFO, "CVideoPlayerAudio: display reset occurred, checking for passthrough");
  else
    CLog::LogF(LOGDEBUG, "CVideoPlayerAudio: stream props changed, checking for passthrough");

  m_displayReset = false;

  bool allowpassthrough = true;
  if (auto* sc = CServiceBroker::GetSettingsComponent())
    allowpassthrough =
        !sc->GetSettings()->GetBool(CSettings::SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK);
  if (m_processInfo.IsRealtimeStream() || m_synctype == SYNC_RESAMPLE)
    allowpassthrough = false;
  // #142 S5：直通打开失败回退后本流保持 PCM；官方倍速 ≠ 1.0 强制关闭直通（暂停不算）
  if (m_passthroughFallback ||
      (m_speed != DVD_PLAYSPEED_NORMAL && m_speed != DVD_PLAYSPEED_PAUSE))
    allowpassthrough = false;

  CAEStreamInfo::DataType streamType = m_audioSink->GetPassthroughStreamType(
      m_streaminfo.codec, m_streaminfo.samplerate, m_streaminfo.profile);
  std::unique_ptr<IAudioCodec> codec = m_codecFactory(
      m_streaminfo, m_processInfo, allowpassthrough, m_processInfo.AllowDTSHDDecode(), streamType);

  if (!codec || codec->NeedPassthrough() == m_pAudioCodec->NeedPassthrough())
  {
    // passthrough state has not changed
    return false;
  }

  m_pAudioCodec = std::move(codec);

  return true;
}

void CVideoPlayerAudio::OnExit()
{
  CLog::LogF(LOGINFO, "thread end: CVideoPlayerAudio::OnExit()");
}

void CVideoPlayerAudio::SetSpeed(int speed)
{
  if (m_messageQueue.IsInited())
    m_messageQueue.Put(std::make_shared<CDVDMsgInt>(CDVDMsg::PLAYER_SETSPEED, speed), 1);
  else
    m_speed = speed;
}

void CVideoPlayerAudio::Flush(bool sync)
{
  m_messageQueue.Flush();
  m_messageQueue.Put(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_FLUSH, sync), 1);

  m_audioSink->AbortAddPackets();
}

bool CVideoPlayerAudio::AcceptsData() const
{
  return !m_messageQueue.IsFull();
}

bool CVideoPlayerAudio::HasData() const
{
  return m_messageQueue.GetDataSize() > 0;
}

int CVideoPlayerAudio::GetLevel() const
{
  return m_messageQueue.GetLevel();
}

bool CVideoPlayerAudio::IsInited() const
{
  return m_messageQueue.IsInited();
}

void CVideoPlayerAudio::SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority)
{
  m_messageQueue.Put(std::move(pMsg), priority);
}

void CVideoPlayerAudio::FlushMessages()
{
  m_messageQueue.Flush();
}

void CVideoPlayerAudio::SetDynamicRangeCompression(long drc)
{
  m_audioSink->SetDynamicRangeCompression(drc);
}

std::string CVideoPlayerAudio::GetPlayerInfo()
{
  std::unique_lock<CCriticalSection> lock(m_info_section);
  return m_info.info;
}

int CVideoPlayerAudio::GetAudioChannels()
{
  return m_streaminfo.channels;
}

double CVideoPlayerAudio::GetCurrentPts()
{
  return m_audioSink->GetPlayingPts();
}

bool CVideoPlayerAudio::IsPassthrough() const
{
  std::unique_lock<CCriticalSection> lock(m_info_section);
  return m_info.passthrough;
}
