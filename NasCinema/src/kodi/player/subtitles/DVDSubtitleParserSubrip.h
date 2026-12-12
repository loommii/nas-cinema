// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleParserSubrip.h（b 类）。
#pragma once

#include "kodi/player/subtitles/DVDSubtitleParser.h"
#include "kodi/player/subtitles/SubtitlesAdapter.h"

#include <memory>

class CDVDSubtitleParserSubrip : public CDVDSubtitleParserText, private CSubtitlesAdapter
{
public:
  CDVDSubtitleParserSubrip(std::unique_ptr<CDVDSubtitleStream>&& pStream,
                           const std::string& strFile);
  ~CDVDSubtitleParserSubrip() = default;

  bool Open(CDVDStreamInfo& hints) override;
};
