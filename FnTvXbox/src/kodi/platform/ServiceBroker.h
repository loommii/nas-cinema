// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// 对应 Kodi xbmc/ServiceBroker.{h,cpp} + settings/Settings*.h 的最小替身，归类 c（重写）。
//
// Kodi 的 CServiceBroker 管着 30 多个全局服务（GUI、窗口、PVR、AddonMgr…）。播放层只用到其中
// 五个：窗口系统、设置、日志、CPU 信息、渲染系统。这里用「一个注册点 + 静态访问器」替代，
// 目的是让移植文件保持原样调用 `CServiceBroker::GetXxx()`，一行都不用改。
//
// 用法（App 启动时）：
//     CServiceBroker::Register(pWinSystem);   // Unregister 在退出时
// 之后被移植的 Kodi 代码照旧写 `CServiceBroker::GetWinSystem()->GetGfxContext()`。

#include "kodi/contracts/Platform.h"
#include "kodi/contracts/VideoRenderer.h"

#include <map>
#include <mutex>
#include <string>
#include <vector>

// 对应 xbmc/settings/Settings.h 的 SETTING_* 常量（只列播放逻辑读的那几个）。
class CSettings
{
public:
  static constexpr const char* SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE =
      "videoplayer.adjustrefreshrate";
  static constexpr const char* SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK =
      "videoplayer.usedisplayasclock";
  static constexpr const char* SETTING_VIDEOPLAYER_ERRORINASPECT = "videoplayer.errorinaspect";
  static constexpr const char* SETTING_VIDEOPLAYER_STRETCH43 = "videoplayer.stretch43";
  static constexpr const char* SETTING_VIDEOPLAYER_RENDERMETHOD = "videoplayer.rendermethod";
  static constexpr const char* SETTING_VIDEOSCREEN_WHITELIST = "videoscreen.whitelist";
  static constexpr const char* SETTING_VIDEOSCREEN_10BITSURFACES = "videoscreen.10bitsurfaces";

  int GetInt(const std::string& id) const;
  bool GetBool(const std::string& id) const;
  float GetFloat(const std::string& id) const;
  std::string GetString(const std::string& id) const;

  void SetInt(const std::string& id, int value);
  void SetBool(const std::string& id, bool value);
  void SetFloat(const std::string& id, float value);
  void SetString(const std::string& id, const std::string& value);

private:
  mutable std::mutex m_mutex;
  std::map<std::string, std::string> m_values;
};

// 对应 xbmc/settings/AdvancedSettings.h 的播放相关项（按需扩充：目前只列会被读到的）。
class CAdvancedSettings
{
public:
  struct RefreshOverride
  {
    float fpsmin{0.0f};
    float fpsmax{0.0f};
    float refreshmin{0.0f};
    float refreshmax{0.0f};
    float delay{0.0f};
    bool fallback{false};
  };

  int m_iSkipLoopFilter{0};                        // DVDVideoCodecFFmpeg.cpp:416
  std::vector<RefreshOverride> m_videoAdjustRefreshOverrides; // Resolution.cpp:328

  // RenderManager.cpp:887-888；没有 advancedsettings 时返回 0
  double GetLatencyTweak(double /*fps*/) const { return 0.0; }
};

// 对应 xbmc/settings/SettingsComponent.h（只保留播放需要的访问器）
class CSettingsComponent
{
public:
  CSettings* GetSettings() { return &m_settings; }
  CAdvancedSettings* GetAdvancedSettings() { return &m_advancedSettings; }

private:
  CSettings m_settings;
  CAdvancedSettings m_advancedSettings;
};

// 对应 xbmc/utils/log.h 的 CLog 之上的 Logging 服务（RendererDXVA.cpp:124/137 用它判级别）
class CLogging
{
public:
  bool IsLogLevelLogged(int logLevel) const;
  bool CanLogComponent(int component) const;
};

// 对应 xbmc/utils/CPUInfo.h（DXVA.cpp:1367 用它算 refs）
class CCPUInfo
{
public:
  int GetCPUCount() const;
};

// 对应 xbmc/ServiceBroker.h
class CServiceBroker
{
public:
  static IWindowSystem* GetWinSystem();
  static IWindowSystem* GetRenderSystem();
  static CSettingsComponent* GetSettingsComponent();
  static CLogging* GetLogging();
  static CCPUInfo* GetCPUInfo();

  // App 启动/退出时调用；未注册时访问器返回 nullptr（调用方必须判空）
  static void Register(IWindowSystem* winSystem);
  static void Unregister();
  static bool IsRegistered();
};
