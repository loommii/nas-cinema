// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// 极简日志：UWP 没有控制台，输出到 LocalState\playback.log。
//
// 不走 DebugView/OutputDebugString：Xbox 上没有调试器可连，
// 出问题时唯一能拿到现场的办法就是读文件（Device Portal 拉取）。
//
// 体积与级别（t23）：
//   · 20 MB 轮转：到上限换 playback.1.log（只保留 1 个旧文件），轮转在写线程内完成、不丢行
//   · Kodi 侧日志级别默认 INFO；打开 DEBUG 的三级开关见 KodiLogLevel()
//   · 崩溃钩子也走同一个写入口，轮转对它们同样生效

#include <string>

namespace FnTv
{
    // printf 风格
    void Log(char const* fmt, ...);
    // 宽字符串（项目内部诊断多为 std::wstring）
    void LogW(std::wstring const& s);

    // 崩溃现场保护。
    //
    // 进程被 terminate / 访问违例 / 未处理异常带走时，最后几行日志往往正是定位依据，
    // 而默认行为什么都不留（实测两次崩溃都只看到倒数第二行）。
    // 三层钩子：set_terminate / SetUnhandledExceptionFilter / CRT 参数 + 纯虚调用。
    // 每个钩子写一行带异常码的日志，然后交回系统（保留 WER）。
    void InstallCrashHandlers();

    // 主循环看门狗：主线程超过 timeoutMs 没 KickWatchdog()，后台线程写一行告警。
    // 用来区分「崩溃」（有 WER）与「卡死后被系统终止」（无 WER、日志戛然而止）。
    void StartWatchdog(unsigned timeoutMs);
    void KickWatchdog();

    // Kodi 侧（platform/KodiLog）用的日志级别：0=DEBUG 1=INFO 2=WARNING 3=ERROR 4=FATAL 5=SILENT。
    // 三级取值：LocalState\dev-loglevel.txt（存在则优先，PC 用）→ DEVHOOKS 编译期常量
    // （msbuild /p:FnDevLogLevel=debug，主机联调用，仅 -Dev 构建生效）→ 默认 INFO(1)。
    // 签名稳定（App 侧已直接用它打启动日志）。
    int KodiLogLevel();

    // 日志文件路径（LocalState\playback.log）；解析失败时为空串
    std::wstring const& LogFilePath();
    // 已轮转出的旧文件路径（LocalState\playback.1.log）
    std::wstring const& LogFileOldPath();
}
