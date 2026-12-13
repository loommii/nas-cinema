// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleParserMicroDVD.h（a 类：原样复制）。
#pragma once

#include "kodi/player/subtitles/DVDSubtitleParser.h"
#include "kodi/player/subtitles/SubtitlesAdapter.h"

#include <memory>

class CDVDSubtitleParserMicroDVD : public CDVDSubtitleParserText, private CSubtitlesAdapter
{
public:
  CDVDSubtitleParserMicroDVD(std::unique_ptr<CDVDSubtitleStream>&& stream,
                             const std::string& strFile);
  ~CDVDSubtitleParserMicroDVD() override = default;

  bool Open(CDVDStreamInfo& hints) override;

private:
  double m_framerate;
};
