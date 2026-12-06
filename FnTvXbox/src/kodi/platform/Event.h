// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 对应 Kodi xbmc/threads/Event.h:35-239，归类 b。
//
// 类定义在契约里（kodi/contracts/Platform.h），实现（含 pimpl）在 Event.cpp。本头只补：
//   · 两个模板成员（CEvent::Wait(duration)、CEventGroup::wait(duration)）的定义
//   · XbmcThreads 命名空间别名 —— Kodi 把 CEventGroup 放在 XbmcThreads 里，
//     移植代码写的是 `XbmcThreads::CEventGroup`，两种写法在这里统一到同一个类型
//
// 语义（与 Kodi 一致，别改）：
//   · CEvent 是自动复位（Kodi 默认 manualReset=false）：Wait 成功后若已无其他等待者就清标志。
//     契约没有 manual 参数，所以本项目的事件全是自动复位。
//   · CEventGroup 是「任意一个事件被 Set 即返回」，返回被 Set 的那个事件指针。
//   · 两者都不可拷贝/移动（Kodi 同样不可拷贝）；状态在对象自己的 Impl 里。

#include "kodi/contracts/Platform.h"

#include <chrono>
#include <initializer_list>

namespace XbmcThreads
{
using ::CEventGroup;
} // namespace XbmcThreads

// Kodi 21.1 只有 CEvent（默认自动复位）；CEventAutoReset 是旧版 XBMC 的名字。
// 保留同名别名给移植代码与本层文档使用，语义就是 CEvent（自动复位）。
using CEventAutoReset = CEvent;

template<typename Rep, typename Period>
bool CEvent::Wait(std::chrono::duration<Rep, Period> duration)
{
  return WaitImpl(std::chrono::duration_cast<std::chrono::milliseconds>(duration));
}

template<typename Rep, typename Period>
CEvent* CEventGroup::wait(std::chrono::duration<Rep, Period> duration)
{
  return WaitImpl(std::chrono::duration_cast<std::chrono::milliseconds>(duration));
}
