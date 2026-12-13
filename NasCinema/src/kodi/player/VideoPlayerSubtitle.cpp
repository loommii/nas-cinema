// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/VideoPlayerSubtitle.cpp（b 类：复制 + 补丁）。
// 剪裁说明见头文件。
#include "kodi/player/VideoPlayerSubtitle.h"

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/codec/DVDCodecs.h"
#include "kodi/player/overlay/DVDOverlay.h"
#include "kodi/player/overlay/DVDOverlayCodec.h"
#include "kodi/player/overlay/DVDOverlayCodecFFmpeg.h"
#include "kodi/player/overlay/DVDOverlayCodecSSA.h"
#include "kodi/player/overlay/DVDOverlayCodecText.h"
#include "kodi/player/subtitles/DVDFactorySubtitle.h"
#include "kodi/player/subtitles/DVDSubtitleParser.h"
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
        std::shared_ptr<CDVDOverlay> overlay;

        while ((overlay = m_pOverlayCodec->GetOverlay()))
        {
          m_pOverlayContainer->ProcessAndAddOverlayIfValid(overlay);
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

    /* 文件字幕要在 flush 时清掉当前 overlay，解析器会重新填充。 */
    m_pOverlayContainer->Flush();

    m_lastPts = DVD_NOPTS_VALUE;
  }
}

bool CVideoPlayerSubtitle::OpenFile(const std::string& filename)
{
  // 对应 Kodi VideoPlayerSubtitle.cpp:120-143 的「文件字幕」分支。
  std::unique_lock<CCriticalSection> lock(m_section);

  CloseStream(false);

  std::string file = filename;
  m_pSubtitleFileParser.reset(CDVDFactorySubtitle::CreateParser(file));
  if (!m_pSubtitleFileParser)
  {
    CLog::Log(LOGERROR, "{} - 无法创建字幕解析器：{}", __FUNCTION__, filename);
    CloseStream(true);
    return false;
  }

  CLog::Log(LOGINFO, "Created subtitles parser: {}", m_pSubtitleFileParser->GetName());

  CDVDStreamInfo hints;
  if (!m_pSubtitleFileParser->Open(hints))
  {
    CLog::Log(LOGERROR, "{} - 无法初始化字幕解析器：{}", __FUNCTION__, filename);
    CloseStream(true);
    return false;
  }
  m_pSubtitleFileParser->Reset();

  // 立刻让新字幕生效：清 overlay 容器（旧内嵌字幕的 overlay 不应残留）。
  m_pOverlayContainer->Clear();
  return true;
}

bool CVideoPlayerSubtitle::OpenStream(CDVDStreamInfo hints)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  CloseStream(false);
  m_streaminfo = hints;

  // 这里只建内嵌流；外挂文件走 OpenFile（见头文件说明）。
  // DVD 导航字幕（AV_CODEC_ID_DVD_SUBTITLE）由 CDVDOverlayCodecFFmpeg 接管，
  // 不再像 M2 那样直接拒绝。
  m_pOverlayCodec = CreateOverlayCodec(hints);
  if (m_pOverlayCodec)
  {
    CLog::Log(LOGDEBUG, "Created subtitles overlay codec: {}", m_pOverlayCodec->GetName());
    return true;
  }

  CLog::Log(LOGERROR, "{} - Unable to init overlay codec", __FUNCTION__);
  return false;
}

void CVideoPlayerSubtitle::CloseStream(bool bWaitForBuffers)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  m_pOverlayCodec.reset();
  m_pSubtitleFileParser.reset();

  if (!bWaitForBuffers)
    m_pOverlayContainer->Clear();
}

void CVideoPlayerSubtitle::Process(double pts, double offset)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  // 文件字幕：按当前时钟从解析器的行集合里取该显示的 overlay。
  // 对应 Kodi VideoPlayerSubtitle.cpp:171-206。
  if (m_pSubtitleFileParser)
  {
    if (pts == DVD_NOPTS_VALUE)
      return;

    if (pts + DVD_SEC_TO_TIME(1) < m_lastPts)
    {
      m_pOverlayContainer->Clear();
      m_pSubtitleFileParser->Reset();
    }

    if (m_pOverlayContainer->GetSize() >= 5)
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
  return m_pOverlayContainer->GetSize() < 5;
}
