// SPDX-License-Identifier: AGPL-3.0-or-later
#include "Log.h"

#include "kodi/platform/KodiLog.h" // 把解析出的级别推给 Kodi 侧（t23）

#include <windows.h>
#include <winrt/Windows.Storage.h>

#include <atomic>
#include <cstdarg>
#include <clocale>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <exception>
#include <mutex>
#include <string>
#include <thread>

namespace FnTv
{
    namespace
    {
        std::mutex g_lock;
        bool g_pathResolved = false;
        std::wstring g_path;
        std::wstring g_oldPath;   // playback.1.log

        // 崩溃旁路用的路径快照：Path() 解析成功后拷到这里并置位。
        // 崩溃钩子里不能再调 winrt 去解析路径，只能读这份快照（未就绪就放弃）。
        wchar_t g_crashPath[MAX_PATH + 32] = {};
        volatile LONG g_crashPathReady = 0;

        // ---- 体积保护（t23）----
        // 主机实测：DEBUG 级别 5 分钟 2.76 MB / 25323 行（绝大部分是每帧的 output shader render）。
        // 20 MB 换文件、只留 1 个旧文件，够一段联调回看，又不会把 LocalState 撑大。
        constexpr unsigned long long kMaxLogBytes = 20ull * 1024ull * 1024ull;
        unsigned long long g_bytes = 0;       // 当前文件的字节数（首次打开时量一次，之后按写入累加）
        bool g_sizeKnown = false;
        bool g_rotationGaveUp = false;        // 轮转失败过就不再每行重试（避免每行一次 Delete/Move）

        // ---- 编码（t98）----
        // 窄格式化的 `%ls` 按当前 LC_CTYPE 把宽串转多字节。CRT 默认 "C" 区域下任何非 ASCII
        // 都会失败（实测 rc=-1、errno=42、缓冲区 0 字节），Log() 随后判成空串整行丢掉 ——
        // 「OSK：InputPane=已拿到」这类中文参数的日志从来没写进文件。
        // 切到 UTF-8 区域后 `%ls` 输出 UTF-8，与下面的 MultiByteToWideChar(CP_UTF8) 对齐。
        // 只改编码、不改数字/小数点格式；进程内只调一次（setlocale 不是线程安全的）。
        void EnsureUtf8Locale()
        {
            static std::once_flag once;
            std::call_once(once, []() {
                if (!std::setlocale(LC_CTYPE, ".UTF-8")) std::setlocale(LC_CTYPE, "C");
            });
        }

        std::wstring Utf8ToWide(char const* s)
        {
            std::wstring w;
            if (!s) return w;
            const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
            if (n <= 1) return w;
            w.resize(static_cast<size_t>(n - 1));
            MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
            return w;
        }

        // 取 LocalState\playback.log 的完整路径。
        // 只解析一次：ApplicationData 在启动早期可能失败，失败后重试代价不高，但没必要。
        std::wstring const& Path()
        {
            if (!g_pathResolved)
            {
                g_pathResolved = true;
                try
                {
                    auto folder = winrt::Windows::Storage::ApplicationData::Current().LocalFolder();
                    g_path = std::wstring(folder.Path().c_str()) + L"\\playback.log";
                    g_oldPath = std::wstring(folder.Path().c_str()) + L"\\playback.1.log";

                    // 给崩溃旁路留一份定长快照（先拷内容，最后置标志，避免读到半截）
                    if (g_path.size() < MAX_PATH + 30)
                    {
                        wmemcpy(g_crashPath, g_path.c_str(), g_path.size());
                        g_crashPath[g_path.size()] = L'\0';
                        InterlockedExchange(&g_crashPathReady, 1);
                    }
                }
                catch (...)
                {
                    g_path.clear();
                    g_oldPath.clear();
                }
            }
            return g_path;
        }

        // 轮转到 playback.1.log。调用方必须已持有 g_lock。
        // 不重试、不等待：失败就继续写当前文件，
        // 连续失败则放弃轮转，优先保证「日志不丢、不卡」。
        void RotateLog(std::wstring const& current, std::wstring const& old)
        {
            DeleteFileW(old.c_str());   // 旧文件可能不存在，忽略错误
            if (MoveFileExW(current.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING))
            {
                g_bytes = 0;
                g_sizeKnown = true;
                return;
            }

            // 失败：保留 g_bytes 不清零，但标记放弃，避免每行都做一次 Delete/Move
            g_rotationGaveUp = true;
        }

        void WriteLine(std::wstring const& line)
        {
            std::lock_guard<std::mutex> guard(g_lock);

            auto const& p = Path();
            if (p.empty()) return;

            // 追加写。用 Win32 而非 WinRT 文件 API：
            // 后者是 async 的，在渲染线程里同步等待会卡帧。
            // UWP 的 AppContainer 里 CreateFileW 被 WINAPI_FAMILY 裁掉，
            // 要用 CreateFile2（同样的语义，多一个 creation disposition 参数）。
            // 额外要 FILE_READ_ATTRIBUTES：首行需要 GetFileSizeEx 量一次已有大小。
            CREATEFILE2_EXTENDED_PARAMETERS ext = {};
            ext.dwSize = sizeof(ext);
            HANDLE h = CreateFile2(p.c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_ALWAYS, &ext);
            if (h == INVALID_HANDLE_VALUE) return;

            if (!g_sizeKnown)
            {
                LARGE_INTEGER size = {};
                if (GetFileSizeEx(h, &size))
                {
                    g_bytes = static_cast<unsigned long long>(size.QuadPart);
                    g_sizeKnown = true;
                }
            }

            // 到上限先轮转，再继续写（同一把锁内完成，不丢行）
            if (!g_rotationGaveUp && g_sizeKnown && g_bytes >= kMaxLogBytes && !g_oldPath.empty())
            {
                CloseHandle(h);
                RotateLog(p, g_oldPath);

                // 轮转成功或失败都要重新打开（失败时继续追加当前文件，本次这一行不丢）
                h = CreateFile2(p.c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_ALWAYS, &ext);
                if (h == INVALID_HANDLE_VALUE) return;
            }

            SYSTEMTIME st;
            GetLocalTime(&st);
            wchar_t stamp[32];
            swprintf_s(stamp, L"%02d:%02d:%02d.%03d  ",
                       st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

            std::wstring out = stamp + line + L"\r\n";

            int bytes = WideCharToMultiByte(CP_UTF8, 0, out.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (bytes > 1)
            {
                std::string utf8(static_cast<size_t>(bytes - 1), '\0');
                WideCharToMultiByte(CP_UTF8, 0, out.c_str(), -1, utf8.data(), bytes, nullptr, nullptr);

                DWORD written = 0;
                WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
                g_bytes += written;
            }
            CloseHandle(h);
        }

        // ---- Kodi 日志级别（t23）----
        // 0=DEBUG 1=INFO 2=WARNING 3=ERROR 4=FATAL 5=SILENT（与 contracts/Platform.h 的 LOG* 一致）
        constexpr int kLevelInfo = 1;

        int ParseLevelToken(char const* text, size_t len)
        {
            auto eq = [&](char const* word) {
                const size_t n = strlen(word);
                if (len < n) return false;
                for (size_t i = 0; i < n; ++i)
                {
                    char c = text[i];
                    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                    if (c != word[i]) return false;
                }
                return true;
            };
            if (eq("debug")) return 0;
            if (eq("info")) return 1;
            if (eq("warning") || eq("warn")) return 2;
            if (eq("error")) return 3;
            if (eq("fatal")) return 4;
            if (eq("silent") || eq("none") || eq("off")) return 5;
            return -1;
        }

        // LocalState\dev-loglevel.txt：存在则优先（主机上传走不通，主机用编译期常量）
        int LevelFromFile(std::wstring const& dir)
        {
            if (dir.empty()) return -1;
            std::wstring file = dir + L"\\dev-loglevel.txt";
            HANDLE h = CreateFile2(file.c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, nullptr);
            if (h == INVALID_HANDLE_VALUE) return -1;

            char buf[64] = {};
            DWORD read = 0;
            ReadFile(h, buf, sizeof(buf) - 1, &read, nullptr);
            CloseHandle(h);
            if (read == 0) return -1;

            // 取第一段非空 token（去掉行尾 \r\n 与 BOM）
            size_t i = 0;
            if (read >= 3 && static_cast<unsigned char>(buf[0]) == 0xEF &&
                static_cast<unsigned char>(buf[1]) == 0xBB &&
                static_cast<unsigned char>(buf[2]) == 0xBF)
                i = 3;
            while (i < read && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' || buf[i] == '\n')) ++i;
            size_t start = i;
            while (i < read && buf[i] != ' ' && buf[i] != '\t' && buf[i] != '\r' && buf[i] != '\n' && buf[i] != ',') ++i;
            return ParseLevelToken(buf + start, i - start);
        }

        int ResolveKodiLogLevel()
        {
            // 1) dev-loglevel.txt（优先，PC 上用）
            if (auto const& p = Path(); !p.empty())
            {
                const size_t slash = p.find_last_of(L'\\');
                const int fromFile = LevelFromFile(slash == std::wstring::npos ? std::wstring() : p.substr(0, slash));
                if (fromFile >= 0) return fromFile;
            }

            // 2) DEVHOOKS 编译期常量（主机联调）。只在 -Dev 构建里定义；
            //    非 Dev 构建传 /p:FnDevLogLevel 会被 build-player.ps1 直接报错。
#if defined(DEVHOOKS) && defined(FNTV_DEV_LOGLEVEL)
            if (FNTV_DEV_LOGLEVEL >= 0 && FNTV_DEV_LOGLEVEL <= 5) return FNTV_DEV_LOGLEVEL;
#endif

            // 3) 默认 INFO（DEBUG 默认关闭：每帧日志会把 20 MB 在十几分钟内写满）
            return kLevelInfo;
        }
    }

    void LogW(std::wstring const& s)
    {
        WriteLine(s);
    }
    void Log(char const* fmt, ...)
    {
        if (!fmt) return;
        EnsureUtf8Locale();

        char buf[1024] = {};
        va_list ap;
        va_start(ap, fmt);
        vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
        va_end(ap);

        // 空缓冲 + 非空格式串 = 格式化整体失败（`_TRUNCATE` 截断也会返回 -1，所以不看返回值）。
        // 至少把格式串本身写出来：否则「一行都没有」会被误读成「这段代码没跑」。
        if (buf[0] == '\0')
        {
            WriteLine(std::wstring(L"[格式化失败] ") + Utf8ToWide(fmt));
            return;
        }

        int chars = MultiByteToWideChar(CP_UTF8, 0, buf, -1, nullptr, 0);
        if (chars <= 1) return;

        std::wstring w(static_cast<size_t>(chars - 1), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, buf, -1, w.data(), chars);
        WriteLine(w);
    }

    int KodiLogLevel()
    {
        // 进程生命周期内不变：解析一次（文件 + 编译期常量）
        static int const level = ResolveKodiLogLevel();
        return level;
    }

    namespace
    {
        // 把级别解析交给 Kodi 侧（t23）：provider 是惰性调用，静态初始化阶段不碰 winrt，
        // 也就不必担心「ApplicationData 在启动早期不可用」。
        // 桌面自测不编译本文件，provider 保持空 → 那边默认 INFO。
        struct KodiLogLevelBootstrap
        {
            KodiLogLevelBootstrap() { KodiCompat::SetLogLevelProvider(&KodiLogLevel); }
        };
        KodiLogLevelBootstrap g_kodiLogLevelBootstrap;
    }

    std::wstring const& LogFilePath()
    {
        return Path();
    }

    std::wstring const& LogFileOldPath()
    {
        return g_oldPath;
    }

    // ------------------------------------------------------------------
    // 崩溃现场保护
    //
    // 实测两次崩溃都只留下「崩溃前的倒数第二行」：真正的那一步永远缺失，
    // 因为进程被直接带走、缓冲区没落地。下面每个钩子只做一件事——
    // 把「我是怎么死的」写进日志，然后交给系统按原样处理（不吞异常）。
    // 钩子里不能用 winrt、不能分配堆、不能加锁太久，否则会二次崩溃。
    // ------------------------------------------------------------------

    namespace
    {
        // 旁路写一行（自带时间戳 + CRLF）：不加锁、不分配、不抛异常，失败即放弃。
        // 不走 WriteLine 的原因：普通入口持一把非递归 mutex（锁内有 CreateFile2/WriteFile/
        // 20 MB 轮转），崩溃钩子/看门狗若走同一入口，崩溃一旦发生在持锁期间就会自锁 ——
        // 现象正是「进程消失、一条记录都没有」。限制：最多一行、不轮转、路径未就绪时啥都不写。
        void LogBypassLine(wchar_t const* text)
        {
            if (InterlockedCompareExchange(&g_crashPathReady, 0, 0) == 0)
                return;

            SYSTEMTIME st;
            GetLocalTime(&st);

            wchar_t line[640];
            swprintf_s(line, L"%02d:%02d:%02d.%03d  %s\r\n",
                       st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                       text ? text : L"?");

            char utf8[1024];
            const int bytes = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8), nullptr, nullptr);
            if (bytes <= 1) return;

            CREATEFILE2_EXTENDED_PARAMETERS ext = {};
            ext.dwSize = sizeof(ext);
            // 必须带 FILE_SHARE_WRITE：否则普通写路径正开着文件时这里打不开（正是要防的场景）
            HANDLE h = CreateFile2(g_crashPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   OPEN_ALWAYS, &ext);
            if (h == INVALID_HANDLE_VALUE) return;

            DWORD written = 0;
            WriteFile(h, utf8, static_cast<DWORD>(bytes - 1), &written, nullptr);
            CloseHandle(h);
        }

        void WriteCrashLine(wchar_t const* what, unsigned long long code)
        {
            wchar_t buf[512];
            swprintf_s(buf, L"!!! 崩溃 %s code=0x%08llX !!!", what ? what : L"?", code);
            LogBypassLine(buf);
        }

        void OnTerminate()
        {
            WriteCrashLine(L"std::terminate（未捕获的 C++ 异常）", 0);
            // 尝试取一下当前异常（terminate 里可以调 current_exception）
            try
            {
                auto ep = std::current_exception();
                if (ep)
                {
                    try { std::rethrow_exception(ep); }
                    catch (std::exception const& e)
                    {
                        wchar_t buf[512];
                        int n = MultiByteToWideChar(CP_UTF8, 0, e.what(), -1, nullptr, 0);
                        if (n > 1)
                        {
                            std::wstring w(static_cast<size_t>(n - 1), L'\0');
                            MultiByteToWideChar(CP_UTF8, 0, e.what(), -1, w.data(), n);
                            swprintf_s(buf, L"    what(): %s", w.c_str());
                            LogBypassLine(buf);
                        }
                    }
                    catch (...) { LogBypassLine(L"    what(): <非 std::exception>"); }
                }
            }
            catch (...) {}
            LogBypassLine(L"!!! 进程即将终止（terminate）!!!");
            // 不调用 abort 之外的清理：保持原行为（系统仍会记录 WER）
            std::abort();
        }

        LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* info)
        {
            unsigned long long code = 0;
            if (info && info->ExceptionRecord)
                code = info->ExceptionRecord->ExceptionCode;
            WriteCrashLine(L"未处理异常（SEH）", code);
            if (info && info->ExceptionRecord && info->ExceptionRecord->ExceptionAddress)
            {
                wchar_t buf[512];
                // 只打地址没法定位：加模块名 + 偏移，等于离线版符号化。
                HMODULE module = nullptr;
                wchar_t modulePath[MAX_PATH] = {};
                unsigned long long offset = 0;
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       static_cast<LPCWSTR>(info->ExceptionRecord->ExceptionAddress),
                                       &module) &&
                    module)
                {
                    GetModuleFileNameW(module, modulePath, MAX_PATH);
                    offset = reinterpret_cast<unsigned long long>(
                        info->ExceptionRecord->ExceptionAddress) -
                             reinterpret_cast<unsigned long long>(module);
                }
                const wchar_t* base = wcsrchr(modulePath, L'\\');
                swprintf_s(buf, L"    地址=%p 线程=%lu 模块=%s+0x%llX",
                           info->ExceptionRecord->ExceptionAddress, GetCurrentThreadId(),
                           base ? base + 1 : (modulePath[0] ? modulePath : L"<未知>"), offset);
                LogBypassLine(buf);

                // 崩溃现场的调用栈：只有地址 + 模块偏移时，稳定复现的崩溃也只能靠猜。
                // 走 RtlCaptureStackBackTrace（不需要 DbgHelp，UWP 里也能用），
                // 每帧同样打成「模块+偏移」，拿 exe/pdb 离线符号化即可。
                void* frames[32] = {};
                const unsigned short depth =
                    RtlCaptureStackBackTrace(0, 32, frames, nullptr);
                for (unsigned short i = 0; i < depth; ++i)
                {
                    HMODULE frameModule = nullptr;
                    wchar_t framePath[MAX_PATH] = {};
                    unsigned long long frameOffset = 0;
                    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                           static_cast<LPCWSTR>(frames[i]), &frameModule) &&
                        frameModule)
                    {
                        GetModuleFileNameW(frameModule, framePath, MAX_PATH);
                        frameOffset = reinterpret_cast<unsigned long long>(frames[i]) -
                                      reinterpret_cast<unsigned long long>(frameModule);
                    }
                    const wchar_t* frameBase = wcsrchr(framePath, L'\\');
                    swprintf_s(buf, L"    #%02u %s+0x%llX", i,
                               frameBase ? frameBase + 1
                                         : (framePath[0] ? framePath : L"<未知>"),
                               frameOffset);
                    LogBypassLine(buf);
                }
            }
            LogBypassLine(L"!!! 进程即将终止（SEH）!!!");
            return EXCEPTION_CONTINUE_SEARCH;   // 交回系统，保留 WER
        }

        void OnInvalidParameter(wchar_t const* expr, wchar_t const* func, wchar_t const* file,
                                unsigned int line, uintptr_t)
        {
            wchar_t buf[512];
            swprintf_s(buf, L"!!! CRT 无效参数 expr=%s func=%s file=%s line=%u !!!",
                       expr ? expr : L"?", func ? func : L"?", file ? file : L"?", line);
            LogBypassLine(buf);
        }

        void OnPureCall()
        {
            LogBypassLine(L"!!! 纯虚函数调用（pure virtual call）!!!");
        }

        // ---- 看门狗 ----
        std::atomic<unsigned long long> g_lastKick{0};
        std::atomic<bool> g_watchdogRun{false};
        std::atomic<int> g_loopPhase{0};
        std::thread g_watchdogThread;

        // 与 LoopPhase 一一对应。看门狗走旁路写日志，名字必须是静态常量。
        wchar_t const* const kLoopPhaseNames[] = {
            L"空闲", L"ProcessEvents", L"UI-输入", L"UI-状态推进", L"D3D-取锁",
            L"视频渲染", L"UI-取绘制目标", L"UI-布局", L"UI-绘制", L"Present" };

        unsigned long long NowMs()
        {
            return GetTickCount64();
        }

        wchar_t const* LoopPhaseName()
        {
            const int idx = g_loopPhase.load(std::memory_order_relaxed);
            if (idx < 0 || idx >= static_cast<int>(LoopPhase::Count)) return L"?";
            return kLoopPhaseNames[idx];
        }

        void WatchdogLoop(unsigned timeoutMs)
        {
            bool warned = false;
            while (g_watchdogRun.load())
            {
                Sleep(timeoutMs / 2 + 1);
                if (!g_watchdogRun.load()) break;

                unsigned long long last = g_lastKick.load();
                unsigned long long now = NowMs();
                if (last != 0 && now - last > timeoutMs)
                {
                    if (!warned)
                    {
                        wchar_t buf[320];
                        swprintf_s(buf,
                                   L"!!! 主线程疑似卡死：已 %llu ms 未推进（阈值 %u ms），卡在「%s」!!!",
                                   now - last, timeoutMs, LoopPhaseName());
                        LogBypassLine(buf);
                        warned = true;
                    }
                }
                else
                {
                    warned = false;
                }
            }
        }
    }

    void InstallCrashHandlers()
    {
        std::set_terminate(&OnTerminate);
        SetUnhandledExceptionFilter(&OnUnhandledException);
        _set_invalid_parameter_handler(&OnInvalidParameter);
        _set_purecall_handler(&OnPureCall);
        Log("崩溃处理器已安装（terminate / SEH / CRT 参数 / 纯虚调用）");
    }

    void StartWatchdog(unsigned timeoutMs)
    {
        if (g_watchdogRun.exchange(true)) return;   // 已在跑
        g_lastKick.store(NowMs());
        g_watchdogThread = std::thread(&WatchdogLoop, timeoutMs);
        g_watchdogThread.detach();
        Log("看门狗已启动（阈值 %u ms）", timeoutMs);
    }

    void KickWatchdog()
    {
        g_lastKick.store(NowMs());
    }

    void SetLoopPhase(LoopPhase phase)
    {
        g_loopPhase.store(static_cast<int>(phase), std::memory_order_relaxed);
    }
}
