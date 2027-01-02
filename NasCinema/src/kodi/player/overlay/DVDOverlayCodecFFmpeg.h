// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayCodecFFmpeg.h（a 类：原样复制）。
// 22.0 对齐（#138 S5a）：未移植立体拆分用的 m_pendingOverlay/m_loggedStereoSplit（本项目无 WinSystem/3D）。
//
// 图像类字幕（PGS / DVD / DVB）走 ffmpeg 的 subtitle 解码器：ffmpeg 解出 AVSubtitle
// （调色板 + 索引位图），这里转成 CDVDOverlayImage 交给渲染器合成。文本类不走这条
// （CDVDOverlayCodecText / CDVDOverlayCodecSSA）。
#pragma once

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/player/overlay/DVDOverlayCodec.h"

#include <libavcodec/avcodec.h>

#include <memory>

class CDVDOverlayCodecFFmpeg : public CDVDOverlayCodec
{
public:
  CDVDOverlayCodecFFmpeg();
  ~CDVDOverlayCodecFFmpeg() override;
  bool Open(CDVDStreamInfo& hints, CDVDCodecOptions& options) override;
  OverlayMessage Decode(DemuxPacket* pPacket) override;
  void Reset() override;
  void Flush() override;
  std::shared_ptr<CDVDOverlay> GetOverlay() override;

private:
  AVCodecContext* m_pCodecContext;
  AVSubtitle m_Subtitle;
  int m_SubtitleIndex;
  double m_StartTime;
  double m_StopTime;

  int m_width;
  int m_height;
};
