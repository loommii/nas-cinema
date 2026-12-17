// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDCodecs/Overlay/OverlayCodecWebVTT.h（b 类：复制 + 补丁）。
//
// 剪裁：WebVTTISOHandler（fMP4 封装）不移植。调用方只走「文本 WebVTT」两条路：
//   · HLS 的内嵌字幕流（AV_CODEC_ID_WEBVTT，文本行包）；
//   · 外挂 .vtt 文件（CDVDSubtitleParserWebVTT）。
#pragma once

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/player/overlay/DVDOverlayCodec.h"
#include "kodi/player/subtitles/SubtitlesAdapter.h"
#include "kodi/player/subtitles/webvtt/WebVTTHandler.h"

#include <memory>
#include <string>
#include <vector>

class CDVDOverlay;

class COverlayCodecWebVTT : public CDVDOverlayCodec, private CSubtitlesAdapter
{
public:
  COverlayCodecWebVTT();
  ~COverlayCodecWebVTT() override = default;
  bool Open(CDVDStreamInfo& hints, CDVDCodecOptions& options) override;
  OverlayMessage Decode(DemuxPacket* pPacket) override;
  // 直接解码一段完整的 .vtt 文本（HLS 字幕旁路用，不走 DemuxPacket）。
  // periodStartUs：时间轴基准（同 SetPeriodStart 的语义，0 表示不偏移）。
  // containerStartUs / mediaRefRawUs：X-TIMESTAMP-MAP 的 33 位时钟展开参照与容器起点
  // 偏移（微秒；mediaRefRawUs < 0 表示不启用这两步对齐，保持上游语义）。
  // 返回 true = 文本被接受并已写入 libass 事件表（空分片/无 cue 也返回 true）。
  bool DecodeText(const std::string& text, double periodStartUs = 0.0,
                  double containerStartUs = 0.0, double mediaRefRawUs = -1.0);
  void Reset() override;
  void Flush() override;
  std::shared_ptr<CDVDOverlay> GetOverlay() override;

private:
  // Decode / DecodeText 共用的「文本 → libass 事件表」步骤。
  void DecodeLines(const std::string& payload);

  std::shared_ptr<CDVDOverlay> m_pOverlay;
  CWebVTTHandler m_webvttHandler;
  bool m_allowFlush{true};
  bool m_isDataPacket{false};
};
