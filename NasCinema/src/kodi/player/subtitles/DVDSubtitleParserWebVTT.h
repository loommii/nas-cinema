// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/SubtitleParserWebVTT.h（b 类：复制 + 补丁）。
// 偏离清单见 webvtt/WebVTTHandler.h。
#pragma once

#include "kodi/player/subtitles/DVDSubtitleParser.h"
#include "kodi/player/subtitles/SubtitlesAdapter.h"

#include <memory>
#include <string>

class CDVDSubtitleParserWebVTT : public CDVDSubtitleParserText, private CSubtitlesAdapter
{
public:
  CDVDSubtitleParserWebVTT(std::unique_ptr<CDVDSubtitleStream>&& pStream,
                           const std::string& strFile);
  ~CDVDSubtitleParserWebVTT() = default;

  bool Open(CDVDStreamInfo& hints) override;
};
