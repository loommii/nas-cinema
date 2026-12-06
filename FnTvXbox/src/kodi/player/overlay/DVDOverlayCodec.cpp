// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayCodec.cpp（a 类：原样复制）。
#include "kodi/player/overlay/DVDOverlayCodec.h"

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/codec/DVDCodecs.h"

void CDVDOverlayCodec::GetAbsoluteTimes(double& starttime, double& stoptime, DemuxPacket* pkt)
{
  if (!pkt)
    return;

  double duration = 0.0;
  double pts = starttime;

  // we assume pts from packet is better than what
  // decoder gives us, only take duration
  // from decoder if available
  if (stoptime > starttime)
    duration = stoptime - starttime;
  else if (pkt->duration != DVD_NOPTS_VALUE)
    duration = pkt->duration;

  if (pkt->pts != DVD_NOPTS_VALUE)
    pts = pkt->pts;
  else if (pkt->dts != DVD_NOPTS_VALUE)
    pts = pkt->dts;

  starttime = pts;
  if (duration > 0)
    stoptime = pts + duration;
  else
    stoptime = 0;
}
