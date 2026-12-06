// SPDX-License-Identifier: AGPL-3.0-or-later
//
// 系统虚拟键盘（OSK）探针 v2 —— 帧循环驱动，背景见 OskSpike.h。
//
// 判定口径（先写清楚，免得又得出 t72 那种结论）：
//   · `TryShow()` 的返回值只表示「请求被受理」，主机上恒为 true，不能当判据；
//   · `InputPane.Visible` / `OccludedRect` 在 Xbox 上不可信 —— C# 版日志里键盘明明弹出来了，
//     `Showing` 事件的 `OccludedRect` 高度仍是 0，`paneVisible` 也是 false（#13）；
//   · 唯一可信的判据是截图。所以本探针只负责把键盘保持在「编辑上下文已聚焦 + 请求已发出」
//     的状态足够久，由人去截图判读。
//
// 三个阶段：
//   A（0–6 s）    `InputPaneDisplayPolicy::Automatic` + `NotifyFocusEnter`（t72 只测了这一条）；
//   B（7.5–26 s） `Manual` + `NotifyFocusEnter` + 显式 `InputPane::TryShow()`（t72 漏掉的组合）；
//   C（26–31 s）  在 B 的基础上再试 `CoreInputView::TryShow(Gamepad)`。
// 全程 1 Hz 打一行：Visible / OccludedRect / 各回调计数 / 缓冲内容。
//
// 这是探针，不是产品代码：状态放在静态变量里、回调捕获全局、跑完就结束。
// 产品实现要让 context 活到会话结束并用 revoker 管理事件（见 ITextInput.h 注释）。

#include "OskSpike.h"

#include <windows.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.System.Profile.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Text.Core.h>
#include <winrt/Windows.UI.ViewManagement.Core.h>
#include <winrt/Windows.UI.ViewManagement.h>

#include <string>

#include "Log.h"

namespace FnTv::DevProbe
{
    namespace
    {
        using namespace winrt::Windows::UI::Core;
        using namespace winrt::Windows::UI::Text::Core;
        using namespace winrt::Windows::UI::ViewManagement;
        using namespace winrt::Windows::UI::ViewManagement::Core;

        // 阶段边界（毫秒，自 Start 起算）。时间窗留得长，够截图与观察。
        constexpr ULONGLONG kPhaseAEnd = 6000;
        constexpr ULONGLONG kPhaseBStart = 7500;
        constexpr ULONGLONG kPhaseBEnd = 26000;
        constexpr ULONGLONG kPhaseCEnd = 31000;
        constexpr ULONGLONG kDoneAt = 33000;

        struct Spike
        {
            bool started = false;
            bool done = false;
            ULONGLONG t0 = 0;
            ULONGLONG lastLog = 0;
            int phase = 0;

            CoreTextEditContext context{ nullptr };
            InputPane pane{ nullptr };
            std::wstring text;
            int32_t caret = 0;

            int textUpdating = 0;
            int textRequested = 0;
            int selectionRequested = 0;
            int layoutRequested = 0;
            int focusRemoved = 0;
            int showingEvents = 0;
            int hidingEvents = 0;
            bool tryShowResult = false;
            bool tryShowCalled = false;
        };

        Spike g;

        std::wstring RectText(winrt::Windows::Foundation::Rect const& r)
        {
            wchar_t buf[160];
            swprintf_s(buf, L"{x=%.0f y=%.0f w=%.0f h=%.0f}", static_cast<double>(r.X),
                       static_cast<double>(r.Y), static_cast<double>(r.Width),
                       static_cast<double>(r.Height));
            return buf;
        }

        // 读一次 InputPane 状态。某些设备族上 GetForCurrentView 会抛，逐次防异常。
        void LogPaneState(char const* tag)
        {
            if (!g.pane)
            {
                Log("%s InputPane 拿不到", tag);
                return;
            }
            try
            {
                const bool visible = g.pane.Visible();
                Log("%s Visible=%ls OccludedRect=%ls", tag, visible ? L"true" : L"false",
                    RectText(g.pane.OccludedRect()).c_str());
            }
            catch (...)
            {
                Log("%s 读 InputPane 抛异常", tag);
            }
        }

        // 每秒一行的状态行：数字够判断「键盘有没有在产生输入」。
        void LogStatus(char const* tag, ULONGLONG elapsedMs)
        {
            bool visible = false;
            winrt::Windows::Foundation::Rect occ{};
            if (g.pane)
            {
                try
                {
                    visible = g.pane.Visible();
                    occ = g.pane.OccludedRect();
                }
                catch (...) {}
            }
            Log("%s t=%llu ms Visible=%ls occ=%ls Showing=%d Hiding=%d TextUpdating=%d "
                "TextRequested=%d SelectionRequested=%d LayoutRequested=%d FocusRemoved=%d 缓冲=\"%ls\"",
                tag, elapsedMs, visible ? L"true" : L"false", RectText(occ).c_str(), g.showingEvents,
                g.hidingEvents, g.textUpdating, g.textRequested, g.selectionRequested,
                g.layoutRequested, g.focusRemoved, g.text.c_str());
        }

        void HookContext()
        {
            // TextUpdating：系统把按键/IME 的结果交进来。产品实现按 range 替换；
            // 探针也照做，否则键盘自带输入框与我们的缓冲会不同步。
            g.context.TextUpdating([](CoreTextEditContext const&,
                                      CoreTextTextUpdatingEventArgs const& args) {
                ++g.textUpdating;
                const auto range = args.Range();
                const std::wstring incoming(args.Text().c_str());
                const int32_t start = range.StartCaretPosition;
                const int32_t end = range.EndCaretPosition;
                Log("[B] TextUpdating #%d text=\"%ls\" range=[%d,%d)", g.textUpdating,
                    incoming.c_str(), start, end);
                if (start < 0 || end < start || static_cast<size_t>(end) > g.text.size())
                {
                    args.Result(CoreTextTextUpdatingResult::Failed);
                    return;
                }
                g.text.replace(static_cast<size_t>(start), static_cast<size_t>(end - start), incoming);
                g.caret = start + static_cast<int32_t>(incoming.size());
                const auto sel = args.NewSelection();
                if (sel.EndCaretPosition >= 0 &&
                    static_cast<size_t>(sel.EndCaretPosition) <= g.text.size())
                {
                    g.caret = sel.EndCaretPosition;
                }
                args.Result(CoreTextTextUpdatingResult::Succeeded);
            });

            // TextRequested：不回填，系统侧输入框就是空的（t72 也验证过会触发）。
            g.context.TextRequested([](CoreTextEditContext const&,
                                       CoreTextTextRequestedEventArgs const& args) {
                ++g.textRequested;
                args.Request().Text(g.text);
            });

            // SelectionRequested：不回填选区，TextUpdating 可能根本不触发。
            g.context.SelectionRequested([](CoreTextEditContext const&,
                                            CoreTextSelectionRequestedEventArgs const& args) {
                ++g.selectionRequested;
                CoreTextRange sel{};
                sel.StartCaretPosition = g.caret;
                sel.EndCaretPosition = g.caret;
                args.Request().Selection(sel);
            });

            g.context.SelectionUpdating([](CoreTextEditContext const&,
                                           CoreTextSelectionUpdatingEventArgs const& args) {
                const auto sel = args.Selection();
                if (sel.EndCaretPosition >= 0)
                    g.caret = sel.EndCaretPosition;
                args.Result(CoreTextSelectionUpdatingResult::Succeeded);
            });

            // LayoutRequested：中文候选窗/键盘定位都要位置。给输入框所在区域即可。
            g.context.LayoutRequested([](CoreTextEditContext const&,
                                         CoreTextLayoutRequestedEventArgs const& args) {
                ++g.layoutRequested;
                auto bounds = args.Request().LayoutBounds();
                winrt::Windows::Foundation::Rect hint{ 120.0f, 120.0f, 600.0f, 80.0f };
                bounds.TextBounds(hint);
            });

            g.context.FocusRemoved([](CoreTextEditContext const&,
                                      winrt::Windows::Foundation::IInspectable const&) {
                ++g.focusRemoved;
                Log("[B] FocusRemoved #%d", g.focusRemoved);
            });
        }

        void HookPane()
        {
            if (!g.pane) return;
            try
            {
                g.pane.Showing([](InputPane const&, InputPaneVisibilityEventArgs const& args) {
                    ++g.showingEvents;
                    Log("[Pane] Showing #%d occluded=%ls", g.showingEvents,
                        RectText(args.OccludedRect()).c_str());
                });
                g.pane.Hiding([](InputPane const&, InputPaneVisibilityEventArgs const&) {
                    ++g.hidingEvents;
                    Log("[Pane] Hiding #%d", g.hidingEvents);
                });
            }
            catch (...)
            {
                Log("[Pane] 订阅 Showing/Hiding 失败");
            }
        }
    }

    void StartOskSpike()
    {
        if (g.started) return;
        g.started = true;
        g.t0 = GetTickCount64();
        g.lastLog = g.t0;

        Log("=== OSK 探针 v2 开始（-Dev -DevOsk）：帧循环内运行，A=Automatic/B=Manual+TryShow/C=Gamepad ===");

        try
        {
            auto v = winrt::Windows::System::Profile::AnalyticsInfo::VersionInfo();
            Log("OSK：设备族=%ls 版本=%ls", v.DeviceFamily().c_str(),
                v.DeviceFamilyVersion().c_str());
        }
        catch (...)
        {
            Log("OSK：读不到设备族/版本");
        }

        try
        {
            auto inputView = CoreInputView::GetForCurrentView();
            if (inputView)
            {
                for (CoreInputViewKind kind : { CoreInputViewKind::Keyboard, CoreInputViewKind::Gamepad })
                {
                    const wchar_t* name = (kind == CoreInputViewKind::Keyboard) ? L"Keyboard" : L"Gamepad";
                    try
                    {
                        Log("OSK：IsKindSupported(%ls)=%ls", name,
                            inputView.IsKindSupported(kind) ? L"true" : L"false");
                    }
                    catch (...)
                    {
                        Log("OSK：IsKindSupported(%ls) 抛异常", name);
                    }
                }
            }
        }
        catch (...)
        {
            Log("OSK：拿不到 CoreInputView");
        }

        try
        {
            g.pane = InputPane::GetForCurrentView();
            Log("OSK：InputPane=%ls", g.pane ? L"已拿到" : L"null");
            HookPane();
        }
        catch (...)
        {
            Log("OSK：读 InputPane 抛异常");
        }

        try
        {
            auto manager = CoreTextServicesManager::GetForCurrentView();
            Log("OSK：CoreTextServicesManager=%ls", manager ? L"已拿到" : L"null");
            if (!manager)
            {
                Log("=== OSK 探针无法继续（没有文本服务管理器）===");
                g.done = true;
                return;
            }
            g.context = manager.CreateEditContext();
            Log("OSK：CreateEditContext=%ls", g.context ? L"成功" : L"null");
            if (!g.context)
            {
                Log("=== OSK 探针无法继续（没有编辑上下文）===");
                g.done = true;
                return;
            }

            HookContext();
            g.context.Name(L"fnos-osk-probe");
            g.context.InputScope(CoreTextInputScope::Text);
            g.context.InputPaneDisplayPolicy(CoreTextInputPaneDisplayPolicy::Automatic);
            Log("[A] 策略=Automatic，准备 NotifyFocusEnter");
            LogPaneState("[A] 聚焦之前");
            g.context.NotifyFocusEnter();
            Log("[A] NotifyFocusEnter 已调用（不显式 TryShow，看 Automatic 会不会弹）");
            LogPaneState("[A] 聚焦之后");
            g.phase = 1;
        }
        catch (winrt::hresult_error const& e)
        {
            Log("OSK：初始化抛 hresult 0x%08X：%ls", static_cast<unsigned>(e.code()),
                e.message().c_str());
            g.done = true;
        }
        catch (...)
        {
            Log("OSK：初始化抛未知异常");
            g.done = true;
        }
    }

    void TickOskSpike()
    {
        if (!g.started || g.done) return;

        const ULONGLONG now = GetTickCount64();
        const ULONGLONG elapsed = now - g.t0;

        // 阶段推进
        if (g.phase == 1 && elapsed >= kPhaseAEnd)
        {
            LogStatus("[A] 结束", elapsed);
            try
            {
                g.context.NotifyFocusLeave();
                if (g.pane) g.pane.TryHide();
            }
            catch (...) {}
            LogPaneState("[A] 收键盘之后");
            g.phase = 2;
            return;
        }
        if (g.phase == 2 && elapsed >= kPhaseBStart)
        {
            try
            {
                g.context.InputPaneDisplayPolicy(CoreTextInputPaneDisplayPolicy::Manual);
                Log("[B] 策略=Manual，NotifyFocusEnter + InputPane.TryShow");
                g.context.NotifyFocusEnter();
                g.tryShowCalled = true;
                g.tryShowResult = g.pane ? g.pane.TryShow() : false;
                Log("[B] TryShow 返回=%ls（这个值不可信，只看截图）",
                    g.tryShowResult ? L"true" : L"false");
            }
            catch (winrt::hresult_error const& e)
            {
                Log("[B] 抛 hresult 0x%08X：%ls", static_cast<unsigned>(e.code()),
                    e.message().c_str());
            }
            catch (...) { Log("[B] 抛未知异常"); }
            LogPaneState("[B] TryShow 之后");
            g.phase = 3;
            return;
        }
        if (g.phase == 3 && elapsed >= kPhaseBEnd)
        {
            LogStatus("[B] 结束", elapsed);
            try
            {
                auto inputView = CoreInputView::GetForCurrentView();
                if (inputView)
                {
                    const bool shown = inputView.TryShow(CoreInputViewKind::Gamepad);
                    Log("[C] CoreInputView.TryShow(Gamepad)=%ls", shown ? L"true" : L"false");
                }
            }
            catch (...) { Log("[C] TryShow(Gamepad) 抛异常"); }
            g.phase = 4;
            return;
        }
        if (g.phase == 4 && elapsed >= kPhaseCEnd)
        {
            LogStatus("[C] 结束", elapsed);
            try
            {
                g.context.NotifyFocusLeave();
                if (g.pane) g.pane.TryHide();
            }
            catch (...) {}
            LogPaneState("[C] 收键盘之后");
            g.phase = 5;
            return;
        }
        if (g.phase == 5 && elapsed >= kDoneAt)
        {
            Log("=== OSK 探针 v2 结束：TextUpdating=%d TextRequested=%d LayoutRequested=%d "
                "Showing=%d Hiding=%d 缓冲=\"%ls\" ===",
                g.textUpdating, g.textRequested, g.layoutRequested, g.showingEvents, g.hidingEvents,
                g.text.c_str());
            g.done = true;
            // 上下文留到进程结束：产品实现同样要求活到会话结束，这里不析构。
            return;
        }

        // 1 Hz 状态行
        if (now - g.lastLog >= 1000)
        {
            g.lastLog = now;
            LogStatus(g.phase == 1 ? "[A]" : (g.phase == 3 ? "[B]" : "[C]"), elapsed);
        }
    }
}
