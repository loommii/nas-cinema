// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDCodecs/Overlay/OverlayCodecWebVTT.cpp（b 类：复制 + 补丁）。
// 偏离清单见 WebVTTHandler.h；本文件只做「文本包 → libass 事件」的接线，没有 fMP4/ISO 分支。
#include "kodi/player/overlay/OverlayCodecWebVTT.h"

#include "kodi/player/subtitles/DVDSubtitleStream.h"
#include "kodi/platform/KodiLog.h"

#include <string>
#include <vector>

COverlayCodecWebVTT::COverlayCodecWebVTT()
  : CDVDOverlayCodec("WebVTT Subtitle Decoder"), m_pOverlay(nullptr)
{
}

bool COverlayCodecWebVTT::Open(CDVDStreamInfo& hints, CDVDCodecOptions& options)
{
  m_pOverlay.reset();

  if (!Initialize())
    return false;

  m_isDataPacket = (hints.flags & FLAG_WEBVTT_DATA_PACKETS) != 0;

  if (!m_webvttHandler.Initialize())
    return false;

  return true;
}

OverlayMessage COverlayCodecWebVTT::Decode(DemuxPacket* pPacket)
{
  if (!pPacket)
    return OverlayMessage::OC_ERROR;

  const std::string payload(reinterpret_cast<const char*>(pPacket->pData),
                            static_cast<size_t>(pPacket->iSize));
  m_webvttHandler.Reset();

  // WebVTT subtitles has no relation with packet PTS then if
  // a period/chapter change happens (e.g. HLS streaming) VP can detect a discontinuity
  // and adjust the packet PTS by substracting the pts offset correction value,
  // so here we have to adjust WebVTT subtitles PTS by substracting it at same way
  m_webvttHandler.SetPeriodStart(pPacket->m_ptsOffsetCorrection * -1);

  if (m_isDataPacket)
  {
    // ffmpeg 的 webvtt demuxer 只给 cue 文本，没有签名、时间行和 settings，
    // 时间取包的 dts/duration（Kodi e902da5fb0）。
    m_webvttHandler.InitDecoderCue(pPacket->dts, pPacket->dts + pPacket->duration);
  }
  else if (!m_webvttHandler.CheckSignature(payload))
  {
    return OverlayMessage::OC_ERROR;
  }

  DecodeLines(payload);

  return m_pOverlay ? OverlayMessage::OC_DONE : OverlayMessage::OC_OVERLAY;
}

bool COverlayCodecWebVTT::DecodeText(const std::string& text, double periodStartUs,
                                     double containerStartUs, double mediaRefRawUs)
{
  m_webvttHandler.Reset();
  if (periodStartUs != 0.0)
    m_webvttHandler.SetPeriodStart(periodStartUs);
  if (mediaRefRawUs >= 0.0)
    m_webvttHandler.SetTimestampMapAlignment(containerStartUs, mediaRefRawUs);
  if (!m_webvttHandler.CheckSignature(text))
    return false;
  DecodeLines(text);
  return true;
}

void COverlayCodecWebVTT::DecodeLines(const std::string& payload)
{
  std::vector<subtitleData> subtitleList;

  // 逐个按行喂给处理器（上游用 CCharArrayParser；我们直接用 string + find 换行）。
  // 行尾与上游 CharArrayParser::ReadNextLine 一致：\n、\r\n、孤立 \r 都算换行。
  // 不带数据包标志的 HLS 分片可能只有第一包带签名，无签名包由处理器拒绝并按 OC_ERROR 丢弃，
  // 与上游一致。
  std::string line;
  std::string::size_type start = 0;
  while (start <= payload.size())
  {
    std::string::size_type pos = start;
    while (pos < payload.size() && payload[pos] != '\n' && payload[pos] != '\r')
      ++pos;
    line = payload.substr(start, pos - start);
    if (pos >= payload.size())
    {
      start = payload.size() + 1;
    }
    else
    {
      // \r\n 当一次换行；畸形 \r\r\n 整个算一次换行（22.0 CharArrayParser::ReadNextLine 同）。
      start = pos + 1;
      if (payload[pos] == '\r')
      {
        if (start < payload.size() && payload[start] == '\n')
          ++start;
        else if (start + 1 < payload.size() && payload[start] == '\r' &&
                 payload[start + 1] == '\n')
          start += 2;
      }
    }
    m_webvttHandler.DecodeLine(line, &subtitleList);
  }

  // We send an empty line to mark the end of the last Cue
  m_webvttHandler.DecodeLine("", &subtitleList);

  for (auto& subData : subtitleList)
  {
    KODI::SUBTITLES::STYLE::subtitleOpts opts;
    opts.useMargins = subData.useMargins;
    opts.marginLeft = subData.marginLeft;
    opts.marginRight = subData.marginRight;
    opts.marginVertical = subData.marginVertical;

    AddSubtitle(subData.text, subData.startTime, subData.stopTime, &opts);
  }
}

void COverlayCodecWebVTT::Reset()
{
  Flush();
}

void COverlayCodecWebVTT::Flush()
{
  if (m_allowFlush)
  {
    m_pOverlay.reset();
    m_webvttHandler.ForgetLastCue();
    FlushSubtitles();
  }
}

std::shared_ptr<CDVDOverlay> COverlayCodecWebVTT::GetOverlay()
{
  if (m_pOverlay)
    return nullptr;
  m_pOverlay = CreateOverlay();
  m_pOverlay->SetOverlayContainerFlushable(m_allowFlush);
  m_pOverlay->SetForcedMargins(m_webvttHandler.IsForcedMargins());
  return m_pOverlay;
}
