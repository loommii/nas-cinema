// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/VideoPlayerSubtitle.cpp（b 类：复制 + 补丁）。
// 22.0 对齐（#138 S5a）：连续相同 overlay 合并为 CDVDOverlayGroup；OpenStream 上报字幕解码器名
// （ProcessInfo::ResetSubtitleCodecInfo/SetSubtitleDecoderName）；Clear/GetSize → ClearSubtitles/GetSubtitleSize。
// 剪裁说明见头文件。
#include "kodi/player/VideoPlayerSubtitle.h"

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/codec/DVDCodecs.h"
#include "kodi/player/overlay/DVDOverlay.h"
#include "kodi/player/overlay/DVDOverlayCodec.h"
#include "kodi/player/overlay/DVDOverlayCodecFFmpeg.h"
#include "kodi/player/overlay/DVDOverlayCodecSSA.h"
#include "kodi/player/overlay/DVDOverlayCodecText.h"
#include "kodi/player/ProcessInfo.h"
#include "kodi/player/overlay/OverlayCodecWebVTT.h"
#include "kodi/player/subtitles/DVDFactorySubtitle.h"
#include "kodi/player/subtitles/DVDSubtitleParser.h"
#include "kodi/player/subtitles/hls/HlsSubtitleSource.h"
#include "kodi/input/Url.h"
#include "kodi/platform/KodiLog.h"

#include <libavcodec/avcodec.h>

#include <mutex>

// Kodi 的 CDVDFactoryCodec::CreateOverlayCodec（DVDFactoryCodec.cpp:247-288）按 codec 选解码器。
// 文本类（TEXT/SUBRIP）走 libass 事件表（CDVDOverlayCodecText）；ASS/SSA 走
// CDVDOverlayCodecSSA（DecodeHeader/DecodeDemuxPkt，NATIVE 样式）；其余（PGS/DVD/DVB
// 等图像类）交给 ffmpeg 的 subtitle 解码器（CDVDOverlayCodecFFmpeg）。
static std::unique_ptr<CDVDOverlayCodec> CreateOverlayCodec(CDVDStreamInfo& hint)
{
  switch (hint.codec)
  {
    case AV_CODEC_ID_TEXT:
    case AV_CODEC_ID_SUBRIP:
    {
      auto codec = std::make_unique<CDVDOverlayCodecText>();
      CDVDCodecOptions options;
      if (codec->Open(hint, options))
        return codec;
      return nullptr;
    }
    case AV_CODEC_ID_SSA:
    case AV_CODEC_ID_ASS:
    {
      auto codec = std::make_unique<CDVDOverlayCodecSSA>();
      CDVDCodecOptions options;
      if (codec->Open(hint, options))
        return codec;
      return nullptr;
    }
    case AV_CODEC_ID_WEBVTT:
    {
      // HLS 的 `EXT-X-MEDIA:TYPE=SUBTITLES` 字幕流 / 内嵌 WebVTT：走上游同款处理器，
      // 直接进 libass 事件表。不接这一支的话会落到下面的 ffmpeg 解码器，
      // 它输出 ASS 格式的 AVSubtitle，而 GetOverlay 只认位图 —— 会被静默丢弃。
      auto codec = std::make_unique<COverlayCodecWebVTT>();
      CDVDCodecOptions options;
      if (codec->Open(hint, options))
        return codec;
      return nullptr;
    }
    default:
    {
      // 与 Kodi 同：其余一律尝试 ffmpeg 的 subtitle 解码器（PGS / DVD / DVB / TX3G…）。
      auto codec = std::make_unique<CDVDOverlayCodecFFmpeg>();
      CDVDCodecOptions options;
      if (codec->Open(hint, options))
        return codec;
      return nullptr;
    }
  }
}

CVideoPlayerSubtitle::CVideoPlayerSubtitle(CDVDOverlayContainer* pOverlayContainer,
                                           CProcessInfo& processInfo)
  : IDVDStreamPlayer(processInfo)
{
  m_pOverlayContainer = pOverlayContainer;
  m_lastPts = DVD_NOPTS_VALUE;
}

CVideoPlayerSubtitle::~CVideoPlayerSubtitle()
{
  CloseStream(true);
}

void CVideoPlayerSubtitle::Flush()
{
  SendMessage(std::make_shared<CDVDMsg>(CDVDMsg::GENERAL_FLUSH), 0);
}

namespace
{
// 22.0（上游 VideoPlayerSubtitle.cpp:40-54）：一条解码包可能吐出多条同窗口 overlay（如多行 ASS
// 分别成条），把它们合成一个 CDVDOverlayGroup 再进容器，渲染侧按组当一条字幕处理。
std::shared_ptr<CDVDOverlayGroup> InitialiseNewOverlayGroup(std::shared_ptr<CDVDOverlay>& overlay)
{
  auto group{std::make_shared<CDVDOverlayGroup>()};
  group->iPTSStartTime = overlay->iPTSStartTime;
  group->iPTSStopTime = overlay->iPTSStopTime;
  group->bForced = overlay->bForced;
  group->replace = overlay->replace;
  group->SetOverlayContainerFlushable(overlay->IsOverlayContainerFlushable());
  group->m_overlays.emplace_back(overlay);
  return group;
}
} // namespace

void CVideoPlayerSubtitle::SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (pMsg->IsType(CDVDMsg::DEMUXER_PACKET))
  {
    auto pMsgDemuxerPacket = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg);
    DemuxPacket* pPacket = pMsgDemuxerPacket->GetPacket();

    if (m_pOverlayCodec)
    {
      OverlayMessage result = m_pOverlayCodec->Decode(pPacket);

      if (result == OverlayMessage::OC_OVERLAY)
      {
        // 22.0：把同一显示窗口的连续 overlay 归成一个 CDVDOverlayGroup
        if (std::shared_ptr<CDVDOverlay> overlay{m_pOverlayCodec->GetOverlay()}; overlay != nullptr)
        {
          auto group{InitialiseNewOverlayGroup(overlay)};
          while ((overlay = m_pOverlayCodec->GetOverlay()) != nullptr)
          {
            if (*group->m_overlays.back() == *overlay)
              group->m_overlays.emplace_back(overlay);
            else
            {
              m_pOverlayContainer->ProcessAndAddOverlayIfValid(group);
              group = InitialiseNewOverlayGroup(overlay);
            }
          }
          m_pOverlayContainer->ProcessAndAddOverlayIfValid(group);

          if (!m_loggedOverlay)
          {
            m_loggedOverlay = true;
            CLog::LogF(LOGINFO, "字幕 overlay 首次交给容器");
          }
        }
      }
    }
    // DVD 导航 SPU（AV_CODEC_ID_DVD_SUBTITLE）不接：只做内嵌文本字幕。
  }
  else if (pMsg->IsType(CDVDMsg::GENERAL_FLUSH) || pMsg->IsType(CDVDMsg::GENERAL_RESET))
  {
    if (m_pOverlayCodec)
      m_pOverlayCodec->Flush();
    if (m_pSubtitleFileParser)
      m_pSubtitleFileParser->Reset();
    // HLS 旁路：flush 清空事件表后必须让旁路失效并按当前位置重拉当前分片，
    // 否则 loadedSeq 仍等于当前段，同段 seek 后字幕消失直到下一段；在途旧响应也要作废。
    if (m_hlsSubtitle)
      m_hlsSubtitle->Invalidate();

    /* 文件字幕要在 flush 时清掉当前 overlay，解析器会重新填充。 */
    m_pOverlayContainer->Flush();
    // 容器的 flush 会拿掉 HLS 旁路那个空壳 overlay；下次拿到 .vtt 时要重新塞回去。
    m_overlayAdded = false;

    m_lastPts = DVD_NOPTS_VALUE;
  }
}

// 外挂字幕加载失败时，播放层不能把正在正常显示的旧字幕一起丢掉：
// 解析器/解析结果都先在本地建好，成功后再替换当前来源；失败保持原状返回 false。
struct PreparedSubtitleFile
{
  std::unique_ptr<CDVDSubtitleParser> parser;
};

std::shared_ptr<PreparedSubtitleFile> CVideoPlayerSubtitle::PrepareFile(const std::string& filename)
{
  std::string file = filename;
  std::unique_ptr<CDVDSubtitleParser> parser(CDVDFactorySubtitle::CreateParser(file));
  if (!parser)
  {
    CLog::Log(LOGERROR, "{} - 无法创建字幕解析器：{}", __FUNCTION__, filename);
    return nullptr;
  }

  CLog::Log(LOGINFO, "Created subtitles parser: {}", parser->GetName());

  CDVDStreamInfo hints;
  if (!parser->Open(hints))
  {
    CLog::Log(LOGERROR, "{} - 无法初始化字幕解析器：{}", __FUNCTION__, filename);
    return nullptr;
  }
  parser->Reset();
  auto prepared = std::make_shared<PreparedSubtitleFile>();
  prepared->parser = std::move(parser);
  return prepared;
}

bool CVideoPlayerSubtitle::InstallPreparedFile(std::shared_ptr<PreparedSubtitleFile> prepared)
{
  if (!prepared || !prepared->parser) return false;
  std::unique_lock<CCriticalSection> lock(m_section);
  // 播放线程里替换旧来源（旁路线程、旧 codec、旧解析器），再挂新解析器并清旧 overlay。
  StopHlsSubtitle();
  m_pOverlayCodec.reset();
  m_pSubtitleFileParser.reset();
  m_overlayAdded = false;
  m_loggedOverlay = false;
  m_pSubtitleFileParser = std::move(prepared->parser);
  m_pOverlayContainer->Clear();
  return true;
}

bool CVideoPlayerSubtitle::OpenFile(const std::string& filename)
{
  // 兼容旧接口：解析准备与提交都在当前线程完成。
  auto prepared = PrepareFile(filename);
  return prepared && InstallPreparedFile(std::move(prepared));
}

bool CVideoPlayerSubtitle::OpenStream(CDVDStreamInfo hints)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  m_processInfo.ResetSubtitleCodecInfo();

  // 先建新 codec，成功后再替换：失败时旧字幕来源保持不动。
  std::unique_ptr<CDVDOverlayCodec> codec = CreateOverlayCodec(hints);
  if (!codec)
  {
    CLog::Log(LOGERROR, "{} - Unable to init overlay codec", __FUNCTION__);
    return false;
  }

  CloseStream(false);
  m_streaminfo = hints;
  m_pOverlayCodec = std::move(codec);
  const std::string& name = m_pOverlayCodec->GetName();
  CLog::Log(LOGDEBUG, "Created subtitles overlay codec: {}", name);
  m_processInfo.SetSubtitleDecoderName(name);
  return true;
}

bool CVideoPlayerSubtitle::OpenHlsSubtitle(
    const std::string& playlistUrl,
    std::function<std::shared_ptr<IInputStream>(const std::string&)> factory,
    double containerStartUs)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  // 旁路的 .vtt 是完整文本（含时间行与 X-TIMESTAMP-MAP）：走 COverlayCodecWebVTT 的
  // 文本路径（不置 FLAG_WEBVTT_DATA_PACKETS）。
  CDVDStreamInfo hint;
  hint.codec = AV_CODEC_ID_WEBVTT;
  hint.type = STREAM_SUBTITLE;
  std::unique_ptr<CDVDOverlayCodec> codec = CreateOverlayCodec(hint);
  if (!codec)
  {
    CLog::Log(LOGERROR, "{} - Unable to init WebVTT overlay codec for HLS subtitle", __FUNCTION__);
    return false;
  }

  // 与 OpenFile/OpenStream 同款：新 codec 建好后才关掉上一条来源。
  CloseStream(false);
  m_pOverlayCodec = std::move(codec);
  m_processInfo.SetSubtitleDecoderName(m_pOverlayCodec->GetName());
  m_overlayAdded = false;
  m_hlsStartUs = containerStartUs;

  m_hlsSubtitle = std::make_unique<KodiSubtitles::CHlsSubtitleSource>(playlistUrl, std::move(factory));
  m_hlsSubtitle->Start();
  CLog::Log(LOGINFO, "{} - HLS 字幕旁路已开始：{}", __FUNCTION__,
            KodiInput::RedactUrl(playlistUrl));
  return true;
}

int CVideoPlayerSubtitle::GetHlsPlaylistState() const
{
  if (!m_hlsSubtitle)
    return static_cast<int>(KodiSubtitles::HlsPlaylistState::Failed);
  return static_cast<int>(m_hlsSubtitle->GetPlaylistState());
}

void CVideoPlayerSubtitle::StopHlsSubtitle()
{
  if (m_hlsSubtitle)
  {
    m_hlsSubtitle->Stop();
    m_hlsSubtitle.reset();
  }
}

void CVideoPlayerSubtitle::CloseStream(bool bWaitForBuffers)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  StopHlsSubtitle();
  m_pOverlayCodec.reset();
  m_pSubtitleFileParser.reset();
  m_overlayAdded = false;

  if (!bWaitForBuffers)
    m_pOverlayContainer->ClearSubtitles(); // 22.0：只清字幕，保留盘片菜单
}

void CVideoPlayerSubtitle::Process(double pts, double offset)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  // HLS 字幕旁路：把当前时钟告诉后台线程，再取它已拉好的 .vtt 文本进事件表。
  // libass 事件表只在本线程写（旁路线程只放原文进 pending）。
  if (m_hlsSubtitle)
  {
    if (pts != DVD_NOPTS_VALUE)
      m_hlsSubtitle->SetPosition(static_cast<int64_t>(pts));

    std::vector<std::string> vt;
    if (m_hlsSubtitle->TakeVtt(vt))
    {
      auto* webvtt = dynamic_cast<COverlayCodecWebVTT*>(m_pOverlayCodec.get());
      if (webvtt)
      {
        // mediaRefRawUs 取当前位置（播放时钟、片内微秒）加回 containerStartUs：
        // MPEGTS 在 33 位原始时钟上，离当前媒体位置最近的那个周期就是当前片内时刻。
        const double mediaRefRawUs =
            (pts == DVD_NOPTS_VALUE ? 0.0 : pts) + m_hlsStartUs;
        for (auto& text : vt)
          webvtt->DecodeText(text, 0.0, m_hlsStartUs, mediaRefRawUs);
        if (!m_overlayAdded)
        {
          if (std::shared_ptr<CDVDOverlay> overlay = m_pOverlayCodec->GetOverlay())
          {
            m_pOverlayContainer->ProcessAndAddOverlayIfValid(overlay);
            m_overlayAdded = true;
          }
        }
      }
    }
    return;
  }

  // 文件字幕：按当前时钟从解析器的行集合里取该显示的 overlay。
  // 对应 Kodi VideoPlayerSubtitle.cpp:171-206。
  if (m_pSubtitleFileParser)
  {
    if (pts == DVD_NOPTS_VALUE)
      return;

    if (pts + DVD_SEC_TO_TIME(1) < m_lastPts)
    {
      m_pOverlayContainer->ClearSubtitles();
      m_pSubtitleFileParser->Reset();
    }

    if (m_pOverlayContainer->GetSubtitleSize() >= 5)
      return;

    std::shared_ptr<CDVDOverlay> pOverlay = m_pSubtitleFileParser->Parse(pts);
    // 把当前时间点该显示的 overlay 全部加进去
    while (pOverlay)
    {
      pOverlay->iPTSStartTime -= offset;
      if (pOverlay->iPTSStopTime != 0.0)
        pOverlay->iPTSStopTime -= offset;

      m_pOverlayContainer->ProcessAndAddOverlayIfValid(pOverlay);
      pOverlay = m_pSubtitleFileParser->Parse(pts);
    }

    m_lastPts = pts;
  }
}

bool CVideoPlayerSubtitle::AcceptsData() const
{
  // FIXME : This may still be causing problems + magic number :(
  return m_pOverlayContainer->GetSubtitleSize() < 5;
}
