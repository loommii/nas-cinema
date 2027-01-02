// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/VideoPlayerVideo.cpp（GPL-2.0-or-later）。
//
// 补丁（相对 Kodi，逐条）：
//   1. CDVDFactoryCodec::CreateVideoCodec → m_codecFactory 注入（见 PlayerFactory.h）。
//   2. CDVDCodecUtils::NormalizeFrameduration → PlayerUtils::NormalizeFrameduration（player/FrameDuration.h）。
//   3. CDVDOverlayContainer（字幕 overlay）不移植：ProcessOverlays 变空实现，字幕相关成员保留接口。
//   4. m_processInfo.GetVideoBufferManager().ReleasePools() 去掉：buffer 池归 codec/buffer 模块
//      （CProcessInfo 里也没有 CVideoBufferManager，见 ProcessInfo.h 顶部）。
//   5. hint.codecOptions 的 CODEC_FORCE_SOFTWARE 由 CVideoPlayer::OpenVideoStream 按
//      CPlayerOptions.forceSoftwareDecode 置入（issue #103）；
//      OpenStream 不设 CODEC_ALLOW_FALLBACK（本仓库硬解链恒允许回落，见 DVDVideoCodecFFmpeg.cpp）。
//   6. （22.0 起作废）原先因契约缺 codec_tag 去掉了 H264 的 codec_tag 判断；S5a 已把
//      CDVDStreamInfo::codec_tag 补回，S5b 按 22.0 恢复 `(H264 && (tag==0 || avc1 || avc2))` 条件，
//      并从 extradata 必需列表里去掉 AV1（22.0 改动）。
//   7. CDVDDemuxUtils::FreeDemuxPacket 不变（platform/DemuxPacketUtils.cpp 已实现）。
//   8. CLog::Log 的 {} 占位符改用 LogF（平台层 Log 是 printf 风格，见 platform/KodiLog.h）。
//   9. 22.0 对齐（#138 S5b）：
//      · 构造增 messageQueueTimeSize；队列数据上限 = 设置 videoplayer.queuedatasize 的 MB 数
//        （本工程无设置服务，取默认 128 MB）、时间窗 = messageQueueTimeSize（默认 8.0 s）；
//      · 精确 seek 丢画面状态机：ResetSeekDrop()（OpenStream / GENERAL_FLUSH 调用）、Process 记录
//        「首个保留包」的 dts/pts、ProcessDecoderOutput 把目标前的画面标 DVP_FLAG_DROPPED（上限 250 帧）；
//      · DROP_VERYLATE 在快进时即使 m_bAllowDrop=false 也要生效；OutputPicture 在快进时等待渲染缓冲
//        超时直接丢帧（让渲染池自然排空）；UpdatePlayerInfo() 上报 ProcessInfo（LiveBitRate/QueueLevel/
//        QueueDataLevel）；VC_EOF 启动消息带 timestampPending=true；日志用 avcodec_get_name；
//      · 立体模式开关由 RENDER_STEREO_MODE_* 宏改成 22.0 的 enum class RenderStereoMode；
//      · 未跟：unique_lock CTAD（同 S2 结论）。

#include "kodi/player/VideoPlayerVideo.h"

#include "kodi/contracts/Demuxer.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/MathUtils.h"
#include "kodi/platform/StringUtils.h"
#include "kodi/player/FrameDuration.h"
#include "kodi/player/ProcessInfo.h"
#include "kodi/player/overlay/DVDOverlay.h"
#include "kodi/player/overlay/DVDOverlayContainer.h"

#include <cmath>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>

// AV_DISPOSITION_* 在 libavformat 里，契约头只包含 libavcodec；
// av_get_pix_fmt_name 在 libavutil/pixdesc.h（日志里打印像素格式名，issue #111）。
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
}

// windows.h 的 min/max 宏会打断 std::min/std::max（契约 VideoRenderer.h 里间接包含它）
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

using namespace std::chrono_literals;

namespace
{
// 渲染器配置连续失败达到该次数即按致命错误处理（issue #111）：
// 1~2 次可能只是解码/渲染切换瞬间的过渡，3 次足以确认「选不出渲染器或渲染器起不来」。
constexpr int kRendererConfigureFailLimit = 3;
} // namespace

// 22.0：立体模式宏改成 enum class RenderStereoMode（见 contracts/PlaybackTypes.h）

class CDVDMsgVideoCodecChange : public CDVDMsg
{
public:
  CDVDMsgVideoCodecChange(const CDVDStreamInfo& hints, std::unique_ptr<IVideoCodec> codec)
    : CDVDMsg(GENERAL_STREAMCHANGE), m_codec(std::move(codec)), m_hints(hints)
  {
  }
  ~CDVDMsgVideoCodecChange() override = default;

  std::unique_ptr<IVideoCodec> m_codec;
  CDVDStreamInfo m_hints;
};

CVideoPlayerVideo::CVideoPlayerVideo(
    IClock* pClock,
    CDVDMessageQueue& parent,
    IRenderManager& renderManager,
    CProcessInfo& processInfo,
    double messageQueueTimeSize,
    std::function<std::unique_ptr<IVideoCodec>(CDVDStreamInfo&, CProcessInfo&)> codecFactory,
    CDVDOverlayContainer* pOverlayContainer)
  : CThread("VideoPlayerVideo"),
    IDVDStreamPlayerVideo(processInfo),
    m_messageQueue("video"),
    m_messageParent(parent),
    m_renderManager(renderManager),
    m_codecFactory(std::move(codecFactory)),
    m_pOverlayContainer(pOverlayContainer)
{
  m_pClock = pClock;

  m_speed = DVD_PLAYSPEED_NORMAL;

  // Kodi 原文是 false，由 CVideoPlayer::SetVideoSettings → SetSubtitleVisibleInternal 打开。
  // 我们的起播路径不保证调 SetVideoSettings（桥只在用户改设置时调），所以默认按
  // CVideoSettings::m_SubtitleOn 的默认值（true）：有字幕就显示，之后由 SetSubtitleVisible 覆盖。
  m_bRenderSubs = true;
  m_paused = false;
  m_syncState = IDVDStreamPlayer::SYNC_STARTING;
  m_iSubtitleDelay = 0;
  m_iLateFrames = 0;
  m_iDroppedRequest = 0;
  m_fForcedAspectRatio = 0;

  // 22.0：数据上限取设置 videoplayer.queuedatasize（默认 128 MB：128 Mbit/s UHD 蓝光跑 8 秒），
  // 时间窗由 messageQueueTimeSize 给（本工程无设置服务，直接用默认值）
  const int sizeMB = 128;
  m_messageQueue.SetMaxDataSize(sizeMB * 1024 * 1024);
  m_messageQueue.SetMaxTimeSize(messageQueueTimeSize);

  m_iDroppedFrames = 0;
  m_fFrameRate = 25;
  m_fStableFrameRate = 0.0;
  m_iFrameRateCount = 0;
  m_bAllowDrop = false;
  m_iFrameRateErr = 0;
  m_iFrameRateLength = 0;
  m_bFpsInvalid = false;
}

CVideoPlayerVideo::~CVideoPlayerVideo()
{
  m_bAbortOutput = true;
  StopThread();
}

double CVideoPlayerVideo::GetOutputDelay()
{
  double time = m_messageQueue.GetPacketCount(CDVDMsg::DEMUXER_PACKET);
  if (m_fFrameRate)
    time = (time * DVD_TIME_BASE) / m_fFrameRate;
  else
    time = 0.0;

  if (m_speed != 0)
    time = time * DVD_PLAYSPEED_NORMAL / abs(m_speed);

  return time;
}

std::unique_ptr<IVideoCodec> CVideoPlayerVideo::CreateCodec(CDVDStreamInfo& hint)
{
  if (!m_codecFactory)
  {
    CLog::LogF(LOGERROR, "CVideoPlayerVideo::CreateCodec - no codec factory injected");
    return nullptr;
  }
  return m_codecFactory(hint, m_processInfo);
}

bool CVideoPlayerVideo::OpenStream(CDVDStreamInfo hint)
{
  if (hint.flags & AV_DISPOSITION_ATTACHED_PIC)
    return false;
  if (!hint.extradata)
  {
    // codecs which require extradata（22.0：H264 按 codec_tag 区分，avc1/avc2/无 tag 才必须要；
    // AV1 不再强制要求 extradata）
    if (hint.codec == AV_CODEC_ID_NONE || hint.codec == AV_CODEC_ID_MPEG1VIDEO ||
        hint.codec == AV_CODEC_ID_MPEG2VIDEO ||
        (hint.codec == AV_CODEC_ID_H264 &&
         (hint.codec_tag == 0 || hint.codec_tag == MKTAG('a', 'v', 'c', '1') ||
          hint.codec_tag == MKTAG('a', 'v', 'c', '2'))) ||
        hint.codec == AV_CODEC_ID_HEVC || hint.codec == AV_CODEC_ID_MPEG4 ||
        hint.codec == AV_CODEC_ID_WMV3 || hint.codec == AV_CODEC_ID_VC1)
    {
      CLog::LogF(LOGERROR, "Codec id {} require extradata.", static_cast<int>(hint.codec));
      return false;
    }
  }

  CLog::LogF(LOGINFO, "Creating video codec: {}", avcodec_get_name(hint.codec));

  if (m_messageQueue.IsInited())
  {
    std::unique_ptr<IVideoCodec> codec = CreateCodec(hint);
    if (!codec)
    {
      CLog::LogF(LOGINFO, "CVideoPlayerVideo::OpenStream - could not open video codec");
    }

    SendMessage(std::make_shared<CDVDMsgVideoCodecChange>(hint, std::move(codec)), 0);
  }
  else
  {
    m_processInfo.ResetVideoCodecInfo();

    std::unique_ptr<IVideoCodec> codec = CreateCodec(hint);
    if (!codec)
    {
      CLog::LogF(LOGERROR, "CVideoPlayerVideo::OpenStream - could not open video codec");
      return false;
    }

    OpenStream(hint, std::move(codec));
    CLog::LogF(LOGINFO, "Creating video thread");
    m_messageQueue.Init();
    m_processInfo.SetLevelVQ(0);
    Create();
  }
  return true;
}

void CVideoPlayerVideo::OpenStream(CDVDStreamInfo& hint, std::unique_ptr<IVideoCodec> codec)
{
  CLog::LogF(LOGDEBUG, "CVideoPlayerVideo::OpenStream - open stream with codec: {}",
             avcodec_get_name(hint.codec));

  // 新流/解码器重开都要清掉上一轮的渲染失败累计（issue #111）。
  ResetFatalError();

  // 容器报的帧率通常不准
  if (hint.fpsrate && hint.fpsscale)
  {
    m_fFrameRate =
        DVD_TIME_BASE / PlayerUtils::NormalizeFrameduration(static_cast<double>(DVD_TIME_BASE) *
                                                            hint.fpsscale / hint.fpsrate);

    m_bFpsInvalid = false;
    m_processInfo.SetVideoFps(static_cast<float>(m_fFrameRate));
  }
  else
  {
    m_fFrameRate = 25;
    m_bFpsInvalid = true;
    m_processInfo.SetVideoFps(0);
  }

  m_ptsTracker.ResetVFRDetection();
  ResetFrameRateCalc();

  m_iDroppedRequest = 0;
  m_iLateFrames = 0;

  if (m_fFrameRate > 120 || m_fFrameRate < 5)
  {
    CLog::LogF(LOGERROR,
              "CVideoPlayerVideo::OpenStream - Invalid framerate {}, using forced 25fps and just "
              "trust timestamps",
              static_cast<int>(m_fFrameRate));
    m_fFrameRate = 25;
  }

  // 流里有 aspect 就用它
  if (hint.forced_aspect)
    m_fForcedAspectRatio = static_cast<float>(hint.aspect);
  else
    m_fForcedAspectRatio = 0.0f;

  if (m_pVideoCodec && m_pVideoCodec->Reconfigure(hint))
  {
    // 复用旧解码器
    codec = std::move(m_pVideoCodec);
  }

  m_pVideoCodec.reset();

  if (!codec)
  {
    CLog::LogF(LOGINFO, "Creating video codec: {}", avcodec_get_name(hint.codec));
    codec = CreateCodec(hint);
    if (!codec)
    {
      CLog::LogF(LOGERROR, "CVideoPlayerVideo::OpenStream - could not open video codec");
      m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_ABORT));
      StopThread();
    }
  }

  m_pVideoCodec = std::move(codec);
  m_hints.Assign(hint, true);
  m_stalled = m_messageQueue.GetPacketCount(CDVDMsg::DEMUXER_PACKET) == 0;
  m_rewindStalled = false;
  m_packets.clear();
  m_syncState = IDVDStreamPlayer::SYNC_STARTING;
  ResetSeekDrop();
  m_renderManager.ShowVideo(false);
}

// 22.0 新增（上游 :244-250）：重新开始「精确 seek 丢掉的包」跟踪
void CVideoPlayerVideo::ResetSeekDrop()
{
  m_awaitingFirstKeptPacket = true;
  m_seekDropping = false;
  m_seekDropBeforePts = DVD_NOPTS_VALUE;
  m_seekDroppedPictures = 0;
}

void CVideoPlayerVideo::CloseStream(bool bWaitForBuffers)
{
  // 等缓冲清空
  if (bWaitForBuffers && m_speed > 0)
  {
    SendMessage(std::make_shared<CDVDMsg>(CDVDMsg::VIDEO_DRAIN), 0);
    m_messageQueue.WaitUntilEmpty();
  }

  m_messageQueue.Abort();

  // 等解码线程退出
  CLog::LogF(LOGINFO, "waiting for video thread to exit");

  m_bAbortOutput = true;
  StopThread();

  m_messageQueue.End();

  // 顺序照上游（VideoPlayerVideo.cpp:735-745）：先放 codec，再放 picture。
  // 旧帧的 AVBufferRef 持有解码器的一份引用（GetBuffer/ReleaseBuffer 计数，
  // 见 contracts/VideoCodec.h 的 IHardwareDecoder），所以 reset codec 时解码器
  // 与池都还活着，随后 Release picture 归还的是活对象 —— 两步不能调换。
  CLog::LogF(LOGINFO, "deleting video codec");
  m_pVideoCodec.reset();

  if (m_picture.videoBuffer)
  {
    m_picture.videoBuffer->Release();
    m_picture.videoBuffer = nullptr;
  }
}

bool CVideoPlayerVideo::AcceptsData() const
{
  bool full = m_messageQueue.IsFull();
  return !full;
}

bool CVideoPlayerVideo::HasData() const
{
  return m_messageQueue.GetDataSize() > 0;
}

bool CVideoPlayerVideo::IsInited() const
{
  return m_messageQueue.IsInited();
}

void CVideoPlayerVideo::SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority)
{
  m_messageQueue.Put(pMsg, priority);
  m_processInfo.SetLevelVQ(m_messageQueue.GetLevel());
}

void CVideoPlayerVideo::SendMessageBack(const std::shared_ptr<CDVDMsg>& pMsg, int priority)
{
  m_messageQueue.PutBack(pMsg, priority);
  m_processInfo.SetLevelVQ(m_messageQueue.GetLevel());
}

void CVideoPlayerVideo::FlushMessages()
{
  m_messageQueue.Flush();
  m_processInfo.SetLevelVQ(m_messageQueue.GetLevel());
}

MsgQueueReturnCode CVideoPlayerVideo::GetMessage(std::shared_ptr<CDVDMsg>& pMsg,
                                                 std::chrono::milliseconds timeout,
                                                 int& priority)
{
  MsgQueueReturnCode ret = m_messageQueue.Get(pMsg, timeout, priority);
  m_processInfo.SetLevelVQ(m_messageQueue.GetLevel());
  return ret;
}

void CVideoPlayerVideo::Process()
{
  CLog::LogF(LOGINFO, "running thread: video_thread");

  double pts = 0;
  double frametime = static_cast<double>(DVD_TIME_BASE) / m_fFrameRate;

  bool bRequestDrop = false;
  int iDropDirective;
  bool onlyPrioMsgs = false;

  m_videoStats.Start();
  m_droppingStats.Reset();
  m_iDroppedFrames = 0;
  m_rewindStalled = false;
  m_outputSate = OUTPUT_NORMAL;

  while (!m_bStop)
  {
    auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::duration<double, std::micro>(m_stalled ? frametime : frametime * 10));
    int iPriority = 0;

    if (m_syncState == IDVDStreamPlayer::SYNC_WAITSYNC)
      iPriority = 1;

    if (m_paused)
      iPriority = 1;

    if (onlyPrioMsgs)
    {
      iPriority = 1;
      timeout = 1ms;
    }

    std::shared_ptr<CDVDMsg> pMsg;
    MsgQueueReturnCode ret = GetMessage(pMsg, timeout, iPriority);

    onlyPrioMsgs = false;

    if (MSGQ_IS_ERROR(ret))
    {
      if (!m_messageQueue.ReceivedAbortRequest())
        CLog::LogF(LOGERROR, "MSGQ_IS_ERROR returned true ({})", static_cast<int>(ret));

      break;
    }
    else if (ret == MSGQ_TIMEOUT)
    {
      if (m_outputSate == OUTPUT_AGAIN && m_picture.videoBuffer)
      {
        m_outputSate = OutputPicture(&m_picture);
        if (m_outputSate == OUTPUT_AGAIN)
        {
          onlyPrioMsgs = true;
          continue;
        }
      }
      // 上一帧还没交出去，别再要新帧
      else if ((m_speed != DVD_PLAYSPEED_PAUSE || m_processInfo.IsFrameAdvance() ||
                m_syncState != IDVDStreamPlayer::SYNC_INSYNC) &&
               !m_paused)
      {
        if (ProcessDecoderOutput(frametime, pts))
        {
          onlyPrioMsgs = true;
          continue;
        }
      }

      // 只等优先消息时，这不算 stall
      if (iPriority)
        continue;

      // 大概是 stillframe：改按流帧率出图
      if (!m_stalled)
      {
        // 把解码器里剩的图挤出来
        while (!m_bStop && m_pVideoCodec)
        {
          m_pVideoCodec->SetCodecControl(DVD_CODEC_CTRL_DRAIN);
          if (!ProcessDecoderOutput(frametime, pts))
            break;
        }

        CLog::LogF(LOGDEBUG, "CVideoPlayerVideo - Stillframe detected, switching to forced {:f} fps",
                   m_fFrameRate);
        m_stalled = true;
        pts += frametime * 4;
      }

      // 超时了，把上一张图交出去
      if (m_picture.videoBuffer)
      {
        m_picture.pts = pts;
        m_outputSate = OutputPicture(&m_picture);
        pts += frametime;
      }

      continue;
    }

    if (pMsg->IsType(CDVDMsg::GENERAL_SYNCHRONIZE))
    {
      if (std::static_pointer_cast<CDVDMsgGeneralSynchronize>(pMsg)->Wait(100ms, SYNCSOURCE_VIDEO))
      {
        CLog::LogF(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::GENERAL_SYNCHRONIZE");
      }
      else
        SendMessage(pMsg, 1); // 作为优先消息放回，先处理别的优先消息
      m_droppingStats.Reset();
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_RESYNC))
    {
      pts = std::static_pointer_cast<CDVDMsgDouble>(pMsg)->m_value;

      m_syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_droppingStats.Reset();
      m_rewindStalled = false;
      m_renderManager.ShowVideo(true);

      CLog::LogF(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::GENERAL_RESYNC({:f})", pts);
    }
    else if (pMsg->IsType(CDVDMsg::VIDEO_SET_ASPECT))
    {
      CLog::LogF(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::VIDEO_SET_ASPECT");
      m_fForcedAspectRatio = static_cast<float>(*std::static_pointer_cast<CDVDMsgDouble>(pMsg));
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_RESET))
    {
      if (m_pVideoCodec)
        m_pVideoCodec->Reset();

      if (m_picture.videoBuffer)
      {
        m_picture.videoBuffer->Release();
        m_picture.videoBuffer = nullptr;
      }
      m_packets.clear();
      m_droppingStats.Reset();
      m_syncState = IDVDStreamPlayer::SYNC_STARTING;
      m_renderManager.ShowVideo(false);
      m_rewindStalled = false;
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_FLUSH)) // 由 CVideoPlayerVideo::Flush() 发来的私有消息
    {
      bool sync = std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value;
      if (m_pVideoCodec)
        m_pVideoCodec->Reset();

      if (m_picture.videoBuffer)
      {
        m_picture.videoBuffer->Release();
        m_picture.videoBuffer = nullptr;
      }
      m_packets.clear();
      pts = 0;
      m_rewindStalled = false;
      ResetSeekDrop();

      m_ptsTracker.Flush();
      // 帧率要重算（Kodi 注释里也标了 TODO：本该在 streamchange 时做）
      ResetFrameRateCalc();
      m_droppingStats.Reset();

      m_stalled = true;
      if (sync)
      {
        m_syncState = IDVDStreamPlayer::SYNC_STARTING;
        m_renderManager.ShowVideo(false);
      }

      m_renderManager.DiscardBuffer();
      FlushMessages();
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SETSPEED))
    {
      m_speed = std::static_pointer_cast<CDVDMsgInt>(pMsg)->m_value;
      if (m_pVideoCodec)
        m_pVideoCodec->SetSpeed(m_speed);

      m_droppingStats.Reset();
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_STREAMCHANGE))
    {
      auto msg = std::static_pointer_cast<CDVDMsgVideoCodecChange>(pMsg);

      while (!m_bStop && m_pVideoCodec)
      {
        m_pVideoCodec->SetCodecControl(DVD_CODEC_CTRL_DRAIN);
        bool cont = ProcessDecoderOutput(frametime, pts);

        if (!cont)
          break;
      }

      OpenStream(msg->m_hints, std::move(msg->m_codec));
      msg->m_codec = nullptr;
      if (m_picture.videoBuffer)
      {
        m_picture.videoBuffer->Release();
        m_picture.videoBuffer = nullptr;
      }
    }
    else if (pMsg->IsType(CDVDMsg::VIDEO_DRAIN))
    {
      while (!m_bStop && m_pVideoCodec)
      {
        m_pVideoCodec->SetCodecControl(DVD_CODEC_CTRL_DRAIN);
        if (!ProcessDecoderOutput(frametime, pts))
          break;
      }
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_PAUSE))
    {
      m_paused = std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value;
      CLog::LogF(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::GENERAL_PAUSE: {}", m_paused);
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_REQUEST_STATE))
    {
      SStateMsg msg;
      msg.player = VideoPlayer_VIDEO;
      msg.syncState = m_syncState;
      m_messageParent.Put(std::make_shared<CDVDMsgType<SStateMsg>>(CDVDMsg::PLAYER_REPORT_STATE, msg));
    }
    else if (pMsg->IsType(CDVDMsg::DEMUXER_PACKET))
    {
      DemuxPacket* pPacket = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacket();
      bool bPacketDrop = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacketDrop();

      // After a flush, VideoPlayer drops the packets before the target of an accurate seek.
      // Decoders apply the drop flag to the pictures they output rather than to the packets
      // they were decoded from, so a decoder with latency still outputs some of them.
      if (m_awaitingFirstKeptPacket)
      {
        if (bPacketDrop)
        {
          m_seekDropping = true;
        }
        else
        {
          m_awaitingFirstKeptPacket = false;
          if (m_seekDropping)
          {
            m_seekDropping = false;
            m_seekDropBeforePts = pPacket->dts != DVD_NOPTS_VALUE ? pPacket->dts : pPacket->pts;
          }
        }
      }

      if (m_stalled)
      {
        CLog::LogF(LOGDEBUG, "CVideoPlayerVideo - Stillframe left, switching to normal playback");
        m_stalled = false;
      }

      bRequestDrop = false;
      iDropDirective = CalcDropRequirement(pts);

      // Framerate calibration exists to avoid dropping frames during normal playback before we're
      // confident what the real framerate is. That doesn't apply during trick-play and
      // DROP_VERYLATE must not be silently disabled.
      if ((iDropDirective & DROP_VERYLATE) && (m_bAllowDrop || m_speed > DVD_PLAYSPEED_NORMAL) &&
          !bPacketDrop)
      {
        bRequestDrop = true;
      }
      if (iDropDirective & DROP_DROPPED)
      {
        m_iDroppedFrames++;
        m_ptsTracker.Flush();
      }
      if (m_messageQueue.GetDataSize() == 0 || m_speed < 0)
      {
        bRequestDrop = false;
        m_iDroppedRequest = 0;
        m_iLateFrames = 0;
      }

      int codecControl = 0;
      if (iDropDirective & DROP_BUFFER_LEVEL)
        codecControl |= DVD_CODEC_CTRL_HURRY;
      if (m_speed > DVD_PLAYSPEED_NORMAL)
        codecControl |= DVD_CODEC_CTRL_NO_POSTPROC;
      if (bPacketDrop)
        codecControl |= DVD_CODEC_CTRL_DROP;
      if (bRequestDrop)
        codecControl |= DVD_CODEC_CTRL_DROP_ANY;
      if (!m_renderManager.Supports(RENDERFEATURE_ROTATION))
        codecControl |= DVD_CODEC_CTRL_ROTATE;
      m_pVideoCodec->SetCodecControl(codecControl);

      if (m_pVideoCodec->AddData(*pPacket))
      {
        // 缓冲一些包，解码器万一 flush 可以恢复
        if (m_pVideoCodec->GetConvergeCount() > 0)
        {
          m_packets.emplace_back(pMsg, 0);
          if (m_packets.size() > m_pVideoCodec->GetConvergeCount() ||
              m_packets.size() * frametime > DVD_SEC_TO_TIME(10))
            m_packets.pop_front();
        }

        m_videoStats.AddSampleBytes(pPacket->iSize);
        UpdatePlayerInfo();

        if (ProcessDecoderOutput(frametime, pts))
        {
          onlyPrioMsgs = true;
        }
      }
      else
      {
        SendMessageBack(pMsg);
        onlyPrioMsgs = true;
      }
    }
  }
}

// 22.0 新增（上游 :644-651）：把视频实时码率/队列水位上报 ProcessInfo
void CVideoPlayerVideo::UpdatePlayerInfo()
{
  m_processInfo.SetVideoLiveBitRate(GetVideoBitrate());
  m_processInfo.SetVideoQueueLevel(std::min(99, m_messageQueue.GetLevel()));
  m_processInfo.SetVideoQueueDataLevel(std::min(99, m_messageQueue.GetLevel(true)));
}

bool CVideoPlayerVideo::ProcessDecoderOutput(double& frametime, double& pts)
{
  CDVDVideoCodec::VCReturn decoderState = m_pVideoCodec->GetPicture(&m_picture);

  if (decoderState == CDVDVideoCodec::VC_BUFFER)
  {
    return false;
  }

  // 解码器被 flush 过，要重新 seek 回去才能继续渲染
  if (decoderState == CDVDVideoCodec::VC_FLUSHED)
  {
    CLog::LogF(LOGDEBUG, "CVideoPlayerVideo - video decoder was flushed");
    while (!m_packets.empty())
    {
      auto msg = std::static_pointer_cast<CDVDMsgDemuxerPacket>(m_packets.front().first);
      m_packets.pop_front();

      SendMessage(msg, 10);
    }

    m_pVideoCodec->Reset();
    m_packets.clear();
    m_renderManager.DiscardBuffer();
    return false;
  }

  if (decoderState == CDVDVideoCodec::VC_REOPEN)
  {
    while (!m_packets.empty())
    {
      auto msg = std::static_pointer_cast<CDVDMsgDemuxerPacket>(m_packets.front().first);
      m_packets.pop_front();
      SendMessage(msg, 10);
    }

    m_pVideoCodec->Reopen();
    m_packets.clear();
    m_renderManager.DiscardBuffer();
    return false;
  }

  // 解码器出错，让它 reset 免得后面更糟
  if (decoderState == CDVDVideoCodec::VC_ERROR)
  {
    CLog::LogF(LOGDEBUG, "CVideoPlayerVideo - video decoder returned error");
    return false;
  }

  if (decoderState == CDVDVideoCodec::VC_EOF)
  {
    if (m_syncState == IDVDStreamPlayer::SYNC_STARTING)
    {
      SStartMsg msg;
      msg.player = VideoPlayer_VIDEO;
      msg.cachetime = DVD_MSEC_TO_TIME(50);
      msg.cachetotal = DVD_MSEC_TO_TIME(100);
      msg.timestamp = DVD_NOPTS_VALUE;
      msg.timestampPending = true; // 22.0：稍后会再报一次带正常时间戳的启动消息
      m_messageParent.Put(std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED, msg));
    }
    return false;
  }

  // 有新的一帧
  if (decoderState == CDVDVideoCodec::VC_PICTURE)
  {
    bool hasTimestamp = true;

    m_picture.iDuration = frametime;

    // 校验时间戳：dts/pts 都无效就用按帧时长推算的 pts；只有 pts 无效就用 dts
    if (m_picture.dts == DVD_NOPTS_VALUE && m_picture.pts == DVD_NOPTS_VALUE)
    {
      m_picture.pts = pts;
      hasTimestamp = false;
    }
    else if (m_picture.pts == DVD_NOPTS_VALUE)
      m_picture.pts = m_picture.dts;

    // 强制宽高比
    if (m_fForcedAspectRatio != 0.0f)
    {
      m_picture.iDisplayWidth =
          static_cast<int>(m_picture.iDisplayHeight * m_fForcedAspectRatio);
      if (m_picture.iDisplayWidth > m_picture.iWidth)
      {
        m_picture.iDisplayWidth = m_picture.iWidth;
        m_picture.iDisplayHeight = static_cast<int>(m_picture.iDisplayWidth / m_fForcedAspectRatio);
      }
    }

    // 解码器没给立体模式时按设置补（22.0：enum class RenderStereoMode）
    if (m_picture.stereoMode.empty())
    {
      std::string stereoMode;
      switch (static_cast<RenderStereoMode>(m_processInfo.GetVideoSettings().m_StereoMode))
      {
        case RenderStereoMode::SPLIT_VERTICAL:
          stereoMode = "left_right";
          if (m_processInfo.GetVideoSettings().m_StereoInvert)
            stereoMode = "right_left";
          break;
        case RenderStereoMode::SPLIT_HORIZONTAL:
          stereoMode = "top_bottom";
          if (m_processInfo.GetVideoSettings().m_StereoInvert)
            stereoMode = "bottom_top";
          break;
        default:
          stereoMode = m_hints.stereo_mode;
          break;
      }
      if (!stereoMode.empty() && stereoMode != "mono")
      {
        m_picture.stereoMode = stereoMode;
      }
    }

    // 帧里有 pts（通常来自 demux 包）就用它
    if (m_picture.pts != DVD_NOPTS_VALUE)
    {
      pts = m_picture.pts;
    }

    // 22.0：丢掉「首个保留包」之前的画面 —— 被丢的包解出的画面即使解码器有延迟也会吐出来。
    // 无时间戳的画面不能终结这段判断（否则会在没有起始时间时就把流标成已开始）。
    if (m_seekDropping || m_seekDropBeforePts != DVD_NOPTS_VALUE)
    {
      constexpr int MAX_SEEK_DROPPED_PICTURES = 250;
      const bool before = m_seekDropping || !hasTimestamp || m_picture.pts < m_seekDropBeforePts;
      if (before && ++m_seekDroppedPictures <= MAX_SEEK_DROPPED_PICTURES)
      {
        m_picture.iFlags |= DVP_FLAG_DROPPED;
      }
      else
      {
        CLog::LogF(LOGDEBUG, "CVideoPlayerVideo - dropped {} pictures before the seek target {:f}",
                   std::min(m_seekDroppedPictures, MAX_SEEK_DROPPED_PICTURES), m_picture.pts);
        m_awaitingFirstKeptPacket = false;
        m_seekDropping = false;
        m_seekDropBeforePts = DVD_NOPTS_VALUE;
      }
    }

    double extraDelay = 0.0;
    if (m_picture.iRepeatPicture)
    {
      extraDelay = m_picture.iRepeatPicture * m_picture.iDuration;
      m_picture.iDuration += extraDelay;
    }

    m_picture.pts = pts + extraDelay;
    // 猜下一帧的 pts；iDuration 一定有效
    if (m_speed != 0)
      pts += m_picture.iDuration * m_speed / abs(m_speed);

    m_outputSate = OutputPicture(&m_picture);

    if (m_outputSate == OUTPUT_AGAIN)
    {
      return true;
    }
    else if (m_outputSate == OUTPUT_ABORT)
    {
      return false;
    }
    else if ((m_outputSate == OUTPUT_DROPPED) && !(m_picture.iFlags & DVP_FLAG_DROPPED))
    {
      m_iDroppedFrames++;
      m_ptsTracker.Flush();
    }

    if (m_syncState == IDVDStreamPlayer::SYNC_STARTING && m_outputSate != OUTPUT_DROPPED &&
        !(m_picture.iFlags & DVP_FLAG_DROPPED))
    {
      m_syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
      SStartMsg msg;
      msg.player = VideoPlayer_VIDEO;
      msg.cachetime = DVD_MSEC_TO_TIME(50);  // 与 Kodi 相同：还没做队列时长统计
      msg.cachetotal = DVD_MSEC_TO_TIME(100);
      msg.timestamp = hasTimestamp ? (pts + m_renderManager.GetDelay() * 1000) : DVD_NOPTS_VALUE;
      m_messageParent.Put(std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED, msg));
    }

    frametime = static_cast<double>(DVD_TIME_BASE) / m_fFrameRate;
  }

  return true;
}

void CVideoPlayerVideo::OnExit()
{
  CLog::LogF(LOGINFO, "thread end: video_thread");
}

void CVideoPlayerVideo::SetSpeed(int speed)
{
  if (m_messageQueue.IsInited())
    SendMessage(std::make_shared<CDVDMsgInt>(CDVDMsg::PLAYER_SETSPEED, speed), 1);
  else
    m_speed = speed;
}

void CVideoPlayerVideo::Flush(bool sync)
{
  // 用消息做 flush：这个函数从播放控制线程调用，队列里已取出的包要先处理完
  SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_FLUSH, sync), 1);
  m_bAbortOutput = true;
}

void CVideoPlayerVideo::ProcessOverlays(const VideoPicture* /*pSource*/, double pts)
{
  // 对应 Kodi VideoPlayerVideo.cpp:803-844。
  if (!m_pOverlayContainer)
    return;

  // 移除已过时的 overlay
  if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
    m_pOverlayContainer->CleanUp(pts - m_iSubtitleDelay);

  VecOverlays overlays;

  {
    std::unique_lock<CCriticalSection> lock(*m_pOverlayContainer);

    VecOverlays* pVecOverlays = m_pOverlayContainer->GetOverlays();
    auto it = pVecOverlays->begin();

    // 按时间与 forced 标志挑出该画的 overlay
    while (it != pVecOverlays->end())
    {
      std::shared_ptr<CDVDOverlay>& pOverlay = *it++;
      if (!pOverlay->bForced && !m_bRenderSubs)
        continue;

      double pts2 = pOverlay->bForced ? pts : pts - m_iSubtitleDelay;

      if (pOverlay->iPTSStartTime <= pts2 &&
          (pOverlay->iPTSStopTime > pts2 || pOverlay->iPTSStopTime == 0LL))
      {
        if (pOverlay->IsOverlayType(DVDOVERLAY_TYPE_GROUP))
          overlays.insert(overlays.end(),
                          static_cast<CDVDOverlayGroup&>(*pOverlay).m_overlays.begin(),
                          static_cast<CDVDOverlayGroup&>(*pOverlay).m_overlays.end());
        else
          overlays.push_back(pOverlay);
      }
    }

    for (it = overlays.begin(); it != overlays.end(); ++it)
    {
      double pts2 = (*it)->bForced ? pts : pts - m_iSubtitleDelay;
      m_renderManager.AddOverlay(*it, pts2);
    }
  }
}

CVideoPlayerVideo::EOutputState CVideoPlayerVideo::OutputPicture(const VideoPicture* pPicture)
{
  m_bAbortOutput = false;

  if (m_processInfo.GetVideoStereoMode() != pPicture->stereoMode)
  {
    m_processInfo.SetVideoStereoMode(pPicture->stereoMode);
    // 通知播放参数变化
    m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_AVCHANGE));
  }

  double config_framerate = m_bFpsInvalid ? 0.0 : m_fFrameRate;
  if (m_processInfo.GetVideoInterlaced())
  {
    if (MathUtils::FloatEquals(static_cast<float>(config_framerate), 25.0f, 0.02f))
      config_framerate = 50.0;
    else if (MathUtils::FloatEquals(static_cast<float>(config_framerate), 29.97f, 0.02f))
      config_framerate = 59.94;
  }

  int sorient = m_processInfo.GetVideoSettings().m_Orientation;
  int orientation = sorient != 0 ? (sorient + m_hints.orientation) % 360 : m_hints.orientation;

  if (!m_renderManager.Configure(*pPicture, static_cast<float>(config_framerate), orientation,
                                 m_pVideoCodec->GetAllowedReferences()))
  {
    ++m_renderFailCount;
    if (m_renderFailCount == 1)
    {
      const char* bufferName = pPicture->videoBuffer
                                   ? av_get_pix_fmt_name(pPicture->videoBuffer->GetFormat())
                                   : nullptr;
      CLog::LogF(LOGERROR,
                 "{} - failed to configure renderer: {}x{} pix_fmt={} buffer_fmt={} "
                 "colorBits={} color_space={} primaries={} transfer={} full_range={} "
                 "interlaced={}",
                 __FUNCTION__, pPicture->iWidth, pPicture->iHeight,
                 static_cast<int>(pPicture->pixelFormat), bufferName ? bufferName : "none",
                 pPicture->colorBits, static_cast<int>(pPicture->color_space),
                 static_cast<int>(pPicture->color_primaries),
                 static_cast<int>(pPicture->color_transfer), pPicture->color_range,
                 (pPicture->iFlags & DVP_FLAG_INTERLACED) ? 1 : 0);
    }
    // 连续失败若干次说明不是偶发失败：停止继续黑屏空转，让播放线程带错误码退出到 UI 错误页。
    if (m_renderFailCount >= kRendererConfigureFailLimit &&
        m_fatalErrorCode.load(std::memory_order_acquire) == 0)
    {
      m_fatalErrorCode.store(kPlaybackErrorRendererUnavailable, std::memory_order_release);
      CLog::LogF(LOGERROR,
                 "{} - 渲染器连续 {} 次配置失败，终止播放并上报错误码 {}（请切换码率/转码档）",
                 __FUNCTION__, m_renderFailCount, kPlaybackErrorRendererUnavailable);
      m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_ABORT));
    }
    return OUTPUT_ABORT;
  }
  m_renderFailCount = 0;

  // 试着算出真实帧率
  m_ptsTracker.Add(pPicture->pts);
  if (!m_stalled)
    CalcFrameRate();

  // 把帧率告诉时钟：它可能想按刷新率整数倍微调速度
  m_pClock->UpdateFramerate(m_fFrameRate);

  // 算出这一帧还要等多久才该上屏
  double iPlayingClock, iCurrentClock;

  iPlayingClock = m_pClock->GetClock(iCurrentClock, false); // 取当前时钟快照

  if (m_speed < 0)
  {
    double renderPts;
    int queued, discard;
    int lateframes;
    double inputPts = m_droppingStats.m_lastPts;
    m_renderManager.GetStats(lateframes, renderPts, queued, discard);
    if (pPicture->pts > renderPts || queued > 0)
    {
      if (inputPts >= renderPts)
      {
        m_rewindStalled = true;
        CThread::Sleep(50ms);
      }
      return OUTPUT_DROPPED;
    }
    else if (pPicture->pts < iPlayingClock)
    {
      return OUTPUT_DROPPED;
    }
  }

  if ((pPicture->iFlags & DVP_FLAG_DROPPED))
  {
    m_droppingStats.AddOutputDropGain(pPicture->pts, 1);
    CLog::LogF(LOGDEBUG, "{} - dropped in output", __FUNCTION__);
    return OUTPUT_DROPPED;
  }

  auto timeToDisplay = std::chrono::milliseconds(DVD_TIME_TO_MSEC(pPicture->pts - iPlayingClock));

  // 等待时间不能为负
  std::chrono::milliseconds maxWaitTime = std::min(std::max(timeToDisplay + 500ms, 50ms), 500ms);
  // 快进时不要等
  if (m_speed > DVD_PLAYSPEED_NORMAL)
    maxWaitTime = std::max(timeToDisplay, 0ms);
  int buffer = m_renderManager.WaitForBuffer(m_bAbortOutput, maxWaitTime);
  if (buffer < 0)
  {
    // 22.0：快进时解码比上屏快，渲染缓冲池会被填满。这里直接丢这一帧让渲染器自然排空
    // （下一轮拿到的就是更新的帧，而不是最早解出来的旧帧）。
    if (m_speed > DVD_PLAYSPEED_NORMAL)
    {
      m_droppingStats.AddOutputDropGain(pPicture->pts, 1);
      return OUTPUT_DROPPED;
    }

    if (m_speed != DVD_PLAYSPEED_PAUSE)
      CLog::LogF(LOGWARNING, "{} - timeout waiting for buffer", __FUNCTION__);

    return OUTPUT_AGAIN;
  }

  ProcessOverlays(pPicture, pPicture->pts);

  EINTERLACEMETHOD deintMethod = EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE;
  deintMethod = static_cast<EINTERLACEMETHOD>(m_processInfo.GetVideoSettings().m_InterlaceMethod);
  if (!m_processInfo.Supports(deintMethod))
    deintMethod = m_processInfo.GetDeinterlacingMethodDefault();

  if (!m_renderManager.AddVideoPicture(*pPicture, m_bAbortOutput, deintMethod,
                                      (m_syncState == ESyncState::SYNC_STARTING)))
  {
    m_droppingStats.AddOutputDropGain(pPicture->pts, 1);
    return OUTPUT_DROPPED;
  }

  return OUTPUT_NORMAL;
}

std::string CVideoPlayerVideo::GetPlayerInfo()
{
  std::ostringstream s;
  s << "vq:" << std::setw(2) << std::min(99, m_processInfo.GetLevelVQ());
  s << "% " << std::fixed << std::setprecision(3) << m_messageQueue.GetTimeSize();
  s << "s, Mb/s:" << std::fixed << std::setprecision(2)
    << static_cast<double>(GetVideoBitrate()) / (1024.0 * 1024.0);
  s << ", fr:" << std::fixed << std::setprecision(3) << m_fFrameRate;
  s << ", drop:" << m_iDroppedFrames;
  s << ", skip:" << m_renderManager.GetSkippedFrames();

  int pc = m_ptsTracker.GetPatternLength();
  if (pc > 0)
    s << ", pc:" << pc;
  else
    s << ", pc:none";

  return s.str();
}

int CVideoPlayerVideo::GetVideoBitrate()
{
  return static_cast<int>(m_videoStats.GetBitrate());
}

// Kodi settings/AdvancedSettings.h:169 + AdvancedSettings.cpp:168 的 m_videoFpsDetect，
// 默认值 1（0=不猜帧率，1=只在差分模式简单时采用实测值，2=总是采用），
// 可由 advancedsettings.xml 的 <fpsdetect> 覆盖（范围 0..2）。
// 没有 advancedsettings.xml，按 Kodi 默认值固定为 1；将来接 CAdvancedSettings 时再改成读配置。
constexpr int kVideoFpsDetect = 1;
void CVideoPlayerVideo::ResetFrameRateCalc()
{
  m_fStableFrameRate = 0.0;
  m_iFrameRateCount = 0;
  m_iFrameRateLength = 1;
  m_iFrameRateErr = 0;
  // Kodi VideoPlayerVideo.cpp:976-983 读 m_videoFpsDetect，默认值 1（AdvancedSettings.cpp:168），
  // 即帧率测出来之前不允许丢帧；只有显式配 <fpsdetect>0</fpsdetect>（不猜帧率）时，
  // 才从第一帧起就允许丢帧。kVideoFpsDetect 非 0 时这里必须为 false，否则会在
  // 识别出帧率前就开始丢帧（t31 在 CalcFrameRate 里补的是同一族判据）。
  m_bAllowDrop = (kVideoFpsDetect == 0);
}

double CVideoPlayerVideo::GetCurrentPts()
{
  double renderPts;
  int sleepTime;
  int queued, discard;

  m_renderManager.GetStats(sleepTime, renderPts, queued, discard);

  if (renderPts == DVD_NOPTS_VALUE)
    return DVD_NOPTS_VALUE;
  else if (m_stalled)
    return DVD_NOPTS_VALUE;
  else if (m_speed == DVD_PLAYSPEED_NORMAL)
  {
    if (renderPts < 0)
      renderPts = 0;
  }
  return renderPts;
}

#define MAXFRAMERATEDIFF 0.01
#define MAXFRAMESERR 1000


void CVideoPlayerVideo::CalcFrameRate()
{
  if (m_iFrameRateLength >= 128 || kVideoFpsDetect == 0)
    return; // 不猜帧率（Kodi 的 m_videoFpsDetect == 0 分支）

  if (!m_ptsTracker.HasFullBuffer())
    return; // 只有差异环形缓冲填满才能算

  // 看 pts 差分模式能否给出正确的帧时长
  double frameduration = m_ptsTracker.GetFrameDuration();
  if (m_ptsTracker.VFRDetection())
    frameduration = m_ptsTracker.GetMinFrameDuration();

  // Kodi 的 m_videoFpsDetect == 1（默认值）只在「差分模式长度为 1」或「检测到 VFR」时
  // 采用实测帧率。模式长度 > 1 说明 pts 有拉片/重复/抖动，实测平均值会把帧率算成
  // 1/2、1/4（23.976 → 47.952 → 95.904），进而每次 Configure 都重建渲染器、清空队列。
  // 缺这一条就是 t31 的帧率跳变与重配置风暴。
  if ((frameduration == DVD_NOPTS_VALUE) ||
      (kVideoFpsDetect == 1 && m_ptsTracker.GetPatternLength() > 1 &&
       !m_ptsTracker.VFRDetection()))
  {
    // 没测出好帧率：清掉累积值，连错 1000 次就放弃
    m_fStableFrameRate = 0.0;
    m_iFrameRateCount = 0;
    m_iFrameRateErr++;

    if (m_iFrameRateErr == MAXFRAMESERR && m_iFrameRateLength == 1)
    {
      CLog::LogF(LOGDEBUG,
                "{} counted {} frames without being able to calculate the framerate, giving up",
                __FUNCTION__, m_iFrameRateErr);
      m_bAllowDrop = true;
      m_iFrameRateLength = 128;
    }
    return;
  }

  double framerate = DVD_TIME_BASE / frameduration;

  // 还没有累积值就先存起来
  if (m_iFrameRateCount == 0)
  {
    m_fStableFrameRate = framerate;
    m_iFrameRateCount++;
  }
  // 当前测出的帧率是否与累积的平均值一致
  else if (fabs(m_fStableFrameRate / m_iFrameRateCount - framerate) <= MAXFRAMERATEDIFF)
  {
    m_fStableFrameRate += framerate;
    m_iFrameRateCount++;

    // 测够 m_iFrameRateLength 秒的帧率后
    if (m_iFrameRateCount >= MathUtils::round_int(framerate) * m_iFrameRateLength)
    {
      // 与容器报的帧率差太多就采用实测值
      if (fabs(m_fFrameRate - (m_fStableFrameRate / m_iFrameRateCount)) > MAXFRAMERATEDIFF ||
          m_bFpsInvalid)
      {
        CLog::LogF(LOGDEBUG, "{} framerate was:{:f} calculated:{:f}", __FUNCTION__, m_fFrameRate,
                   m_fStableFrameRate / m_iFrameRateCount);
        m_fFrameRate = m_fStableFrameRate / m_iFrameRateCount;
        m_bFpsInvalid = false;
        m_processInfo.SetVideoFps(static_cast<float>(m_fFrameRate));
      }

      // 清掉累积值，下次测量时间翻倍
      m_fStableFrameRate = 0.0;
      m_iFrameRateCount = 0;
      m_iFrameRateLength *= 2;

      // 帧率可信了，才允许丢帧
      m_bAllowDrop = true;
    }
  }
  else // 测出的帧率对不上，清掉重来
  {
    m_fStableFrameRate = 0.0;
    m_iFrameRateCount = 0;
  }
}

int CVideoPlayerVideo::CalcDropRequirement(double pts)
{
  int result = 0;
  int lateframes;
  double iDecoderPts, iRenderPts;
  int iSkippedPicture = -1;
  int iDroppedFrames = -1;
  int iBufferLevel;
  int queued, discard;

  m_droppingStats.m_lastPts = pts;

  // 取解码器统计
  if (!m_pVideoCodec->GetCodecStats(iDecoderPts, iDroppedFrames, iSkippedPicture))
    iDecoderPts = pts;
  if (iDecoderPts == DVD_NOPTS_VALUE)
    iDecoderPts = pts;

  // 取渲染统计
  m_renderManager.GetStats(lateframes, iRenderPts, queued, discard);
  iBufferLevel = queued + discard;

  if (iBufferLevel < 0)
    result |= DROP_BUFFER_LEVEL;
  else if (iBufferLevel < 2)
  {
    // Kodi 这里还有一条 "hurry: {}" 的 DEBUG 日志，靠 LOGVIDEO 组件过滤才不刷屏；
    // 我们的 CLog 没有组件过滤，逐包打会把 playback.log 写爆，所以只留判定不记日志。
    result |= DROP_BUFFER_LEVEL;
  }

  if (m_bAllowDrop)
  {
    if (iSkippedPicture > 0)
    {
      CDroppingStats::CGain gain;
      gain.frames = iSkippedPicture;
      gain.pts = iDecoderPts;
      m_droppingStats.m_gain.push_back(gain);
      m_droppingStats.m_totalGain += gain.frames;
      result |= DROP_DROPPED;
      CLog::LogF(LOGDEBUG,
                "CVideoPlayerVideo::CalcDropRequirement - dropped pictures, lateframes: {}, "
                "Bufferlevel: {}, dropped: {}",
                lateframes, iBufferLevel, iSkippedPicture);
    }
    if (iDroppedFrames > 0)
    {
      CDroppingStats::CGain gain;
      gain.frames = iDroppedFrames;
      gain.pts = iDecoderPts;
      m_droppingStats.m_gain.push_back(gain);
      m_droppingStats.m_totalGain += iDroppedFrames;
      result |= DROP_DROPPED;
      CLog::LogF(LOGDEBUG,
                "CVideoPlayerVideo::CalcDropRequirement - dropped in decoder, lateframes: {}, "
                "Bufferlevel: {}, dropped: {}",
                lateframes, iBufferLevel, iDroppedFrames);
    }
  }

  // 扣掉已经补偿的丢帧量
  while (!m_droppingStats.m_gain.empty() && iRenderPts >= m_droppingStats.m_gain.front().pts)
  {
    m_droppingStats.m_totalGain -= m_droppingStats.m_gain.front().frames;
    m_droppingStats.m_gain.pop_front();
  }

  // 算延迟帧数
  int lateness = lateframes - m_droppingStats.m_totalGain;

  if (lateness > 0 && m_speed)
  {
    result |= DROP_VERYLATE;
  }
  return result;
}

void CDroppingStats::Reset()
{
  m_gain.clear();
  m_totalGain = 0;
}

void CDroppingStats::AddOutputDropGain(double pts, int frames)
{
  CDroppingStats::CGain gain;
  gain.frames = frames;
  gain.pts = pts;
  m_gain.push_back(gain);
  m_totalGain += frames;
}
