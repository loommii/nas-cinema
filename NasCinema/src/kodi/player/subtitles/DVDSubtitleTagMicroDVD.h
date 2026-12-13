// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleTagMicroDVD.h（a 类：原样复制）。
#pragma once

#include <string>

#define FLAG_BOLD 0
#define FLAG_ITALIC 1
#define FLAG_UNDERLINE 2
#define FLAG_STRIKETHROUGH 3
#define FLAG_COLOR 4

#define TAG_ALL_LINE 1
#define TAG_ONE_LINE 2

class CDVDSubtitleTagMicroDVD
{
public:
  CDVDSubtitleTagMicroDVD()
  {
    m_flag[FLAG_BOLD] = 0;
    m_flag[FLAG_ITALIC] = 0;
    m_flag[FLAG_UNDERLINE] = 0;
    m_flag[FLAG_STRIKETHROUGH] = 0;
    m_flag[FLAG_COLOR] = 0;
  }
  virtual ~CDVDSubtitleTagMicroDVD() = default;
  void ConvertLine(std::string& strUTF8);

private:
  int m_flag[5];
};
