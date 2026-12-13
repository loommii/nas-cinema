// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleParserSSA.h（a 类：原样复制）。
#pragma once

#include "kodi/player/subtitles/DVDSubtitleParser.h"
#include "kodi/player/subtitles/DVDSubtitlesLibass.h"

#include <memory>

class CDVDSubtitleParserSSA : public CDVDSubtitleParserText
{
public:
  CDVDSubtitleParserSSA(std::unique_ptr<CDVDSubtitleStream>&& pStream, const std::string& strFile);
  ~CDVDSubtitleParserSSA() override = default;

  bool Open(CDVDStreamInfo& hints) override;

private:
  std::shared_ptr<CDVDSubtitlesLibass> m_libass;
};
