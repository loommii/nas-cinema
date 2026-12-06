// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/screens/TextEditBox.h"

#include "ui/framework/Style.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"

#include <algorithm>

namespace ui::screens
{

void TextEditBox::Configure(ITextInput* input, std::wstring initial, Changed changed,
                            Closed closed, bool password)
{
  m_input = input;
  m_text = std::move(initial);
  m_caret = m_text.size();
  m_changed = std::move(changed);
  m_closed = std::move(closed);
  m_password = password;
  m_editing = false;
}

bool TextEditBox::BeginEdit(Rect const& caretRect)
{
  if (!m_input || !m_input->IsAvailable()) return false;
  // SetSink 会先结束上一个输入框的会话（若还开着），再绑定到本框。
  m_input->SetSink(this);
  m_editing = m_input->BeginEdit(caretRect, m_text, m_password);
  if (!m_editing) m_input->SetSink(nullptr);
  m_caret = m_text.size();
  return m_editing;
}

void TextEditBox::EndEdit(bool commit)
{
  if (!m_input) return;
  if (m_editing) m_input->EndEdit(commit);
  m_editing = false;
  m_input->SetSink(nullptr);
}

void TextEditBox::UpdateCaretRect(Rect const& caretRect)
{
  if (m_input && m_editing) m_input->UpdateCaretRect(caretRect);
}

void TextEditBox::SetText(std::wstring text)
{
  m_text = std::move(text);
  m_caret = m_text.size();
}

void TextEditBox::OnTextUpdated(TextInputState const& state)
{
  m_text = state.text;
  m_caret = std::min(state.caret, m_text.size());
  if (m_changed) m_changed();
}

void TextEditBox::OnClosed(TextInputCloseReason reason)
{
  // 系统键盘逐字同步文本，取消也不回滚（见 ITextInput::EndEdit）；这里只结束编辑态并通知屏。
  m_editing = false;
  m_occluded = Rect{};
  if (m_input) m_input->SetSink(nullptr);
  if (m_closed) m_closed(reason);
}

void TextEditBox::OnOccluded(Rect const& occluded)
{
  m_occluded = occluded;
}

float TextEditBox::TextWidth(IDrawContext& dc, float fontSize) const
{
  TextStyle style = ui::screens::Text(fontSize, style::textTitle);
  if (!m_password) return dc.MeasureText(m_text, style).w;
  std::wstring masked(m_text.size(), L'\u2022');
  return dc.MeasureText(masked, style).w;
}

void TextEditBox::Render(IDrawContext& dc, Rect const& box, bool focused, bool caretVisible,
                         float fontSize, float radius, wchar_t const* placeholder,
                         Color const& fill) const
{
  if (fill.a > 0.0f) dc.FillRoundedRect(box, radius, fill);
  dc.StrokeRoundedRect(box, radius, focused ? 4.0f : 2.0f,
                       focused ? style::borderBorder4 : style::borderBorder0);

  const float padding = 24.0f;
  Rect textBox{box.x + padding, box.y, std::max(0.0f, box.w - padding * 2.0f), box.h};
  TextStyle textStyle = ui::screens::Text(fontSize, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);

  std::wstring shown;
  if (m_password)
    shown.assign(m_text.size(), L'\u2022');
  else
    shown = m_text;

  if (shown.empty() && placeholder && placeholder[0] != 0)
  {
    TextStyle hint = ui::screens::Text(fontSize, style::textTips, 400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(placeholder, textBox, hint);
  }
  else
  {
    dc.DrawText(shown, textBox, textStyle);
  }

  if (focused && m_editing && caretVisible)
  {
    const std::wstring prefix = shown.substr(0, std::min(m_caret, shown.size()));
    const float caretX = box.x + padding + dc.MeasureText(prefix, textStyle).w;
    const float caretTop = box.y + box.h * 0.5f - fontSize * 0.62f;
    dc.FillRect(Rect{caretX, caretTop, 2.0f, fontSize * 1.24f}, style::textTitle);
  }
}

} // namespace ui::screens
