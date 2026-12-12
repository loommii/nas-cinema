// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleLineCollection.cpp（b 类）。
// 用 vector + 下标实现，游标语义与 Kodi 的链表一致（Get 取当前条并前进）。
#include "kodi/player/subtitles/DVDSubtitleLineCollection.h"

#include <algorithm>
#include <utility>

void CDVDSubtitleLineCollection::Add(std::shared_ptr<CDVDOverlay> pSubtitle)
{
  m_overlays.push_back(std::move(pSubtitle));
}

void CDVDSubtitleLineCollection::Sort()
{
  std::stable_sort(m_overlays.begin(), m_overlays.end(),
                   [](const std::shared_ptr<CDVDOverlay>& a, const std::shared_ptr<CDVDOverlay>& b) {
                     return a->iPTSStartTime < b->iPTSStartTime;
                   });
}

std::shared_ptr<CDVDOverlay> CDVDSubtitleLineCollection::Get(double iPts)
{
  std::shared_ptr<CDVDOverlay> pOverlay;

  while (m_index < m_overlays.size() && m_overlays[m_index]->iPTSStopTime < iPts)
    ++m_index;

  if (m_index < m_overlays.size())
  {
    pOverlay = m_overlays[m_index];
    // advance to the next overlay
    ++m_index;
  }
  return pOverlay;
}

void CDVDSubtitleLineCollection::Reset()
{
  m_index = 0;
}

void CDVDSubtitleLineCollection::Remove()
{
  if (m_index > 0 && m_index <= m_overlays.size())
    m_overlays.erase(m_overlays.begin());
}

void CDVDSubtitleLineCollection::Clear()
{
  m_overlays.clear();
  m_index = 0;
}
