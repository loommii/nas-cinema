// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDFactorySubtitle.h/.cpp（b 类：复制 + 补丁）。
//
// 剪裁：只识别 SubRip（.srt，官方 APK 的外挂字幕主格式）。
// MicroDVD/MPL2/Vplayer/SAMI/WebVTT/SSA 文件格式留到后续；内嵌 ASS 文本流走
// CDVDOverlayCodecText，外挂 .ass 文件未接。
#pragma once

#include <string>

class CDVDSubtitleParser;

class CDVDFactorySubtitle
{
public:
  static CDVDSubtitleParser* CreateParser(std::string& strFile);
};
