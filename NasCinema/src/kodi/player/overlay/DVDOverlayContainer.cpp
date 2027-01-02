// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/DVDOverlayContainer.cpp（b 类：复制 + 补丁）。
// 22.0 对齐（#138 S5a）：ProcessAndAddOverlayIfValid 的 discMenu 隔离与排序、CleanUp 的 discMenu 判等、
// ClearSubtitles / GetSubtitleSize（std::ranges → std::find_if/count_if，项目是 C++17）。
//
// 剪裁：UpdateOverlayInfo 不移植（依赖 DVD 导航与 CDVDOverlaySpu，我们没有）。
#include "kodi/player/overlay/DVDOverlayContainer.h"

#include "kodi/player/overlay/DVDOverlay.h"

#include <algorithm>
#include <memory>
#include <mutex>

CDVDOverlayContainer::~CDVDOverlayContainer()
{
  Clear();
}

void CDVDOverlayContainer::ProcessAndAddOverlayIfValid(const std::shared_ptr<CDVDOverlay>& pOverlay)
{
  std::unique_lock<CCriticalSection> lock(*this);

  // 把还没结束的 overlay 截到新 overlay 的起点：同一时刻可能同时有多个 overlay
  // 排队，只在遇到新的起点时才停掉它们
  for (int i = m_overlays.size(); i > 0;)
  {
    i--;
    // 22.0：字幕与盘片菜单互不截断（菜单由输入流自己管理显示时长）
    if (m_overlays[i]->IsDiscMenu() != pOverlay->IsDiscMenu())
      continue;
    if (m_overlays[i]->iPTSStopTime)
    {
      if (!m_overlays[i]->replace)
        break;
      if (m_overlays[i]->iPTSStopTime <= pOverlay->iPTSStartTime)
        break;
    }

    if (m_overlays[i]->iPTSStartTime != pOverlay->iPTSStartTime)
      m_overlays[i]->iPTSStopTime = pOverlay->iPTSStartTime;
  }

  // Overlays are drawn in container order, and disc menus belong above subtitles
  // （22.0：字幕插入到第一个盘片菜单之前，没有菜单则追加到末尾）
  auto position = m_overlays.end();
  if (!pOverlay->IsDiscMenu())
    position = std::find_if(m_overlays.begin(), m_overlays.end(),
                            [](const std::shared_ptr<CDVDOverlay>& overlay) {
                              return overlay->IsDiscMenu();
                            });
  m_overlays.insert(position, pOverlay);
}

VecOverlays* CDVDOverlayContainer::GetOverlays()
{
  return &m_overlays;
}

VecOverlays::iterator CDVDOverlayContainer::Remove(VecOverlays::iterator itOverlay)
{
  std::unique_lock<CCriticalSection> lock(*this);
  return m_overlays.erase(itOverlay);
}

void CDVDOverlayContainer::CleanUp(double pts)
{
  std::unique_lock<CCriticalSection> lock(*this);

  auto it = m_overlays.begin();
  while (it != m_overlays.end())
  {
    const std::shared_ptr<CDVDOverlay>& pOverlay = *it;

    // forced overlay 不删（菜单用），由 clear 负责；
    // stoptime = 0 表示结束时间要用下一条的 starttime，所以也不能删
    if (!pOverlay->bForced && pOverlay->iPTSStopTime <= pts && pOverlay->iPTSStopTime != 0)
    {
      it = Remove(it);
      continue;
    }
    else if (pOverlay->bForced)
    {
      // 看有没有更新的替代
      auto it2 = it;
      bool bNewer = false;
      while (!bNewer && ++it2 != m_overlays.end())
      {
        const std::shared_ptr<CDVDOverlay>& pOverlay2 = *it2;
        // There can be multiple overlays queued at same start point.
        // Skip them to find a new start point.（22.0：只在同类之间比较，字幕与菜单互不顶替）
        if (pOverlay2->bForced && pOverlay2->IsDiscMenu() == pOverlay->IsDiscMenu() &&
            pOverlay2->iPTSStartTime <= pts)
          bNewer = true;
      }

      if (bNewer)
      {
        it = Remove(it);
        continue;
      }
    }
    ++it;
  }
}

void CDVDOverlayContainer::Flush()
{
  std::unique_lock<CCriticalSection> lock(*this);

  // 只清标记为 flushable 的 overlay
  m_overlays.erase(std::remove_if(m_overlays.begin(), m_overlays.end(),
                                  [](const std::shared_ptr<CDVDOverlay>& ov) {
                                    return ov->IsOverlayContainerFlushable();
                                  }),
                   m_overlays.end());
}

void CDVDOverlayContainer::Clear()
{
  std::unique_lock<CCriticalSection> lock(*this);
  m_overlays.clear();
}

void CDVDOverlayContainer::ClearSubtitles()
{
  std::unique_lock<CCriticalSection> lock(*this);
  m_overlays.erase(std::remove_if(m_overlays.begin(), m_overlays.end(),
                                  [](const std::shared_ptr<CDVDOverlay>& ov) {
                                    return !ov->IsDiscMenu();
                                  }),
                   m_overlays.end());
}

size_t CDVDOverlayContainer::GetSize()
{
  return m_overlays.size();
}

size_t CDVDOverlayContainer::GetSubtitleSize()
{
  std::unique_lock<CCriticalSection> lock(*this);
  return static_cast<size_t>(std::count_if(
      m_overlays.begin(), m_overlays.end(),
      [](const std::shared_ptr<CDVDOverlay>& ov) { return !ov->IsDiscMenu(); }));
}

bool CDVDOverlayContainer::ContainsOverlayType(DVDOverlayType type)
{
  bool result = false;

  std::unique_lock<CCriticalSection> lock(*this);

  auto it = m_overlays.begin();
  while (!result && it != m_overlays.end())
  {
    if ((*it)->IsOverlayType(type))
      result = true;
    ++it;
  }

  return result;
}
