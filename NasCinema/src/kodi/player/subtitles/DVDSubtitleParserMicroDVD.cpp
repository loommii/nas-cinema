// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleParserMicroDVD.cpp（b 类：复制 + 补丁）。
// 格式：`{起始帧}{结束帧}正文`，帧率取 hints 的 fps（缺省 25）。
// 补丁：CRegExp → CRegExpCompat（std::regex，模式串照上游）。
#include "kodi/player/subtitles/DVDSubtitleParserMicroDVD.h"

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/player/subtitles/DVDSubtitleTagMicroDVD.h"
#include "kodi/player/subtitles/RegExpCompat.h"
#include "kodi/platform/KodiLog.h"

#include <cstdlib>

CDVDSubtitleParserMicroDVD::CDVDSubtitleParserMicroDVD(std::unique_ptr<CDVDSubtitleStream>&& stream,
                                                       const std::string& filename)
  : CDVDSubtitleParserText(std::move(stream), filename, "MicroDVD Subtitle Parser"),
    m_framerate(DVD_TIME_BASE / 25.0)
{
}

bool CDVDSubtitleParserMicroDVD::Open(CDVDStreamInfo& hints)
{
  if (!CDVDSubtitleParserText::Open())
    return false;

  if (!Initialize())
    return false;

  CLog::Log(LOGDEBUG, "{} - framerate {}:{}", __FUNCTION__, hints.fpsrate, hints.fpsscale);
  if (hints.fpsscale > 0 && hints.fpsrate > 0)
  {
    m_framerate = static_cast<double>(hints.fpsscale) / static_cast<double>(hints.fpsrate);
    m_framerate *= DVD_TIME_BASE;
  }
  else
    m_framerate = DVD_TIME_BASE / 25.0;

  CRegExpCompat reg;
  if (!reg.RegComp("\\{([0-9]+)\\}\\{([0-9]+)\\}(.+)"))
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
