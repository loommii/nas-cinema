// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）settings/DisplaySettings.{h,cpp} 的播放子集。
// 归类 c（重写）：Kodi 的原类同时管界面校准、立体、HDR 设置项与对话框，
// 播放几何真正读的只有「像素比 / 缩放 / 垂直位移 / 非线性拉伸」四个量和分辨率表。
#pragma once

// 分辨率表的存在理由：BaseRenderer::SetViewMode 与 Resolution::ChooseBestResolution
// 都要按「模式字符串 ↔ RESOLUTION」查表（Kodi 用 CDisplaySettings::GetStringFromRes）。
// 契约里的 RESOLUTION 是固定枚举，动态模式从 RES_CUSTOM 起按序号排（与 Kodi 一致，
// Kodi 也是隐式转整型当索引用）。
//
// 分辨率表由窗口系统在 UpdateResolutions() 里填（WinSystem.cpp），播放层只读；
// RES_WINDOW / RES_DESKTOP 两个固定项由 SetDesktopResolution 维护。

#include "kodi/contracts/PlaybackTypes.h"

#include <map>
#include <mutex>
#include <string>
#include <vector>

// windowing/Resolution.h 的模式标志位（BaseRenderer/Resolution 的白名单比较都按它筛）
#define D3DPRESENTFLAG_INTERLACED 0x00000002
#define D3DPRESENTFLAG_PROGRESSIVE 0x00000004
#define D3DPRESENTFLAG_MODEMASK 0x00000006

class CDisplaySettings
{
public:
  static CDisplaySettings& GetInstance();

  CDisplaySettings(const CDisplaySettings&) = delete;
  CDisplaySettings& operator=(const CDisplaySettings&) = delete;

  // --- 视图模式的输出量（BaseRenderer::SetViewMode 写，ManageRenderArea 读）
  float GetPixelRatio() const { return m_pixelRatio; }
  void SetPixelRatio(float ratio) { m_pixelRatio = ratio; }
  float GetZoomAmount() const { return m_zoomAmount; }
  void SetZoomAmount(float zoom) { m_zoomAmount = zoom; }
  float GetVerticalShift() const { return m_verticalShift; }
  void SetVerticalShift(float shift) { m_verticalShift = shift; }
  bool IsNonLinearStretched() const { return m_nonLinearStretch; }
  void SetNonLinearStretched(bool stretch) { m_nonLinearStretch = stretch; }

  // --- 分辨率表
  void ClearCustomResolutions();
  // 追加一个模式，返回它的 RESOLUTION 值（从 RES_CUSTOM 起）
  RESOLUTION AddResolution(const RESOLUTION_INFO& res);
  size_t ResolutionInfoSize() const;
  bool HasResolution(RESOLUTION res) const;

  RESOLUTION_INFO GetResolutionInfo(RESOLUTION res) const;
  bool SetResolutionInfo(RESOLUTION res, const RESOLUTION_INFO& info);

  RESOLUTION GetCurrentResolution() const { return m_currentResolution; }
  void SetCurrentResolution(RESOLUTION res) { m_currentResolution = res; }

  RESOLUTION GetDesktopResolution() const { return RES_DESKTOP; }
  void SetDesktopResolution(const RESOLUTION_INFO& info);

  // "2560x1440 @ 59.94Hz" ↔ RESOLUTION。字符串格式必须与 Kodi 相同：
  // 白名单匹配靠它，日志里也靠它跟 Kodi 的 kodi.log 对行。
  std::string GetStringFromRes(RESOLUTION res) const;
  RESOLUTION GetResFromString(const std::string& str) const;

private:
  CDisplaySettings();

  mutable std::mutex m_mutex;
  float m_pixelRatio = 1.0f;
  float m_zoomAmount = 1.0f;
  float m_verticalShift = 0.0f;
  bool m_nonLinearStretch = false;

  RESOLUTION_INFO m_windowInfo;
  RESOLUTION_INFO m_desktopInfo;
  std::vector<RESOLUTION_INFO> m_customResolutions; // 下标 0 == RES_CUSTOM
  RESOLUTION m_currentResolution = RES_DESKTOP;
};

// windowing/Resolution.cpp:37-51 的构造函数语义：strMode 由宽高与刷新率生成。
RESOLUTION_INFO MakeResolutionInfo(int width,
                                   int height,
                                   int screenWidth,
                                   int screenHeight,
                                   float refreshRate,
                                   bool interlaced,
                                   bool fullScreen);
