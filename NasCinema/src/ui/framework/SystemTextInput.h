// SPDX-License-Identifier: AGPL-3.0-or-later
// 系统虚拟键盘后端（`TextInputBackend::SystemOsk`），本应用唯一的文本输入实现。
//
// 不用 XAML 文本框是因为本工程是纯 CoreWindow（见 `.claude/rules/architecture.md`「播放器」一节），没有 XAML 宿主；
// 无 XAML 的等价官方通道是 `CoreTextEditContext` + `InputPane`。
// 只发 `TryShow`（t72 路径 C）或只聚焦（路径 A）都不可靠，主机实测「编辑上下文已聚焦 ∧
// 显式 TryShow」才稳定弹出（t97）。
//
// `InputPane.Visible` / `OccludedRect` 在主机上恒为 false / 0×0，不能用它们判断键盘是否可见；
// 本类不做「键盘在不在」的判断，只用它们算遮挡区。
//
// 线程/重入（t98）：TSF 回调里只改内存状态并置脏位，绝不调 TSF / `InputPane` / `CoreWindow`；
// 这些调用统一在 `Frame()`（宿主每帧、应用线程）里做。细节见 ITextInput.h。
//
// 字符通道默认只认 TSF（`TextUpdating`，含 IME/拼音候选）。窗口字符事件（`InputKind::Char`）
// 只在「本会话没收到过 TextUpdating ∧ 系统键盘没被受理」时兜底，即 PC 桌面无软键盘的场景；
// 两条通道都取会重复插入。
#pragma once

#include "ui/contracts/ITextInput.h"

#include <memory>
#include <string_view>

namespace ui
{

class SystemTextInput final : public ITextInput
{
public:
  SystemTextInput();
  ~SystemTextInput() override;

  // ---- ITextInput ----
  TextInputBackend Backend() const override { return TextInputBackend::SystemOsk; }
  bool IsAvailable() const override { return true; }
  bool Editing() const override;

  void SetSink(ITextInputSink* sink) override;

  bool BeginEdit(Rect const& caretRect, std::wstring_view initialText,
                 bool password = false) override;
  void UpdateCaretRect(Rect const& caretRect) override;
  void EndEdit(bool commit) override;
  bool OnKey(InputEvent const& ev) override;
  void Frame(double dtSeconds) override;

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace ui
