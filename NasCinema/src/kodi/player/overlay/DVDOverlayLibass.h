// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayLibass.h（a 类：原样复制）。
//
// 单独拆出来的原因：Kodi 21.1 的 CDVDOverlayText 继承它（文本内容在 libass 事件表里，
// overlay 只持句柄）。SubtitlesAdapter 与 ASS 渲染都要用。
#pragma once

#include "kodi/player/overlay/DVDOverlay.h"
#include "kodi/player/subtitles/DVDSubtitlesLibass.h"

#include <memory>

class CDVDOverlayLibass : public CDVDOverlay
{
public:
  explicit CDVDOverlayLibass(const std::shared_ptr<CDVDSubtitlesLibass>& libass,
                             DVDOverlayType type)
    : CDVDOverlay(type), m_libass(libass)
  {
  }

  CDVDOverlayLibass(const CDVDOverlayLibass& src) : CDVDOverlay(src), m_libass(src.m_libass) {}

  ~CDVDOverlayLibass() override = default;

  /*!
  \brief Getter for Libass handler
  \return The Libass handler.
  */
  std::shared_ptr<CDVDSubtitlesLibass> GetLibassHandler() const { return m_libass; }

private:
  std::shared_ptr<CDVDSubtitlesLibass> m_libass;
};
