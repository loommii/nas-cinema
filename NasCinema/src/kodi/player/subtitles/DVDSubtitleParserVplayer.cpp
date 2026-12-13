// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleParserVplayer.cpp（b 类：复制 + 补丁）。
// 格式：`时:分:秒:正文`，1 秒精度；没有结束时间，用下一条起点兜（间距超过 4 秒时用 4 秒）。
// 补丁：CRegExp → CRegExpCompat（std::regex，模式串照上游）。
#include "kodi/player/subtitles/DVDSubtitleParserVplayer.h"

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/player/subtitles/RegExpCompat.h"
#include "kodi/platform/StringUtils.h"

#include <cstdlib>

CDVDSubtitleParserVplayer::CDVDSubtitleParserVplayer(std::unique_ptr<CDVDSubtitleStream>&& pStream,
                                                     const std::string& strFile)
  : CDVDSubtitleParserText(std::move(pStream), strFile, "VPlayer Subtitle Parser"),
    m_framerate(DVD_TIME_BASE)
{
}

bool CDVDSubtitleParserVplayer::Open(CDVDStreamInfo& hints)
{
  (void)hints;
  if (!CDVDSubtitleParserText::Open())
    return false;

  if (!Initialize())
    return false;

  // Vplayer 字幕是 1 秒精度
  m_framerate = DVD_TIME_BASE;

  // Vplayer 没有结束时间，用下一条的起点。间距超过 4 秒时用 4 秒，
  // 避免安静场景里字幕一直挂在屏幕上。
  int defaultDuration = 4 * static_cast<int>(m_framerate);

  CRegExpCompat reg;
  if (!reg.RegComp("([0-9]+):([0-9]+):([0-9]+):(.+)$"))
    return false;

  int prevSubId = NO_SUBTITLE_ID;
  double prevPTSStartTime = 0.;
  std::string line;

  while (m_pStream->ReadLine(line))
  {
    if (reg.RegFind(line) > -1)
    {
      int hour = std::atoi(reg.GetMatch(1).c_str());
      int min = std::atoi(reg.GetMatch(2).c_str());
      int sec = std::atoi(reg.GetMatch(3).c_str());
      std::string currText = reg.GetMatch(4);

      double currPTSStartTime = m_framerate * (3600 * hour + 60 * min + sec);

      // 用当前行的起点补上一行的结束时间；间距过长则保留默认 4 秒
      double PTSDuration = currPTSStartTime - prevPTSStartTime;

      if (PTSDuration < defaultDuration)
        ChangeSubtitleStopTime(prevSubId, currPTSStartTime);

      // 一行里用 | 分隔多行字幕
      StringUtils::Replace(currText, "|", "\n");

      prevSubId = AddSubtitle(currText, currPTSStartTime, currPTSStartTime + defaultDuration);

      prevPTSStartTime = currPTSStartTime;
    }
  }

  m_collection.Add(CreateOverlay());

  return true;
}
