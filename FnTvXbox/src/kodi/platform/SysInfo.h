// SPDX-License-Identifier: AGPL-3.0-or-later
// 对应 Kodi xbmc/utils/SystemInfo.h 里播放层真正用到的两个判定，归类 c（重写）。
//
// 为什么需要它：DXVA 的 surface 数量策略按「是否 Xbox」分叉（DXVA.cpp:1365-1373）——
// Xbox 上显存紧张，≤1080p 才多加 refs，4K 一个都不加。判错了会直接
// 撑爆内存配额（AGENTS.md 规则 5：超配额是进程被系统终止，日志都留不下）。
//
// 实现方式：UWP 里本可用 `Windows.System.Profile.AnalyticsInfo` 的 device family 判定，
// 但 codec 层不该依赖 apartment。所以由 App 检测好后注入，平台层只存结论。
#pragma once

namespace CSysInfo
{
// 是否运行在 Xbox 主机上。
//
// 判定依据：UWP 应用在 Xbox 上运行时，AnalyticsInfo 的 DeviceFamily 是 "Windows.Xbox"；
// 只看 `RtlGetVersion` 读到的版本号无法区分。内存配额也能作旁证：Xbox 的
// ApplicationMemoryUsageLimit 明显大于 PC 的常规值（主机 5 GB 档）。
//
// 结论由 App 在启动时注入（App 里已有 `Gamingdeviceinformation.h` 的 `IsXbox()` 调用点，
// 见 src/App.cpp）。未注入时保守地当作「非 Xbox」——PC 路径的 refs 更多，
// Xbox 上会退到 4K 限 16 张。
void SetXbox(bool isXbox);
bool IsXbox();
} // namespace CSysInfo
