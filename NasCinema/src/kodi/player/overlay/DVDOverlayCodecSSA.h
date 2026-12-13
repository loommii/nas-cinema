// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayCodecSSA.h（a 类：原样复制）。
//
// 内嵌 ASS/SSA 流（AV_CODEC_ID_ASS / AV_CODEC_ID_SSA）的解码器：
// Open 用流的 extradata 建 ASS track（DecodeHeader），每个包走 DecodeDemuxPkt 进事件表，
// 产出一个持有整条 track 的 CDVDOverlaySSA —— 由 libass 按片源自带样式渲染（NATIVE）。
#pragma once

#include "kodi/player/overlay/DVDOverlayCodec.h"
#include "kodi/player/subtitles/DVDSubtitlesLibass.h"

#include <memory>

class CDVDOverlaySSA;

class CDVDOverlayCodecSSA : public CDVDOverlayCodec
{
public:
  CDVDOverlayCodecSSA();
  ~CDVDOverlayCodecSSA() override = default;
  bool Open(CDVDStreamInfo& hints, CDVDCodecOptions& options) override;
  OverlayMessage Decode(DemuxPacket* pPacket) override;
  void Reset() override;
  void Flush() override;
  std::shared_ptr<CDVDOverlay> GetOverlay() override;

private:
  std::shared_ptr<CDVDSubtitlesLibass> m_libass;
  std::shared_ptr<CDVDOverlaySSA> m_pOverlay;
  int m_order;
};
