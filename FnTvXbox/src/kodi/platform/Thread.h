// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 对应 Kodi xbmc/threads/Thread.h:44-119 + Thread.cpp，归类 b。
//
// 类定义在契约里；这里补 CThread::Sleep 模板的定义（转发给私有 SleepImpl）。
// 语义：
//   · Sleep(>10ms) 在自己线程上等待时，StopThread() 能打断它（Kodi Thread.h:54-61）
//   · Process()/OnStartup()/OnExit() 由 Create() 起的线程按序执行
//   · AbortableWait(event, timeout) 在事件与停止事件上二选一唤醒（Thread.h:100-109）
//
// 补丁：Kodi 用 CThreadLifetime + 平台线程（Win32 CreateThread）；这里用 std::thread，
// Xbox 上同等可用，且省掉 CThreadLifetime 对 ServiceBroker 的依赖。
// 状态在 CThread::Impl（Thread.cpp）—— 对象不可拷贝/移动，避免出现「共享线程状态」的副本。

#include "kodi/contracts/Platform.h"
#include "kodi/platform/Event.h"

#include <chrono>

namespace KodiCompat
{
// 当前线程对应的 CThread（Kodi 的 CThread::GetCurrentThread()；契约未声明，先给内部版本）
CThread* CurrentCompatThread();
} // namespace KodiCompat

template<typename Rep, typename Period>
void CThread::Sleep(std::chrono::duration<Rep, Period> duration)
{
  SleepImpl(std::chrono::duration_cast<std::chrono::milliseconds>(duration));
}
