// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayText.h（a 类：原样复制）。
//
// 注意：Kodi 21.1 的文本 overlay 不含文本内容 —— 文本在 libass 的 ASS_Track 事件表里，
// 这个类只是给 overlay 容器一个可入队的句柄（见 SubtitlesAdapter::CreateOverlay 的注释）。
#pragma once

#include "kodi/player/overlay/DVDOverlayLibass.h"
#include "kodi/player/subtitles/DVDSubtitlesLibass.h"

#include <memory>

class CDVDOverlayText : public CDVDOverlayLibass
{
public:
  explicit CDVDOverlayText(const std::shared_ptr<CDVDSubtitlesLibass>& libass)
    : CDVDOverlayLibass(libass, DVDOVERLAY_TYPE_TEXT)
  {
    replace = true;
  }

  ~CDVDOverlayText() override = default;

  std::shared_ptr<CDVDOverlay> Clone() override { return std::make_shared<CDVDOverlayText>(*this); }

  void SetTextAlignEnabled(bool enable) override { m_enableTextAlign = enable; }
};
