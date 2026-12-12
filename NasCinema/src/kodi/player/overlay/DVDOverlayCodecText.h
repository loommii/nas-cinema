// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayCodecText.h（a 类：原样复制）。
#pragma once

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/player/overlay/DVDOverlayCodec.h"
#include "kodi/player/subtitles/SubtitlesAdapter.h"

#include <libavcodec/avcodec.h>

class CDVDOverlay;

class CDVDOverlayCodecText : public CDVDOverlayCodec, private CSubtitlesAdapter
{
public:
  CDVDOverlayCodecText();
  ~CDVDOverlayCodecText() override = default;
  bool Open(CDVDStreamInfo& hints, CDVDCodecOptions& options) override;
  OverlayMessage Decode(DemuxPacket* pPacket) override;
  void Reset() override;
  void Flush() override;
  std::shared_ptr<CDVDOverlay> GetOverlay() override;

  // Specialization of CSubtitlesAdapter
  void PostProcess(std::string& text) override;

private:
  std::shared_ptr<CDVDOverlay> m_pOverlay;
  CDVDStreamInfo m_hints;
  int m_prevSubId{-1};
  bool m_changePrevStopTime{false};
  AVCodecID m_codecId{AV_CODEC_ID_NONE};
};
