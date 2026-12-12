// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/framework/SystemTextInput.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Text.Core.h>
#include <winrt/Windows.UI.ViewManagement.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>

#include "Log.h"

namespace ui
{
namespace
{
using namespace winrt::Windows::UI::Core;
using namespace winrt::Windows::UI::Text::Core;
using namespace winrt::Windows::UI::ViewManagement;

constexpr float kCanvasW = 1920.0f;
constexpr float kCanvasH = 1080.0f;

// 设计画布 ↔ 窗口 DIP 的换算（letterbox，与 D2D 后端建立坐标时同一套公式）。
struct CanvasMapping
{
  float scale = 1.0f;
  float offsetX = 0.0f;
  float offsetY = 0.0f;
};

// 只准在应用线程调用：TSF 回调里调 `CoreWindow::GetForCurrentThread()` 会与文本服务
// 互相等待（t98 主机卡死）。缓存值在 BeginEdit / UpdateCaretRect / Frame 里刷新。
CanvasMapping MeasureMapping()
{
  CanvasMapping m;
  try
  {
    auto window = CoreWindow::GetForCurrentThread();
    if (!window) return m;
    const auto bounds = window.Bounds();
    if (bounds.Width <= 1.0f || bounds.Height <= 1.0f) return m;
    m.scale = std::min(bounds.Width / kCanvasW, bounds.Height / kCanvasH);
    if (m.scale <= 0.0f) m.scale = 1.0f;
    m.offsetX = (bounds.Width - kCanvasW * m.scale) * 0.5f;
    m.offsetY = (bounds.Height - kCanvasH * m.scale) * 0.5f;
  }
  catch (...)
  {
  }
  return m;
}

// 请求键盘到键盘上屏要 2–4 秒（主机实测有快有慢）：这期间应用仍收得到按键，而按键都不是
// 给输入框的（输入框还没有键盘）。只保留「取消 / 提交」两个明确意图，其余全部吞掉 ——
// 否则等键盘时按一下方向键，会话就被当成「键盘已收起」结束了。
constexpr auto kShowGrace = std::chrono::milliseconds(5000);

// 撤销事件订阅的公共壳。InputPane 是视图级单例，生命周期比本对象长：
// 不撤销就会在销毁后收到迟到的 Hiding（主机实测晚到数秒），lambda 里的 this 已经悬空。
template <typename RevokeFn>
void RevokeToken(std::optional<winrt::event_token>& token, RevokeFn&& revoke)
{
  if (!token) return;
  try
  {
    revoke(*token);
  }
  catch (...)
  {
  }
  token.reset();
}
} // namespace

struct SystemTextInput::Impl
{
  ITextInputSink* sink = nullptr;

  CoreTextEditContext context{nullptr};
  InputPane pane{nullptr};
  bool contextReady = false;
  bool paneHooked = false;

  std::optional<winrt::event_token> tokTextUpdating;
  std::optional<winrt::event_token> tokTextRequested;
  std::optional<winrt::event_token> tokSelectionRequested;
  std::optional<winrt::event_token> tokSelectionUpdating;
  std::optional<winrt::event_token> tokLayoutRequested;
  std::optional<winrt::event_token> tokFocusRemoved;
  std::optional<winrt::event_token> tokPaneShowing;
  std::optional<winrt::event_token> tokPaneHiding;

  bool editing = false;
  bool closing = false;   // Close() 内部：FocusRemoved 不算用户操作

  // 字符通道门：两者任一成立就丢弃窗口字符（见 ITextInput.h 的「输入通道」）。
  bool tsfActive = false;      // 本会话确实收到过 TextUpdating
  bool keyboardShown = false;  // TryShow 被受理
  bool windowCharDropped = false;  // 只记一次丢弃日志，避免每键一行

  // 请求键盘的时刻：上屏前的几秒里方向键要吞掉（见 kShowGrace）。
  std::chrono::steady_clock::time_point showRequestedAt{};
  bool WithinShowGrace() const
  {
    return keyboardShown && !tsfActive &&
           std::chrono::steady_clock::now() - showRequestedAt < kShowGrace;
  }

  bool password = false;

  std::wstring text;
  size_t caret = 0;
  size_t selection = 0;
  Rect caretRect{};
  CanvasMapping mapping{};

  // TSF 回调只写这些标志；平台调用与 sink 通知在 Frame() 里落地（t98 重入约束）。
  bool textDirty = false;
  bool layoutDirty = false;
  bool occlusionDirty = false;
  bool closePending = false;
  TextInputCloseReason pendingReason = TextInputCloseReason::SystemDismissed;

  ~Impl() { RevokeAll(); }

  void EnsureContext();
  void HookPane();
  void RevokeAll();
  void SyncText();   // 全量同步文本 + 选区给文本服务
  void SyncLayout(); // 只同步布局（光标位置变了）
  void PushText();   // 通知屏：文本/光标变了
  void UpdateOcclusion();
  void Close(TextInputCloseReason reason);
  void Insert(std::wstring_view insertion);
  void Backspace();
};

void SystemTextInput::Impl::EnsureContext()
{
  if (contextReady) return;
  try
  {
    auto manager = CoreTextServicesManager::GetForCurrentView();
    if (!manager)
    {
      FnTv::Log("UI 输入：没有 CoreTextServicesManager，只能收窗口字符事件");
      return;
    }
    context = manager.CreateEditContext();
    if (!context)
    {
      FnTv::Log("UI 输入：CreateEditContext 返回空，只能收窗口字符事件");
      return;
    }

    context.Name(L"fntv-text");
    context.InputScope(CoreTextInputScope::Text);
    // Manual：由本应用决定何时弹/收。Automatic 在主机上也能弹，但触发时机与收键盘不可控。
    context.InputPaneDisplayPolicy(CoreTextInputPaneDisplayPolicy::Manual);

    tokTextUpdating = context.TextUpdating(
        [this](CoreTextEditContext const&, CoreTextTextUpdatingEventArgs const& args) {
          if (!editing)
          {
            args.Result(CoreTextTextUpdatingResult::Failed);
            return;
          }

          const auto range = args.Range();
          const std::wstring incoming(args.Text().c_str());
          const int32_t start = range.StartCaretPosition;
          const int32_t end = range.EndCaretPosition;
          if (start < 0 || end < start || static_cast<size_t>(end) > text.size())
          {
            FnTv::Log("UI 输入：TSF 写入越界 start=%d end=%d 长度=%zu", start, end, text.size());
            args.Result(CoreTextTextUpdatingResult::Failed);
            return;
          }

          text.replace(static_cast<size_t>(start), static_cast<size_t>(end - start), incoming);
          caret = static_cast<size_t>(start) + incoming.size();
          selection = 0;
          const auto sel = args.NewSelection();
          if (sel.EndCaretPosition >= 0 && static_cast<size_t>(sel.EndCaretPosition) <= text.size())
          {
            caret = static_cast<size_t>(sel.EndCaretPosition);
            const int32_t selStart =
                std::clamp<int32_t>(sel.StartCaretPosition, 0, static_cast<int32_t>(caret));
            selection = caret - static_cast<size_t>(selStart);
          }
          args.Result(CoreTextTextUpdatingResult::Succeeded);
          tsfActive = true;
          textDirty = true;
          layoutDirty = true;

          // 系统键盘的「完成」键在部分输入法下送 \r/\n：当作提交，别把回车塞进地址框。
          if (text.find_first_of(L"\r\n") != std::wstring::npos)
          {
            text.erase(std::remove_if(text.begin(), text.end(),
                                      [](wchar_t c) { return c == L'\r' || c == L'\n'; }),
                       text.end());
            caret = text.size();
            selection = 0;
            closePending = true;
            pendingReason = TextInputCloseReason::Submitted;
          }
        });

    // 文本服务要「当前全部文本」时必须回填，否则系统键盘的输入行是空的。
    tokTextRequested = context.TextRequested(
        [this](CoreTextEditContext const&, CoreTextTextRequestedEventArgs const& args) {
          args.Request().Text(winrt::hstring(text));
        });

    // 选区不回填，部分输入法下 TextUpdating 根本不来（社区已知坑）。
    tokSelectionRequested = context.SelectionRequested(
        [this](CoreTextEditContext const&, CoreTextSelectionRequestedEventArgs const& args) {
          CoreTextRange sel{};
          sel.StartCaretPosition = static_cast<int32_t>(caret);
          sel.EndCaretPosition = static_cast<int32_t>(caret + selection);
          args.Request().Selection(sel);
        });

    tokSelectionUpdating = context.SelectionUpdating(
        [this](CoreTextEditContext const&, CoreTextSelectionUpdatingEventArgs const& args) {
          const auto sel = args.Selection();
          if (sel.EndCaretPosition >= 0 && static_cast<size_t>(sel.EndCaretPosition) <= text.size())
            caret = static_cast<size_t>(sel.EndCaretPosition);
          selection = (sel.EndCaretPosition > sel.StartCaretPosition)
                          ? static_cast<size_t>(sel.EndCaretPosition - sel.StartCaretPosition)
                          : 0;
          args.Result(CoreTextSelectionUpdatingResult::Succeeded);
          tsfActive = true;
          textDirty = true;
        });

    // IME 候选窗位置：把输入框的设计画布矩形换算成窗口 DIP 交给系统。
    // 只用缓存的 mapping —— 这里在 TSF 的栈上，不许碰 CoreWindow（t98）。
    tokLayoutRequested = context.LayoutRequested(
        [this](CoreTextEditContext const&, CoreTextLayoutRequestedEventArgs const& args) {
          auto request = args.Request();
          if (request.IsCanceled()) return;
          auto bounds = request.LayoutBounds();
          const float w = std::max(1.0f, caretRect.w * mapping.scale);
          const float h = std::max(1.0f, caretRect.h * mapping.scale);
          bounds.TextBounds(winrt::Windows::Foundation::Rect{
              mapping.offsetX + caretRect.x * mapping.scale,
              mapping.offsetY + caretRect.y * mapping.scale, w, h});
        });

    // 系统可能强行收走焦点（切场景、其他系统 UI 抢焦点）：标记待收尾，Frame 里再 Close。
    tokFocusRemoved = context.FocusRemoved(
        [this](CoreTextEditContext const&, winrt::Windows::Foundation::IInspectable const&) {
          FnTv::Log("UI 输入：FocusRemoved（等 Frame 收尾）");
          if (editing && !closing)
          {
            closePending = true;
            pendingReason = TextInputCloseReason::FocusLost;
          }
        });

    contextReady = true;
    FnTv::Log("UI 输入：编辑上下文就绪（CoreTextEditContext）");
  }
  catch (winrt::hresult_error const& e)
  {
    FnTv::Log("UI 输入：建编辑上下文失败 hresult 0x%08X", static_cast<unsigned>(e.code()));
  }
  catch (...)
  {
    FnTv::Log("UI 输入：建编辑上下文抛未知异常");
  }
}

void SystemTextInput::Impl::HookPane()
{
  if (paneHooked) return;
  try
  {
    pane = InputPane::GetForCurrentView();
  }
  catch (...)
  {
    pane = nullptr;
  }
  if (!pane) return;
  paneHooked = true;

  // 这两个事件只用来标脏：回调里读 OccludedRect 会把输入面板拉回自己的栈（t98）。
  tokPaneShowing = pane.Showing([this](InputPane const&, InputPaneVisibilityEventArgs const&) {
    FnTv::Log("UI 输入：键盘弹出事件（主机 occluded 恒 0，看不到可见性）");
    occlusionDirty = true;
  });
  tokPaneHiding = pane.Hiding([this](InputPane const&, InputPaneVisibilityEventArgs const&) {
    FnTv::Log("UI 输入：键盘收起事件（编辑=%d）", editing ? 1 : 0);
    // 不在这里结束编辑：主机上 Hiding 会晚到几秒，可能误伤紧接着的下一次编辑。
    // 真正的判据是「键盘还开着时应用收不到按键；一旦收到就说明键盘已收起」（见 OnKey）。
    occlusionDirty = true;
  });
}

void SystemTextInput::Impl::RevokeAll()
{
  if (context)
  {
    RevokeToken(tokTextUpdating, [this](winrt::event_token t) { context.TextUpdating(t); });
    RevokeToken(tokTextRequested, [this](winrt::event_token t) { context.TextRequested(t); });
    RevokeToken(tokSelectionRequested,
                [this](winrt::event_token t) { context.SelectionRequested(t); });
    RevokeToken(tokSelectionUpdating, [this](winrt::event_token t) { context.SelectionUpdating(t); });
    RevokeToken(tokLayoutRequested, [this](winrt::event_token t) { context.LayoutRequested(t); });
    RevokeToken(tokFocusRemoved, [this](winrt::event_token t) { context.FocusRemoved(t); });
  }
  if (pane)
  {
    RevokeToken(tokPaneShowing, [this](winrt::event_token t) { pane.Showing(t); });
    RevokeToken(tokPaneHiding, [this](winrt::event_token t) { pane.Hiding(t); });
  }
}

void SystemTextInput::Impl::SyncText()
{
  if (!contextReady) return;
  try
  {
    CoreTextRange modified{};
    modified.StartCaretPosition = 0;
    modified.EndCaretPosition = static_cast<int32_t>(text.size());
    CoreTextRange sel{};
    sel.StartCaretPosition = static_cast<int32_t>(caret);
    sel.EndCaretPosition = static_cast<int32_t>(caret + selection);
    context.NotifyTextChanged(modified, static_cast<int32_t>(text.size()), sel);
    context.NotifySelectionChanged(sel);
    context.NotifyLayoutChanged();
  }
  catch (...)
  {
  }
}

void SystemTextInput::Impl::SyncLayout()
{
  if (!contextReady) return;
  try
  {
    context.NotifyLayoutChanged();
  }
  catch (...)
  {
  }
}

void SystemTextInput::Impl::PushText()
{
  if (!sink) return;
  TextInputState state;
  state.text = text;
  state.caret = std::min(caret, text.size());
  state.selectionLength = selection;
  sink->OnTextUpdated(state);
}

void SystemTextInput::Impl::UpdateOcclusion()
{
  if (!sink) return;
  Rect occluded{};
  if (paneHooked && pane)
  {
    try
    {
      const auto r = pane.OccludedRect();
      const CanvasMapping m = MeasureMapping();
      if (r.Width > 0.0f && r.Height > 0.0f)
      {
        const float x = (r.X - m.offsetX) / m.scale;
        const float y = (r.Y - m.offsetY) / m.scale;
        const float w = r.Width / m.scale;
        const float h = r.Height / m.scale;
        occluded = Rect{std::max(0.0f, x), std::max(0.0f, y), std::min(w, kCanvasW),
                        std::min(h, kCanvasH)};
      }
    }
    catch (...)
    {
    }
  }
  sink->OnOccluded(occluded);
}

void SystemTextInput::Impl::Close(TextInputCloseReason reason)
{
  if (!editing) return;
  editing = false;
  tsfActive = false;
  keyboardShown = false;
  windowCharDropped = false;
  closing = true;
  if (contextReady)
  {
    try
    {
      context.NotifyFocusLeave();
    }
    catch (...)
    {
    }
  }
  if (paneHooked && pane)
  {
    try
    {
      pane.TryHide();
    }
    catch (...)
    {
    }
  }
  closing = false;

  // 上面两个调用可能同步触发 Hiding 回调并置脏位：会话已结束，别让它们复活。
  textDirty = false;
  layoutDirty = false;
  occlusionDirty = false;
  closePending = false;

  // 只记长度与原因：playback.log 会被整份拉走，内容（尤其密码）不能落盘。
  FnTv::Log("UI 输入：结束编辑 reason=%d 长度=%zu", static_cast<int>(reason), text.size());

  ITextInputSink* target = sink;
  if (target)
  {
    target->OnOccluded(Rect{});
    target->OnClosed(reason);
  }
}

void SystemTextInput::Impl::Insert(std::wstring_view insertion)
{
  const size_t pos = std::min(caret, text.size());
  text.insert(pos, insertion.data(), insertion.size());
  caret = pos + insertion.size();
  selection = 0;
  SyncText();
  PushText();
}

void SystemTextInput::Impl::Backspace()
{
  if (text.empty()) return;
  const size_t pos = std::min(caret, text.size());
  if (pos == 0) return;
  text.erase(pos - 1, 1);
  caret = pos - 1;
  selection = 0;
  SyncText();
  PushText();
}

SystemTextInput::SystemTextInput() : m_impl(std::make_unique<Impl>()) {}

SystemTextInput::~SystemTextInput()
{
  if (m_impl && m_impl->editing) m_impl->Close(TextInputCloseReason::SystemDismissed);
}

bool SystemTextInput::Editing() const
{
  return m_impl && m_impl->editing;
}

void SystemTextInput::SetSink(ITextInputSink* sink)
{
  Impl& s = *m_impl;
  // 换 sink 等于换输入对象：先把旧会话收尾（OnClosed 打在旧 sink 上），
  // 否则新 box 会收到不属于它的关闭通知，留下「editing=true 但没有 sink」的僵尸会话。
  if (sink != s.sink && s.editing) s.Close(TextInputCloseReason::SystemDismissed);
  s.sink = sink;
}

bool SystemTextInput::BeginEdit(Rect const& caretRect, std::wstring_view initialText, bool password)
{
  Impl& s = *m_impl;
  if (s.editing) s.Close(TextInputCloseReason::SystemDismissed);  // 正常由 SetSink 收尾，这里只防御

  s.text.assign(initialText.data(), initialText.size());
  s.caret = s.text.size();
  s.selection = 0;
  s.caretRect = caretRect;
  s.password = password;
  s.mapping = MeasureMapping();

  s.EnsureContext();
  s.HookPane();

  s.editing = true;
  s.tsfActive = false;
  s.keyboardShown = false;
  s.windowCharDropped = false;
  s.textDirty = false;
  s.layoutDirty = false;
  s.occlusionDirty = false;
  s.closePending = false;

  if (s.contextReady)
  {
    try
    {
      // 密码框关掉 IME 学习/联想：否则候选词会记住账号密码。
      s.context.InputScope(password ? CoreTextInputScope::Password : CoreTextInputScope::Text);
    }
    catch (...)
    {
    }
    s.SyncText();
    try
    {
      s.context.NotifyFocusEnter();
    }
    catch (...)
    {
    }
    try
    {
      if (s.pane) s.keyboardShown = s.pane.TryShow();
    }
    catch (...)
    {
    }
    if (s.keyboardShown) s.showRequestedAt = std::chrono::steady_clock::now();
    // 返回值只代表「请求被受理」，不代表已经弹出（主机上恒为 true，PC 上可能为 false）。
    FnTv::Log("UI 输入：开始编辑（密码=%d 文本长度=%zu）TryShow=%d", password ? 1 : 0,
              s.text.size(), s.keyboardShown ? 1 : 0);
  }
  else
  {
    FnTv::Log("UI 输入：开始编辑（无编辑上下文，走窗口字符事件）");
  }

  s.UpdateOcclusion();
  return true;
}

void SystemTextInput::UpdateCaretRect(Rect const& caretRect)
{
  Impl& s = *m_impl;
  s.caretRect = caretRect;
  if (!s.editing) return;
  s.mapping = MeasureMapping();
  s.SyncLayout();
}

void SystemTextInput::EndEdit(bool commit)
{
  m_impl->Close(commit ? TextInputCloseReason::Submitted : TextInputCloseReason::Cancelled);
}

bool SystemTextInput::OnKey(InputEvent const& ev)
{
  Impl& s = *m_impl;
  if (!s.editing) return false;

  // TSF 已经排了「结束会话」（例如送来了 \r）：先落地，按键不再交给应用，免得多走一次导航。
  if (s.closePending)
  {
    s.closePending = false;
    s.Close(s.pendingReason);
    return true;
  }

  // 抬起/摇杆事件不改变文本，也不代表「键盘收起」：必须原样吞掉，
  // 否则「按 A 进入编辑」那条事件的 KeyUp 会立刻把会话关掉。
  if (ev.kind == InputKind::KeyUp || ev.kind == InputKind::Thumb) return true;

  if (ev.kind == InputKind::Char)
  {
    // 窗口通道把退格也当字符送（0x08）；0x7F 是 Delete，单行输入框里同样当退格。
    if (ev.codepoint == 0x08 || ev.codepoint == 0x7F)
    {
      s.Backspace();
      return true;
    }

    // 字符只认一条通道：TSF 或系统键盘接管了就丢弃窗口字符（否则重复插入）；
    // 两个都不成立（PC 桌面无软键盘）才用窗口字符兜底。
    if (s.tsfActive || s.keyboardShown)
    {
      if (!s.windowCharDropped)
      {
        s.windowCharDropped = true;
        FnTv::Log("UI 输入：窗口字符交 TSF 处理（tsf=%d 键盘=%d），本会话不再记丢弃",
                  s.tsfActive ? 1 : 0, s.keyboardShown ? 1 : 0);
      }
      return true;
    }

    if (ev.codepoint >= 0x20)
    {
      const wchar_t ch = static_cast<wchar_t>(ev.codepoint);
      s.Insert(std::wstring_view(&ch, 1));
    }
    return true;
  }

  if (ev.kind == InputKind::KeyDown || ev.kind == InputKind::Repeat)
  {
    // 键盘还没上屏的等待期：只认取消、提交与退格，其余按键吞掉（见 kShowGrace）。
    if (s.WithinShowGrace())
    {
      if (ev.key == Key::B || ev.key == Key::Escape)
      {
        s.Close(TextInputCloseReason::Cancelled);
        return true;
      }
      if (ev.key == Key::Enter || ev.key == Key::Menu)
      {
        s.Close(TextInputCloseReason::Submitted);
        return true;
      }
      // 退格是明确的编辑意图（地址框预填后清空），等待期也照做。
      if (ev.key == Key::Backspace)
      {
        s.Backspace();
        return true;
      }
      return true;
    }

    if (ev.key == Key::Backspace)
    {
      s.Backspace();
      return true;
    }
    if (ev.key == Key::Enter || ev.key == Key::Menu)
    {
      s.Close(TextInputCloseReason::Submitted);
      return true;
    }
    if (ev.key == Key::B || ev.key == Key::Escape)
    {
      s.Close(TextInputCloseReason::Cancelled);
      return true;
    }
  }

  // 其余按键：系统键盘开着时应用根本收不到；能收到就说明键盘已收起。
  // 先结束编辑（保留已输入的文本），再把事件交回宿主照常分发 —— 否则会卡在「输入态」。
  s.Close(TextInputCloseReason::SystemDismissed);
  return false;
}

void SystemTextInput::Frame(double)
{
  Impl& s = *m_impl;
  if (!s.editing) return;

  // 应用线程：窗口尺寸可能已变，刷新一次供 IME 候选窗使用（回调里只用这份缓存）。
  s.mapping = MeasureMapping();

  if (s.textDirty)
  {
    s.textDirty = false;
    s.PushText();
  }
  if (s.layoutDirty)
  {
    s.layoutDirty = false;
    s.SyncLayout();
  }
  if (s.occlusionDirty)
  {
    s.occlusionDirty = false;
    s.UpdateOcclusion();
  }
  if (s.closePending)
  {
    s.closePending = false;
    s.Close(s.pendingReason);
  }
}

} // namespace ui
