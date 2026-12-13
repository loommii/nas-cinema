// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayCodecSSA.cpp（b 类：复制 + 补丁）。
//
// 【与 Kodi 的偏离（全部）】
//  1. Kodi 在 GetOverlay 里读 CSettings 的 overrideStyles 决定是否强制 margin；我们没有
//     字幕设置系统，固定按默认 OverrideStyles::DISABLED 处理（等价 SetForcedMargins(true)）。
//  2. CServiceBroker / ServiceBroker 依赖删掉；日志走 CLog，锁走 CCriticalSection。
//  3. 含 Dialogue 行的包按行切开逐条送 libass：Kodi 用 StringUtils::Tokenize 切 "\r\n"，
//     我们的 StringUtils 有同语义实现（见 platform/StringUtils.h）。
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "kodi/player/overlay/DVDOverlayCodecSSA.h"

#include "kodi/codec/DVDCodecs.h"
#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/player/overlay/DVDOverlaySSA.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/StringUtils.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

CDVDOverlayCodecSSA::CDVDOverlayCodecSSA()
  : CDVDOverlayCodec("SSA Subtitle Decoder"),
    m_libass(std::make_shared<CDVDSubtitlesLibass>()),
    m_pOverlay(nullptr)
{
  m_order = 0;
  m_libass->Configure();
}

bool CDVDOverlayCodecSSA::Open(CDVDStreamInfo& hints, CDVDCodecOptions& /*options*/)
{
  if (hints.codec != AV_CODEC_ID_SSA && hints.codec != AV_CODEC_ID_ASS)
    return false;

  m_pOverlay.reset();

  // 内嵌 ASS 流的 extradata 就是 `[Script Info]/[V4+ Styles]/[Events]` 头块。
  if (!hints.extradata || hints.extradataSize <= 0)
  {
    CLog::Log(LOGERROR, "{} - ASS/SSA 流没有 extradata，无法建立 track", __FUNCTION__);
    return false;
  }
  return m_libass->DecodeHeader(reinterpret_cast<char*>(hints.extradata.get()),
                                hints.extradataSize);
}

OverlayMessage CDVDOverlayCodecSSA::Decode(DemuxPacket* pPacket)
{
  if (!pPacket)
    return OverlayMessage::OC_ERROR;

  double pts = pPacket->dts != DVD_NOPTS_VALUE ? pPacket->dts : pPacket->pts;
  // libass 只有毫秒精度
  pts = std::round(pts / 1000) * 1000;

  uint8_t* data = pPacket->pData;
  int size = pPacket->iSize;
  double duration = pPacket->duration;
  if (duration == DVD_NOPTS_VALUE)
    duration = 0.0;

  if (strncmp(reinterpret_cast<const char*>(data), "Dialogue:", 9) == 0)
  {
    int sh, sm, ss, sc, eh, em, es, ec;
    double beg, end;
    size_t pos;
    std::string line, line2;
    std::vector<std::string> lines;
    StringUtils::Tokenize(std::string(reinterpret_cast<const char*>(data), size), lines, "\r\n");
    for (size_t i = 0; i < lines.size(); i++)
    {
      line = lines[i];
      StringUtils::Trim(line);
      std::unique_ptr<char[]> layer(new char[line.length() + 1]);

      if (sscanf(line.c_str(), "%*[^:]:%[^,],%d:%d:%d%*c%d,%d:%d:%d%*c%d", layer.get(), &sh, &sm,
                 &ss, &sc, &eh, &em, &es, &ec) != 9)
        continue;

      end = 10000 * ((eh * 360000.0) + (em * 6000.0) + (es * 100.0) + ec);
      beg = 10000 * ((sh * 360000.0) + (sm * 6000.0) + (ss * 100.0) + sc);

      pos = line.find_first_of(',', 0);
      pos = line.find_first_of(',', pos + 1);
      pos = line.find_first_of(',', pos + 1);
      if (pos == std::string::npos)
        continue;

      line2 = StringUtils::Format("{},{},{}", m_order++, layer.get(), line.substr(pos + 1));

      m_libass->DecodeDemuxPkt(line2.c_str(), static_cast<int>(line2.length()), beg, end - beg);
    }
  }
  else
  {
    m_libass->DecodeDemuxPkt(reinterpret_cast<char*>(data), size, pts, duration);
  }

  return m_pOverlay ? OverlayMessage::OC_DONE : OverlayMessage::OC_OVERLAY;
}

void CDVDOverlayCodecSSA::Reset()
{
  Flush();
}

void CDVDOverlayCodecSSA::Flush()
{
  m_pOverlay.reset();
  m_order = 0;
}

std::shared_ptr<CDVDOverlay> CDVDOverlayCodecSSA::GetOverlay()
{
  if (m_pOverlay)
    return nullptr;
  m_pOverlay = std::make_shared<CDVDOverlaySSA>(m_libass);
  m_pOverlay->iPTSStartTime = 0;
  m_pOverlay->iPTSStopTime = DVD_NOPTS_VALUE;
  // 默认 OverrideStyles::DISABLED：margin 由样式/文件自己管（forced margins = true），
  // 与 Kodi 默认设置的行为一致（其默认值就是 DISABLED）。
  m_pOverlay->SetForcedMargins(true);
  return m_pOverlay;
}
