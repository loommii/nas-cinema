// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleLineCollection.h/.cpp（a/b 类）。
//
// 剪裁：保留链表语义（Add/Sort/Get/Reset/Clear），它是「按时间顺序取字幕行」的游标机。
// 用 vector + 下标代替裸链表更安全，但游标语义必须一致（Get 每次前进一条），
// 所以这里保留 m_pCurrent 的等价物（m_index）。
#pragma once

#include "kodi/player/overlay/DVDOverlay.h"

#include <memory>
#include <vector>

class CDVDSubtitleLineCollection
{
public:
  CDVDSubtitleLineCollection() = default;
  virtual ~CDVDSubtitleLineCollection() = default;

  void Add(std::shared_ptr<CDVDOverlay> pSubtitle);
  void Sort();

  std::shared_ptr<CDVDOverlay> Get(double iPts = 0LL); // get the first overlay in this fifo

  void Reset();
  void Remove();
  void Clear();
  int GetSize() { return static_cast<int>(m_overlays.size()); }

private:
  std::vector<std::shared_ptr<CDVDOverlay>> m_overlays;
  size_t m_index{0};
};
