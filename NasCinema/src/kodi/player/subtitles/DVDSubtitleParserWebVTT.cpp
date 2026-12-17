// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/SubtitleParserWebVTT.cpp（b 类：复制 + 补丁）。
// 偏离清单见 webvtt/WebVTTHandler.h。
#include "kodi/player/subtitles/DVDSubtitleParserWebVTT.h"

#include "kodi/player/overlay/DVDOverlay.h"
#include "kodi/player/subtitles/webvtt/WebVTTHandler.h"

#include <vector>

CDVDSubtitleParserWebVTT::CDVDSubtitleParserWebVTT(std::unique_ptr<CDVDSubtitleStream>&& pStream,
                                                   const std::string& strFile)
  : CDVDSubtitleParserText(std::move(pStream), strFile, "WebVTT Subtitle Parser")
{
}

bool CDVDSubtitleParserWebVTT::Open(CDVDStreamInfo& hints)
{
  if (!CDVDSubtitleParserText::Open())
    return false;

  if (!Initialize())
    return false;

  CWebVTTHandler webvttHandler;

  if (!webvttHandler.Initialize())
    return false;

  // Get the first chars to check WebVTT signature
  if (!webvttHandler.CheckSignature(m_pStream->Read(10)))
    return false;
  m_pStream->Seek(0);

  // Start decoding all lines
  std::vector<subtitleData> subtitleList;
  std::string line;

  while (m_pStream->ReadLine(line))
  {
    webvttHandler.DecodeLine(line, &subtitleList);
  }

  // We send an empty line to mark the end of the last Cue
  webvttHandler.DecodeLine("", &subtitleList);

  // Send decoded lines to the renderer
  for (auto& subData : subtitleList)
  {
    KODI::SUBTITLES::STYLE::subtitleOpts opts;
    opts.useMargins = subData.useMargins;
    opts.marginLeft = subData.marginLeft;
    opts.marginRight = subData.marginRight;
    opts.marginVertical = subData.marginVertical;

    AddSubtitle(subData.text, subData.startTime, subData.stopTime, &opts);
  }

  std::shared_ptr<CDVDOverlay> overlay = CreateOverlay();
  overlay->SetForcedMargins(webvttHandler.IsForcedMargins());
  m_collection.Add(overlay);

  return true;
}
