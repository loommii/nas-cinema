// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/DVDOverlayContainer.h/.cpp（b 类：复制 + 补丁）。
// 22.0 对齐（#138 S5a）：ClearSubtitles/GetSubtitleSize 与盘片菜单（disc menu）排序/清理语义。
//
// 剪裁：UpdateOverlayInfo（DVD 导航菜单的 forced SPU 更新）不移植 —— 我们没有 DVD 导航。
// 其余（ProcessAndAddOverlayIfValid 的去重语义、CleanUp 的按 pts 清理、Flush 的 flushable 标记）
// 与上游逐行一致：「同一时刻只显示一条字幕」的正确性就靠这些。
#pragma once

#include "kodi/contracts/Platform.h"
#include "kodi/player/overlay/DVDOverlay.h"

#include <memory>

class CDVDOverlayContainer : public CCriticalSection
{
public:
  virtual ~CDVDOverlayContainer();

  /*!
  * \brief Adds an overlay into the container by processing the existing overlay collection first
  */
  void ProcessAndAddOverlayIfValid(const std::shared_ptr<CDVDOverlay>& pPicture);

  VecOverlays* GetOverlays(); // get the first overlay in this fifo
  bool ContainsOverlayType(DVDOverlayType type);

  void Clear(); // clear the fifo and delete all overlays

  /*
   * \brief Delete all overlays except disc menus, which are not redrawn until they change.
   */
  void ClearSubtitles();

  /*
   * \brief Flush the overlays.
   */
  void Flush();

  void CleanUp(double pts); // validates all overlays against current pts
  size_t GetSize();
  size_t GetSubtitleSize(); // number of overlays that are not disc menus

private:
  VecOverlays::iterator Remove(VecOverlays::iterator itOverlay); // removes a specific overlay

  VecOverlays m_overlays;
};
