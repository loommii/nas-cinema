// SPDX-License-Identifier: AGPL-3.0-or-later
// Xbox 判定。见 SysInfo.h 里为什么需要它、为什么由 App 注入。

#include "kodi/platform/SysInfo.h"

#include <atomic>

namespace CSysInfo
{
namespace
{
// 默认 false：PC 路径的 refs 更多，万一没注入也只是「Xbox 上 4K 退到 16 张 surface」，
// 不会比注入错了更糟（注入成 Xbox 但实际在 PC 上才会少给 refs、可能花屏）。
std::atomic<bool> g_isXbox{false};
} // namespace

void SetXbox(bool isXbox)
{
  g_isXbox.store(isXbox, std::memory_order_relaxed);
}

bool IsXbox()
{
  return g_isXbox.load(std::memory_order_relaxed);
}
} // namespace CSysInfo
