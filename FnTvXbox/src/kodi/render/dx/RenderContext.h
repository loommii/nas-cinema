// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）rendering/dx/RenderContext.h。
// 归类 b（补丁见下）。
#pragma once

// 这是让移植文件一行不改的胶水：Kodi 的渲染代码里 DX::Windowing()->xxx 出现上百次，
// 它返回 CWinSystemWin10DX*。我们把返回值改成契约 IWindowSystem*
// （CWinSystemUWP 实现它），方法名沿用 Kodi 的拼写。

#include "kodi/contracts/VideoRenderer.h"
#include "kodi/platform/ServiceBroker.h"

namespace DX
{
inline IWindowSystem* Windowing()
{
  // 未注册时返回 nullptr；调用处必须判空（见 platform/ServiceBroker.h 的说明）
  return CServiceBroker::GetWinSystem();
}
} // namespace DX
