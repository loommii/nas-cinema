// SPDX-License-Identifier: AGPL-3.0-or-later
// 屏侧文本框：把 ITextInput（系统虚拟键盘 / 硬件键盘）接到一个可视输入框。
//
// 屏只负责：
//   · 焦点进入 + A → 调 BeginEdit（caretRect 用设计画布坐标）；
//   · 每帧按 text/caret 画文本与光标（光标闪烁由 dt 驱动）；
//   · 收到 OnOccluded 后把输入区上移，保证输入框不被键盘盖住；
//   · Submitted = 提交、Cancelled = 取消；取消不回滚（系统键盘逐字同步文本），
//     屏不该假设取消能还原初始文本（见 ITextInput::EndEdit）。
#pragma once

#include "ui/contracts/IDrawContext.h"
#include "ui/contracts/ITextInput.h"
#include "ui/framework/Style.h"

#include <functional>
#include <string>

namespace ui::screens
{

class TextEditBox final : public ITextInputSink
{
public:
  using Changed = std::function<void()>;
  using Closed = std::function<void(TextInputCloseReason)>;

  // 绑定输入后端与初始文本；changed/closed 都在 UI 线程（系统键盘的 TSF 回调经
  // ITextInput::Frame 落地后才回调这里，不在 TSF 的栈上）。
  void Configure(ITextInput* input, std::wstring initial, Changed changed, Closed closed,
                 bool password = false);

  bool BeginEdit(Rect const& caretRect);
  void EndEdit(bool commit);
  void UpdateCaretRect(Rect const& caretRect);

  bool Editing() const { return m_editing; }
  std::wstring const& Text() const { return m_text; }
  size_t Caret() const { return m_caret; }
  Rect const& Occluded() const { return m_occluded; }
  void SetText(std::wstring text);
  void SetPassword(bool password) { m_password = password; }
  bool IsPassword() const { return m_password; }

  // ---- ITextInputSink ----
  void OnTextUpdated(TextInputState const& state) override;
  void OnCompositionChanged(std::wstring_view) override {}
  void OnClosed(TextInputCloseReason reason) override;
  void OnOccluded(Rect const& occluded) override;

  // 绘制：box 为输入框矩形；focused 决定边框 2dp/4dp 白。
  // fill 是框内底色：官方 TvEditView（`bg_edit_view_selector`）只描边不填底，传透明即可；
  // 默认的 fill_fill_2 留给填底的输入框（如搜索页）。
  void Render(IDrawContext& dc, Rect const& box, bool focused, bool caretVisible,
              float fontSize = 32.0f, float radius = 16.0f,
              wchar_t const* placeholder = L"", Color const& fill = style::fillFill2) const;

  // 文本实际宽度（用于把 caret 画在正确位置）。
  float TextWidth(IDrawContext& dc, float fontSize) const;

private:
  ITextInput* m_input = nullptr;
  std::wstring m_text;
  size_t m_caret = 0;
  bool m_editing = false;
  bool m_password = false;
  Rect m_occluded{};
  Changed m_changed;
  Closed m_closed;
};

} // namespace ui::screens
