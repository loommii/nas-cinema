// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleParserSubrip.cpp（b 类：复制 + 补丁）。
// 剪裁：无。
// Kodi 原文用 sscanf 解析时间行；UWP 工程开 /WX，C4996 会变 error。必须在 CRT 头之前定义。
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "kodi/player/subtitles/DVDSubtitleParserSubrip.h"

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/player/subtitles/DVDSubtitleTagSami.h"
#include "kodi/platform/StringUtils.h"

#include <cstdio>

CDVDSubtitleParserSubrip::CDVDSubtitleParserSubrip(std::unique_ptr<CDVDSubtitleStream>&& pStream,
                                                   const std::string& strFile)
  : CDVDSubtitleParserText(std::move(pStream), strFile, "SubRip Subtitle Parser")
{
}

bool CDVDSubtitleParserSubrip::Open(CDVDStreamInfo& hints)
{
  if (!CDVDSubtitleParserText::Open())
    return false;

  if (!Initialize())
    return false;

  CDVDSubtitleTagSami TagConv;
  if (!TagConv.Init())
    return false;

  std::string line;

  while (m_pStream->ReadLine(line))
  {
    StringUtils::Trim(line);

    if (line.length() > 0)
    {
      char sep;
      int hh1, mm1, ss1, ms1, hh2, mm2, ss2, ms2;
      int c = sscanf(line.c_str(), "%d%c%d%c%d%c%d --> %d%c%d%c%d%c%d\n", &hh1, &sep, &mm1, &sep,
                     &ss1, &sep, &ms1, &hh2, &sep, &mm2, &sep, &ss2, &sep, &ms2);

      if (c == 1)
      {
        // 序号行，跳过
      }
      else if (c == 14) // 时间行
      {
        double iPTSStartTime =
            ((double)(((hh1 * 60 + mm1) * 60) + ss1) * 1000 + ms1) * (DVD_TIME_BASE / 1000);
        double iPTSStopTime =
            ((double)(((hh2 * 60 + mm2) * 60) + ss2) * 1000 + ms2) * (DVD_TIME_BASE / 1000);

        std::string convText;
        while (m_pStream->ReadLine(line))
        {
          StringUtils::Trim(line);

          // 空行 = 这一条字幕结束，下一条马上开始
          if (line.empty())
            break;

          if (convText.size() > 0)
            convText += "\n";
          TagConv.ConvertLine(line);
          convText += line;
        }

        if (!convText.empty())
        {
          TagConv.CloseTag(convText);
          AddSubtitle(convText, iPTSStartTime, iPTSStopTime);
        }
      }
    }
  }

  m_collection.Add(CreateOverlay());

  return true;
}
