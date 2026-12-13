// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleParserMPL2.h（a 类：原样复制）。
#pragma once

#include "kodi/player/subtitles/DVDSubtitleParser.h"
#include "kodi/player/subtitles/SubtitlesAdapter.h"

#include <memory>

class CDVDSubtitleParserMPL2 : public CDVDSubtitleParserText, private CSubtitlesAdapter
{
public:
  CDVDSubtitleParserMPL2(std::unique_ptr<CDVDSubtitleStream>&& stream, const std::string& strFile);
  ~CDVDSubtitleParserMPL2() override = default;

  bool Open(CDVDStreamInfo& hints) override;

private:
  double m_framerate;
};
