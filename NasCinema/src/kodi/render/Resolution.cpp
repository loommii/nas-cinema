// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）windowing/Resolution.cpp:71-402。
//
// 补丁（三处，都是契约里没有对应成员，语义不变）：
//   1. CServiceBroker::GetSettingsComponent()->GetSettings()->GetList(...) → GetString + 按行切
//      （我们的 CSettings 只存字符串，白名单是每行一个模式串）
//   2. GetGfxContext().GetAllowedResolutions(...) → 直接遍历 CDisplaySettings 的分辨率表
//      （Kodi 的实现也就是把这个表原样返回）
//   3. 日志用 CLog::LogF 的 {} 占位符

#include "Resolution.h"

#include "DisplaySettings.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/MathUtils.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/platform/StringUtils.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace
{
std::vector<std::string> GetWhitelist()
{
  std::vector<std::string> list;
  auto* component = CServiceBroker::GetSettingsComponent();
  if (!component)
    return list;

  const std::string raw = component->GetSettings()->GetString(CSettings::SETTING_VIDEOSCREEN_WHITELIST);
  size_t start = 0;
  while (start < raw.size())
  {
    size_t end = raw.find('\n', start);
    if (end == std::string::npos)
      end = raw.size();
    std::string item = raw.substr(start, end - start);
    if (!item.empty())
      list.push_back(item);
    start = end + 1;
  }
  return list;
}

RESOLUTION_INFO GetResInfo(RESOLUTION res)
{
  return CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo(res);
}

bool GetBoolSetting(const char* id)
{
  auto* component = CServiceBroker::GetSettingsComponent();
  return component ? component->GetSettings()->GetBool(id) : false;
}

// 22.0：允许硬解 surface 按 codec 块对齐/GPU 要求补齐（高度容差 32px，如 1080→1088、2160→2176）
// 以及编码器裁剪（最多 2%，如 3840→3832）。21.1 只允许精确相等或 +8。
bool MatchesMode(int width, int height, const RESOLUTION_INFO& info)
{
  const auto withinTolerance = [](int v, int screen, int pad)
  { return v <= screen + pad && v >= screen * 0.98; };

  return (withinTolerance(height, info.iScreenHeight, 32) && width <= info.iScreenWidth + 8) ||
         (withinTolerance(width, info.iScreenWidth, 8) && height <= info.iScreenHeight + 32);
}
} // namespace

RESOLUTION CResolutionUtils::ChooseBestResolution(float fps, int width, int height, bool is3D)
{
  RESOLUTION res = CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution();
  float weight = 0.0f;

  if (!FindResolutionFromOverride(fps, width, is3D, res, weight, false))
  {
    if (!FindResolutionFromOverride(fps, width, is3D, res, weight, true))
      FindResolutionFromWhitelist(fps, width, height, is3D, res);
  }

  // 这一行的格式是跟 kodi.log 逐行 diff 的基准之一，别改。
  CLog::Log(LOGINFO, "Display resolution ADJUST : %s (%d) (weight: %.3f)",
            GetResInfo(res).strMode.c_str(), static_cast<int>(res), weight);
  return res;
}

bool CResolutionUtils::HasWhitelist()
{
  return !GetWhitelist().empty();
}

void CResolutionUtils::FindResolutionFromWhitelist(float fps, int width, int height, bool is3D,
                                                   RESOLUTION& resolution)
{
  RESOLUTION_INFO curr = GetResInfo(resolution);
  CLog::Log(LOGINFO, "[WHITELIST] Searching the whitelist for: width: %d, height: %d, fps: %.3f, 3D: %s",
            width, height, fps, is3D ? "true" : "false");

  std::vector<std::string> indexList = GetWhitelist();
  const bool noWhiteList = indexList.empty();

  if (noWhiteList)
  {
    CLog::Log(LOGDEBUG, "[WHITELIST] Using the default whitelist because the user whitelist is empty");
    // 默认白名单 = 引擎报告的所有分辨率里「不小于当前尺寸」且非半帧率的那些
    for (int i = RES_DESKTOP; i < static_cast<int>(CDisplaySettings::GetInstance().ResolutionInfoSize()); i++)
    {
      const RESOLUTION_INFO info = GetResInfo(static_cast<RESOLUTION>(i));
      if (info.iScreenHeight >= curr.iScreenHeight && info.iScreenWidth >= curr.iScreenWidth &&
          (info.dwFlags & D3DPRESENTFLAG_MODEMASK) == (curr.dwFlags & D3DPRESENTFLAG_MODEMASK))
      {
        // 半帧率（25/29.97）不进默认白名单：起播会来回切两次（Kodi 原注）。
        if ((info.fRefreshRate > 30) || MathUtils::FloatEquals(info.fRefreshRate, 24.0f, 0.1f))
          indexList.push_back(info.strMode);
      }
    }
  }

  unsigned int penalty = std::numeric_limits<unsigned int>::max();
  bool found = false;

  auto matchExact = [&](float wantFps, const char* what) {
    for (const auto& mode : indexList)
    {
      const RESOLUTION i = CDisplaySettings::GetInstance().GetResFromString(mode);
      if (i == RES_INVALID)
        continue;
      const RESOLUTION_INFO info = GetResInfo(i);

      // 22.0：MatchesMode（含 32px 高度补齐容差与 2% 裁剪容差）
      if (MatchesMode(width, height, info) &&
          (info.dwFlags & D3DPRESENTFLAG_MODEMASK) == (curr.dwFlags & D3DPRESENTFLAG_MODEMASK) &&
          MathUtils::FloatEquals(info.fRefreshRate, wantFps, 0.01f))
      {
        CLog::Log(LOGDEBUG, "[WHITELIST] Matched an exact resolution with %s %s (%d)", what,
                  info.strMode.c_str(), static_cast<int>(i));
        const unsigned int pen = std::abs(info.iScreenHeight - height) + std::abs(info.iScreenWidth - width);
        if (pen < penalty)
        {
          resolution = i;
          found = true;
          penalty = pen;
        }
      }
    }
  };

  CLog::Log(LOGDEBUG, "[WHITELIST] Searching for an exact resolution with an exact refresh rate");
  matchExact(fps, "an exact refresh rate");
  if (!found)
    CLog::Log(LOGDEBUG, "[WHITELIST] No match for an exact resolution with an exact refresh rate");

  if (noWhiteList || GetBoolSetting(SETTING_VIDEOSCREEN_WHITELIST_DOUBLEREFRESHRATE))
  {
    CLog::Log(LOGDEBUG, "[WHITELIST] Searching for an exact resolution with double the refresh rate");
    matchExact(fps * 2, "double the refresh rate");
    if (found)
      return;
    CLog::Log(LOGDEBUG, "[WHITELIST] No match for an exact resolution with double the refresh rate");
  }
  else if (found)
    return;

  if (noWhiteList || GetBoolSetting(SETTING_VIDEOSCREEN_WHITELIST_PULLDOWN))
  {
    CLog::Log(LOGDEBUG, "[WHITELIST] Searching for an exact resolution with a 3:2 pulldown refresh rate");
    matchExact(fps * 2.5f, "a 3:2 pulldown refresh rate");
    if (found)
      return;
    CLog::Log(LOGDEBUG, "[WHITELIST] No match for a resolution with a 3:2 pulldown refresh rate");
  }

  CLog::Log(LOGDEBUG, "[WHITELIST] Searching for a desktop resolution with an exact refresh rate");

  const RESOLUTION_INFO desktop_info = GetResInfo(CDisplaySettings::GetInstance().GetCurrentResolution());

  auto matchDesktop = [&](float wantFps, const char* what) -> bool {
    for (const auto& mode : indexList)
    {
      const RESOLUTION i = CDisplaySettings::GetInstance().GetResFromString(mode);
      if (i == RES_INVALID)
        continue;
      const RESOLUTION_INFO info = GetResInfo(i);
      if (info.iScreenWidth == desktop_info.iScreenWidth &&
          (info.dwFlags & D3DPRESENTFLAG_MODEMASK) == (desktop_info.dwFlags & D3DPRESENTFLAG_MODEMASK) &&
          MathUtils::FloatEquals(info.fRefreshRate, wantFps, 0.01f))
      {
        CLog::Log(LOGDEBUG, "[WHITELIST] Matched a desktop resolution with %s %s (%d)", what,
                  info.strMode.c_str(), static_cast<int>(i));
        resolution = i;
        return true;
      }
    }
    return false;
  };

  if (matchDesktop(fps, "an exact refresh rate"))
    return;
  CLog::Log(LOGDEBUG, "[WHITELIST] No match for a desktop resolution with an exact refresh rate");

  if (noWhiteList || GetBoolSetting(SETTING_VIDEOSCREEN_WHITELIST_DOUBLEREFRESHRATE))
  {
    CLog::Log(LOGDEBUG, "[WHITELIST] Searching for a desktop resolution with double the refresh rate");
    if (matchDesktop(fps * 2, "double the refresh rate"))
      return;
    CLog::Log(LOGDEBUG, "[WHITELIST] No match for a desktop resolution with double the refresh rate");
  }

  if (noWhiteList || GetBoolSetting(SETTING_VIDEOSCREEN_WHITELIST_PULLDOWN))
  {
    CLog::Log(LOGDEBUG, "[WHITELIST] Searching for a desktop resolution with a 3:2 pulldown refresh rate");
    if (matchDesktop(fps * 2.5f, "a 3:2 pulldown refresh rate"))
      return;
    CLog::Log(LOGDEBUG, "[WHITELIST] No match for a desktop resolution with a 3:2 pulldown refresh rate");
  }

  CLog::Log(LOGDEBUG, "[WHITELIST] No resolution matched");
}

bool CResolutionUtils::FindResolutionFromOverride(float fps, int width, bool is3D,
                                                 RESOLUTION& resolution, float& weight,
                                                 bool fallback)
{
  auto* component = CServiceBroker::GetSettingsComponent();
  if (!component)
    return false;
  auto& overrides = component->GetAdvancedSettings()->m_videoAdjustRefreshOverrides;
  if (overrides.empty())
    return false;

  RESOLUTION_INFO curr = GetResInfo(resolution);

  for (size_t i = 0; i < overrides.size(); i++)
  {
    auto& entry = overrides[i];
    if (entry.fallback != fallback)
      continue;
    if (!fallback && (fps < entry.fpsmin || fps > entry.fpsmax))
      continue;

    for (int j = RES_DESKTOP; j < static_cast<int>(CDisplaySettings::GetInstance().ResolutionInfoSize()); j++)
    {
      const RESOLUTION_INFO info = GetResInfo(static_cast<RESOLUTION>(j));
      if (info.iScreenWidth == curr.iScreenWidth && info.iScreenHeight == curr.iScreenHeight &&
          (info.dwFlags & D3DPRESENTFLAG_MODEMASK) == (curr.dwFlags & D3DPRESENTFLAG_MODEMASK))
      {
        if (info.fRefreshRate <= entry.refreshmax && info.fRefreshRate >= entry.refreshmin)
        {
          resolution = static_cast<RESOLUTION>(j);
          CLog::Log(LOGDEBUG, "Found Resolution %s (%d) from %s of fps %.3f", info.strMode.c_str(), j,
                    fallback ? "fallback" : "override", fps);
          weight = RefreshWeight(info.fRefreshRate, fps);
          return true;
        }
      }
    }
  }
  return false;
}

float CResolutionUtils::RefreshWeight(float refresh, float fps)
{
  if (fps <= 0.0f)
    return 0.0f;

  const float div = refresh / fps;
  const int round = MathUtils::round_int(static_cast<double>(div));

  float weight = 0.0f;
  if (round < 1)
    weight = (fps - refresh) / fps;
  else
    weight = std::fabs(div / round - 1.0f);

  // 高刷要惩罚（30fps 内容在 60Hz 比 120Hz 好）；只在 >60Hz 时惩罚，避免 30i 切两次
  if (refresh > 60 && round > 1)
    weight += round / 10000.0f;

  return weight;
}
