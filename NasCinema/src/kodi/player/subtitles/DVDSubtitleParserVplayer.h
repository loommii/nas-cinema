// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleParserVplayer.h（a 类：原样复制）。
#pragma once

#include "kodi/player/subtitles/DVDSubtitleParser.h"
#include "kodi/player/subtitles/SubtitlesAdapter.h"

#include <memory>

class CDVDSubtitleParserVplayer : public CDVDSubtitleParserText, private CSubtitlesAdapter
{
public:
  CDVDSubtitleParserVplayer(std::unique_ptr<CDVDSubtitleStream>&& pStream,
                            const std::string& strFile);
  ~CDVDSubtitleParserVplayer() override = default;

  bool Open(CDVDStreamInfo& hints) override;

private:
  double m_framerate;
};
