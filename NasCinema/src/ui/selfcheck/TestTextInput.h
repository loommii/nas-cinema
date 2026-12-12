// SPDX-License-Identifier: AGPL-3.0-or-later
// 自检用文本输入替身（不是产品代码）。
//
// 为什么需要替身：真实现（framework/SystemTextInput）要 CoreWindow 与 TSF，
// 而离屏自检是控制台进程 —— CoreTextServicesManager::GetForCurrentView() 拿不到视图，
// 系统键盘也不可能出现。但「屏 ↔ 宿主的文本输入契约」仍要能测：
// 编辑会话开始/结束、字符与退格、提交/取消、遮挡区回调。
//
// 与真实现对齐的口径（改真实现时同步改这里，否则自检会测一个产品上不成立的行为）：
//   · 取消不回滚（系统键盘逐字同步）；
//   · 换 sink 会先结束旧会话（t98 审查 #4）；
//   · 字符通道门：TSF 已接管（SetSystemKeyboard(true) 或推过 TSF 文本）就丢弃窗口字符。
//     默认不模拟系统键盘 —— 离屏环境本来就没有，历史用例都走窗口字符通道；
//     要验证主机语义（键盘开着时窗口字符被丢弃）时显式打开。
#pragma once

#include "ui/contracts/ITextInput.h"

#include <algorithm>
#include <string>
#include <string_view>

namespace ui::selfcheck
{

class TestTextInput final : public ITextInput
{
public:
  TextInputBackend Backend() const override { return TextInputBackend::SystemOsk; }
  bool IsAvailable() const override { return true; }
  bool Editing() const override { return m_editing; }

  void SetSink(ITextInputSink* sink) override
  {
    if (sink != m_sink && m_editing) Close(TextInputCloseReason::SystemDismissed);
    m_sink = sink;
  }

  bool BeginEdit(Rect const& caretRect, std::wstring_view initialText,
                 bool password = false) override
  {
    if (m_editing) Close(TextInputCloseReason::SystemDismissed);
    m_editing = true;
    m_password = password;
    m_tsfActive = false;
    m_text.assign(initialText.data(), initialText.size());
    m_caret = m_text.size();
    m_caretRect = caretRect;
    ++m_sessions;
    if (m_sink) m_sink->OnOccluded(m_occluded);
    return true;
  }

  void UpdateCaretRect(Rect const& caretRect) override { m_caretRect = caretRect; }

  void EndEdit(bool commit) override
  {
    Close(commit ? TextInputCloseReason::Submitted : TextInputCloseReason::Cancelled);
  }

  bool OnKey(InputEvent const& ev) override
  {
    if (!m_editing) return false;
    if (ev.kind == InputKind::KeyUp || ev.kind == InputKind::Thumb) return true;

    if (ev.kind == InputKind::Char)
    {
      if (ev.codepoint == 0x08 || ev.codepoint == 0x7F)
      {
        Backspace();
        return true;
      }
      // 与真实现同一条门：TSF/系统键盘接管时不走窗口字符。
      if (m_tsfActive || m_keyboardShown) return true;
      if (ev.codepoint >= 0x20)
        Insert(std::wstring(1, static_cast<wchar_t>(ev.codepoint)));
      return true;
    }

    if (ev.kind == InputKind::KeyDown || ev.kind == InputKind::Repeat)
    {
      if (ev.key == Key::Backspace)
      {
        Backspace();
        return true;
      }
      if (ev.key == Key::Enter || ev.key == Key::Menu)
      {
        Close(TextInputCloseReason::Submitted);
        return true;
      }
      if (ev.key == Key::B || ev.key == Key::Escape)
      {
        Close(TextInputCloseReason::Cancelled);
        return true;
      }
    }

    // 与真实现一致：其余按键意味着「系统键盘已收起」，结束编辑后把事件交回宿主。
    Close(TextInputCloseReason::SystemDismissed);
    return false;
  }

  // 真实现把 TSF 回调攒到 Frame 落地；替身没有平台调用，直接即时生效。
  void Frame(double) override {}

  // ---- 自检注入/断言（产品侧没有这些接口） ----
  // 模拟主机：系统键盘已受理（真实现里是 TryShow 返回 true）。
  void SetSystemKeyboard(bool on) { m_keyboardShown = on; }
  // 模拟 TSF 送字：与 TextUpdating 一样在光标处插入，并关掉窗口字符通道。
  void PushTsfText(std::wstring_view s)
  {
    m_tsfActive = true;
    Insert(s);
  }
  void SetOccluded(Rect const& r)
  {
    m_occluded = r;
    if (m_editing && m_sink) m_sink->OnOccluded(r);
  }
  std::wstring const& Text() const { return m_text; }
  int Sessions() const { return m_sessions; }
  bool Password() const { return m_password; }

private:
  void PushText()
  {
    if (!m_sink) return;
    TextInputState state;
    state.text = m_text;
    state.caret = std::min(m_caret, m_text.size());
    m_sink->OnTextUpdated(state);
  }

  void Insert(std::wstring_view s)
  {
    const size_t pos = std::min(m_caret, m_text.size());
    m_text.insert(pos, s.data(), s.size());
    m_caret = pos + s.size();
    PushText();
  }

  void Backspace()
  {
    const size_t pos = std::min(m_caret, m_text.size());
    if (pos == 0) return;
    m_text.erase(pos - 1, 1);
    m_caret = pos - 1;
    PushText();
  }

  void Close(TextInputCloseReason reason)
  {
    if (!m_editing) return;
    m_editing = false;
    m_tsfActive = false;
    if (m_sink)
    {
      m_sink->OnOccluded(Rect{});
      m_sink->OnClosed(reason);
    }
  }

  ITextInputSink* m_sink = nullptr;
  bool m_editing = false;
  bool m_password = false;
  bool m_tsfActive = false;
  bool m_keyboardShown = false;
  std::wstring m_text;
  size_t m_caret = 0;
  int m_sessions = 0;
  Rect m_caretRect{};
  Rect m_occluded{};
};

} // namespace ui::selfcheck
