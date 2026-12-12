// SPDX-License-Identifier: AGPL-3.0-or-later
// 对应 Kodi xbmc/utils/log.h（CLog 的输出端），归类 c（重写）。
//
// 文件名叫 KodiLog 而不是 Log：本工程已有 src/Log.cpp，MSVC 的中间文件按基名命名，
// 两个 Log.cpp 会互相覆盖 obj（实测：链接期 FnTv::LogW 找不到定义）。
// 移植文件里的 `#include "utils/log.h"` 由 platform/utils/log.h 转发到本头，不影响上游写法。
//
// 落点：已有 FnTv::LogW（写 LocalState\playback.log）。不改那份实现，只在前面加一行等级前缀，
// 便于与项目其它日志区分、也便于 grep。
//
// 为什么默认 INFO 而不是 DEBUG（t23）：主机实测 DEBUG 下 5 分钟 2.76 MB / 25323 行（绝大部分是
// 每帧的 `output shader render`），十几分钟就写满 20 MB 轮转；要现场问题时再开 DEBUG——
// 开关见 FnTv::KodiLogLevel()（LocalState\dev-loglevel.txt 或 DEVHOOKS 编译期常量）。

#include "kodi/platform/KodiLog.h"

// 项目已有的 FnTv::LogW（src/Log.h）。用相对路径，避免与 platform 下的同名头互相遮蔽。
#include "../../Log.h"

#include <windows.h>

#include <atomic>
#include <string>

namespace
{
// 级别：显式覆盖（SetLevel，自测用）优先；否则问 provider（项目层注册，读文件/编译期常量）；
// 都没有就 INFO。DEBUG 默认关闭是 t23 的结论：每帧日志十几分钟就写满 20 MB。
std::atomic<int> g_level{-1};              // -1 = 没有显式覆盖
std::atomic<KodiCompat::LogLevelProvider> g_provider{nullptr};

// UTF-8 → UTF-16。FnTv::LogW 收宽字符串（项目内诊断多为 wstring）。
std::wstring ToWide(const std::string& utf8)
{
  if (utf8.empty())
    return std::wstring();

  const int needed = ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
                                           static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0)
    return std::wstring();

  std::wstring out(static_cast<size_t>(needed), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), out.data(), needed);
  return out;
}

const char* LevelTag(int level)
{
  switch (level)
  {
    case LOGDEBUG:
      return "DEBUG";
    case LOGINFO:
      return "INFO";
    case LOGWARNING:
      return "WARN";
    case LOGERROR:
      return "ERROR";
    case LOGFATAL:
      return "FATAL";
    default:
      return "LOG";
  }
}
} // namespace

namespace KodiCompat
{
void EmitLine(int logLevel, const std::string& message)
{
  // 截断行为与 printf 版一致（正文上限 kMaxLogMessage）；超长只截正文，不减前缀
  const size_t bodyLen = message.size() > kMaxLogMessage ? kMaxLogMessage : message.size();

  std::string line;
  line.reserve(bodyLen + 24);
  line += "[kodi/";
  line += LevelTag(logLevel);
  line += "] ";
  line.append(message, 0, bodyLen);
  line += '\n';

  FnTv::LogW(ToWide(line));
}

int Level()
{
  const int override = g_level.load(std::memory_order_relaxed);
  if (override >= 0)
    return override;

  if (auto provider = g_provider.load(std::memory_order_acquire))
  {
    const int level = provider();
    if (level >= 0 && level <= LOGSILENT)
      return level;
  }

  return LOGINFO;
}

void SetLevel(int level)
{
  g_level.store(level, std::memory_order_relaxed);
}

void SetLogLevelProvider(LogLevelProvider provider)
{
  g_provider.store(provider, std::memory_order_release);
}
} // namespace KodiCompat
