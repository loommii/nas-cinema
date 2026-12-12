// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// 对应 Kodi xbmc/utils/log.h，归类 c（重写：Kodi 的 CLog 有多路 sink、组件过滤、syslog 转发；
// 我们只要「一行文本进 LocalState\playback.log」，落点复用已有的 FnTv::LogW）。
//
// 两种风格都要支持——Kodi 原文与我们的旧代码在树里都出现：
//   CLog::Log(level, "fmt {} {}", a, b)     Kodi 21.1 的 CLog::Log 本身就是 fmt 模板（utils/log.h:89-96）
//   CLog::Log(level, "printf %s %d", s, n)  printf 风格（旧代码 / 我们自己的模块）
//   CLog::LogF(level, "fmt {} {}", a, b)    同上（Kodi 里 LogF 是宏、会给行首加 `__FUNCTION__: `；这里不加）
// 判定规则与说明符细则见 Format.h（FormatAnyInto / FormatInto / PrintfInto）。
//
// 重载选择：无参数的调用走 printf 版（不解析格式，更便宜）；带参数的调用走模板版。
// 两版都在 IsLogLevelLogged 之后才做格式化——被过滤掉的日志零成本（t23 的级别门控依赖这一点）。

#include "kodi/contracts/Platform.h"

#include "kodi/platform/Format.h"

#include <cstdarg>
#include <cstdio>
#include <string>
#include <utility>

namespace KodiCompat
{
// 由 KodiLog.cpp 实现
void EmitLine(int logLevel, const std::string& message);
int Level();
// 显式覆盖级别（自测用；会压过 provider）。传 -1 取消覆盖。
void SetLevel(int level);

// 级别的「动态默认值」提供者（t23）：项目层（src/Log.cpp）在静态初始化时注册，
// 由它去读 LocalState\dev-loglevel.txt 与 DEVHOOKS 编译期常量。
// 不注册时 Level() 返回 INFO —— 桌面自测正是这种情形（它们不编译 src/Log.cpp）。
using LogLevelProvider = int (*)();
void SetLogLevelProvider(LogLevelProvider provider);

// 单条日志正文上限：与 printf 版的栈缓冲同宽，超长截断（保持既有截断行为）
constexpr size_t kMaxLogMessage = 2048;
} // namespace KodiCompat

inline void CLog::Log(int logLevel, const char* format, ...)
{
  if (!IsLogLevelLogged(logLevel))
    return;

  char buffer[KodiCompat::kMaxLogMessage];
  va_list args;
  va_start(args, format);
  std::vsnprintf(buffer, sizeof(buffer), format ? format : "", args);
  va_end(args);

  KodiCompat::EmitLine(logLevel, std::string(buffer));
}

namespace KodiCompat
{
namespace detail
{
// 两种风格共用的出口：先按风格格式化，再交给 EmitLine。
template<typename... Args>
inline void FormatAndEmit(int logLevel, const char* format, Args&&... args)
{
  std::string message;
  message.reserve(256);
  FormatAnyInto(message, format, std::forward<Args>(args)...);
  EmitLine(logLevel, message);
}
} // namespace detail
} // namespace KodiCompat

// Kodi 风格的 CLog::Log(level, "{} …", args…)
// 与 printf 版重载共存：带参数的调用选这里（ellipsis 的转换更差），无参数的调用仍走 printf 版。
template<typename... Args>
void CLog::Log(int logLevel, const char* format, Args&&... args)
{
  if (!IsLogLevelLogged(logLevel))
    return;
  KodiCompat::detail::FormatAndEmit(logLevel, format, std::forward<Args>(args)...);
}

template<typename... Args>
void CLog::LogF(int logLevel, const char* format, Args&&... args)
{
  if (!IsLogLevelLogged(logLevel))
    return;
  KodiCompat::detail::FormatAndEmit(logLevel, format, std::forward<Args>(args)...);
}

inline bool CLog::IsLogLevelLogged(int logLevel)
{
  return logLevel >= KodiCompat::Level();
}
