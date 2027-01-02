// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/VideoPlayer.cpp（GPL-2.0-or-later）。
//
// 补丁（相对 Kodi，逐条；剪裁清单见下）：
//   1. 下游四个模块用 PlayerFactories 注入，不直接 new（见 PlayerFactory.h）。
//   2. 没有 GUI 线程持锁：Kodi 的 CloseFile 用 CSingleExit 放开 GraphicContext 锁，这里不需要。
//   3. CSelectionStreams 换成「挑第一条能开的视频流/音频流」；语言/声道偏好属 GUI 设置，
//      等 UI 阶段用消息机补齐。
//   4. IInputStream 的缓存状态接口（GetCacheStatus / SetReadRate）在 #99 已补（带默认实现，
//      对应 Kodi XFILE::SCacheStatus）：带缓存的输入（CCachedInputStream）走 Kodi 的
//      GetCachingTimes 水位/速率逻辑；不支持的输入回落「队列里排队的播放时长」（补丁 4 的兜底）。
//   5. CDVDMsgPlayerSeek::CMode 只有 time/backward/accurate/sync：relative 由调用点换算成绝对时间，
//      restore/trickplay 没有 EDL/拖动条，不参与。
//   6. IInputStream 没有 GetIPosTime/NextStream/GetIChapter/GetDisplayTime/CanPause，
//      UpdatePlayState/Process 里对应分支按「输入流不支持」处理。
//   7. IDemuxer 没有 OpenStream/EnableStream/GetPrograms：流由 demux 默认全部可读。
//   8. CJobQueue（outboundEvents）去掉，回调直接在播放线程同步发（没有 Kodi GUI 线程要保护）。
//   9. CLog::Log 的 {} 占位符改用 LogF（平台层 Log 是 printf 风格）。
//  10. 日志里的 URL 只打 '?' 之前的部分：Authx 签名在 query 里，不能落盘（AGENTS.md 规则 8c/8d）。
//  11. 解码方式（issue #103）：OpenVideoStream 按 CPlayerOptions.forceSoftwareDecode 给
//      hint.codecOptions 置/清 CODEC_FORCE_SOFTWARE（上游由设置项的「允许硬解」决定，
//      本仓库没有设置页，改由播放页选项传入）。
//  12. 22.0 对齐（#138 S5c，逐项与上游 diff 对照）：
//      · 流式状态：`SetStateStreaming(EvaluateIsStreaming())` 在 Prepare 与主循环（输入/解封装打开后）
//        各刷一次；新增公开 `IsStreaming()`/`IsLiveStream()`；`EvaluateIsStreaming` 用 S4a/S4b 的
//        `IInputStream::IsStreaming`/`IDemuxer::IsStreaming`，URL 后缀判 `.m3u8/.mpd/.ism/.isml` 与
//        `.ism/manifest`（上游还看 CFileItem 属性/mime，我们没有 FileItem，改为按 URL 路径判）；
//      · 起播同步：`SStartMsg::timestampPending` → `m_CurrentVideo.starttimePending`；新增
//        `ShouldDeferSync`/`m_syncStartPtsWait`（视频起点未定且音频起点也未知时最多等 2 s 再锚定时钟），
//        `starttimePending` 在 syncVideo / video&&audio 对齐、OpenVideoStream、FlushBuffers 时清零；
//      · `GetCaughtUpClock()` + `m_stateClock`：UpdatePlayState 的 time 用「时钟追平 startpts」，
//        写 m_State 时记 m_stateClock（22.0 起 SETSPEED 修正时间也刷新它——本项目暂无 EDL 消费者）；
//      · `UpdateHasVideoAudio()`：OpenDefaultStreams 与 ReadPacket 流变化后统一重算 m_HasVideo/Audio；
//      · `OpenInputStream` 开头 `m_overlayContainer.Clear()`；`OnExit` 关字幕流后再 `Clear()`；
//      · `OpenStream` 字幕分支：PGS 的色域/primaries/trc 继承当前视频流 hints（BD-ROM Part 3 字幕与
//        视频同色彩）；`OpenAudioStream`/`OpenVideoStream` 头 `m_syncStartPtsWait.reset()`（视频另清
//        starttimePending）；
//      · `HandlePlaySpeed`：缓存满阈值用 `m_messageQueueTimeSize`（不再硬编码 8.0）；实时流缓存解除改为
//        「音频/视频队列都 >10% 或 m_cachingTimer 超时」；直播流速调时钟在 passthrough 下跳过；
//        同步状态机按 22.0 重构（syncAudio/syncVideo/deferNoPts，maxAudioTime 用 m_messageQueueTimeSize）；
//      · `FlushBuffers`：头 `m_syncStartPtsWait.reset()`、sync 时清 starttimePending、
//        `if (sync) DiscardBuffer()`（避免占满渲染池导致 seek 后字幕被丢）、tempo 判据用
//        `IsTempoAllowed(m_playSpeed/NORMAL)`；`CheckContinuity` 大跳阈值 500ms→1000ms；
//      · `HandleMessages`：GENERAL_FLUSH 在流未开时只 flush 字幕（不冲掉随后打开流的首包）；
//        SETSPEED 修正时间后刷新 `m_stateClock`，且「从 FF/RW 回到 1.0x 或 tempo 档」都补 seek
//        （tempo 档判定用 IsTempoAllowed；本项目不区分 SetTempo 消息，processInfo 仍记 SetSpeed）；
//        PLAYER_STARTED 视频分支带 `starttimePending`；
//      · `Process`：连续空包（>10 个）让出 10ms；`GetQueueTime` 用 `m_messageQueueTimeSize * 1000`；
//        `UpdatePlayState` 的 cache_level 分母用 `m_messageQueueTimeSize * 1000` 并记 `m_stateClock`。
//      · 未移植（依赖未移植能力，保留 21.1 行为）：EDL 广告跳过（m_Edl/QueueAutoSceneSkip/
//        MarkCommBreakSkipped/CheckAutoSceneSkip 重写/GetEdlTime/GetSourceStreamLength/IsNearStreamEnd）、
//        章节与书签（GetChapterPosMs/ToRawChapter/CalculateCurrentChapter/bookmarks/ToVisibleChapter）、
//        `CLanguageTag` 语言选流重写（PredicateSubtitleFilter/PredicateAudioFilter）、
//        `SeekToNearestTarget`/SeekCandidate 重构（章节/书签/场景合并步进；我们的 SeekTimeEx/SetSpeed
//        保持现状）、`SelectionStreams` 增删（本工程没有 CSelectionStreams）、demuxer EnableStream/
//        demuxDisabled/ReopenSubtitleStream（IDemuxer 无 EnableStream）、CFileItem/UpdateFileItemStreamDetails/
//        UpdateStack/SaveCurrentState（无 FileItem）、CDataCacheCore/AnnouncementManager/GUI 通告、
//        RenderCapture/GetRects/GetOrientation/HasVisibleOverlay（渲染接口未移植）、
//        CanTempo 虚函数（调用点仍在 UpdatePlayState 内联读设置）、unique_lock CTAD（同 S2 结论）。

#include "kodi/player/VideoPlayer.h"

#include "kodi/codec/DVDCodecs.h"
#include "kodi/player/VideoPlayerAudio.h"
#include "kodi/player/VideoPlayerSubtitle.h"
#include "kodi/player/subtitles/hls/HlsSubtitleSource.h"
#include "kodi/player/FrameDuration.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/input/Url.h"
#include "kodi/platform/MathUtils.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/platform/StringUtils.h"
#include "kodi/platform/TimeUtils.h"

#include <algorithm>
#include <cmath>
#include <mutex>

// AV_DISPOSITION_* 在 libavformat 里，契约头只包含 libavcodec
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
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
using KodiInput::RedactUrl;

// 22.0 EvaluateIsStreaming 的后缀判断（StringUtils 无 EndsWithNoCase，补一个本地版）
bool HasSuffixNoCase(const std::string& str, const std::string& suffix)
{
  return str.size() >= suffix.size() &&
         StringUtils::CompareNoCase(str.substr(str.size() - suffix.size()), suffix) == 0;
}

// 内嵌字幕切换由播放线程完成，成功或失败都要把调用方 token 原样带回；
// 只带流号的 CDVDMsgInt 无法让迟到回执与最新一次 UI 选择对上。
class CSubtitleSelectMsg final : public CDVDMsg
{
public:
  CSubtitleSelectMsg(int streamId, int token)
    : CDVDMsg(PLAYER_SET_SUBTITLESTREAM), m_streamId(streamId), m_token(token)
  {
  }

  int m_streamId;
  int m_token;
};

// 统一字幕命令：只由播放线程消费。外挂解析器已由桥 worker 准备，消息里只带结果。
class CSubtitleCommandMsg final : public CDVDMsg
{
public:
  explicit CSubtitleCommandMsg(PlayerSubtitleCommand command)
    : CDVDMsg(PLAYER_SET_SUBTITLESTREAM), m_command(std::move(command))
  {
  }

  PlayerSubtitleCommand m_command;
};
} // namespace

CVideoPlayer::CVideoPlayer(IPlayerCallback& callback, PlayerFactories factories)
  : CThread("VideoPlayer"),
    m_CurrentAudio(STREAM_AUDIO, VideoPlayer_AUDIO),
    m_CurrentVideo(STREAM_VIDEO, VideoPlayer_VIDEO),
    m_CurrentSubtitle(STREAM_SUBTITLE, VideoPlayer_SUBTITLE),
    m_messenger("player"),
    m_callback(callback),
    m_factories(std::move(factories))
{
  m_players_created = false;

  m_State.Clear();

  m_bAbortRequest = false;
  m_offset_pts = 0.0;
  m_playSpeed = DVD_PLAYSPEED_NORMAL;
  m_streamPlayerSpeed = DVD_PLAYSPEED_NORMAL;
  m_caching = CACHESTATE_DONE;
  m_HasVideo = false;
  m_HasAudio = false;

  m_processInfo.reset(CProcessInfo::CreateInstance());
  m_processInfo->SetSpeed(1.0);
  m_processInfo->SetTempo(1.0);
  m_processInfo->SetFrameAdvance(false);

  // 渲染管理器在 Kodi 里是成员对象（构造顺序：clock → renderManager → 流线程），
  // 这里按注入的工厂建。没注入就是「无渲染器」：播放状态可用，但不出画面。
  if (m_factories.createRenderManager)
    m_renderManager = m_factories.createRenderManager(m_clock, this);

  CreatePlayers();

  m_displayLost = false;
  m_error = false;
  m_bCloseRequest = false;
}

CVideoPlayer::~CVideoPlayer()
{
  CloseFile();
  DestroyPlayers();
}

void CVideoPlayer::CreatePlayers()
{
  if (m_players_created)
    return;

  if (m_renderManager)
  {
    m_VideoPlayerVideo = std::make_unique<CVideoPlayerVideo>(&m_clock, m_messenger, *m_renderManager,
                                                            *m_processInfo,
                                                            m_messageQueueTimeSize,
                                                            m_factories.createVideoCodec,
                                                            &m_overlayContainer);
  }
  if (m_factories.createAudioCodec)
  {
    m_VideoPlayerAudio = std::make_unique<CVideoPlayerAudio>(&m_clock, m_messenger, *m_processInfo,
                                                            m_messageQueueTimeSize,
                                                            m_factories.createAudioCodec);
  }

  // 字幕线程不依赖渲染器（只往 overlay 容器写），所以总是创建。
  m_VideoPlayerSubtitle =
      std::make_unique<CVideoPlayerSubtitle>(&m_overlayContainer, *m_processInfo);

  m_players_created = true;
}

void CVideoPlayer::DestroyPlayers()
{
  if (!m_players_created)
    return;

  m_VideoPlayerVideo.reset();
  m_VideoPlayerAudio.reset();
  m_VideoPlayerSubtitle.reset();

  m_players_created = false;
}

bool CVideoPlayer::OpenFile(const std::string& url, const CPlayerOptions& options)
{
  CLog::LogF(LOGINFO, "VideoPlayer::OpenFile: {}", RedactUrl(url));

  if (IsRunning())
  {
    // 不支持「播放中换片」（Kodi 用 CDVDMsgOpenFile）。
    // 调用方必须先 CloseFile 再 OpenFile，否则两个文件的状态会互相踩。
    CLog::LogF(LOGWARNING, "VideoPlayer::OpenFile - player still running, call CloseFile first");
    return false;
  }

  m_item = url;
  m_playerOptions = options;

  // 新会话 = 所有参数回初始化值。速度要显式复位：上一会话可能留下 pending 请求
  // （SetSpeed 在 !CanSeek 时缓存）或非 1.0 的 m_playSpeed，不清的话新会话起播后会被补发，
  // 表现为「重开了却还是 2.0x」。
  m_playSpeed = DVD_PLAYSPEED_NORMAL;
  m_streamPlayerSpeed = DVD_PLAYSPEED_NORMAL;
  m_demuxerSpeed = DVD_PLAYSPEED_NORMAL;
  m_pendingSpeed.store(0.0f);
  m_processInfo->SetSpeed(1.0f);
  m_processInfo->SetNewSpeed(1.0f);
  m_processInfo->SetTempo(1.0f);
  m_processInfo->SetNewTempo(1.0f);

  m_processInfo->SetPlayTimes(0, 0, 0, 0);
  // 字幕策略属于本次会话，不能被上一部片留在进程级设置里的显隐/轨号覆盖。
  // UI 在调用前已确定来源；播放层仍按 Kodi 的播放线程异步开流。
  {
    const PlayerSubtitleStart subtitleStart = m_playerOptions.subtitleStart;
    m_subtitleStart.store(subtitleStart);
    CVideoSettings settings = m_processInfo->GetVideoSettings();
    settings.m_SubtitleOn = subtitleStart != PlayerSubtitleStart::Disabled;
    settings.m_SubtitleStream =
        subtitleStart == PlayerSubtitleStart::Embedded ? m_playerOptions.subtitleStream : -1;
    m_pendingSubtitleToken.store(0);
    // 音轨同理：上一部片选的轨的 uniqueId 在新文件里指向别的流（甚至越界），
    // 必须回到 Kodi 默认的「-1 = 用默认轨」；本次起播带了目标轨就用它。
    settings.m_AudioStream = m_playerOptions.audioStream;
    m_processInfo->SetVideoSettings(settings);
  }
  m_bAbortRequest = false;
  m_error = false;
  m_playbackErrorCode = 0;
  // 视频线程对象跨会话复用，必须一并清掉上一会话残留的渲染器致命错误码（issue #111）。
  if (m_VideoPlayerVideo)
    m_VideoPlayerVideo->ResetFatalError();
  m_openFatalHttpStatus = 0;
  m_bCloseRequest = false;
  m_effectiveSubtitleIndex.store(-1);
  m_hasPendingHlsSubtitle = false;
  m_pendingSubtitleCommands.clear();
  if (m_renderManager)
    m_renderManager->PreInit();

  Create();
  m_messenger.Init();

  m_callback.OnPlayBackStarted();

  return true;
}

bool CVideoPlayer::CloseFile(bool /*reopen*/)
{
  // 关闭路径每一步都打 DEBUG：死锁时日志能直接指出卡在哪一步（t30）。
  // 顺序与 Kodi VideoPlayer.cpp:700-735 一致：先 abort 所有阻塞源，再 UnInit 渲染器，最后无上限等线程。
  const auto tStart = std::chrono::steady_clock::now();
  auto since = [&tStart]() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 tStart)
        .count();
  };

  CLog::LogF(LOGINFO, "CVideoPlayer::CloseFile()");

  m_bAbortRequest = true; // 其它线程的循环条件（已改 atomic）
  m_bCloseRequest = true;
  CLog::LogF(LOGDEBUG, "CloseFile[{} ms]: abortRequest set (player thread alive={})", since(),
             IsRunning());

  if (m_pDemuxer)
  {
    m_pDemuxer->Abort();
    CLog::LogF(LOGDEBUG, "CloseFile[{} ms]: demuxer aborted", since());
  }
  // 还卡在工厂 Open() 里的那个 demuxer：没有它的 Abort，播放线程会一直等 HLS 子流返回，
  // StopThread 永远等不到退出（t109：切档后卡在「waiting for threads to exit」）。
  if (IDemuxer* opening = m_openingDemuxer.load(std::memory_order_acquire))
  {
    opening->Abort();
    CLog::LogF(LOGDEBUG, "CloseFile[{} ms]: opening demuxer aborted", since());
  }

  if (m_pInputStream)
  {
    m_pInputStream->Abort();
    CLog::LogF(LOGDEBUG, "CloseFile[{} ms]: input stream aborted", since());
  }

  if (m_renderManager)
  {
    m_renderManager->UnInit();
    CLog::LogF(LOGDEBUG, "CloseFile[{} ms]: render manager un-initialized", since());
  }

  CLog::LogF(LOGINFO, "VideoPlayer: waiting for threads to exit");

  // Kodi 这里用 CSingleExit 放开 GUI 线程持有的 GraphicContext 锁（VideoPlayer.cpp:725）；
  // 我们没有 GUI 锁，直接等主线程收尾。
  StopThread();

  m_HasVideo = false;
  m_HasAudio = false;

  CLog::LogF(LOGINFO, "VideoPlayer: finished waiting ({} ms total)", since());
  return true;
}

bool CVideoPlayer::IsPlaying() const
{
  return !m_bStop;
}

void CVideoPlayer::OnStartup()
{
  m_syncStartPtsWait.reset();
  m_CurrentVideo.Clear();
  m_CurrentAudio.Clear();
}

bool CVideoPlayer::OpenInputStream()
{
  // 22.0：上一次的盘片菜单 overlay 不会被已关闭的输入流移除，开新输入流前先清空容器
  m_overlayContainer.Clear();

  CLog::LogF(LOGINFO, "Creating InputStream");

  if (!m_factories.createInputStream)
  {
    CLog::LogF(LOGERROR, "CVideoPlayer::OpenInputStream - no input stream factory injected");
    return false;
  }

  m_openFatalHttpStatus = 0;
  m_pInputStream = m_factories.createInputStream(m_item, &m_openFatalHttpStatus);
  if (m_pInputStream == nullptr)
  {
    CLog::LogF(LOGERROR, "CVideoPlayer::OpenInputStream - unable to create input stream for [{}]",
               RedactUrl(m_item));
    return false;
  }

  if (!m_pInputStream->Open())
  {
    CLog::LogF(LOGERROR, "CVideoPlayer::OpenInputStream - error opening [{}]", RedactUrl(m_item));
    return false;
  }
  // 输入流已打开：工厂失败路径的状态码不再适用（后续 4xx 由 demuxer/输入流自己记录）。
  m_openFatalHttpStatus = 0;

  // 不自动扫描同名外挂字幕（CUtil::ScanForExternalSubtitles）：外挂字幕由 UI 下载后
  // 经 LoadSubtitleFile 载入

  m_clock.Reset();

  return true;
}

bool CVideoPlayer::OpenDemuxStream()
{
  CloseDemuxer();

  CLog::LogF(LOGINFO, "Creating Demuxer");

  if (!m_factories.createDemuxer)
  {
    CLog::LogF(LOGERROR, "{} - no demuxer factory injected", __FUNCTION__);
    return false;
  }

  m_openFatalHttpStatus = 0;
  m_pDemuxer = m_factories.createDemuxer(
      m_pInputStream,
      [this](IDemuxer* opening) { m_openingDemuxer.store(opening, std::memory_order_release); },
      &m_openFatalHttpStatus);
  m_openingDemuxer.store(nullptr, std::memory_order_release);
  if (!m_pDemuxer)
  {
    // 工厂失败时已把首片 410 写进 m_openFatalHttpStatus，OnExit 从那里补取（见 OnExit）。
    CLog::LogF(LOGERROR, "{} - Error creating demuxer", __FUNCTION__);
    return false;
  }
  m_openFatalHttpStatus = 0;

  m_demuxerSpeed = DVD_PLAYSPEED_NORMAL;
  m_processInfo->SetStateRealtime(false);

  // 对应 Kodi VideoPlayer.cpp:855-858（#99）：源有长度时把源码率告诉输入流缓存（CFileCache 按 1.1x 限速）。
  int64_t len = m_pInputStream ? m_pInputStream->GetLength() : 0;
  int64_t tim = m_pDemuxer->GetStreamLength();
  if (len > 0 && tim > 0)
    m_pInputStream->SetReadRate(static_cast<uint32_t>(len * 1000 / tim));

  m_offset_pts = 0;

  return true;
}

void CVideoPlayer::CloseDemuxer()
{
  m_pDemuxer.reset();
}

// 22.0：切换曲目（或流变化）复用同一播放器实例时，上一项的 HasVideo/HasAudio 不能残留
void CVideoPlayer::UpdateHasVideoAudio()
{
  if (m_CurrentVideo.id < 0)
    m_HasVideo = false;
  if (m_CurrentAudio.id < 0)
    m_HasAudio = false;
}

void CVideoPlayer::OpenDefaultStreams(bool reset)
{
  if (!m_pDemuxer)
    return;

  // 只挑「第一条能开的视频流 + 第一条能开的音频流」。
  // Kodi 的 CSelectionStreams 带语言/编码/声道/偏好过滤（VideoPlayer.cpp:875-1017），
  // 那些偏好来自 GUI 设置，等 UI 阶段再接。
  bool valid = false;
  for (CDemuxStream* stream : m_pDemuxer->GetStreams())
  {
    if (!stream || stream->type != STREAM_VIDEO || stream->disabled)
      continue;

    if (OpenStream(m_CurrentVideo, stream->demuxerId, stream->uniqueId, stream->source, reset))
    {
      valid = true;
      break;
    }
  }
  if (!valid)
  {
    CloseStream(m_CurrentVideo, true);
    m_processInfo->ResetVideoCodecInfo();
  }

  // 音轨：从 `m_AudioStream` 指定的轨（`SelectAudioStream` 写入，跨 seek/重开保留）
  // 开始尝试，否则第一条能开的。Kodi 用 `PredicateAudioFilter(m_AudioStream, preferStereo)`
  // 做完整的语言/编码偏好排序，我们只保留「用户指定的那条优先」。
  valid = false;
  if (!m_playerOptions.videoOnly)
  {
    const int wantedAudio = m_processInfo->GetVideoSettings().m_AudioStream;
    const auto audioStreams = m_pDemuxer->GetStreams();
    // 两趟：先找指定的，找不到再退回 Kodi 的「第一条能开的」。
    for (int pass = 0; pass < 2 && !valid; ++pass)
    {
      for (CDemuxStream* stream : audioStreams)
      {
        if (!stream || stream->type != STREAM_AUDIO || stream->disabled)
          continue;
        if (pass == 0 && stream->uniqueId != wantedAudio)
          continue;

        if (OpenStream(m_CurrentAudio, stream->demuxerId, stream->uniqueId, stream->source, reset))
        {
          valid = true;
          break;
        }
      }
    }
  }
  if (!valid)
  {
    CloseStream(m_CurrentAudio, true);
    m_processInfo->ResetAudioCodecInfo();
  }

  UpdateHasVideoAudio();

  // 音轨/字幕的选流见上（`m_AudioStream` 两趟 / 第一条能开的字幕流）；
  // 运行中切换走 `HandleMessages` 的 PLAYER_SET_AUDIOSTREAM / PLAYER_SET_SUBTITLESTREAM
  // 分支（关流 → 开流 → trickplay seek 回位，Kodi VideoPlayer.cpp:2787-2895）。

  // 字幕来源由本次会话的策略决定。Disabled 必须连流都不开：仅设置 m_SubtitleOn=false
  // 挡不住 Kodi 的强制字幕（渲染器对 bForced 不过滤显隐）。
  // 外挂是独立来源：流变化重建内置字幕流不能关掉它的渲染，也不能把 Disabled 当成
  // 「用户关闭」。外挂安装时已停止内置来源，这里只保持显隐即可。
  if (m_effectiveSubtitleIndex.load() == -2)
  {
    if (m_VideoPlayerVideo)
      m_VideoPlayerVideo->EnableSubtitle(true);
    return;
  }
  valid = false;
  {
    const PlayerSubtitleStart subtitleStart = m_subtitleStart.load();
    int wantedSubtitle = m_processInfo->GetVideoSettings().m_SubtitleStream;
    const auto subtitleStreams = m_pDemuxer->GetStreams();
    if (subtitleStart == PlayerSubtitleStart::Disabled)
    {
      CloseStream(m_CurrentSubtitle, false);
    }
    else if (subtitleStart == PlayerSubtitleStart::Embedded)
    {
      bool realTargetPresent = false;
      for (CDemuxStream* stream : subtitleStreams)
      {
        if (!stream || stream->type != STREAM_SUBTITLE || stream->uniqueId != wantedSubtitle)
          continue;
        realTargetPresent = true;
        if (OpenStream(m_CurrentSubtitle, stream->demuxerId, stream->uniqueId, stream->source,
                       reset))
        {
          valid = true;
          CLog::LogF(LOGINFO, "起播字幕流 {} 已开（按确定计划）", stream->uniqueId);
        }
        break;
      }
      // 转码 HLS 的资源标识是合成旁路流；映射的是同一选择，不是目标缺失时退回第一条。
      if (!valid && !realTargetPresent && wantedSubtitle >= 0)
      {
        for (CDemuxStream* stream : subtitleStreams)
        {
          if (!stream || stream->type != STREAM_SUBTITLE || stream->disabled ||
              HlsSubtitlePlaylistForStream(stream->uniqueId).empty())
            continue;
          if (OpenStream(m_CurrentSubtitle, stream->demuxerId, stream->uniqueId, stream->source,
                         reset))
          {
            valid = true;
            CLog::LogF(LOGINFO, "起播字幕按 HLS 旁路映射打开（目标 {}）", wantedSubtitle);
          }
          break;
        }
      }
      const int pendingToken = m_pendingSubtitleToken.exchange(0);
      const uint64_t pendingSession = CurrentSubtitleSession();
      if (valid && pendingToken != 0)
        m_callback.OnSubtitleApplied(pendingSession, static_cast<uint64_t>(pendingToken),
                                     wantedSubtitle);
      else if (!valid && pendingToken != 0)
        m_callback.OnSubtitleError(pendingSession, static_cast<uint64_t>(pendingToken),
                                   wantedSubtitle, "起播时目标字幕流不存在或无法打开");
      if (!valid)
      {
        CLog::LogF(LOGWARNING, "起播字幕目标 {} 不可用，本次不开字幕", wantedSubtitle);
        CloseStream(m_CurrentSubtitle, false);
      }
    }
    else
    {
      // 没有明确选择，才采用默认规则。
      for (CDemuxStream* stream : subtitleStreams)
      {
        if (!stream || stream->type != STREAM_SUBTITLE || stream->disabled)
          continue;
        if (OpenStream(m_CurrentSubtitle, stream->demuxerId, stream->uniqueId, stream->source,
                       reset))
        {
          valid = true;
          CLog::LogF(LOGINFO, "起播字幕流 {} 已开（默认规则）", stream->uniqueId);
          break;
        }
      }
      if (!valid)
        CloseStream(m_CurrentSubtitle, false);
    }
  }
  if (!valid)
    m_processInfo->ResetSubtitleCodecInfo(); // 22.0：没有字幕流在用时清掉字幕解码器名

  if (m_VideoPlayerVideo)
    m_VideoPlayerVideo->EnableSubtitle(
        valid && m_subtitleStart.load() != PlayerSubtitleStart::Disabled &&
        m_processInfo->GetVideoSettings().m_SubtitleOn);
}

bool CVideoPlayer::ReadPacket(DemuxPacket*& packet, CDemuxStream*& stream)
{
  if (m_pDemuxer)
    packet = m_pDemuxer->Read();

  if (packet)
  {
    // 流变了：重开默认流
    if (packet->iStreamId == DMX_SPECIALID_STREAMCHANGE)
    {
      OpenDefaultStreams(false);
      UpdateHasVideoAudio();

      return true;
    }

    UpdateCorrection(packet, m_offset_pts);

    if (packet->iStreamId < 0)
      return true;

    if (m_pDemuxer)
    {
      stream = m_pDemuxer->GetStream(packet->iStreamId);
      if (!stream)
      {
        CLog::LogF(LOGERROR, "{} - Error demux packet doesn't belong to a valid stream",
                  __FUNCTION__);
        return false;
      }
    }
    return true;
  }
  return false;
}

bool CVideoPlayer::IsValidStream(const CCurrentStream& stream)
{
  if (stream.id < 0)
    return true; // 没选流当有效处理

  if (stream.source != STREAM_SOURCE_DEMUX)
    return false;

  if (!m_pDemuxer)
    return false;

  CDemuxStream* st = m_pDemuxer->GetStream(stream.id);
  if (st == nullptr || st->disabled)
    return false;
  if (st->type != stream.type)
    return false;

  return true;
}

bool CVideoPlayer::IsBetterStream(const CCurrentStream& current, CDemuxStream* stream)
{
  // 只看视频模式下不要重开非视频流
  if (m_playerOptions.videoOnly && current.type != STREAM_VIDEO)
    return false;

  if (stream->disabled)
    return false;

  if (stream->source == current.source && stream->uniqueId == current.id &&
      stream->demuxerId == current.demuxerId)
    return false;

  if (stream->type != current.type)
    return false;

  if (current.id < 0)
    return true;

  return false;
}

void CVideoPlayer::CheckBetterStream(CCurrentStream& current, CDemuxStream* stream)
{
  IDVDStreamPlayer* player = GetStreamPlayer(current.player);
  if (!IsValidStream(current) && (player == nullptr || player->IsStalled()))
    CloseStream(current, true);

  if (IsBetterStream(current, stream))
    OpenStream(current, stream->demuxerId, stream->uniqueId, stream->source);
}

void CVideoPlayer::Prepare()
{
  SetPlaySpeed(DVD_PLAYSPEED_NORMAL);
  m_processInfo->SetSpeed(1.0);
  m_processInfo->SetTempo(1.0);
  m_processInfo->SetFrameAdvance(false);
  m_State.Clear();
  m_CurrentVideo.hint.Clear();
  m_CurrentAudio.hint.Clear();
  m_CurrentSubtitle.hint.Clear();
  m_SpeedState.Reset(DVD_NOPTS_VALUE);
  m_offset_pts = 0;
  m_CurrentAudio.lastdts = DVD_NOPTS_VALUE;
  m_CurrentVideo.lastdts = DVD_NOPTS_VALUE;
  m_CurrentSubtitle.lastdts = DVD_NOPTS_VALUE;

  if (!OpenInputStream())
  {
    m_bAbortRequest = true;
    m_error = true;
    return;
  }

  if (!OpenDemuxStream())
  {
    m_bAbortRequest = true;
    m_error = true;
    return;
  }
  if (m_processInfo)
    m_processInfo->SetStateStreaming(EvaluateIsStreaming());

  // 编解码器已知后给播放器一次重新考虑的机会
  CreatePlayers();

  OpenDefaultStreams();
  ProcessPendingSubtitleCommands();

  // 「从上次停的位置继续播」：只有 starttime/startpercent，没有 EDL（剪裁项）。
  int starttime = 0;
  if (m_playerOptions.starttime > 0 || m_playerOptions.startpercent > 0)
  {
    if (m_playerOptions.startpercent > 0 && m_pDemuxer)
    {
      starttime = static_cast<int>(static_cast<double>(m_pDemuxer->GetStreamLength()) *
                                   (m_playerOptions.startpercent / 100.0));
    }
    else
    {
      starttime = static_cast<int>(m_playerOptions.starttime * 1000); // s → ms
    }
    CLog::LogF(LOGDEBUG, "{} - Start position set to last stopped position: {}", __FUNCTION__,
               starttime);
  }

  if (starttime > 0)
  {
    double startpts = DVD_NOPTS_VALUE;
    if (m_pDemuxer)
    {
      if (m_pDemuxer->SeekTime(starttime, true, &startpts))
      {
        FlushBuffers(starttime / 1000 * AV_TIME_BASE, true, true);
        CLog::LogF(LOGDEBUG, "{} - starting demuxer from: {}", __FUNCTION__, starttime);
      }
      else
        CLog::LogF(LOGDEBUG, "{} - failed to start demuxing from: {}", __FUNCTION__, starttime);
    }

    m_clock.Discontinuity(DVD_MSEC_TO_TIME(starttime));
  }

  UpdatePlayState(0);

  SetCaching(CACHESTATE_FLUSH);
}

void CVideoPlayer::Process()
{
  Prepare();

  unsigned int emptyPackets = 0;

  while (!m_bAbortRequest)
  {
    // 显示丢失（HDR/模式切换）时先停一停
    if (m_displayLost)
    {
      CThread::Sleep(50ms);
      continue;
    }

    // 处理 seek/flush/速度/abort 等消息
    HandleMessages();

    if (m_bAbortRequest)
    {
      // 有这条却没有 OnExit = 卡在循环之后；没有它 = 卡在循环体内的阻塞调用
      // （demux Read / 队列等待）
      CLog::LogF(LOGDEBUG, "CVideoPlayer::Process - abort request seen, breaking out of loop");
      break;
    }

    if (!m_pInputStream)
    {
      if (!OpenInputStream())
      {
        m_bAbortRequest = true;
        break;
      }
    }

    if (!m_pDemuxer)
    {
      if (m_pInputStream->IsEOF())
        break;

      if (!OpenDemuxStream())
      {
        m_bAbortRequest = true;
        break;
      }

      OpenDefaultStreams();
      UpdatePlayState(0);
      ProcessPendingSubtitleCommands();
    }

    if (m_processInfo)
      m_processInfo->SetStateStreaming(EvaluateIsStreaming());

    // 处理由播放速度引发的 seek
    HandlePlaySpeed();

    // 更新播放状态
    UpdatePlayState(200);
    // 最新意图若还没到条件就只保留这一条；旧于栅栏的暂存命令在这里被丢弃。
    ProcessPendingSubtitleCommands();
    // HLS 源只有读到新清单才算生效；旧意图的结果直接撤销，不能回执成新操作成功。
    PollPendingHlsSubtitle();

    // 让字幕线程按当前时钟推进（Kodi VideoPlayer.cpp:1424 的同一位置）。
    // 第二个参数是 m_State.time_offset（EDL/章节时间偏移），没有 EDL，恒 0。
    if (m_VideoPlayerSubtitle)
      m_VideoPlayerSubtitle->Process(m_clock.GetClock(), 0.0);

    // 告诉 demux 要不要抓紧填缓冲
    if (m_demuxerSpeed != DVD_PLAYSPEED_PAUSE)
    {
      int audioLevel = 90;
      int videoLevel = 90;
      bool fillBuffer = false;
      if (m_CurrentAudio.id >= 0 && m_VideoPlayerAudio)
        audioLevel = m_VideoPlayerAudio->GetLevel();
      if (m_CurrentVideo.id >= 0)
        videoLevel = m_processInfo->GetLevelVQ();
      if (videoLevel < 85 && audioLevel < 85)
      {
        fillBuffer = true;
      }
      if (m_pDemuxer)
        m_pDemuxer->FillBuffer(fillBuffer);
    }

    // 队列满就不再读
    if ((m_VideoPlayerAudio && !m_VideoPlayerAudio->AcceptsData() && m_CurrentAudio.id >= 0) ||
        (m_VideoPlayerVideo && !m_VideoPlayerVideo->AcceptsData() && m_CurrentVideo.id >= 0))
    {
      if (m_playSpeed == DVD_PLAYSPEED_PAUSE && m_demuxerSpeed != DVD_PLAYSPEED_PAUSE)
      {
        if (m_pDemuxer)
          m_pDemuxer->SetSpeed(DVD_PLAYSPEED_PAUSE);
        m_demuxerSpeed = DVD_PLAYSPEED_PAUSE;
      }
      CThread::Sleep(10ms);
      continue;
    }

    // 调 demux 速度（有些 rtsp 服务端要事前知道要快进）
    if (m_playSpeed != DVD_PLAYSPEED_PAUSE && m_demuxerSpeed != m_playSpeed)
    {
      if (m_pDemuxer)
        m_pDemuxer->SetSpeed(m_playSpeed);
      m_demuxerSpeed = m_playSpeed;
    }

    DemuxPacket* pPacket = nullptr;
    CDemuxStream* pStream = nullptr;
    {
      // 慢读告警：CloseFile 之后某次 ReadPacket 迟迟不返回，这条日志直接指出
      // 「卡在 demux/input 的读」而不是播放控制逻辑（t30 取证用）。
      const auto tRead = std::chrono::steady_clock::now();
      ReadPacket(pPacket, pStream);
      const auto readMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - tRead)
                              .count();
      if (readMs > 500)
        CLog::LogF(LOGWARNING, "CVideoPlayer::Process - ReadPacket took {} ms (abort={})", readMs,
                   m_bAbortRequest.load());
    }
    if (pPacket && !pStream)
    {
      // 大概是空包，释放掉继续
      CDVDDemuxUtils::FreeDemuxPacket(pPacket);

      // 22.0：跟不上码率的源会把空包立刻连续塞回来；连续 10 个以上时让出 10ms
      if (++emptyPackets > 10)
        CThread::Sleep(10ms);

      continue;
    }

    emptyPackets = 0;

    if (!pPacket)
    {
      // 暂停时 demuxer 可能一直返回空包
      if (m_playSpeed == DVD_PLAYSPEED_PAUSE)
        continue;

      if (m_CurrentVideo.inited && m_VideoPlayerVideo)
      {
        m_VideoPlayerVideo->SendMessage(std::make_shared<CDVDMsg>(CDVDMsg::VIDEO_DRAIN));
      }

      m_CurrentAudio.inited = false;
      m_CurrentVideo.inited = false;

      // 如果在缓存就恢复播放
      SetCaching(CACHESTATE_DONE);

      // 播放器还有数据就继续跑，允许往回 seek
      if ((m_VideoPlayerAudio && m_VideoPlayerAudio->HasData()) ||
          (m_VideoPlayerVideo && m_VideoPlayerVideo->HasData()))
      {
        CThread::Sleep(100ms);
        continue;
      }

      if (!m_pInputStream->IsEOF())
        CLog::LogF(LOGINFO, "{} - eof reading from demuxer", __FUNCTION__);

      break;
    }

    // 看看有没有更该播的流
    CheckBetterStream(m_CurrentAudio, pStream);
    CheckBetterStream(m_CurrentVideo, pStream);

    ProcessPacket(pStream, pPacket);
  }
}

bool CVideoPlayer::CheckIsCurrent(const CCurrentStream& current, CDemuxStream* stream, DemuxPacket* pkg)
{
  return current.id == pkg->iStreamId && current.demuxerId == stream->demuxerId &&
         current.source == stream->source && current.type == stream->type;
}

void CVideoPlayer::ProcessPacket(CDemuxStream* pStream, DemuxPacket* pPacket)
{
  // 只处理属于已选流的包
  if (CheckIsCurrent(m_CurrentAudio, pStream, pPacket))
    ProcessAudioData(pStream, pPacket);
  else if (CheckIsCurrent(m_CurrentVideo, pStream, pPacket))
    ProcessVideoData(pStream, pPacket);
  else if (CheckIsCurrent(m_CurrentSubtitle, pStream, pPacket))
    ProcessSubData(pStream, pPacket);
  else
  {
    CDVDDemuxUtils::FreeDemuxPacket(pPacket); // 用不上，直接释放
  }
}

void CVideoPlayer::CheckStreamChanges(CCurrentStream& current, CDemuxStream* stream)
{
  if (current.stream != static_cast<void*>(stream) || current.changes != stream->changes)
  {
    // 检查 demux 的提示或 extra data 有没有变，变了就重开流
    CDVDStreamInfo hint(static_cast<const CDemuxStream&>(*stream), true);
    if (!current.hint.Equal(hint, CDVDStreamInfo::COMPARE_EXTRADATA))
    {
      OpenDefaultStreams(false);
    }

    current.stream = static_cast<void*>(stream);
    current.changes = stream->changes;
  }
}

void CVideoPlayer::ProcessAudioData(CDemuxStream* pStream, DemuxPacket* pPacket)
{
  CheckStreamChanges(m_CurrentAudio, pStream);

  bool checkcont = CheckContinuity(m_CurrentAudio, pPacket);
  UpdateTimestamps(m_CurrentAudio, pPacket);

  if (checkcont && (m_CurrentAudio.avsync == CCurrentStream::AV_SYNC_CHECK))
    m_CurrentAudio.avsync = CCurrentStream::AV_SYNC_NONE;

  bool drop = false;
  if (CheckPlayerInit(m_CurrentAudio))
    drop = true;

  if (m_VideoPlayerAudio)
  {
    m_VideoPlayerAudio->SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pPacket, drop));
  }
  else
  {
    CDVDDemuxUtils::FreeDemuxPacket(pPacket);
  }

  if (!drop)
    m_CurrentAudio.packets++;
}

void CVideoPlayer::ProcessVideoData(CDemuxStream* pStream, DemuxPacket* pPacket)
{
  CheckStreamChanges(m_CurrentVideo, pStream);
  bool checkcont = false;

  if (pPacket->iSize != 4) // stillframe 的 EOF_SEQUENCE 不参与连续性检查
  {
    checkcont = CheckContinuity(m_CurrentVideo, pPacket);
    UpdateTimestamps(m_CurrentVideo, pPacket);
  }
  if (checkcont && (m_CurrentVideo.avsync == CCurrentStream::AV_SYNC_CHECK))
    m_CurrentVideo.avsync = CCurrentStream::AV_SYNC_NONE;

  bool drop = false;
  if (CheckPlayerInit(m_CurrentVideo))
    drop = true;

  if (m_VideoPlayerVideo)
  {
    m_VideoPlayerVideo->SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pPacket, drop));
  }
  else
  {
    CDVDDemuxUtils::FreeDemuxPacket(pPacket);
  }

  if (!drop)
    m_CurrentVideo.packets++;
}

void CVideoPlayer::ProcessSubData(CDemuxStream* pStream, DemuxPacket* pPacket)
{
  CheckStreamChanges(m_CurrentSubtitle, pStream);

  UpdateTimestamps(m_CurrentSubtitle, pPacket);

  bool drop = false;
  if (CheckPlayerInit(m_CurrentSubtitle))
    drop = true;

  // 字幕包没有 CheckContinuity/AVSYNC 参与（Kodi 的 ProcessSubData 也没有）。

  if (m_VideoPlayerSubtitle)
  {
    m_VideoPlayerSubtitle->SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pPacket, drop));
  }
  else
  {
    CDVDDemuxUtils::FreeDemuxPacket(pPacket);
  }

  if (!drop)
    m_CurrentSubtitle.packets++;
  if (!m_subtitlePacketLogged)
  {
    m_subtitlePacketLogged = true;
    CLog::LogF(LOGINFO, "字幕首包进入播放线程：stream={} drop={} packets={}",
               m_CurrentSubtitle.id, drop ? 1 : 0, m_CurrentSubtitle.packets);
  }
}

bool CVideoPlayer::CheckPlayerInit(CCurrentStream& current)
{
  if (current.inited)
    return false;

  if (current.startpts != DVD_NOPTS_VALUE)
  {
    if (current.dts == DVD_NOPTS_VALUE)
    {
      CLog::LogF(LOGDEBUG, "{} - dropping packet type:{} dts:{:f} to get to start point at {:f}",
                 __FUNCTION__, current.player, current.dts, current.startpts);
      return true;
    }

    if ((current.startpts - current.dts) > DVD_SEC_TO_TIME(20))
    {
      CLog::LogF(LOGDEBUG, "{} - too far to decode before finishing seek", __FUNCTION__);
      if (m_CurrentAudio.startpts != DVD_NOPTS_VALUE)
        m_CurrentAudio.startpts = current.dts;
      if (m_CurrentVideo.startpts != DVD_NOPTS_VALUE)
        m_CurrentVideo.startpts = current.dts;
    }

    if (current.dts < current.startpts)
    {
      CLog::LogF(LOGDEBUG, "{} - dropping packet type:{} dts:{:f} to get to start point at {:f}",
                 __FUNCTION__, current.player, current.dts, current.startpts);
      return true;
    }
  }

  if (current.dts != DVD_NOPTS_VALUE)
  {
    current.inited = true;
    current.startpts = current.dts;
  }
  return false;
}

void CVideoPlayer::UpdateCorrection(DemuxPacket* pkt, double correction)
{
  pkt->m_ptsOffsetCorrection = correction;

  if (pkt->dts != DVD_NOPTS_VALUE)
    pkt->dts -= correction;
  if (pkt->pts != DVD_NOPTS_VALUE)
    pkt->pts -= correction;
}

void CVideoPlayer::UpdateTimestamps(CCurrentStream& current, DemuxPacket* pPacket)
{
  double dts = current.dts;
  // 更新保存的值
  if (pPacket->dts != DVD_NOPTS_VALUE)
    dts = pPacket->dts;
  else if (pPacket->pts != DVD_NOPTS_VALUE)
    dts = pPacket->pts;

  // 顺便算个平均时长
  if (pPacket->duration != DVD_NOPTS_VALUE)
    current.dur = pPacket->duration;
  else if (dts != DVD_NOPTS_VALUE && current.dts != DVD_NOPTS_VALUE)
    current.dur = 0.1 * (current.dur * 9 + (dts - current.dts));

  current.dts = dts;

  current.dispTime = static_cast<int>(pPacket->dispTime);
}

namespace
{
void UpdateLimits(double& minimum, double& maximum, double dts)
{
  if (dts == DVD_NOPTS_VALUE)
    return;
  if (minimum == DVD_NOPTS_VALUE || minimum > dts)
    minimum = dts;
  if (maximum == DVD_NOPTS_VALUE || maximum < dts)
    maximum = dts;
}
} // namespace

bool CVideoPlayer::CheckContinuity(CCurrentStream& current, DemuxPacket* pPacket)
{
  if (m_playSpeed < DVD_PLAYSPEED_PAUSE)
    return false;

  if (pPacket->dts == DVD_NOPTS_VALUE || current.dts == DVD_NOPTS_VALUE)
    return false;

  double mindts = DVD_NOPTS_VALUE, maxdts = DVD_NOPTS_VALUE;
  UpdateLimits(mindts, maxdts, m_CurrentAudio.dts);
  UpdateLimits(mindts, maxdts, m_CurrentVideo.dts);
  UpdateLimits(mindts, maxdts, m_CurrentAudio.dts_end());
  UpdateLimits(mindts, maxdts, m_CurrentVideo.dts_end());

  // 拿不到 max/min 就什么也做不了
  if (mindts == DVD_NOPTS_VALUE || maxdts == DVD_NOPTS_VALUE)
    return false;

  double correction = 0.0;
  if (pPacket->dts > maxdts + DVD_MSEC_TO_TIME(1000))
  {
    CLog::LogF(LOGDEBUG,
              "CVideoPlayer::CheckContinuity - resync forward :{}, prev:{:f}, curr:{:f}, diff:{:f}",
              static_cast<int>(current.type), current.dts, pPacket->dts, pPacket->dts - maxdts);
    correction = pPacket->dts - maxdts;
  }

  // 大跨度跳变要先确认再修正
  if (pPacket->dts + DVD_MSEC_TO_TIME(1000) < current.dts_end())
  {
    CLog::LogF(LOGDEBUG,
              "CVideoPlayer::CheckContinuity - resync backward :{}, prev:{:f}, curr:{:f}, diff:{:f}",
              static_cast<int>(current.type), current.dts, pPacket->dts, pPacket->dts - current.dts);
    correction = pPacket->dts - current.dts_end();
  }
  else if (pPacket->dts < current.dts)
  {
    CLog::LogF(LOGDEBUG,
              "CVideoPlayer::CheckContinuity - wrapback :{}, prev:{:f}, curr:{:f}, diff:{:f}",
              static_cast<int>(current.type), current.dts, pPacket->dts, pPacket->dts - current.dts);
  }

  double lastdts = pPacket->dts;
  if (correction != 0.0)
  {
    // 两个流的 dts 要接近，或者其中一个是无效的（例如没有音轨）
    double this_dts = pPacket->dts;
    double that_dts = current.type == STREAM_AUDIO ? m_CurrentVideo.lastdts : m_CurrentAudio.lastdts;

    if (m_CurrentAudio.id == -1 || m_CurrentVideo.id == -1 ||
        current.lastdts == DVD_NOPTS_VALUE ||
        fabs(this_dts - that_dts) < DVD_MSEC_TO_TIME(1000))
    {
      m_offset_pts += correction;
      UpdateCorrection(pPacket, correction);
      lastdts = pPacket->dts;
      CLog::LogF(LOGDEBUG, "CVideoPlayer::CheckContinuity - update correction: {:f}", correction);
      if (current.avsync == CCurrentStream::AV_SYNC_CHECK)
        current.avsync = CCurrentStream::AV_SYNC_CONT;
    }
    else
    {
      // 还没确认：先把包标成未知，等另一个流的下一个包来确认
      pPacket->dts = DVD_NOPTS_VALUE;
      pPacket->pts = DVD_NOPTS_VALUE;
    }
  }
  else
  {
    if (current.avsync == CCurrentStream::AV_SYNC_CHECK)
      current.avsync = CCurrentStream::AV_SYNC_CONT;
  }
  current.lastdts = lastdts;
  return true;
}

// 22.0 新增（上游 VideoPlayer.cpp:2120-2143）：视频 worker 还在起步（EOF 报了 NOPTS 起点、
// 稍后会再报有效时间戳）时，等它一下再锚定时钟；最多等 2 秒，超时就带告警照常锚定。
bool CVideoPlayer::ShouldDeferSync(bool ready, std::chrono::steady_clock::time_point now)
{
  // EOF can report a NOPTS start while the video worker keeps decoding. Ordinary
  // PLAYER_STARTED messages put the worker in WAITSYNC, where waiting cannot help.
  if (!ready || !m_CurrentVideo.starttimePending || m_CurrentAudio.starttime != DVD_NOPTS_VALUE ||
      m_CurrentVideo.starttime != DVD_NOPTS_VALUE)
  {
    m_syncStartPtsWait.reset();
    return false;
  }

  if (!m_syncStartPtsWait)
    m_syncStartPtsWait = now;
  else if (now - *m_syncStartPtsWait >= 2000ms)
  {
    m_syncStartPtsWait.reset();
    CLog::LogF(LOGWARNING,
               "VideoPlayer::Sync - no valid start pts after 2000ms, anchoring clock anyway");
    return false;
  }
  return true;
}

void CVideoPlayer::HandlePlaySpeed()
{
  const bool tolerateStall = (m_CurrentVideo.hint.flags & AV_DISPOSITION_STILL_IMAGE) != 0;

  if (tolerateStall && m_caching != CACHESTATE_DONE)
    SetCaching(CACHESTATE_DONE);

  const bool audioAccepts = !m_VideoPlayerAudio || m_VideoPlayerAudio->AcceptsData();
  const bool videoAccepts = !m_VideoPlayerVideo || m_VideoPlayerVideo->AcceptsData();
  const bool audioStalled = m_VideoPlayerAudio && m_VideoPlayerAudio->IsStalled();
  const bool videoStalled = m_VideoPlayerVideo && m_VideoPlayerVideo->IsStalled();
  const int audioLevel = m_VideoPlayerAudio ? m_VideoPlayerAudio->GetLevel() : 100;

  if (m_caching == CACHESTATE_FULL)
  {
    CacheInfo cache = GetCachingTimes();
    if (cache.valid)
    {
      // Note: Previously used cache.level >= 1 would keep video stalled
      // event after cache was full
      // Talk link: https://github.com/xbmc/xbmc/pull/23760
      if (cache.level < 0.0 || cache.time > m_messageQueueTimeSize)
        SetCaching(CACHESTATE_INIT);
      // 低速率（cache.level<0）时 Kodi 还弹一条 toast（CGUIDialogKaiToast::QueueNotification）；
      // 我们 UI 层没有对应组件，这里只切状态（与 Kodi 的缓存决策一致）。
    }
    else
    {
      if ((!audioAccepts && m_CurrentAudio.id >= 0) || (!videoAccepts && m_CurrentVideo.id >= 0))
        SetCaching(CACHESTATE_INIT);
    }

    // 22.0：实时流起播/缓冲恢复时音频与视频队列都要到 10%；视频长时间没恢复时等
    // m_cachingTimer 超时后放行（避免音视频只恢复一路时永远卡在缓冲态）
    if (m_pInputStream && m_pInputStream->IsRealtime())
    {
      const bool audioReady = m_CurrentAudio.id < 0 || audioLevel > 10;
      const bool videoReady = m_CurrentVideo.id < 0 || m_processInfo->GetLevelVQ() > 10;

      if (audioReady && (videoReady || m_cachingTimer.IsTimePast()))
      {
        if (!videoReady)
        {
          CLog::LogF(LOGDEBUG,
                     "Stream stalled, caching timeout reached before video recovered. "
                     "Audio: {} - Video: {}",
                     audioLevel, m_processInfo->GetLevelVQ());
        }
        SetCaching(CACHESTATE_INIT);
      }
    }
  }

  if (m_caching == CACHESTATE_INIT)
  {
    // 所有已启用的流都 inited 就算完了
    if ((m_CurrentVideo.id >= 0 || m_CurrentAudio.id >= 0) &&
        (m_CurrentVideo.id < 0 || m_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_STARTING) &&
        (m_CurrentAudio.id < 0 || m_CurrentAudio.syncState != IDVDStreamPlayer::SYNC_STARTING))
      SetCaching(CACHESTATE_PLAY);

    // 例外处理
    if (m_CurrentAudio.id >= 0 && m_CurrentVideo.id >= 0)
    {
      if ((!audioAccepts || !videoAccepts) && m_cachingTimer.IsTimePast())
      {
        SetCaching(CACHESTATE_DONE);
      }
    }
  }

  if (m_caching == CACHESTATE_PLAY)
  {
    // 所有已启用的流都开始播了就算完了
    if ((m_CurrentVideo.id < 0 || !videoStalled) && (m_CurrentAudio.id < 0 || !audioStalled))
      SetCaching(CACHESTATE_DONE);
  }

  if (m_caching == CACHESTATE_DONE)
  {
    if (m_playSpeed == DVD_PLAYSPEED_NORMAL && !tolerateStall)
    {
      // 音频或视频流卡住时采取措施
      if (((audioStalled && m_CurrentAudio.inited) || (videoStalled && m_CurrentVideo.inited)) &&
          m_syncTimer.IsTimePast())
      {
        if (m_pInputStream && m_pInputStream->IsRealtime())
        {
          if ((m_CurrentAudio.id >= 0 &&
               m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_INSYNC && audioStalled) ||
              (m_CurrentVideo.id >= 0 &&
               m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC &&
               m_processInfo->GetLevelVQ() == 0))
          {
            CLog::LogF(LOGDEBUG, "Stream stalled, start buffering. Audio: {} - Video: {}",
                       audioLevel, m_processInfo->GetLevelVQ());

            if (audioAccepts && videoAccepts)
              SetCaching(CACHESTATE_FULL);
            else
              FlushBuffers(DVD_NOPTS_VALUE, false, true);
          }
        }
        else
        {
          // 音视频都跑空了就开始缓存
          if (audioLevel <= 50 && m_processInfo->GetLevelVQ() <= 50)
          {
            SetCaching(CACHESTATE_FULL);
          }
          else if (m_CurrentAudio.id >= 0 && m_CurrentAudio.inited &&
                   m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_INSYNC && audioLevel == 0)
          {
            CLog::LogF(LOGDEBUG,
                       "CVideoPlayer::HandlePlaySpeed - audio stream stalled, triggering re-sync");
            FlushBuffers(DVD_NOPTS_VALUE, true, true);
            CDVDMsgPlayerSeek::CMode mode;
            mode.time = GetUpdatedTime();
            mode.backward = false;
            mode.accurate = true;
            mode.sync = true;
            m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
          }
        }
      }
      // 直播流：按音频队列水位微调时钟速度
      // 22.0：跳过直通——直通包很小、瞬间排空，GetLevel() 长期接近 0，会立刻 SetSpeedAdjust(-0.05)
      // 且永远到不了 >10 的恢复阈值，导致 -50ms/s 的时钟漂移（VideoPlayer.cpp:2278-2283）
      else if (m_pInputStream && m_pInputStream->IsRealtime())
      {
        if (m_CurrentAudio.id >= 0 && !IsPassthrough())
        {
          double adjust = -1.0; // 未决定的标记值
          if (m_clock.GetSpeedAdjust() >= 0 && audioLevel < 5)
            adjust = -0.05;

          if (m_clock.GetSpeedAdjust() < 0 && audioLevel > 10)
            adjust = 0.0;

          if (adjust != -1.0)
          {
            m_clock.SetSpeedAdjust(adjust);
          }
        }
      }
    }
  }

  // 流与时钟同步（起播三态状态机）
  if ((m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_WAITSYNC) ||
      (m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_WAITSYNC))
  {
    unsigned int threshold = 20;
    const bool realtime = m_pInputStream && m_pInputStream->IsRealtime();
    if (realtime)
      threshold = 40;

    bool video = m_CurrentVideo.id < 0 ||
                 (m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_WAITSYNC) ||
                 (m_CurrentVideo.packets == 0 && m_CurrentAudio.packets > threshold) ||
                 (!audioAccepts && m_processInfo->GetLevelVQ() < 10);
    bool audio = m_CurrentAudio.id < 0 ||
                 (m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_WAITSYNC) ||
                 (m_CurrentAudio.packets == 0 && m_CurrentVideo.packets > threshold) ||
                 (!videoAccepts && audioLevel < 10);

    // 22.0：把原两个长条件提成局部量，并判断是否需要「等视频报出有效起点」再锚定时钟
    const bool syncAudio =
        m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_WAITSYNC &&
        (m_CurrentAudio.avsync == CCurrentStream::AV_SYNC_CONT ||
         m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC);
    const bool syncVideo =
        m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_WAITSYNC &&
        (m_CurrentVideo.avsync == CCurrentStream::AV_SYNC_CONT ||
         m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_INSYNC);
    const bool deferNoPts = ShouldDeferSync(video && audio && !syncAudio && !syncVideo,
                                            std::chrono::steady_clock::now());

    if (syncAudio)
    {
      m_CurrentAudio.syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_CurrentAudio.avsync = CCurrentStream::AV_SYNC_NONE;
      if (m_VideoPlayerAudio)
        m_VideoPlayerAudio->SendMessage(
            std::make_shared<CDVDMsgDouble>(CDVDMsg::GENERAL_RESYNC, m_clock.GetClock()), 1);
    }
    else if (syncVideo)
    {
      m_CurrentVideo.syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_CurrentVideo.avsync = CCurrentStream::AV_SYNC_NONE;
      m_CurrentVideo.starttimePending = false;
      if (m_VideoPlayerVideo)
        m_VideoPlayerVideo->SendMessage(
            std::make_shared<CDVDMsgDouble>(CDVDMsg::GENERAL_RESYNC, m_clock.GetClock()), 1);
    }
    else if (video && audio && !deferNoPts)
    {
      double clock = 0;
      if (m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_WAITSYNC)
        CLog::LogF(LOGDEBUG, "VideoPlayer::Sync - Audio - pts: {:f}, cache: {:f}, totalcache: {:f}",
                   m_CurrentAudio.starttime, m_CurrentAudio.cachetime, m_CurrentAudio.cachetotal);
      if (m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_WAITSYNC)
        CLog::LogF(LOGDEBUG, "VideoPlayer::Sync - Video - pts: {:f}, cache: {:f}, totalcache: {:f}",
                   m_CurrentVideo.starttime, m_CurrentVideo.cachetime, m_CurrentVideo.cachetotal);

      if (m_CurrentVideo.starttime != DVD_NOPTS_VALUE && m_CurrentVideo.packets > 0 &&
          m_playSpeed == DVD_PLAYSPEED_PAUSE)
      {
        clock = m_CurrentVideo.starttime;
      }
      else if (m_CurrentAudio.starttime != DVD_NOPTS_VALUE && m_CurrentAudio.packets > 0)
      {
        if (realtime)
          clock = m_CurrentAudio.starttime - m_CurrentAudio.cachetotal - DVD_MSEC_TO_TIME(400);
        else
          clock = m_CurrentAudio.starttime - m_CurrentAudio.cachetime;

        if (m_CurrentVideo.starttime != DVD_NOPTS_VALUE && (m_CurrentVideo.packets > 0))
        {
          if (m_CurrentVideo.starttime - m_CurrentVideo.cachetotal < clock)
          {
            clock = m_CurrentVideo.starttime - m_CurrentVideo.cachetotal;
          }
          else if (m_CurrentVideo.starttime > m_CurrentAudio.starttime && !realtime)
          {
            // 22.0：不再硬编码 8 秒队列——按 messageQueueTimeSize 与音频水位折算可等的上限
            const double audioTimeMs = m_messageQueueTimeSize * 1000.0 * audioLevel / 100.0;
            const double maxAudioTime = clock + DVD_MSEC_TO_TIME(audioTimeMs);
            if ((m_CurrentVideo.starttime - m_CurrentVideo.cachetotal) > maxAudioTime)
              clock = maxAudioTime;
            else
              clock = m_CurrentVideo.starttime - m_CurrentVideo.cachetotal;
          }
        }
      }
      else if (m_CurrentVideo.starttime != DVD_NOPTS_VALUE && m_CurrentVideo.packets > 0)
      {
        clock = m_CurrentVideo.starttime - m_CurrentVideo.cachetotal;
      }

      m_syncStartPtsWait.reset();
      m_clock.Discontinuity(clock);
      m_CurrentAudio.syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_CurrentAudio.avsync = CCurrentStream::AV_SYNC_NONE;
      m_CurrentVideo.syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_CurrentVideo.avsync = CCurrentStream::AV_SYNC_NONE;
      m_CurrentVideo.starttimePending = false;
      if (m_VideoPlayerAudio)
        m_VideoPlayerAudio->SendMessage(
            std::make_shared<CDVDMsgDouble>(CDVDMsg::GENERAL_RESYNC, clock), 1);
      if (m_VideoPlayerVideo)
        m_VideoPlayerVideo->SendMessage(
            std::make_shared<CDVDMsgDouble>(CDVDMsg::GENERAL_RESYNC, clock), 1);
      SetCaching(CACHESTATE_DONE);
      UpdatePlayState(0);

      m_syncTimer.Set(3000ms);

      if (!m_State.streamsReady)
      {
        m_callback.OnAVStarted();
        m_State.streamsReady = true;
      }
    }
    else
    {
      // 流线程起不来的例外：解码器在 demux 缓冲长度内没找到关键帧
      if (m_CurrentAudio.id >= 0 && m_CurrentVideo.id >= 0 && !audioAccepts &&
          m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_STARTING && videoStalled &&
          m_CurrentVideo.packets > 10)
      {
        CLog::LogF(LOGWARNING, "VideoPlayer::Sync - stream player video does not start, flushing buffers");
        FlushBuffers(DVD_NOPTS_VALUE, true, true);
      }
    }
  }
  else
    m_syncStartPtsWait.reset();

  // 处理 ff/rw
  if (m_playSpeed != DVD_PLAYSPEED_NORMAL && m_playSpeed != DVD_PLAYSPEED_PAUSE)
  {
    bool check = true;

    // 只在有视频时检查
    if (m_CurrentVideo.id < 0 || m_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_INSYNC)
      check = false;
    // 视频消息队列还没起来，或已经见过 eof
    else if (m_CurrentVideo.inited == false && m_playSpeed >= 0)
      check = false;
    // 时间没往前走就不查
    else if (m_SpeedState.lasttime == GetTime())
      check = false;
    // 屏上帧没有有效时间戳就跳过
    else if (!m_VideoPlayerVideo || m_VideoPlayerVideo->GetCurrentPts() == DVD_NOPTS_VALUE)
      check = false;
    // 屏上帧没变就跳过
    else if (m_SpeedState.lastpts == m_VideoPlayerVideo->GetCurrentPts() &&
             (m_SpeedState.lastpts > m_State.dts || m_playSpeed > 0))
      check = false;

    if (check)
    {
      m_SpeedState.lastpts = m_VideoPlayerVideo->GetCurrentPts();
      m_SpeedState.lasttime = GetTime();
      m_SpeedState.lastabstime = m_clock.GetAbsoluteClock();

      double error;
      error = m_clock.GetClock() - m_SpeedState.lastpts;
      error *= m_playSpeed / abs(m_playSpeed);

      // 快进越快，允许的误差越大
      if (m_playSpeed > DVD_PLAYSPEED_NORMAL)
      {
        double errorwin = static_cast<double>(m_playSpeed) / DVD_PLAYSPEED_NORMAL;
        if (errorwin > 8.0)
          errorwin = 8.0;
        error /= errorwin;
      }

      if (error > DVD_MSEC_TO_TIME(1000))
      {
        error = (m_clock.GetClock() - m_SpeedState.lastseekpts) / 1000;

        if (std::abs(error) > 1000 ||
            (m_VideoPlayerVideo->IsRewindStalled() && std::abs(error) > 100))
        {
          CLog::LogF(LOGDEBUG, "CVideoPlayer::Process - Seeking to catch up, error was: {:f}", error);
          m_SpeedState.lastseekpts = m_clock.GetClock();
          int direction = (m_playSpeed > 0) ? 1 : -1;
          double iTime = (m_clock.GetClock() + m_State.time_offset + 1000000.0 * direction) / 1000;
          CDVDMsgPlayerSeek::CMode mode;
          mode.time = static_cast<int64_t>(iTime);
          mode.backward = (m_playSpeed < 0);
          mode.accurate = false;
          mode.sync = false;
          m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
        }
      }
    }
  }

  // 复位 tempo
  if (!m_State.cantempo)
  {
    float currentTempo = m_processInfo->GetNewTempo();
    if (currentTempo != 1.0f)
    {
      SetTempo(1.0f);
    }
  }
}

void CVideoPlayer::SynchronizeDemuxer()
{
  if (IsCurrentThread())
    return;
  if (!m_messenger.IsInited())
    return;

  auto message = std::make_shared<CDVDMsgGeneralSynchronize>(500ms, SYNCSOURCE_PLAYER);
  m_messenger.Put(message);
  message->Wait(m_bStop, 0);
}

IDVDStreamPlayer* CVideoPlayer::GetStreamPlayer(unsigned int target)
{
  if (target == VideoPlayer_AUDIO)
    return m_VideoPlayerAudio.get();
  if (target == VideoPlayer_VIDEO)
    return m_VideoPlayerVideo.get();
  if (target == VideoPlayer_SUBTITLE)
    return m_VideoPlayerSubtitle.get();
  return nullptr;
}

void CVideoPlayer::SendPlayerMessage(std::shared_ptr<CDVDMsg> pMsg, unsigned int target)
{
  IDVDStreamPlayer* player = GetStreamPlayer(target);
  if (player)
    player->SendMessage(std::move(pMsg), 0);
}

void CVideoPlayer::OnExit()
{
  CLog::LogF(LOGINFO, "CVideoPlayer::OnExit()");

  SetCaching(CACHESTATE_DONE);
  CLog::LogF(LOGDEBUG, "OnExit: caching done");

  if (!m_bAbortRequest)
    CLog::LogF(LOGINFO, "VideoPlayer: eof, waiting for queues to empty");

  // 视频线程的渲染器致命错误先抄下来（CloseStream 之后对象内容不再可信，issue #111）。
  int fatalVideoError = m_playbackErrorCode;
  if (fatalVideoError == 0 && m_VideoPlayerVideo)
    fatalVideoError = m_VideoPlayerVideo->GetFatalErrorCode();

  CloseStream(m_CurrentAudio, !m_bAbortRequest);
  CLog::LogF(LOGDEBUG, "OnExit: audio stream closed");

  CloseStream(m_CurrentVideo, !m_bAbortRequest);
  CLog::LogF(LOGDEBUG, "OnExit: video stream closed");

  // 字幕线程不是真正的流线程，Kodi 注释里 waitForBuffers 在这里借作「清 overlay 容器」。
  // 视频流先关再清 overlay，顺序与 Kodi VideoPlayer.cpp:2538 一致。
  CloseStream(m_CurrentSubtitle, false); // clear overlay container
  m_overlayContainer.Clear();

  // 致命 HTTP 4xx 先抄下来（下面会 reset 解封装器/输入流）：官方把分片 4xx 当致命错误、
  // 立即 onError，不能按 EOF 走播完页（「切 720P 后直接变成播放结束」）。
  // m_openFatalHttpStatus 覆盖两条工厂失败路径（输入流 Open 失败 / 解封装 Open 失败，
  // 失败对象都随工厂析构）；两者都取不到再看输入流自己记的（主播放列表 410）。
  int fatalHttpStatus = m_pDemuxer ? m_pDemuxer->GetFatalError() : 0;
  if (fatalHttpStatus == 0) fatalHttpStatus = m_openFatalHttpStatus;
  if (fatalHttpStatus == 0 && m_pInputStream)
    fatalHttpStatus = m_pInputStream->GetFatalHttpStatus();

  m_pDemuxer.reset();
  m_pInputStream.reset();

  // 结束前给当前仍未完成的意图一个终态。被新意图取代的命令不需要回执（屏幕已不再等它），
  // 但当前命令若随队列被清掉会让 Coordinator 永远停在 Applying。
  auto failCurrent = [this](uint64_t sessionId, uint64_t opId, int index) {
    if (sessionId != 0 && opId != 0 && IsSubtitleIntentCurrent(sessionId, opId))
      m_callback.OnSubtitleError(sessionId, opId, index, "播放会话已结束");
  };
  if (m_hasPendingHlsSubtitle)
    failCurrent(m_hlsSubtitleSession, m_hlsSubtitleOp, m_hlsSubtitleIndex);
  m_hasPendingHlsSubtitle = false;
  while (!m_pendingSubtitleCommands.empty())
  {
    PlayerSubtitleCommand const& cmd = m_pendingSubtitleCommands.front();
    failCurrent(cmd.sessionId, cmd.opId, cmd.streamId);
    m_pendingSubtitleCommands.pop_front();
  }
  {
    std::shared_ptr<CDVDMsg> pending;
    while (m_messenger.Get(pending, 0ms) == MSGQ_OK)
    {
      if (const auto command = std::dynamic_pointer_cast<CSubtitleCommandMsg>(pending))
      {
        PlayerSubtitleCommand const& cmd = command->m_command;
        failCurrent(cmd.sessionId, cmd.opId, cmd.streamId);
      }
    }
  }

  m_messenger.End();

  m_bStop = true;

  const int playbackErrorCode = fatalHttpStatus != 0 ? fatalHttpStatus : fatalVideoError;
  const bool error = m_error || playbackErrorCode != 0;
  const bool close = m_bCloseRequest;
  if (close)
    m_callback.OnPlayBackStopped();
  else if (error)
  {
    if (fatalHttpStatus != 0)
      CLog::LogF(LOGERROR, "CVideoPlayer::OnExit - fatal HTTP status {} (link invalid)", fatalHttpStatus);
    else if (fatalVideoError != 0)
      CLog::LogF(LOGERROR, "CVideoPlayer::OnExit - fatal playback error code {} (no usable renderer)",
                 fatalVideoError);
    m_callback.OnPlayBackError(playbackErrorCode);
  }
  else
    m_callback.OnPlayBackEnded();
}

bool CVideoPlayer::SubmitSubtitleCommand(PlayerSubtitleCommand command)
{
  // 只投消息队列：所有流/解析器/显隐状态都归播放线程，调用线程不碰任何字幕成员。
  if (command.sessionId == 0 || command.opId == 0) return false;
  if (command.kind == PlayerSubtitleCommandKind::External && !command.prepared) return false;
  return m_messenger.Put(std::make_shared<CSubtitleCommandMsg>(std::move(command))) == MSGQ_OK;
}

uint64_t CVideoPlayer::CurrentSubtitleSession() const
{
  return m_subtitleIntent.Session();
}

void CVideoPlayer::BeginSubtitleSession(uint64_t sessionId)
{
  m_subtitleIntent.Begin(sessionId);
  m_effectiveSubtitleIndex.store(-1);
}

void CVideoPlayer::EndSubtitleSession(uint64_t sessionId)
{
  m_subtitleIntent.End(sessionId);
  m_effectiveSubtitleIndex.store(-1);
}

void CVideoPlayer::SupersedeSubtitleIntent(uint64_t sessionId, uint64_t opId)
{
  m_subtitleIntent.Supersede(sessionId, opId);
}

bool CVideoPlayer::IsSubtitleIntentCurrent(uint64_t sessionId, uint64_t opId) const
{
  return m_subtitleIntent.IsCurrent(sessionId, opId);
}

void CVideoPlayer::SetEffectiveSubtitleIndex(uint64_t sessionId, int index, bool notify)
{
  const int previous = m_effectiveSubtitleIndex.exchange(index);
  if (notify && previous != index && sessionId != 0)
    m_callback.OnSubtitleEffectiveChanged(sessionId, index);
}

void CVideoPlayer::ExecuteSubtitleCommand(PlayerSubtitleCommand const& command)
{
  if (!IsSubtitleIntentCurrent(command.sessionId, command.opId))
  {
    CLog::LogF(LOGINFO, "字幕命令 op={} sid={} 已过期，丢弃", command.opId,
               command.sessionId);
    return;
  }

  auto applySettings = [this](int streamId, bool visible) {
    CVideoSettings settings = m_processInfo->GetVideoSettings();
    settings.m_SubtitleStream = streamId;
    settings.m_SubtitleOn = visible;
    m_processInfo->SetVideoSettings(settings);
    if (m_VideoPlayerVideo) m_VideoPlayerVideo->EnableSubtitle(visible);
  };
  m_subtitlePacketLogged = false;
  if (m_hasPendingHlsSubtitle)
  {
    // 上一条 HLS 已经在等清单且尚未生效；新命令到来先停旧加载，避免它在后台
    // 稍后完成还把旧语言的 overlay 塞进来。实际来源此前已经公告为“无字幕”。
    if (m_VideoPlayerSubtitle) m_VideoPlayerSubtitle->CloseStream(false);
    m_CurrentSubtitle.Clear();
    m_subtitleStart.store(PlayerSubtitleStart::Disabled);
    CVideoSettings settings = m_processInfo->GetVideoSettings();
    settings.m_SubtitleStream = -1;
    settings.m_SubtitleOn = false;
    m_processInfo->SetVideoSettings(settings);
    if (m_VideoPlayerVideo) m_VideoPlayerVideo->EnableSubtitle(false);
  }
  m_hasPendingHlsSubtitle = false;

  if (command.kind == PlayerSubtitleCommandKind::Close)
  {
    // 显式关闭必须同时停掉字幕线程来源与内置流；外挂解析器不占
    // `m_CurrentSubtitle.id`，所以不能只靠 CloseStream(m_CurrentSubtitle)。
    if (m_VideoPlayerSubtitle) m_VideoPlayerSubtitle->CloseStream(false);
    m_CurrentSubtitle.Clear();
    m_subtitleStart.store(PlayerSubtitleStart::Disabled);
    m_pendingSubtitleToken.store(0);
    m_effectiveSubtitleIndex.store(-1);
    applySettings(-1, false);
    CLog::LogF(LOGINFO, "字幕命令 op={} sid={}：关闭并停掉当前来源", command.opId,
               command.sessionId);
    m_callback.OnSubtitleApplied(command.sessionId, command.opId, -1);
    return;
  }

  if (command.kind == PlayerSubtitleCommandKind::External)
  {
    if (!m_VideoPlayerSubtitle || !command.prepared)
    {
      m_callback.OnSubtitleError(command.sessionId, command.opId, -2, "外挂字幕解析器未准备好");
      return;
    }
    // InstallPreparedFile 内部先建好/持有新解析器，再替换旧来源并清旧 overlay；
    // 这一步在播放线程执行，不依赖后面的消息顺序。
    if (!m_VideoPlayerSubtitle->InstallPreparedFile(command.prepared))
    {
      m_callback.OnSubtitleError(command.sessionId, command.opId, -2, "外挂字幕安装失败");
      return;
    }
    m_CurrentSubtitle.Clear();
    m_subtitleStart.store(PlayerSubtitleStart::Disabled);
    m_pendingSubtitleToken.store(0);
    m_effectiveSubtitleIndex.store(-2);
    applySettings(-1, true);
    CLog::LogF(LOGINFO, "字幕命令 op={} sid={}：外挂已生效 {}", command.opId,
               command.sessionId, command.path);
    m_callback.OnSubtitleApplied(command.sessionId, command.opId, -2);
    return;
  }

  if (!m_pDemuxer)
  {
    m_callback.OnSubtitleError(command.sessionId, command.opId, command.streamId,
                               "播放线程尚未就绪");
    return;
  }

  // HLS 转码字幕是独立取片源。每次明确的 Embedded 命令都重建源，不能在 hint 未变时
  // 只发 GENERAL_RESET 复用旧清单；resetSubtitle 已重写服务端清单，旧缓存必须失效。
  auto beginHls = [&](CDemuxStream* stream, int callbackIndex) -> bool {
    if (!m_VideoPlayerSubtitle) return false;
    const std::string playlistUrl = HlsSubtitlePlaylistForStream(stream->uniqueId);
    if (playlistUrl.empty()) return false;
    auto* subPlayer = static_cast<CVideoPlayerSubtitle*>(m_VideoPlayerSubtitle.get());
    const double startUs = m_pDemuxer ? m_pDemuxer->GetStartTimeUs() : 0.0;
    if (!subPlayer->OpenHlsSubtitle(
            playlistUrl,
            [this](const std::string& url) {
              return m_pInputStream ? m_pInputStream->CreateNested(url) : nullptr;
            },
            startUs))
      return false;
    // 与 OpenStream 成功分支保持同一份当前流信息；旁路没有 demux 包，但流变化检测、
    // OpenDefaultStreams 和调试信息仍依赖这些字段。
    m_CurrentSubtitle.id = stream->uniqueId;
    m_CurrentSubtitle.demuxerId = stream->demuxerId;
    m_CurrentSubtitle.source = stream->source;
    m_CurrentSubtitle.hint.Assign(*stream, true);
    m_CurrentSubtitle.stream = static_cast<void*>(stream);
    m_CurrentSubtitle.changes = stream->changes;
    m_CurrentSubtitle.lastdts = DVD_NOPTS_VALUE;
    m_subtitleStart.store(PlayerSubtitleStart::Embedded);
    applySettings(callbackIndex, true);
    // OpenHlsSubtitle 已撤下旧源，实际来源先变为「无」；只有后台清单读到并解析成功
    // 后 PollPendingHlsSubtitle 才回操作成功。过程中新意图可立即作废它。
    SetEffectiveSubtitleIndex(command.sessionId, -1, true);
    m_hasPendingHlsSubtitle = true;
    m_hlsSubtitleSession = command.sessionId;
    m_hlsSubtitleOp = command.opId;
    m_hlsSubtitleIndex = callbackIndex;
    CLog::LogF(LOGINFO, "字幕命令 op={}：开始重建 HLS 字幕源（请求轨 {}）", command.opId,
               callbackIndex);
    return true;
  };

  CDemuxStream* target = nullptr;
  const auto streams = m_pDemuxer->GetStreams();
  if (command.kind == PlayerSubtitleCommandKind::Embedded)
  {
    for (CDemuxStream* stream : streams)
    {
      if (stream && stream->type == STREAM_SUBTITLE && stream->uniqueId == command.streamId)
      {
        target = stream;
        break;
      }
    }
    // 转码 HLS 档：UI 传的是服务端 subtitle_index，demux 里只有合成的旁路字幕流；
    // 没有同号流时改走第一条带 subtitle.m3u8 的合成流（与旧逻辑一致）。
    if (!target)
    {
      for (CDemuxStream* stream : streams)
      {
        if (stream && stream->type == STREAM_SUBTITLE &&
            !HlsSubtitlePlaylistForStream(stream->uniqueId).empty())
        {
          target = stream;
          break;
        }
      }
    }
  }
  else // Auto：只用于字幕列表拿不到时的兼容兜底
  {
    // 不只试第一条：某条打不开时继续找下一个候选。每次失败 OpenStream 会把该流标为
    // disabled，下一次流变化不会再反复碰它。
    for (CDemuxStream* stream : streams)
    {
      if (!stream || stream->type != STREAM_SUBTITLE || stream->disabled) continue;
      if (!HlsSubtitlePlaylistForStream(stream->uniqueId).empty())
      {
        if (beginHls(stream, stream->uniqueId)) return;
        continue; // HLS 启动失败不能退回 OpenStream；后者对同一旁路只会 GENERAL_RESET 旧源
      }
      if (OpenStream(m_CurrentSubtitle, stream->demuxerId, stream->uniqueId, stream->source))
      {
        m_subtitleStart.store(PlayerSubtitleStart::Embedded);
        m_pendingSubtitleToken.store(0);
        applySettings(stream->uniqueId, true);
        m_effectiveSubtitleIndex.store(stream->uniqueId);
        CLog::LogF(LOGINFO, "字幕命令 op={}：Auto 选中内嵌字幕 {} 并生效", command.opId,
                   stream->uniqueId);
        m_callback.OnSubtitleApplied(command.sessionId, command.opId, stream->uniqueId);
        return;
      }
    }
    CLog::LogF(LOGWARNING, "字幕命令 op={}：没有可打开的字幕候选", command.opId);
    m_callback.OnSubtitleError(command.sessionId, command.opId, command.streamId,
                               "没有可打开的字幕候选");
    return;
  }

  if (!target)
  {
    CLog::LogF(LOGWARNING, "字幕命令 op={}：目标 {} 不存在或类型不对", command.opId,
               command.streamId);
    m_callback.OnSubtitleError(command.sessionId, command.opId, command.streamId,
                               "目标字幕流不存在或类型不对");
    return;
  }

  if (command.kind == PlayerSubtitleCommandKind::Embedded)
  {
    if (!HlsSubtitlePlaylistForStream(target->uniqueId).empty())
    {
      if (beginHls(target, command.streamId)) return;
      CLog::LogF(LOGWARNING, "字幕命令 op={}：HLS 字幕源启动失败", command.opId);
      m_callback.OnSubtitleError(command.sessionId, command.opId, command.streamId,
                                 "HLS 字幕源启动失败");
      return;
    }
  }

  // 不先 CloseStream：OpenSubtitleStream 内部先创建新 codec，成功后才替换旧来源。
  // 因此打开失败时旧的 m_CurrentSubtitle 仍在，applied 不被失败目标破坏。
  if (!OpenStream(m_CurrentSubtitle, target->demuxerId, target->uniqueId, target->source))
  {
    CLog::LogF(LOGWARNING, "字幕命令 op={}：打开内嵌字幕 {} 失败，保留原轨", command.opId,
               target->uniqueId);
    m_callback.OnSubtitleError(command.sessionId, command.opId, command.streamId,
                               "打开内嵌字幕流失败");
    return;
  }

  const int wanted = command.kind == PlayerSubtitleCommandKind::Auto ? target->uniqueId
                                                                      : command.streamId;
  m_subtitleStart.store(PlayerSubtitleStart::Embedded);
  m_pendingSubtitleToken.store(0);
  m_effectiveSubtitleIndex.store(wanted);
  applySettings(wanted, true);
  CLog::LogF(LOGINFO, "字幕命令 op={}：内嵌字幕已生效（demux {}，请求 {}）", command.opId,
             target->uniqueId, wanted);
  CLog::LogF(LOGINFO, "字幕命令 op={}：显示标志 renderSubs={} settingsOn={}", command.opId,
             m_VideoPlayerVideo && m_VideoPlayerVideo->IsSubtitleEnabled(),
             m_processInfo->GetVideoSettings().m_SubtitleOn);
  m_callback.OnSubtitleApplied(command.sessionId, command.opId, wanted);
}

void CVideoPlayer::ProcessPendingSubtitleCommands()
{
  while (!m_pendingSubtitleCommands.empty())
  {
    PlayerSubtitleCommand const& front = m_pendingSubtitleCommands.front();
    if (!IsSubtitleIntentCurrent(front.sessionId, front.opId))
    {
      CLog::LogF(LOGINFO, "丢弃已被新意图取代的暂存字幕命令 op={}", front.opId);
      m_pendingSubtitleCommands.pop_front();
      continue;
    }
    if (!m_pDemuxer) return;
    // 外挂安装必须等 streamsReady：此前再跑 OpenDefaultStreams 会把解析器清掉。
    if (front.kind == PlayerSubtitleCommandKind::External && !m_State.streamsReady) break;
    PlayerSubtitleCommand command = std::move(m_pendingSubtitleCommands.front());
    m_pendingSubtitleCommands.pop_front();
    CLog::LogF(LOGINFO, "处理播放线程暂存的字幕命令 op={} kind={}", command.opId,
               static_cast<int>(command.kind));
    ExecuteSubtitleCommand(command);
  }
}

void CVideoPlayer::PollPendingHlsSubtitle()
{
  if (!m_hasPendingHlsSubtitle) return;

  if (!IsSubtitleIntentCurrent(m_hlsSubtitleSession, m_hlsSubtitleOp))
  {
    // 旧意图还没成功就被作废：旧源已经撤下，不能再让它在稍后显示。
    m_hasPendingHlsSubtitle = false;
    if (m_VideoPlayerSubtitle) m_VideoPlayerSubtitle->CloseStream(false);
    m_CurrentSubtitle.Clear();
    m_subtitleStart.store(PlayerSubtitleStart::Disabled);
    m_effectiveSubtitleIndex.store(-1);
    CVideoSettings settings = m_processInfo->GetVideoSettings();
    settings.m_SubtitleStream = -1;
    settings.m_SubtitleOn = false;
    m_processInfo->SetVideoSettings(settings);
    if (m_VideoPlayerVideo) m_VideoPlayerVideo->EnableSubtitle(false);
    CLog::LogF(LOGINFO, "HLS 字幕源 op={} 已过期，停止加载", m_hlsSubtitleOp);
    return;
  }

  int state = static_cast<int>(KodiSubtitles::HlsPlaylistState::Failed);
  if (m_VideoPlayerSubtitle)
    state = m_VideoPlayerSubtitle->GetHlsPlaylistState();
  if (state == static_cast<int>(KodiSubtitles::HlsPlaylistState::Loading)) return;

  const uint64_t session = m_hlsSubtitleSession;
  const uint64_t op = m_hlsSubtitleOp;
  const int index = m_hlsSubtitleIndex;
  m_hasPendingHlsSubtitle = false;
  if (state == static_cast<int>(KodiSubtitles::HlsPlaylistState::Ready))
  {
    m_effectiveSubtitleIndex.store(index);
    CLog::LogF(LOGINFO, "HLS 字幕源 op={} 新清单已就绪并生效（轨 {}）", op, index);
    m_callback.OnSubtitleApplied(session, op, index);
    return;
  }

  // 清单重试耗尽：此前旧源已撤下，真实状态是无字幕，不能回执成功或保留虚假的旧轨。
  if (m_VideoPlayerSubtitle) m_VideoPlayerSubtitle->CloseStream(false);
  m_CurrentSubtitle.Clear();
  m_subtitleStart.store(PlayerSubtitleStart::Disabled);
  m_effectiveSubtitleIndex.store(-1);
  CVideoSettings settings = m_processInfo->GetVideoSettings();
  settings.m_SubtitleStream = -1;
  settings.m_SubtitleOn = false;
  m_processInfo->SetVideoSettings(settings);
  if (m_VideoPlayerVideo) m_VideoPlayerVideo->EnableSubtitle(false);
  CLog::LogF(LOGWARNING, "HLS 字幕源 op={} 清单加载失败", op);
  m_callback.OnSubtitleError(session, op, index, "HLS 字幕清单加载失败");
}

void CVideoPlayer::HandleMessages()
{
  std::shared_ptr<CDVDMsg> pMsg = nullptr;

  while (m_messenger.Get(pMsg, 0ms) == MSGQ_OK)
  {
    if (pMsg->IsType(CDVDMsg::PLAYER_SEEK) && m_messenger.GetPacketCount(CDVDMsg::PLAYER_SEEK) == 0)
    {
      const CDVDMsgPlayerSeek::CMode mode =
          std::static_pointer_cast<CDVDMsgPlayerSeek>(pMsg)->GetMode();

      if (!m_State.canseek)
      {
        m_processInfo->SetStateSeeking(false);
        continue;
      }

      // 上一次 seek 还没完成就跳过非精确 seek
      if (m_CurrentVideo.id >= 0 && m_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_INSYNC)
      {
        double now = m_clock.GetAbsoluteClock();
        if (m_playSpeed == DVD_PLAYSPEED_NORMAL && (now - m_State.lastSeek) / 1000 < 2000 &&
            !mode.accurate)
        {
          m_processInfo->SetStateSeeking(false);
          continue;
        }
      }

      // Kodi VideoPlayer.cpp:2668-2673：trickplay 的 seek（换轨/换节目）不碰缓存状态，
      // 否则切音轨会弹一次 buffering 转圈。
      if (!mode.trickplay)
      {
        m_processInfo->SeekFinished(0);
        SetCaching(CACHESTATE_FLUSH);
      }

      double start = DVD_NOPTS_VALUE;
      double time = static_cast<double>(mode.time);

      // 我们的输入流没有「按位置 seek」的接口（Kodi 的 GetIPosTime == nullptr 分支），
      // 显示时间与 pts 之间的偏移要在这里扣掉。
      if (m_pInputStream)
        time -= m_State.time_offset / 1000;

      CLog::LogF(LOGDEBUG, "demuxer seek to: {:f}", time);
      if (m_pDemuxer && m_pDemuxer->SeekTime(time, mode.backward, &start))
      {
        CLog::LogF(LOGDEBUG, "demuxer seek to: {:f}, success", time);
        // seek 成功后的 dts
        if (start == DVD_NOPTS_VALUE)
          start = DVD_MSEC_TO_TIME(time) - m_State.time_offset;

        m_State.dts = start;
        m_State.lastSeek = m_clock.GetAbsoluteClock();

        FlushBuffers(start, mode.accurate, mode.sync);
      }
      else if (m_pDemuxer)
      {
        CLog::LogF(LOGDEBUG, "VideoPlayer: seek failed or hit end of stream");
        if (start == DVD_NOPTS_VALUE)
          start = DVD_MSEC_TO_TIME(time) - m_State.time_offset;

        m_State.dts = start;

        FlushBuffers(start, false, true);
        if (m_playSpeed != DVD_PLAYSPEED_PAUSE)
        {
          SetPlaySpeed(DVD_PLAYSPEED_NORMAL);
        }
      }

      // Kodi VideoPlayer.cpp:2731-2734：trickplay 的 seek 不置 SeekFinished
      // （缓存状态与 seeking 标志都在分支开头一并跳过）。
      if (!mode.trickplay)
      {
        m_processInfo->SeekFinished(0);
        m_processInfo->SetStateSeeking(false);
      }
    }
    else if (pMsg->IsType(CDVDMsg::DEMUXER_RESET))
    {
      m_CurrentAudio.stream = nullptr;
      m_CurrentVideo.stream = nullptr;

      // 流变了要 reset demuxer
      if (m_pDemuxer)
        m_pDemuxer->Reset();
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_FLUSH))
    {
      // 22.0：流还没开时（例如导航/外部触发的 flush 消息）只清字幕 overlay；
      // 直接 FlushBuffers 会把随后打开流的首包一起冲掉
      if (m_CurrentAudio.id >= 0 || m_CurrentVideo.id >= 0)
        FlushBuffers(DVD_NOPTS_VALUE, true, true);
      else if (m_VideoPlayerSubtitle)
        m_VideoPlayerSubtitle->Flush();
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SET_SUBTITLESTREAM))
    {
      if (const auto command = std::dynamic_pointer_cast<CSubtitleCommandMsg>(pMsg))
      {
        const PlayerSubtitleCommand& cmd = command->m_command;
        if (!IsSubtitleIntentCurrent(cmd.sessionId, cmd.opId))
        {
          CLog::LogF(LOGINFO, "丢弃旧字幕命令 op={} sid={}", cmd.opId, cmd.sessionId);
          continue;
        }
        // 最新意图只占一个槽：任何新命令都先作废旧暂存，绝不从队尾绕过旧命令。
        m_pendingSubtitleCommands.clear();
        const bool isAutoOrEmbedded = cmd.kind == PlayerSubtitleCommandKind::Embedded ||
                                      cmd.kind == PlayerSubtitleCommandKind::Auto;
        const bool needsWait =
            (isAutoOrEmbedded && !m_pDemuxer) ||
            (cmd.kind == PlayerSubtitleCommandKind::External &&
             (!m_pDemuxer || !m_State.streamsReady));
        if (needsWait)
        {
          CLog::LogF(LOGINFO, "字幕命令 op={} 暂存（demux={} streamsReady={}）", cmd.opId,
                     m_pDemuxer ? 1 : 0, m_State.streamsReady ? 1 : 0);
          m_pendingSubtitleCommands.push_back(cmd);
        }
        else
          ExecuteSubtitleCommand(cmd);
        continue;
      }
      // 对应 Kodi VideoPlayer.cpp:2860-2892 的「切字幕流」分支。
      // 在播放线程上执行：关旧字幕流（false = 清 overlay 容器）→ 开新流。
      int streamId = -1;
      int token = 0;
      const uint64_t session = CurrentSubtitleSession();
      if (const auto select = std::dynamic_pointer_cast<CSubtitleSelectMsg>(pMsg))
      {
        streamId = select->m_streamId;
        token = select->m_token;
      }
      else
      {
        streamId = std::static_pointer_cast<CDVDMsgInt>(pMsg)->m_value;
      }

      if (streamId < 0)
      {
        CloseStream(m_CurrentSubtitle, false);
        CVideoSettings settings = m_processInfo->GetVideoSettings();
        settings.m_SubtitleStream = -1;
        m_processInfo->SetVideoSettings(settings);
        SetSubtitleVisible(false);
        continue;
      }
      CDemuxStream* st = m_pDemuxer ? m_pDemuxer->GetStream(streamId) : nullptr;
      if (st && st->type == STREAM_SUBTITLE)
      {
        CloseStream(m_CurrentSubtitle, false);
        if (!OpenStream(m_CurrentSubtitle, st->demuxerId, st->uniqueId, st->source))
        {
          CLog::LogF(LOGWARNING, "{} - 切字幕流 {} 失败", __FUNCTION__, streamId);
          m_CurrentSubtitle.Clear();
          if (token != 0)
            m_callback.OnSubtitleError(session, static_cast<uint64_t>(token), streamId,
                                       "打开内嵌字幕流失败");
        }
        else
        {
          CVideoSettings settings = m_processInfo->GetVideoSettings();
          settings.m_SubtitleStream = streamId;
          m_processInfo->SetVideoSettings(settings);
          if (token != 0)
            m_callback.OnSubtitleApplied(session, static_cast<uint64_t>(token), streamId);
        }
      }
      else
      {
        CLog::LogF(LOGWARNING, "{} - 字幕流 {} 不存在或类型不对", __FUNCTION__, streamId);
        if (token != 0)
          m_callback.OnSubtitleError(session, static_cast<uint64_t>(token), streamId,
                                     "目标字幕流不存在或类型不对");
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SET_AUDIOSTREAM))
    {
      // 对应 Kodi VideoPlayer.cpp:2787-2825 的「切音轨」分支。
      // 在播放线程上执行：关旧音频流（false = 不等缓冲排空）→ 开新流 →
      // trickplay seek 回当前位置（音频线程从新轨的第一包重新起播）。
      const int streamId = std::static_pointer_cast<CDVDMsgInt>(pMsg)->m_value;

      CDemuxStream* st = m_pDemuxer ? m_pDemuxer->GetStream(streamId) : nullptr;
      if (st && st->type == STREAM_AUDIO)
      {
        CloseStream(m_CurrentAudio, false);
        if (!OpenStream(m_CurrentAudio, st->demuxerId, st->uniqueId, st->source))
        {
          CLog::LogF(LOGWARNING, "{} - 切音频流 {} 失败", __FUNCTION__, streamId);
          m_CurrentAudio.Clear();
        }
        else
        {
          CVideoSettings settings = m_processInfo->GetVideoSettings();
          settings.m_AudioStream = streamId;
          m_processInfo->SetVideoSettings(settings);

          CDVDMsgPlayerSeek::CMode mode;
          mode.time = GetUpdatedTime();
          mode.backward = true;
          mode.accurate = true;
          mode.trickplay = true;
          mode.sync = true;
          m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
        }
      }
      else
      {
        CLog::LogF(LOGWARNING, "{} - 音频流 {} 不存在或类型不对", __FUNCTION__, streamId);
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SETSPEED))
    {
      int speed = std::static_pointer_cast<CDVDMsgInt>(pMsg)->m_value;

      // 时钟要跟着修正，否则越走越偏
      if (m_State.timestamp > 0)
      {
        double offset;
        offset = m_clock.GetAbsoluteClock() - m_State.timestamp;
        offset *= m_playSpeed / DVD_PLAYSPEED_NORMAL;
        offset = static_cast<double>(DVD_TIME_TO_MSEC(offset));
        if (offset > 1000)
          offset = 1000;
        if (offset < -1000)
          offset = -1000;
        m_State.time += offset;
        m_State.timestamp = m_clock.GetAbsoluteClock();
        m_stateClock = GetCaughtUpClock();
      }

      if (speed != DVD_PLAYSPEED_PAUSE && m_playSpeed != DVD_PLAYSPEED_PAUSE && speed != m_playSpeed)
      {
        m_callback.OnPlayBackSpeedChanged(speed / DVD_PLAYSPEED_NORMAL);
        m_processInfo->SeekFinished(0);
      }

      // 22.0：从 FF/RW（超出 tempo 区间）回到 1.0x 或 tempo 档（0.5x–2.0x）都要 seek 一次：
      // 倒放回来是时钟与当前 pts 不同步；快进回来是音频队列在 FF 期间被排空，需要重填。
      // 是否属于 tempo 档与 FlushBuffers 的放行判据同源（IsTempoAllowed）。
      // 偏差：上游按消息的 IsTempo() 分 SetTempo/SetSpeed，我们消息只有 int，统一记 SetSpeed。
      const bool isTempoSpeed =
          speed != DVD_PLAYSPEED_NORMAL && speed != DVD_PLAYSPEED_PAUSE &&
          m_processInfo->IsTempoAllowed(static_cast<float>(speed) / DVD_PLAYSPEED_NORMAL);
      const bool wasFFRW = m_playSpeed != DVD_PLAYSPEED_NORMAL &&
                           m_playSpeed != DVD_PLAYSPEED_PAUSE &&
                           !m_processInfo->IsTempoAllowed(static_cast<float>(m_playSpeed.load()) /
                                                          DVD_PLAYSPEED_NORMAL);
      if ((speed == DVD_PLAYSPEED_NORMAL || isTempoSpeed) && wasFFRW)
      {
        double iTime = m_VideoPlayerVideo ? m_VideoPlayerVideo->GetCurrentPts() : DVD_NOPTS_VALUE;
        if (iTime == DVD_NOPTS_VALUE)
          iTime = m_clock.GetClock();
        iTime = (iTime + m_State.time_offset) / 1000;

        CDVDMsgPlayerSeek::CMode mode;
        mode.time = static_cast<int64_t>(iTime);
        mode.backward = m_playSpeed < 0;
        mode.accurate = true;
        mode.sync = true;
        m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
      }

      m_processInfo->SetSpeed(static_cast<float>(speed) / DVD_PLAYSPEED_NORMAL);

      m_processInfo->SetFrameAdvance(false);

      m_playSpeed = speed;

      m_caching = CACHESTATE_DONE;
      m_clock.SetSpeed(speed);
      if (m_VideoPlayerAudio)
        m_VideoPlayerAudio->SetSpeed(speed);
      if (m_VideoPlayerVideo)
        m_VideoPlayerVideo->SetSpeed(speed);
      m_streamPlayerSpeed = speed;
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_STARTED))
    {
      SStartMsg& msg = std::static_pointer_cast<CDVDMsgType<SStartMsg>>(pMsg)->m_value;
      if (msg.player == VideoPlayer_AUDIO)
      {
        m_CurrentAudio.syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
        m_CurrentAudio.cachetime = msg.cachetime;
        m_CurrentAudio.cachetotal = msg.cachetotal;
        m_CurrentAudio.starttime = msg.timestamp;
      }
      if (msg.player == VideoPlayer_VIDEO)
      {
        m_CurrentVideo.syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
        m_CurrentVideo.cachetime = msg.cachetime;
        m_CurrentVideo.cachetotal = msg.cachetotal;
        m_CurrentVideo.starttime = msg.timestamp;
        m_CurrentVideo.starttimePending = msg.timestampPending;
      }
      CLog::LogF(LOGDEBUG, "CVideoPlayer::HandleMessages - player started {}", msg.player);
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_REPORT_STATE))
    {
      SStateMsg& msg = std::static_pointer_cast<CDVDMsgType<SStateMsg>>(pMsg)->m_value;
      if (msg.player == VideoPlayer_AUDIO)
      {
        m_CurrentAudio.syncState = static_cast<IDVDStreamPlayer::ESyncState>(msg.syncState);
      }
      if (msg.player == VideoPlayer_VIDEO)
      {
        m_CurrentVideo.syncState = static_cast<IDVDStreamPlayer::ESyncState>(msg.syncState);
      }
      CLog::LogF(LOGDEBUG, "CVideoPlayer::HandleMessages - player {} reported state: {}", msg.player,
                 msg.syncState);
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_SYNCHRONIZE))
    {
      if (std::static_pointer_cast<CDVDMsgGeneralSynchronize>(pMsg)->Wait(100ms, SYNCSOURCE_PLAYER))
        CLog::LogF(LOGDEBUG, "CVideoPlayer - CDVDMsg::GENERAL_SYNCHRONIZE");
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_AVCHANGE))
    {
      m_callback.OnAVChange();
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_ABORT))
    {
      CLog::LogF(LOGDEBUG, "CVideoPlayer - CDVDMsg::PLAYER_ABORT");
      // 视频线程因渲染器不可用主动中止时带上错误码，OnExit 据此进错误页而不是当成播完/停止。
      if (m_VideoPlayerVideo)
      {
        const int videoError = m_VideoPlayerVideo->GetFatalErrorCode();
        if (videoError != 0)
        {
          m_error = true;
          m_playbackErrorCode = videoError;
        }
      }
      m_bAbortRequest = true;
    }

    // 音轨/字幕切换分支见上（PLAYER_SET_AUDIOSTREAM / PLAYER_SET_SUBTITLESTREAM）；
    // 其余 Kodi 分支（PLAYER_SET_VIDEOSTREAM / SET_PROGRAM / SET_STATE）不移植：
    // 多视频流/节目切换/断点续播不在本工程范围。
  }
}

// ---------------------------------------------------------------------------
// 音轨切换
// ---------------------------------------------------------------------------
bool CVideoPlayer::SelectAudioStream(int index)
{
  if (index < 0)
    return false;

  // demuxer 还没就绪：与字幕同理，先记进设置，`OpenDefaultStreams` 的「先指定轨再第一
  // 条能开的」两趟会用它。丢掉这次选择就会变成「列表勾着某国语，响的是另一条」。
  if (!m_pDemuxer)
  {
    CVideoSettings settings = m_processInfo->GetVideoSettings();
    settings.m_AudioStream = index;
    m_processInfo->SetVideoSettings(settings);
    CLog::LogF(LOGINFO, "{} - demuxer 未就绪，先记下音频流 {}，起播时按它选", __FUNCTION__,
              index);
    return true;
  }

  // 已经是当前轨：不重开流（官方 `isInit`/相同项去重的同语义；避免起播按回包
  // 选轨时把默认轨白白重启一次）。
  if (index == m_CurrentAudio.id)
    return true;

  // 找不到该 uniqueId 的音频流就返回 false（调用方保持原状态）。
  CDemuxStream* target = nullptr;
  for (CDemuxStream* stream : m_pDemuxer->GetStreams())
  {
    if (stream && stream->type == STREAM_AUDIO && stream->uniqueId == index)
    {
      target = stream;
      break;
    }
  }
  if (!target)
    return false;

  // 流切换必须投到播放线程（CVideoPlayer 的状态不是多线程安全的，见桥的头注释）。
  m_messenger.Put(std::make_shared<CDVDMsgInt>(CDVDMsg::PLAYER_SET_AUDIOSTREAM, index));
  return true;
}

int CVideoPlayer::GetAudioStream() const
{
  return m_CurrentAudio.id;
}

void CVideoPlayer::SetCaching(ECacheState state)
{
  if (state == CACHESTATE_FLUSH)
  {
    // 对应 Kodi VideoPlayer.cpp:2241-2246：带缓存状态的输入流走 FULL（按缓存水位/速率决策），
    // 否则回落到「有队列数据就当满缓存，否则从头 init」的老逻辑（补丁 4）。
    CacheInfo cache = GetCachingTimes();
    if (cache.valid)
      state = CACHESTATE_FULL;
    else
      state = GetQueueTime() > 0.0 ? CACHESTATE_FULL : CACHESTATE_INIT;
  }

  if (m_caching == state)
    return;

  CLog::LogF(LOGDEBUG, "CVideoPlayer::SetCaching - caching state {}", static_cast<int>(state));

  if (state == CACHESTATE_FULL || state == CACHESTATE_INIT)
  {
    m_clock.SetSpeed(DVD_PLAYSPEED_PAUSE);

    if (m_VideoPlayerAudio)
      m_VideoPlayerAudio->SetSpeed(DVD_PLAYSPEED_PAUSE);
    if (m_VideoPlayerVideo)
      m_VideoPlayerVideo->SetSpeed(DVD_PLAYSPEED_PAUSE);
    m_streamPlayerSpeed = DVD_PLAYSPEED_PAUSE;

    m_cachingTimer.Set(5000ms);
  }

  if (state == CACHESTATE_PLAY || (state == CACHESTATE_DONE && m_caching != CACHESTATE_PLAY))
  {
    m_clock.SetSpeed(m_playSpeed);
    if (m_VideoPlayerAudio)
      m_VideoPlayerAudio->SetSpeed(m_playSpeed);
    if (m_VideoPlayerVideo)
      m_VideoPlayerVideo->SetSpeed(m_playSpeed);
    m_streamPlayerSpeed = m_playSpeed;
  }
  m_caching = state;

  m_clock.SetSpeedAdjust(0);
}

void CVideoPlayer::SetPlaySpeed(int speed)
{
  if (IsPlaying())
  {
    m_messenger.Put(std::make_shared<CDVDMsgInt>(CDVDMsg::PLAYER_SETSPEED, speed));
  }
  else
  {
    m_playSpeed = speed;
    m_streamPlayerSpeed = speed;
  }
}

bool CVideoPlayer::CanPause() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return m_State.canpause;
}

bool CVideoPlayer::IsPaused() const
{
  return m_playSpeed == DVD_PLAYSPEED_PAUSE;
}

float CVideoPlayer::GetSpeed() const
{
  return static_cast<float>(m_playSpeed) / DVD_PLAYSPEED_NORMAL;
}

void CVideoPlayer::Pause()
{
  // 暂停与正常速度之间切换
  if (m_processInfo->GetNewSpeed() == 0)
  {
    SetSpeed(1);
  }
  else
  {
    SetSpeed(0);
  }
}

bool CVideoPlayer::HasVideo() const
{
  return m_HasVideo;
}

bool CVideoPlayer::HasAudio() const
{
  return m_HasAudio;
}

bool CVideoPlayer::IsPassthrough() const
{
  return m_VideoPlayerAudio && m_VideoPlayerAudio->IsPassthrough();
}

bool CVideoPlayer::CanSeek() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return m_State.canseek;
}

int64_t CVideoPlayer::GetTime()
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return llrint(m_State.time);
}

int64_t CVideoPlayer::GetTotalTime()
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return llrint(m_State.timeMax);
}

float CVideoPlayer::GetPercentage()
{
  int64_t iTotalTime = m_processInfo->GetMaxTime();

  if (!iTotalTime)
    return 0.0f;

  return static_cast<float>(GetTime() * 100) / static_cast<float>(iTotalTime);
}

bool CVideoPlayer::IsCaching() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return m_State.caching;
}

int CVideoPlayer::GetCacheLevel() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return static_cast<int>(m_State.cache_level * 100);
}

double CVideoPlayer::GetCacheTime() const
{
  // 与 GetCacheLevel() 同一个快照（UpdatePlayState 每次循环刷新）。
  // 语义是「队列里排队的播放时长」，不是网络已下载时长 —— 输入流没有缓存状态接口。
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return m_State.cache_time;
}

// 对应 Kodi VideoPlayer.cpp:1802-1854。输入流带缓存（#99：CCachedInputStream / CFileCache）时
// 返回真实缓存状态；否则 valid=false，调用方回落到「队列时长」的老逻辑（补丁 4）。
CacheInfo CVideoPlayer::GetCachingTimes()
{
  CacheInfo info{false, 0.0, 0.0, false};

  if (!m_pInputStream || !m_pDemuxer)
    return info;

  XFILE::SCacheStatus status;
  if (!m_pInputStream->GetCacheStatus(&status))
    return info;

  const uint64_t& maxforward = status.maxforward;
  const uint64_t& cached = status.forward;
  const uint32_t& currate = status.currate;
  const uint32_t& maxrate = status.maxrate;
  const uint32_t& lowrate = status.lowrate;
  (void)maxrate;

  int64_t length = m_pInputStream->GetLength();
  int64_t remain = length - m_pInputStream->Seek(0, SEEK_CUR);

  if (length <= 0 || remain < 0)
    return info;

  double queueTime = GetQueueTime();
  double play_sbp = DVD_MSEC_TO_TIME(m_pDemuxer->GetStreamLength()) / length;
  double queued = 1000.0 * queueTime / play_sbp;

  info.level = 0.0;
  info.offset = (cached + queued) / length;
  info.time = 0.0;
  info.valid = true;

  if (currate == 0)
    return info;

  // estimated playback time of current cached bytes
  const double cacheTime = (static_cast<double>(cached) / currate) + (queueTime / 1000.0);

  // cache level as current forward bytes / max forward bytes [0.0 - 1.0]
  const double cacheLevel = (maxforward > 0) ? static_cast<double>(cached) / maxforward : 0.0;

  info.time = cacheTime;

  if (lowrate > 0)
  {
    // buffer is full & our read rate is too low
    CLog::LogF(LOGDEBUG, "Readrate {} was too low with {} required", lowrate, maxrate);
    info.level = -1.0;
  }
  else
    info.level = cacheLevel;

  return info;
}

bool CVideoPlayer::GetVideoDecodeInfo(bool& hw, std::string& decoder, std::string& pixelFormat,
                                      int& width, int& height, float& fps) const
{
  if (!m_processInfo) return false;
  hw = m_processInfo->IsVideoHwDecoder();
  decoder = m_processInfo->GetVideoDecoderName();
  pixelFormat = m_processInfo->GetVideoPixelFormat();
  m_processInfo->GetVideoDimensions(width, height);
  fps = m_processInfo->GetVideoFps();
  return true;
}

int CVideoPlayer::GetVideoBitrateBps() const
{
  // m_VideoPlayerVideo 在关流时销毁，调用方须持桥的 render 锁（见头文件限制）。
  return m_VideoPlayerVideo ? m_VideoPlayerVideo->GetVideoBitrate() : 0;
}

std::string CVideoPlayer::GetContainerFormat() const
{
  // m_pDemuxer 同样在关流时 reset（与上面同一条互斥限制）。
  return m_pDemuxer ? m_pDemuxer->GetContainerFormat() : std::string();
}

std::string CVideoPlayer::GetVideoCodecName() const
{
  // 官方 ijk `IJKM_KEY_CODEC_NAME`：取视频流的编解码器名（avcodec_get_name，如 hevc / h264）。
  if (!m_pDemuxer) return std::string();
  for (CDemuxStream* stream : m_pDemuxer->GetStreams())
  {
    if (!stream || stream->type != STREAM_VIDEO || stream->disabled) continue;
    const AVCodec* codec = avcodec_find_decoder(stream->codec);
    if (codec) return avcodec_get_name(codec->id);
  }
  return std::string();
}

void CVideoPlayer::GetAudioDecodeInfo(std::string& decoder, std::string& channels,
                                      int& sampleRate) const
{
  if (!m_processInfo) return;
  decoder = m_processInfo->GetAudioDecoderName();
  channels = m_processInfo->GetAudioChannels();
  sampleRate = m_processInfo->GetAudioSampleRate();
}

void CVideoPlayer::SeekTime(int64_t iTime)
{
  // 绝对 seek（拖进度条）：精确、往前找关键帧、并等 demuxer 走到位（Kodi VideoPlayer.cpp:3413-3428）
  SeekTimeEx(iTime, true, true, true);
}

bool CVideoPlayer::SeekTimeRelative(int64_t iTime)
{
  // 相对 seek（连按快进/快退）：Kodi VideoPlayer.cpp:3430-3458 用的是「快」语义 ——
  // accurate=false、backward 按方向、且不调 SynchronizeDemuxer()。
  // 不走精确 seek 的原因：每按一次都从关键帧解码到目标位置，比非精确 seek 慢一到两个数量级，
  // 连按 5 次就明显卡；精确性留给拖进度条那条路径。
  // 相对量在这里换成绝对时间，等价于 Kodi 在播放线程里做
  // time = (clock + time_offset)/1000 + iTime（VideoPlayer.cpp:2682-2685）。
  const int64_t abstime = GetTime() + iTime;
  return SeekTimeEx(abstime, /*accurate=*/false, /*backward=*/iTime < 0, /*syncDemuxer=*/false);
}

bool CVideoPlayer::SeekTimeEx(int64_t iTime, bool accurate, bool backward, bool syncDemuxer)
{
  const int64_t seekOffset = iTime - GetTime();

  CDVDMsgPlayerSeek::CMode mode;
  mode.time = iTime;
  mode.backward = backward;
  mode.accurate = accurate;
  mode.sync = true;

  if (m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode)) != MSGQ_OK)
    return false;

  // 「正在 seek」只在请求入口置位、由 SeekFinished() 收尾清掉（Kodi VideoPlayer.cpp:3453 + 2731-2734）。
  // 之前全树只写 false 从不写 true，m_StateSeeking 恒为 false（t39 判定记录）。
  m_processInfo->SetStateSeeking(true);

  if (syncDemuxer)
    SynchronizeDemuxer();

  m_callback.OnPlayBackSeek(iTime, seekOffset);
  m_processInfo->SeekFinished(seekOffset);
  return true;
}

void CVideoPlayer::SeekPercentage(float iPercent)
{
  int64_t iTotalTime = m_processInfo->GetMaxTime();

  if (!iTotalTime)
    return;

  SeekTime(static_cast<int64_t>(iTotalTime * iPercent / 100));
}

void CVideoPlayer::SetSpeed(float speed)
{
  // 在所有前置校验之前记下请求：起播/重开时 UI 一次性发完倍速就不再重发
  // （PlayerScreen 的 m_speedPending），而此刻流往往还没就绪（CanSeek/CanPause 都是 false）。
  // 丢掉它 → 界面显示 2.0x、实际以 1.0x 播放（121 日志）。真正生效在 UpdatePlayState 里补发。
  if (std::fabs(speed) > 0.001f)
    m_pendingSpeed = speed;

  if (!CanSeek() && !CanPause())
    return;

  // 入参是倍率（1.0 = 正常播放，Kodi IPlayer::SetSpeed 的约定），而树里同时存在 Kodi 的
  // DVD_PLAYSPEED_* 整型常量（NORMAL = 1000）。把常量当倍率传进来会乘成 1000000 倍：
  // 时钟被设成 1000× 慢、每个流收到超范围 tempo 只能 Pause —— 表现是「暂停后再也恢复不了」（t48）。
  // 这里只告警、不换算：换算等于替调用方兜底，还会把「真想 100× 倍速」静默改掉；
  // 调用方必须传倍率（0.0f / 1.0f）。
  if (std::fabs(speed) >= 100.0f)
  {
    CLog::LogF(LOGWARNING,
               "CVideoPlayer::SetSpeed - {:f} looks like a DVD_PLAYSPEED_* integer constant passed to a "
               "multiplier API; caller should pass {:.1f} (value used as-is)",
               speed, speed / static_cast<float>(DVD_PLAYSPEED_NORMAL));
  }

  int iSpeed = static_cast<int>(speed * DVD_PLAYSPEED_NORMAL);

  if (!CanSeek())
  {
    if ((iSpeed != DVD_PLAYSPEED_NORMAL) && (iSpeed != DVD_PLAYSPEED_PAUSE))
      return; // 请求已记在 m_pendingSpeed（见函数开头），流就绪后由 UpdatePlayState 补发
  }

  float currentSpeed = m_processInfo->GetNewSpeed();
  m_processInfo->SetNewSpeed(speed);
  if (iSpeed != static_cast<int>(currentSpeed * DVD_PLAYSPEED_NORMAL))
  {
    if (iSpeed == DVD_PLAYSPEED_NORMAL)
      m_callback.OnPlayBackResumed();
    else if (iSpeed == DVD_PLAYSPEED_PAUSE)
      m_callback.OnPlayBackPaused();

    if (iSpeed == DVD_PLAYSPEED_NORMAL)
    {
      float currentTempo = m_processInfo->GetNewTempo();
      if (currentTempo != 1.0f)
      {
        SetTempo(currentTempo);
        return;
      }
    }
    SetPlaySpeed(iSpeed);
  }
  // 只清掉「这一笔」：如果同一时刻 UI 又提交了新请求，保留它等下一轮补发。
  if (std::fabs(m_pendingSpeed.load() - speed) < 1e-3f)
    m_pendingSpeed = 0.0f;
}

void CVideoPlayer::SetTempo(float tempo)
{
  tempo = floor(tempo * 100.0f + 0.5f) / 100.0f;
  if (m_processInfo->IsTempoAllowed(tempo))
  {
    int speed = static_cast<int>(tempo * DVD_PLAYSPEED_NORMAL);
    m_messenger.Put(std::make_shared<CDVDMsgInt>(CDVDMsg::PLAYER_SETSPEED, speed));

    m_processInfo->SetNewTempo(tempo);
  }
}

bool CVideoPlayer::SupportsTempo() const
{
  return m_State.cantempo;
}

bool CVideoPlayer::OpenStream(CCurrentStream& current,
                              int64_t demuxerId,
                              int iStream,
                              int source,
                              bool reset /*= true*/)
{
  CDemuxStream* stream = nullptr;
  CDVDStreamInfo hint;

  CLog::LogF(LOGINFO, "Opening stream: {} source: {}", iStream, source);

  if (source == STREAM_SOURCE_DEMUX)
  {
    if (!m_pDemuxer)
      return false;

    // Kodi 在这里调 m_pDemuxer->OpenStream(demuxerId, iStream) 把流标记为启用；
    // 契约的 IDemuxer 没有这个方法，demux 默认所有流可读。
    stream = m_pDemuxer->GetStream(iStream);
    if (!stream || stream->disabled)
      return false;

    hint.Assign(*stream, true);
  }
  else
  {
    // 外挂字幕/文本流/CC 复用都不在 OpenStream 里接
    return false;
  }

  bool res = false;
  switch (current.type)
  {
    case STREAM_AUDIO:
      res = OpenAudioStream(hint, reset);
      break;
    case STREAM_VIDEO:
      res = OpenVideoStream(hint, reset);
      break;
    case STREAM_SUBTITLE:
      // 22.0：PGS 调色板自身不带色彩信息，按 BD-ROM Part 3 与所属视频流同色域
      if (hint.codec == AV_CODEC_ID_HDMV_PGS_SUBTITLE)
      {
        hint.colorSpace = m_CurrentVideo.hint.colorSpace;
        hint.colorPrimaries = m_CurrentVideo.hint.colorPrimaries;
        hint.colorTransferCharacteristic = m_CurrentVideo.hint.colorTransferCharacteristic;
      }
      res = OpenSubtitleStream(hint, reset);
      break;
    default:
      res = false;
      break;
  }

  if (res)
  {
    int oldId = current.id;
    current.id = iStream;
    current.demuxerId = demuxerId;
    current.source = source;
    current.hint.Assign(hint, true);
    current.stream = static_cast<void*>(stream);
    current.lastdts = DVD_NOPTS_VALUE;
    if (oldId >= 0 && current.avsync != CCurrentStream::AV_SYNC_FORCE)
      current.avsync = CCurrentStream::AV_SYNC_CHECK;
    if (stream)
      current.changes = stream->changes;
  }
  else
  {
    if (stream)
    {
      // 标记成 disabled，不再反复尝试
      CLog::LogF(LOGWARNING, "{} - Unsupported stream {}. Stream disabled.", __FUNCTION__,
                 stream->uniqueId);
      stream->disabled = true;
    }
  }

  return res;
}

bool CVideoPlayer::OpenAudioStream(CDVDStreamInfo& hint, bool reset)
{
  m_syncStartPtsWait.reset();
  IDVDStreamPlayer* player = GetStreamPlayer(m_CurrentAudio.player);
  if (player == nullptr)
  {
    // 音频模块还没接进来：照样记录 hint，视频侧按「没有音频流」占主导
    CLog::LogF(LOGDEBUG, "{} - no audio stream player (audio module not wired yet)", __FUNCTION__);
    m_HasAudio = false;
    return false;
  }

  if (m_CurrentAudio.id < 0 || !m_CurrentAudio.hint.Equal(hint, CDVDStreamInfo::COMPARE_ALL))
  {
    if (!player->OpenStream(hint))
      return false;

    player->SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_PAUSE, m_displayLost), 1);

    static_cast<IDVDStreamPlayerAudio*>(player)->SetSpeed(m_streamPlayerSpeed);
    m_CurrentAudio.syncState = IDVDStreamPlayer::SYNC_STARTING;
    m_CurrentAudio.packets = 0;
  }
  else if (reset)
    player->SendMessage(std::make_shared<CDVDMsg>(CDVDMsg::GENERAL_RESET), 0);

  m_HasAudio = true;

  static_cast<IDVDStreamPlayerAudio*>(player)->SendMessage(
      std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_REQUEST_STATE), 1);

  return true;
}

bool CVideoPlayer::OpenVideoStream(CDVDStreamInfo& hint, bool reset)
{
  m_syncStartPtsWait.reset();
  m_CurrentVideo.starttimePending = false;
  if (hint.flags & AV_DISPOSITION_ATTACHED_PIC)
    return false;

  // 解码方式（issue #103）：CODEC_FORCE_SOFTWARE 只在视频流 Open 时读取。
  // 硬解档清掉该位，恢复「先试硬解、不可用自动回落」的默认行为。
  if (m_playerOptions.forceSoftwareDecode)
    hint.codecOptions |= CODEC_FORCE_SOFTWARE;
  else
    hint.codecOptions &= ~CODEC_FORCE_SOFTWARE;
  CLog::LogF(LOGINFO, "OpenVideoStream: forceSoftwareDecode={} codecOptions=0x{:x}",
             m_playerOptions.forceSoftwareDecode ? 1 : 0,
             static_cast<unsigned>(hint.codecOptions));

  // 按片源帧率挑显示模式。播放层只算出帧率并请求切换；
  // 「挑哪个模式」由注入的 chooseResolution（render/Resolution）决定，切模式由窗口系统执行。
  if (m_factories.chooseResolution && m_CurrentVideo.id < 0 && m_playerOptions.fullscreen &&
      hint.fpsrate != 0 && hint.fpsscale != 0)
  {
    CSettings* settings = nullptr;
    if (auto* sc = CServiceBroker::GetSettingsComponent())
      settings = sc->GetSettings();

    if (settings &&
        settings->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) != ADJUST_REFRESHRATE_OFF)
    {
      const double framerate =
          DVD_TIME_BASE / PlayerUtils::NormalizeFrameduration(
                              static_cast<double>(DVD_TIME_BASE) * hint.fpsscale /
                              (hint.fpsrate * (hint.interlaced ? 2 : 1)));

      const RESOLUTION res = m_factories.chooseResolution(static_cast<float>(framerate), hint.width,
                                                          hint.height, !hint.stereo_mode.empty());
      if (auto* winSystem = CServiceBroker::GetWinSystem())
        winSystem->GetGfxContext().SetVideoResolution(res, false);
      if (m_renderManager)
        m_renderManager->TriggerUpdateResolution(static_cast<float>(framerate), hint.width,
                                                 hint.height, hint.stereo_mode);
    }
  }

  IDVDStreamPlayer* player = GetStreamPlayer(m_CurrentVideo.player);
  if (player == nullptr)
    return false;

  if (m_CurrentVideo.id < 0 || !m_CurrentVideo.hint.Equal(hint, CDVDStreamInfo::COMPARE_ALL))
  {
    if (!player->OpenStream(hint))
      return false;

    player->SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_PAUSE, m_displayLost), 1);

    static_cast<IDVDStreamPlayerVideo*>(player)->SetSpeed(m_streamPlayerSpeed);
    m_CurrentVideo.syncState = IDVDStreamPlayer::SYNC_STARTING;
    m_CurrentVideo.packets = 0;
  }
  else if (reset)
    player->SendMessage(std::make_shared<CDVDMsg>(CDVDMsg::GENERAL_RESET), 0);

  m_HasVideo = true;

  static_cast<IDVDStreamPlayerVideo*>(player)->SendMessage(
      std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_REQUEST_STATE), 1);

  return true;
}

bool CVideoPlayer::OpenSubtitleStream(CDVDStreamInfo& hint, bool reset)
{
  // Kodi 的 OpenSubtitleStream（VideoPlayer.cpp:3815-3829）只做「hint 变了就重开」，
  // 没有 SetSpeed / PLAYER_REQUEST_STATE —— 字幕线程不参与同步。
  IDVDStreamPlayer* player = GetStreamPlayer(m_CurrentSubtitle.player);
  if (player == nullptr)
    return false;

  if (m_CurrentSubtitle.id < 0 || !m_CurrentSubtitle.hint.Equal(hint, CDVDStreamInfo::COMPARE_ALL))
  {
    // HLS 字幕旁路（issue #48）：主清单剥离后合成的字幕流（uniqueId >= 9000）没有 demux 包，
    // 由 CVideoPlayerSubtitle 按 subtitle.m3u8 独立取片；起旁路需要 URL 与嵌套流工厂。
    const std::string playlistUrl = HlsSubtitlePlaylistForStream(hint.uniqueId);
    if (!playlistUrl.empty())
    {
      auto* subPlayer = static_cast<CVideoPlayerSubtitle*>(player);
      const double startUs = m_pDemuxer ? m_pDemuxer->GetStartTimeUs() : 0.0;
      if (!subPlayer->OpenHlsSubtitle(
              playlistUrl,
              [this](const std::string& url) {
                return m_pInputStream ? m_pInputStream->CreateNested(url) : nullptr;
              },
              startUs))
        return false;
    }
    else if (!player->OpenStream(hint))
    {
      return false;
    }
    m_CurrentSubtitle.syncState = IDVDStreamPlayer::SYNC_STARTING;
    m_CurrentSubtitle.packets = 0;
  }
  else if (reset)
    player->SendMessage(std::make_shared<CDVDMsg>(CDVDMsg::GENERAL_RESET), 0);

  return true;
}

std::string CVideoPlayer::HlsSubtitlePlaylistForStream(int uniqueId) const
{
  return m_pDemuxer ? m_pDemuxer->GetHlsSubtitlePlaylistUrl(uniqueId) : std::string();
}

bool CVideoPlayer::CloseStream(CCurrentStream& current, bool bWaitForBuffers)
{
  if (current.id < 0)
    return false;

  CLog::LogF(LOGINFO, "Closing stream player {}", current.player);

  if (bWaitForBuffers)
    SetCaching(CACHESTATE_DONE);

  IDVDStreamPlayer* player = GetStreamPlayer(current.player);
  if (player)
  {
    if ((current.type == STREAM_AUDIO && current.syncState != IDVDStreamPlayer::SYNC_INSYNC) ||
        (current.type == STREAM_VIDEO && current.syncState != IDVDStreamPlayer::SYNC_INSYNC) ||
        m_bAbortRequest)
      bWaitForBuffers = false;
    player->CloseStream(bWaitForBuffers);
  }

  current.Clear();
  return true;
}

void CVideoPlayer::FlushBuffers(double pts, bool accurate, bool sync)
{
  m_syncStartPtsWait.reset();
  CLog::LogF(LOGDEBUG, "CVideoPlayer::FlushBuffers - flushing buffers");

  double startpts;
  if (accurate)
    startpts = pts;
  else
    startpts = DVD_NOPTS_VALUE;

  m_SpeedState.Reset(pts);

  if (sync)
  {
    m_CurrentAudio.inited = false;
    m_CurrentAudio.avsync = CCurrentStream::AV_SYNC_FORCE;
    m_CurrentAudio.starttime = DVD_NOPTS_VALUE;
    m_CurrentVideo.inited = false;
    m_CurrentVideo.avsync = CCurrentStream::AV_SYNC_FORCE;
    m_CurrentVideo.starttime = DVD_NOPTS_VALUE;
    m_CurrentVideo.starttimePending = false;
  }

  m_CurrentAudio.dts = DVD_NOPTS_VALUE;
  m_CurrentAudio.startpts = startpts;
  m_CurrentAudio.packets = 0;

  m_CurrentVideo.dts = DVD_NOPTS_VALUE;
  m_CurrentVideo.startpts = startpts;
  m_CurrentVideo.packets = 0;

  m_CurrentSubtitle.dts = DVD_NOPTS_VALUE;
  m_CurrentSubtitle.startpts = startpts;
  m_CurrentSubtitle.packets = 0;

  if (m_VideoPlayerAudio)
    m_VideoPlayerAudio->Flush(sync);
  if (m_VideoPlayerVideo)
    m_VideoPlayerVideo->Flush(sync);
  if (m_VideoPlayerSubtitle)
    m_VideoPlayerSubtitle->Flush();

  // 是否走「同步重置」分支：判据必须与 PLAYER_SETSPEED 的放行区间同源
  // （m_processInfo->IsTempoAllowed，本工程 [0.5, 2.0]）。
  // 原实现用的是平台默认 0.75–1.55：2.0x 下整块被跳过 → 两侧 syncState 不复位成
  // SYNC_STARTING、PLAYER_STARTED 不清 → 音频 Pause 后没人再发 RESYNC，永久卡死（121 日志）。
  if (m_playSpeed == DVD_PLAYSPEED_NORMAL || m_playSpeed == DVD_PLAYSPEED_PAUSE ||
      m_processInfo->IsTempoAllowed(static_cast<float>(m_playSpeed.load()) /
                                    DVD_PLAYSPEED_NORMAL))
  {
    // 确保两个流线程真的 flush 完（会进 stalled 状态）
    if (m_VideoPlayerAudio || m_VideoPlayerVideo)
    {
      auto msg = std::make_shared<CDVDMsgGeneralSynchronize>(1s, SYNCSOURCE_AUDIO | SYNCSOURCE_VIDEO);
      if (m_VideoPlayerAudio)
        m_VideoPlayerAudio->SendMessage(msg, 1);
      if (m_VideoPlayerVideo)
        m_VideoPlayerVideo->SendMessage(msg, 1);
      msg->Wait(m_bStop, 0);
    }

    // 清掉还没处理的 PLAYER_STARTED（seek 之前的旧状态）
    m_messenger.Flush(CDVDMsg::PLAYER_STARTED);

    // 然后重新等 init
    SetCaching(CACHESTATE_FLUSH);
    if (sync)
    {
      m_CurrentAudio.syncState = IDVDStreamPlayer::SYNC_STARTING;
      m_CurrentVideo.syncState = IDVDStreamPlayer::SYNC_STARTING;
    }
  }

  // 22.0：丢掉 seek 前排队的画面，避免占满 RenderManager 缓冲池导致 seek 后的
  // 字幕 overlay/字幕被丢弃
  if (sync && m_renderManager)
    m_renderManager->DiscardBuffer();

  if (pts != DVD_NOPTS_VALUE && sync)
    m_clock.Discontinuity(pts);
  UpdatePlayState(0);

  m_demuxerSpeed = DVD_PLAYSPEED_NORMAL;
  if (m_pDemuxer)
    m_pDemuxer->SetSpeed(DVD_PLAYSPEED_NORMAL);
}

void CVideoPlayer::UpdatePlayState(double timeout)
{
  if (m_State.timestamp != 0 &&
      m_State.timestamp + DVD_MSEC_TO_TIME(timeout) > m_clock.GetAbsoluteClock())
    return;

  SPlayerState state(m_State);

  state.dts = DVD_NOPTS_VALUE;
  if (m_CurrentVideo.dts != DVD_NOPTS_VALUE)
    state.dts = m_CurrentVideo.dts;
  else if (m_CurrentAudio.dts != DVD_NOPTS_VALUE)
    state.dts = m_CurrentAudio.dts;
  else if (m_CurrentVideo.startpts != DVD_NOPTS_VALUE)
    state.dts = m_CurrentVideo.startpts;
  else if (m_CurrentAudio.startpts != DVD_NOPTS_VALUE)
    state.dts = m_CurrentAudio.startpts;

  state.timeMin = 0;
  state.chapter = 0;

  if (m_pDemuxer)
  {
    // 22.0：seek 后等时钟追平 startpts，避免把 seek 瞬间的旧时钟写进状态
    state.time = DVD_TIME_TO_MSEC(GetCaughtUpClock());
    state.timeMax = m_pDemuxer->GetStreamLength();
  }

  state.canpause = false;
  state.canseek = false;
  state.cantempo = false;

  if (m_pInputStream)
  {
    state.time_offset = 0;

    const bool realtime = m_pInputStream->IsRealtime();
    m_processInfo->SetStateRealtime(realtime);

    // 「用显示时钟」时才可以做 tempo（Kodi 的 SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK 分支）
    bool useDisplayAsClock = false;
    if (auto* sc = CServiceBroker::GetSettingsComponent())
      useDisplayAsClock =
          sc->GetSettings()->GetBool(CSettings::SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK);

    state.cantempo = useDisplayAsClock && !realtime;
  }

  state.caching = m_caching > CACHESTATE_DONE && m_caching < CACHESTATE_PLAY;

  double queueTime = GetQueueTime();
  CacheInfo cache = GetCachingTimes();

  if (cache.valid)
  {
    state.cache_level = std::max(0.0, std::min(1.0, cache.level));
    state.cache_offset = cache.offset;
    state.cache_time = cache.time;
  }
  else
  {
    // 缓存水位：输入流没有缓存状态（补丁 4），用队列时长当水位（22.0：分母 = 队列时间窗）
    state.cache_level = std::min(1.0, queueTime / (m_messageQueueTimeSize * 1000.0));
    state.cache_offset = state.timeMax > 0.0 ? queueTime / state.timeMax : 0.0;
    state.cache_time = queueTime / 1000.0;
  }

  XFILE::SCacheStatus status;
  if (m_pInputStream && m_pInputStream->GetCacheStatus(&status))
  {
    state.cache_bytes = status.forward;
    if (state.timeMax)
      state.cache_bytes += m_pInputStream->GetLength() * (int64_t)(queueTime / state.timeMax);
  }
  else
    state.cache_bytes = 0;

  state.timestamp = m_clock.GetAbsoluteClock();

  if (state.timeMax <= 0)
  {
    state.timeMax = state.time;
    state.timeMin = state.time;
  }
  if (state.timeMin == state.timeMax)
  {
    state.canseek = false;
    state.cantempo = false;
  }
  else
  {
    state.canseek = true;
    state.canpause = true;
  }

  m_processInfo->SetPlayTimes(0, static_cast<int64_t>(state.time), static_cast<int64_t>(state.timeMin),
                              static_cast<int64_t>(state.timeMax));

  // 流就绪后补发 SetSpeed 的 pending 请求（见 CVideoPlayer::SetSpeed）。
  // 必须在 m_StateSection 锁之外：SetSpeed 会经 CanSeek() 再拿一次这把锁。
  if (state.canseek && std::fabs(m_pendingSpeed.load()) > 0.001f)
  {
    const float pending = m_pendingSpeed.exchange(0.0f);
    if (pending != GetSpeed())
      SetSpeed(pending);
  }

  std::unique_lock<CCriticalSection> lock(m_StateSection);
  m_State = state;
  m_stateClock = GetCaughtUpClock();
}

// 22.0 新增（上游 VideoPlayer.cpp:6056-6064）：seek 刚完成、时钟还没追上 startpts 时先报 startpts
double CVideoPlayer::GetCaughtUpClock()
{
  const double clock{m_clock.GetClock()};
  if (m_CurrentVideo.startpts != DVD_NOPTS_VALUE && clock < m_CurrentVideo.startpts)
    return m_CurrentVideo.startpts;
  return clock;
}

int64_t CVideoPlayer::GetUpdatedTime()
{
  UpdatePlayState(0);
  return llrint(m_State.time);
}

double CVideoPlayer::GetQueueTime()
{
  int a = m_VideoPlayerAudio ? m_VideoPlayerAudio->GetLevel() : 0;
  int v = m_processInfo->GetLevelVQ();
  return std::max(a, v) * m_messageQueueTimeSize * 1000.0 / 100.0;
}

// 22.0 新增（上游 VideoPlayer.cpp:6153-6210）：实时流 / 流式源状态与判定。
// 上游还检查 CFileItem 的 STREAM_PROPERTY_INPUTSTREAM 属性与 mime 类型；本工程 m_item 是 URL
// 字符串、没有 FileItem/mime，按动态路径后缀（去 query/fragment）判。
bool CVideoPlayer::IsLiveStream() const
{
  if (!m_processInfo)
    return false;
  return m_processInfo->IsRealtimeStream();
}

bool CVideoPlayer::IsStreaming() const
{
  if (!m_processInfo)
    return false;
  return m_processInfo->IsStreaming();
}

bool CVideoPlayer::EvaluateIsStreaming() const
{
  if (m_pInputStream && m_pInputStream->IsStreaming())
    return true;

  if (m_pDemuxer && m_pDemuxer->IsStreaming())
    return true;

  // Dyn path extensions（对应上游 m_item.IsType(".m3u8") 等）
  std::string path = m_item;
  const auto cut = path.find_first_of("?#");
  if (cut != std::string::npos)
    path.resize(cut);

  // Smoothstreaming urls may look like https://server/path/subpath.ism/manifest?foo=bar
  return HasSuffixNoCase(path, ".m3u8") || HasSuffixNoCase(path, ".mpd") ||
         HasSuffixNoCase(path, ".ism") || HasSuffixNoCase(path, ".isml") ||
         HasSuffixNoCase(path, ".ism/manifest") || HasSuffixNoCase(path, ".isml/manifest");
}

void CVideoPlayer::GetGeneralInfo(std::string& strGeneralInfo)
{
  if (!m_bStop)
  {
    double apts = m_VideoPlayerAudio ? m_VideoPlayerAudio->GetCurrentPts() : DVD_NOPTS_VALUE;
    double vpts = m_VideoPlayerVideo ? m_VideoPlayerVideo->GetCurrentPts() : DVD_NOPTS_VALUE;
    double dDiff = 0;

    if (apts != DVD_NOPTS_VALUE && vpts != DVD_NOPTS_VALUE)
      dDiff = (apts - vpts) / DVD_TIME_BASE;

    std::string strBuf;
    {
      std::unique_lock<CCriticalSection> lock(m_StateSection);
      strBuf = KodiCompat::Format("forward: {:.1f}% / {:.3f}s", m_State.cache_level * 100.0,
                                  m_State.cache_time);
    }

    strGeneralInfo = KodiCompat::Format("Player: a/v:{: 6.3f}, {}", dDiff, strBuf);
  }
}

void CVideoPlayer::FrameMove()
{
  if (m_renderManager)
    m_renderManager->FrameMove();
}

void CVideoPlayer::Render(bool clear, uint32_t alpha, bool gui)
{
  if (m_renderManager)
    m_renderManager->Render(clear, 0, alpha, gui);
}

void CVideoPlayer::FlushRenderer()
{
  if (m_renderManager)
    m_renderManager->Flush(true, true);
}

void CVideoPlayer::SetRefreshRate(double refreshRate, bool useDisplayAsClock)
{
  m_clock.SetRefreshRate(refreshRate, useDisplayAsClock);
}

CVideoSettings CVideoPlayer::GetVideoSettings() const
{
  return m_processInfo->GetVideoSettings();
}

void CVideoPlayer::SetVideoSettings(CVideoSettings& settings)
{
  m_processInfo->SetVideoSettings(settings);
  if (m_renderManager)
    m_renderManager->SetVideoSettings(settings);
  if (m_VideoPlayerVideo)
  {
    // M3：字幕显隐跟 CVideoSettings.m_SubtitleOn 走（Kodi 的 SetSubtitleVisibleInternal 语义）。
    // 写死 false 会让「用户开着字幕」的会话起播后不显示；
    // 按设置来才不会被 ProcessOverlays 的 `!m_bRenderSubs` 过滤掉。
    m_VideoPlayerVideo->EnableSubtitle(settings.m_SubtitleOn);
    m_VideoPlayerVideo->SetSubtitleDelay(settings.m_SubtitleDelay);
  }
}

// ---------------------------------------------------------------------------
// 字幕
// ---------------------------------------------------------------------------
void CVideoPlayer::SetSubtitleVisible(bool visible)
{
  // 对应 Kodi VideoPlayer.cpp:3364-3369 的 SetSubtitleVisible。
  // 设置与流线程两处都要改：设置是「用户意图」（下次开流/切轨沿用），
  // 流线程的 EnableSubtitle 是「本帧是否画」。
  {
    CVideoSettings settings = m_processInfo->GetVideoSettings();
    settings.m_SubtitleOn = visible;
    m_processInfo->SetVideoSettings(settings);
  }
  if (m_VideoPlayerVideo)
    m_VideoPlayerVideo->EnableSubtitle(visible);
}

bool CVideoPlayer::IsSubtitleVisible() const
{
  return m_processInfo->GetVideoSettings().m_SubtitleOn;
}

int CVideoPlayer::GetSubtitleStream() const
{
  return m_CurrentSubtitle.id;
}

bool CVideoPlayer::SelectSubtitleStream(int index, int token)
{
  if (index < 0)
  {
    // -1 是用户的明确关闭，不只是暂时隐藏：必须让播放线程关掉内置流，否则强制字幕
    // 会绕过 m_SubtitleOn 继续出画。隐藏先挡普通帧，关流由消息按顺序完成。
    m_subtitleStart.store(PlayerSubtitleStart::Disabled);
    m_pendingSubtitleToken.store(0);
    SetSubtitleVisible(false);
    m_messenger.Put(std::make_shared<CSubtitleSelectMsg>(-1, token));
    {
      CVideoSettings settings = m_processInfo->GetVideoSettings();
      settings.m_SubtitleStream = -1;
      m_processInfo->SetVideoSettings(settings);
    }
    return true;
  }

  // demuxer 还没就绪：记下目标轨，交给 `OpenDefaultStreams` 起播时按它选。
  // UI 的「按回包选字幕」在 stream/list 回包时就发，经常早于 OpenFile 打开 demuxer；
  // 这里若直接返回 false，这次选择就被静默丢掉，最后显示的是文件里第一条字幕轨
  // （通常正是那条外语默认轨）——表现就是「列表勾着中文，画面上却是英文」。
  if (!m_pDemuxer)
  {
    CVideoSettings settings = m_processInfo->GetVideoSettings();
    settings.m_SubtitleStream = index;
    m_processInfo->SetVideoSettings(settings);
    SetSubtitleVisible(true);
    m_pendingSubtitleToken.store(token);
    CLog::LogF(LOGINFO, "{} - demuxer 未就绪，先记下字幕流 {}，起播时按它选", __FUNCTION__,
              index);
    return true;
  }

  // 找到该 uniqueId 的字幕流；找不到返回 false（调用方保持原状态）。
  CDemuxStream* target = nullptr;
  for (CDemuxStream* stream : m_pDemuxer->GetStreams())
  {
    if (stream && stream->type == STREAM_SUBTITLE && stream->uniqueId == index)
    {
      target = stream;
      break;
    }
  }
  if (!target)
  {
    // 转码 HLS 档：UI 传的是服务端 subtitle_index，demux 里只有合成的旁路字幕流
    // （uniqueId >= 9000，没有与 index 对应的流）。落到第一条旁路流。
    for (CDemuxStream* stream : m_pDemuxer->GetStreams())
    {
      if (stream && stream->type == STREAM_SUBTITLE &&
          !HlsSubtitlePlaylistForStream(stream->uniqueId).empty())
      {
        CLog::LogF(LOGINFO, "{} - 字幕流 {} 无对应 demux 流，改用 HLS 字幕旁路流 {}", __FUNCTION__,
                   index, stream->uniqueId);
        target = stream;
        break;
      }
    }
  }
  if (!target)
    return false;
  const int targetId = target->uniqueId;
  m_subtitleStart.store(PlayerSubtitleStart::Embedded);

  // 流切换必须投到播放线程（CVideoPlayer 的状态不是多线程安全的，见桥的头注释）。
  // 这里通过消息队列把「切字幕流」交给 HandleMessages。
  m_messenger.Put(std::make_shared<CSubtitleSelectMsg>(targetId, token));
  // 选中一条字幕 = 要显示它（Kodi 的 GUI 层在 `SetSubtitle()` 之后另外调
  // `SetSubtitleVisible(true)`，见 PlayerController.cpp:122 / PlayerOperations.cpp:1332）。
  // 不补这一步，用户先关字幕后选轨时 `m_SubtitleOn` 仍是 false，
  // `ProcessOverlays` 的 `!m_bRenderSubs` 会把刚选的轨全部过滤掉 —— 表现为「选了没反应」。
  SetSubtitleVisible(true);
  return true;
}

void CVideoPlayer::SetSubtitleDelay(double delaySeconds)
{
  {
    CVideoSettings settings = m_processInfo->GetVideoSettings();
    settings.m_SubtitleDelay = static_cast<float>(delaySeconds);
    m_processInfo->SetVideoSettings(settings);
  }
  if (m_VideoPlayerVideo)
    m_VideoPlayerVideo->SetSubtitleDelay(delaySeconds);
}

void CVideoPlayer::SetSubtitleStyle(int fontScale, int marginV, int offsetMs)
{
  // fontScale 是百分比（90/100/125/150/200），libass 的 font_scale 是倍数。
  const double scale = fontScale / 100.0;
  // marginV 是 Kodi 的 720 样式刻度（`ApplyStyle` 里乘 PlayResY/720 换成 script 单位）；
  // 桥负责把 UI 的 1080 画布像素换算过来，这里不再动。
  if (m_renderManager)
    m_renderManager->SetSubtitleStyle(scale, marginV);

  // offsetMs：正 = 字幕延后（Kodi `m_iSubtitleDelay` 参与 overlay 时间比较，单位秒）。
  SetSubtitleDelay(offsetMs / 1000.0);
}

bool CVideoPlayer::LoadSubtitleFile(const std::string& path)
{
  // 外挂字幕：交给字幕线程的文件解析器。对应 Kodi VideoPlayer.cpp:3610-3625
  // 的 OpenSubtitleStream 文件分支。
  if (!m_VideoPlayerSubtitle)
  {
    CLog::LogF(LOGERROR, "{} - 字幕线程未创建", __FUNCTION__);
    return false;
  }

  if (!m_VideoPlayerSubtitle->OpenFile(path))
    return false;

  // 外挂生效后仍保持禁用内置来源，避免解码器重开时又按旧设置选回一条内嵌轨。
  m_subtitleStart.store(PlayerSubtitleStart::Disabled);
  // 外挂字幕默认可见：用户点「加载字幕」的意图就是「显示它」。
  SetSubtitleVisible(true);
  CLog::LogF(LOGINFO, "{} - 已加载外挂字幕：{}", __FUNCTION__, path);
  return true;
}

void CVideoPlayer::SetRenderViewMode(int mode, float zoom, float par, float shift, bool stretch)
{
  CVideoSettings settings = m_processInfo->GetVideoSettings();
  settings.m_ViewMode = mode;
  // 无条件赋值：写成 `if (stretch) = true` 会让非线性拉伸粘住，
  // 开过就再也关不掉（Kodi VideoSettings.cpp:135-142 也是无条件赋 stretch）。
  settings.m_CustomNonLinStretch = stretch;
  settings.m_CustomZoomAmount = zoom;
  settings.m_CustomPixelRatio = par;
  settings.m_CustomVerticalShift = shift;
  m_processInfo->SetVideoSettings(settings);

  if (m_renderManager)
  {
    m_renderManager->SetVideoSettings(settings);
    m_renderManager->SetViewMode(mode);
  }
}

float CVideoPlayer::GetRenderAspectRatio() const
{
  return m_renderManager ? m_renderManager->GetAspectRatio() : 0.0f;
}

bool CVideoPlayer::IsRenderingVideo() const
{
  return m_renderManager && m_renderManager->IsConfigured();
}

void CVideoPlayer::TriggerUpdateResolution()
{
  if (!m_renderManager)
    return;
  std::string stereomode;
  m_renderManager->TriggerUpdateResolution(0, 0, 0, stereomode);
}

bool CVideoPlayer::Supports(EINTERLACEMETHOD method) const
{
  if (!m_processInfo)
    return false;
  return m_processInfo->Supports(method);
}

EINTERLACEMETHOD CVideoPlayer::GetDeinterlacingMethodDefault() const
{
  if (!m_processInfo)
    return EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE;
  return m_processInfo->GetDeinterlacingMethodDefault();
}

bool CVideoPlayer::Supports(ESCALINGMETHOD method) const
{
  return m_renderManager && m_renderManager->Supports(method);
}

bool CVideoPlayer::Supports(ERENDERFEATURE feature) const
{
  // 22.0：没有 postproc 的构建里明确不声明后处理（我们 FFmpeg 9 已无 postproc，恒走这条）
#ifndef HAVE_LIBPOSTPROC
  if (feature == RENDERFEATURE_POSTPROCESS)
    return false;
#endif
  return m_renderManager && m_renderManager->Supports(feature);
}

void CVideoPlayer::VideoParamsChange()
{
  m_messenger.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_AVCHANGE));
}

void CVideoPlayer::GetDebugInfo(std::string& audio, std::string& video, std::string& general)
{
  audio = m_VideoPlayerAudio ? m_VideoPlayerAudio->GetPlayerInfo() : std::string("audio:none");
  video = m_VideoPlayerVideo ? m_VideoPlayerVideo->GetPlayerInfo() : std::string("video:none");
  GetGeneralInfo(general);
}

void CVideoPlayer::UpdateClockSync(bool enabled)
{
  m_processInfo->SetRenderClockSync(enabled);
}

void CVideoPlayer::UpdateRenderInfo(CRenderInfo& info)
{
  m_processInfo->UpdateRenderInfo(info);
}

void CVideoPlayer::UpdateRenderBuffers(int queued, int discard, int free)
{
  m_processInfo->UpdateRenderBuffers(queued, discard, free);
}

void CVideoPlayer::UpdateGuiRender(bool gui)
{
  m_processInfo->SetGuiRender(gui);
}

void CVideoPlayer::UpdateVideoRender(bool video)
{
  m_processInfo->SetVideoRender(video);
}
