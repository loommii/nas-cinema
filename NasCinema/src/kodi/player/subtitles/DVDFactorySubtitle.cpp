// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDFactorySubtitle.cpp（b 类：复制 + 补丁）。
// 剪裁说明见头文件。
// Kodi 原文用 sscanf 嗅探格式；UWP 工程开 /WX，C4996 会变 error。必须在 CRT 头之前定义。
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "kodi/player/subtitles/DVDFactorySubtitle.h"

#include "kodi/player/subtitles/DVDSubtitleParserSubrip.h"
#include "kodi/player/subtitles/DVDSubtitleStream.h"
#include "kodi/platform/KodiLog.h"

#include <cstdio>
#include <memory>

CDVDSubtitleParser* CDVDFactorySubtitle::CreateParser(std::string& strFile)
{
  std::string line;

  std::unique_ptr<CDVDSubtitleStream> pStream(new CDVDSubtitleStream());
  if (!pStream->Open(strFile))
    return nullptr;

  // Kodi 逐行嗅探格式（DVDFactorySubtitle.cpp:31-88）。这里只认 SRT 的时间行；
  // 其余格式命中时记一行日志并放弃（不静默返回 nullptr —— 用户要知道「这个文件不支持」）。
  for (int t = 0; t < 256; t++)
  {
    if (pStream->ReadLine(line))
    {
      int i;
      if (sscanf(line.c_str(), "%d:%d:%d%*c%d --> %d:%d:%d%*c%d", &i, &i, &i, &i, &i, &i, &i, &i) ==
          8)
      {
        return new CDVDSubtitleParserSubrip(std::move(pStream), strFile);
      }
      if (sscanf(line.c_str(), "{%d}{}", &i) == 1 ||
          sscanf(line.c_str(), "{%d}{%d}", &i, &i) == 2)
      {
        CLog::Log(LOGERROR, "{} - MicroDVD 外挂字幕暂不支持：{}", __FUNCTION__, strFile);
        return nullptr;
      }
      if (sscanf(line.c_str(), "[%d][%d]", &i, &i) == 2)
      {
        CLog::Log(LOGERROR, "{} - MPL2 外挂字幕暂不支持：{}", __FUNCTION__, strFile);
        return nullptr;
      }
      if (sscanf(line.c_str(), "%d:%d:%d:", &i, &i, &i) == 3)
      {
        CLog::Log(LOGERROR, "{} - VPlayer 外挂字幕暂不支持：{}", __FUNCTION__, strFile);
        return nullptr;
      }
      if (!strncmp(line.c_str(), "[Script Info]", 13) || !strncmp(line.c_str(), "[Events]", 8) ||
          !strncmp(line.c_str(), "Dialogue:", 9))
      {
        CLog::Log(LOGERROR, "{} - 外挂 ASS/SSA 文件暂不支持：{}", __FUNCTION__, strFile);
        return nullptr;
      }
      if (line == "<SAMI>")
      {
        CLog::Log(LOGERROR, "{} - 外挂 SAMI 字幕暂不支持：{}", __FUNCTION__, strFile);
        return nullptr;
      }
      if (!strncmp(line.c_str(), "WEBVTT", 6))
      {
        CLog::Log(LOGERROR, "{} - 外挂 WebVTT 字幕暂不支持：{}", __FUNCTION__, strFile);
        return nullptr;
      }
    }
    else
      break;
  }

  CLog::Log(LOGERROR, "{} - 无法识别字幕格式：{}", __FUNCTION__, strFile);
  return nullptr;
}
