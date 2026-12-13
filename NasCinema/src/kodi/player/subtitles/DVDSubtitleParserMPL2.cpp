// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleParserMPL2.cpp（b 类：复制 + 补丁）。
// 格式：`[起始时间][结束时间]正文`，时间单位 0.1 秒。
// 补丁：CRegExp → CRegExpCompat（std::regex，模式串照上游）。
#include "kodi/player/subtitles/DVDSubtitleParserMPL2.h"

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/player/subtitles/DVDSubtitleTagMicroDVD.h"
#include "kodi/player/subtitles/RegExpCompat.h"

#include <cstdlib>

CDVDSubtitleParserMPL2::CDVDSubtitleParserMPL2(std::unique_ptr<CDVDSubtitleStream>&& stream,
                                               const std::string& strFile)
  : CDVDSubtitleParserText(std::move(stream), strFile, "MPL2 Subtitle Parser"),
    m_framerate(DVD_TIME_BASE / 10.0)
{
}

bool CDVDSubtitleParserMPL2::Open(CDVDStreamInfo& hints)
{
  (void)hints;
  if (!CDVDSubtitleParserText::Open())
    return false;

  if (!Initialize())
    return false;

  // MPL2 是时间制，精度 0.1 秒
  m_framerate = DVD_TIME_BASE / 10.0;

  CRegExpCompat reg;
  if (!reg.RegComp("\\[([0-9]+)\\]\\[([0-9]+)\\](.+)"))
    return false;
  CDVDSubtitleTagMicroDVD TagConv;
  std::string line;

  while (m_pStream->ReadLine(line))
  {
    int pos = reg.RegFind(line);
    if (pos > -1)
    {
      std::string startFrame(reg.GetMatch(1));
      std::string endFrame(reg.GetMatch(2));
      std::string text(reg.GetMatch(3));

      double iPTSStartTime = m_framerate * std::atoi(startFrame.c_str());
      double iPTSStopTime = m_framerate * std::atoi(endFrame.c_str());

      TagConv.ConvertLine(text);
      AddSubtitle(text, iPTSStartTime, iPTSStopTime);
    }
  }

  m_collection.Add(CreateOverlay());

  return true;
}
