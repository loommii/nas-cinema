// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）settings/DisplaySettings.cpp 的播放子集。

#include "DisplaySettings.h"

#include "kodi/platform/Format.h"

#include <cmath>

namespace
{
std::string MakeModeString(const std::string& output, int width, int height, float refresh, bool interlaced)
{
  // 格式与 Kodi 完全一致（windowing/WinSystem.cpp 的 UpdateDesktopResolution）：
  // 逐行 diff kodi.log 时靠这一列对齐。
  std::string str;
  KodiCompat::FormatInto(str, interlaced ? "{}: {}x{}i @ {:.2f}Hz" : "{}: {}x{} @ {:.2f}Hz", output,
                         width, height, refresh);
  return str;
}
} // namespace

RESOLUTION_INFO MakeResolutionInfo(int width,
                                   int height,
                                   int screenWidth,
                                   int screenHeight,
                                   float refreshRate,
                                   bool interlaced,
                                   bool fullScreen)
{
  RESOLUTION_INFO res;
  res.iWidth = width;
  res.iHeight = height;
  res.iScreenWidth = screenWidth ? screenWidth : width;
  res.iScreenHeight = screenHeight ? screenHeight : height;
  res.bFullScreen = fullScreen;
  res.fRefreshRate = refreshRate;
  res.fPixelRatio = 1.0f;
  res.dwFlags = interlaced ? D3DPRESENTFLAG_INTERLACED : D3DPRESENTFLAG_PROGRESSIVE;
  res.iSubtitles = res.iHeight;
  res.strMode = MakeModeString("Default", width, height, refreshRate, interlaced);
  // Overscan 必须显式填成「无裁切」：SetViewMode 用它算 screenWidth/screenHeight，
  // 留着 0 会让 zoomAmount 变成 inf、CalcDestRect 算出 NaN（Kodi 由 ResetOverscan 负责）。
  res.Overscan.left = 0;
  res.Overscan.top = 0;
  res.Overscan.right = res.iWidth;
  res.Overscan.bottom = res.iHeight;
  return res;
}

CDisplaySettings::CDisplaySettings()
{
  // 未初始化分辨率表时也要能算几何：给一个 1920x1080p60 的兜底，
  // 免得 CalcDestRect 拿到 iWidth=0 直接算成空矩形。
  m_windowInfo = MakeResolutionInfo(1920, 1080, 0, 0, 60.0f, false, false);
  m_desktopInfo = MakeResolutionInfo(1920, 1080, 0, 0, 60.0f, false, true);
}

CDisplaySettings& CDisplaySettings::GetInstance()
{
  static CDisplaySettings instance;
  return instance;
}

void CDisplaySettings::ClearCustomResolutions()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_customResolutions.clear();
}

RESOLUTION CDisplaySettings::AddResolution(const RESOLUTION_INFO& res)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_customResolutions.push_back(res);
  return static_cast<RESOLUTION>(RES_CUSTOM + static_cast<int>(m_customResolutions.size()) - 1);
}

size_t CDisplaySettings::ResolutionInfoSize() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return static_cast<size_t>(RES_CUSTOM) + m_customResolutions.size();
}

bool CDisplaySettings::HasResolution(RESOLUTION res) const
{
  if (res < 0)
    return false;
  return static_cast<size_t>(res) < ResolutionInfoSize();
}

RESOLUTION_INFO CDisplaySettings::GetResolutionInfo(RESOLUTION res) const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (res == RES_WINDOW)
    return m_windowInfo;
  if (res == RES_DESKTOP)
    return m_desktopInfo;
  const int idx = static_cast<int>(res) - static_cast<int>(RES_CUSTOM);
  if (idx >= 0 && static_cast<size_t>(idx) < m_customResolutions.size())
    return m_customResolutions[idx];
  // 越界时返回桌面模式：几何算错也要算出一个有效矩形，不能返回全零
  return m_desktopInfo;
}

bool CDisplaySettings::SetResolutionInfo(RESOLUTION res, const RESOLUTION_INFO& info)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (res == RES_WINDOW)
  {
    m_windowInfo = info;
    return true;
  }
  if (res == RES_DESKTOP)
  {
    m_desktopInfo = info;
    return true;
  }
  const int idx = static_cast<int>(res) - static_cast<int>(RES_CUSTOM);
  if (idx >= 0 && static_cast<size_t>(idx) < m_customResolutions.size())
  {
    m_customResolutions[idx] = info;
    return true;
  }
  return false;
}

void CDisplaySettings::SetDesktopResolution(const RESOLUTION_INFO& info)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_desktopInfo = info;
}

std::string CDisplaySettings::GetStringFromRes(RESOLUTION res) const
{
  return GetResolutionInfo(res).strMode;
}

RESOLUTION CDisplaySettings::GetResFromString(const std::string& str) const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_desktopInfo.strMode == str)
    return RES_DESKTOP;
  if (m_windowInfo.strMode == str)
    return RES_WINDOW;
  for (size_t i = 0; i < m_customResolutions.size(); i++)
  {
    if (m_customResolutions[i].strMode == str)
      return static_cast<RESOLUTION>(RES_CUSTOM + static_cast<int>(i));
  }
  return RES_INVALID;
}
