// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayCodecText.cpp（b 类：复制 + 补丁）。
//
// 剪裁：无。文本字幕（SubRip/SSA 纯文本）经 CSubtitlesAdapter 转成 libass 事件；
// GetOverlay 产出的是「指向 libass 事件表的空壳 overlay」，不是带文本的位图 ——
// 这是 Kodi 21.1 的统一架构。
#include "kodi/player/overlay/DVDOverlayCodecText.h"

#include "kodi/codec/DVDCodecs.h"
#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/player/overlay/DVDOverlayText.h"
#include "kodi/player/subtitles/DVDSubtitleTagSami.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/StringUtils.h"

#include <memory>

namespace
{
// 字幕包可能没有 stop PTS，此时用下一条字幕的 start PTS 当结束时间；
// 否则退回默认 20 秒。这只在包自带 duration 为 0（stop > start 不成立）时生效。
constexpr double DEFAULT_DURATION = 20.0 * static_cast<double>(DVD_TIME_BASE);
} // namespace

CDVDOverlayCodecText::CDVDOverlayCodecText()
  : CDVDOverlayCodec("Text Subtitle Decoder"), m_pOverlay(nullptr)
{
}

bool CDVDOverlayCodecText::Open(CDVDStreamInfo& hints, CDVDCodecOptions& options)
{
  if (hints.codec != AV_CODEC_ID_TEXT && hints.codec != AV_CODEC_ID_SSA &&
      hints.codec != AV_CODEC_ID_SUBRIP)
    return false;

  m_codecId = hints.codec;

  m_pOverlay.reset();

  return Initialize();
}

OverlayMessage CDVDOverlayCodecText::Decode(DemuxPacket* pPacket)
{
  if (!pPacket)
    return OverlayMessage::OC_ERROR;

  uint8_t* data = pPacket->pData;
  char* start = (char*)data;
  char* end = (char*)(data + pPacket->iSize);

  if (m_codecId == AV_CODEC_ID_SSA)
  {
    // currently just skip the prefixed ssa fields (8 fields)
    int nFieldCount = 8;
    while (nFieldCount > 0 && start < end)
    {
      if (*start == ',')
        nFieldCount--;

      start++;
    }
  }

  std::string text(start, end);
  double PTSStartTime = 0;
  double PTSStopTime = 0;

  CDVDOverlayCodec::GetAbsoluteTimes(PTSStartTime, PTSStopTime, pPacket);
  CDVDSubtitleTagSami TagConv;

  if (TagConv.Init())
  {
    TagConv.ConvertLine(text);
    TagConv.CloseTag(text);

    // 与 CC 文本类似：字幕时长无效（stop > start）时假定结束时间由下一个包补上
    if (PTSStopTime < PTSStartTime)
    {
      if (m_changePrevStopTime)
      {
        ChangeSubtitleStopTime(m_prevSubId, PTSStartTime);
        m_changePrevStopTime = false;
      }

      PTSStopTime = PTSStartTime + DEFAULT_DURATION;
      m_changePrevStopTime = true;
    }

    m_prevSubId = AddSubtitle(text, PTSStartTime, PTSStopTime);
  }
  else
    CLog::Log(LOGERROR, "{} - Failed to initialize tag converter", __FUNCTION__);

  return m_pOverlay ? OverlayMessage::OC_DONE : OverlayMessage::OC_OVERLAY;
}

void CDVDOverlayCodecText::PostProcess(std::string& text)
{
  // 输入流里的文本可能带 \r，不删会显示成「豆腐块」空框
  StringUtils::Replace(text, "\r", "");
  CSubtitlesAdapter::PostProcess(text);
}

void CDVDOverlayCodecText::Reset()
{
  Flush();
}

void CDVDOverlayCodecText::Flush()
{
  m_pOverlay.reset();
  FlushSubtitles();
}

std::shared_ptr<CDVDOverlay> CDVDOverlayCodecText::GetOverlay()
{
  if (m_pOverlay)
    return nullptr;
  m_pOverlay = CreateOverlay();
  return m_pOverlay;
}
