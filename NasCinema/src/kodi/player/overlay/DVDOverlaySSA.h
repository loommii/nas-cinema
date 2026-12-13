// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlaySSA.h（a 类：原样复制）。
//
// 与 CDVDOverlayText 的区别：文本 overlay 只是 libass 事件表的空壳句柄（文本由
// CSubtitlesAdapter 加进事件表）；SSA overlay 则由 CDVDSubtitlesLibass 直接持有整条
// ASS track，按内嵌/外挂文件里的原始样式渲染（NATIVE 路径）。
#pragma once

#include "kodi/player/overlay/DVDOverlayLibass.h"

#include <memory>

class CDVDOverlaySSA : public CDVDOverlayLibass
{
public:
  explicit CDVDOverlaySSA(const std::shared_ptr<CDVDSubtitlesLibass>& libass)
    : CDVDOverlayLibass(libass, DVDOVERLAY_TYPE_SSA)
  {
    replace = true;
  }

  ~CDVDOverlaySSA() override = default;

  std::shared_ptr<CDVDOverlay> Clone() override { return std::make_shared<CDVDOverlaySSA>(*this); }
};
