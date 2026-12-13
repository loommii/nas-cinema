// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleParserSami.h（a 类：原样复制）。
#pragma once

#include "kodi/player/subtitles/DVDSubtitleParser.h"
#include "kodi/player/subtitles/SubtitlesAdapter.h"

#include <memory>

class CDVDSubtitleParserSami : public CDVDSubtitleParserText, private CSubtitlesAdapter
{
public:
  CDVDSubtitleParserSami(std::unique_ptr<CDVDSubtitleStream>&& pStream, const std::string& strFile);
  ~CDVDSubtitleParserSami() override = default;

  bool Open(CDVDStreamInfo& hints) override;
};
