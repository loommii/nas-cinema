// SPDX-License-Identifier: AGPL-3.0-or-later
// 对应 Kodi xbmc/ServiceBroker.cpp + settings/Settings.cpp 的最小实现，归类 c（重写）。

#include "kodi/platform/ServiceBroker.h"

#include "kodi/platform/KodiLog.h"

#include <windows.h>

#include <atomic>
#include <cstdlib>

namespace
{
std::atomic<IWindowSystem*> g_winSystem{nullptr};
CSettingsComponent g_settingsComponent;
CLogging g_logging;
CCPUInfo g_cpuInfo;
} // namespace

// ---------------------------------------------------------------- CSettings

int CSettings::GetInt(const std::string& id) const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  auto it = m_values.find(id);
  return it == m_values.end() ? 0 : std::atoi(it->second.c_str());
}

bool CSettings::GetBool(const std::string& id) const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  auto it = m_values.find(id);
  return it != m_values.end() && (it->second == "1" || it->second == "true");
}

float CSettings::GetFloat(const std::string& id) const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  auto it = m_values.find(id);
  return it == m_values.end() ? 0.0f : static_cast<float>(std::atof(it->second.c_str()));
}

std::string CSettings::GetString(const std::string& id) const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  auto it = m_values.find(id);
  return it == m_values.end() ? std::string() : it->second;
}

void CSettings::SetInt(const std::string& id, int value)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_values[id] = std::to_string(value);
}

void CSettings::SetBool(const std::string& id, bool value)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_values[id] = value ? "1" : "0";
}

void CSettings::SetFloat(const std::string& id, float value)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_values[id] = std::to_string(value);
}

void CSettings::SetString(const std::string& id, const std::string& value)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_values[id] = value;
}

// ---------------------------------------------------------------- CLogging

bool CLogging::IsLogLevelLogged(int logLevel) const
{
  return CLog::IsLogLevelLogged(logLevel);
}

bool CLogging::CanLogComponent(int /*component*/) const
{
  // 组件过滤不做：全部放行（Kodi 的 -v component:level 语法不移植）
  return true;
}

// ---------------------------------------------------------------- CCPUInfo

int CCPUInfo::GetCPUCount() const
{
  SYSTEM_INFO info = {};
  ::GetSystemInfo(&info);
  return static_cast<int>(info.dwNumberOfProcessors);
}

// ---------------------------------------------------------------- CServiceBroker

IWindowSystem* CServiceBroker::GetWinSystem()
{
  return g_winSystem.load(std::memory_order_acquire);
}

IWindowSystem* CServiceBroker::GetRenderSystem()
{
  // UWP 里窗口系统与渲染系统是同一个对象（Kodi 的 CWinSystemWin10DX 也兼 CGraphicContext 的宿主）
  return g_winSystem.load(std::memory_order_acquire);
}

CSettingsComponent* CServiceBroker::GetSettingsComponent()
{
  return &g_settingsComponent;
}

CLogging* CServiceBroker::GetLogging()
{
  return &g_logging;
}

CCPUInfo* CServiceBroker::GetCPUInfo()
{
  return &g_cpuInfo;
}

void CServiceBroker::Register(IWindowSystem* winSystem)
{
  g_winSystem.store(winSystem, std::memory_order_release);
}

void CServiceBroker::Unregister()
{
  g_winSystem.store(nullptr, std::memory_order_release);
}

bool CServiceBroker::IsRegistered()
{
  return g_winSystem.load(std::memory_order_acquire) != nullptr;
}
