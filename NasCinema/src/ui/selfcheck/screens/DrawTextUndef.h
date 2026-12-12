// SPDX-License-Identifier: AGPL-3.0-or-later
// 控制台自测专用：windows.h 把 DrawText 定义成 DrawTextW 宏，会让 ui::IDrawContext::DrawText
// 在 backend TU 里被改名、链接缺失（UWP 构建的 WINAPI_FAMILY=APP 不定义该宏）。
// 自测编译统一 /FI 本文件：先拉 windows.h，再把宏去掉。
#pragma once

#include <windows.h>

#ifdef DrawText
#undef DrawText
#endif
