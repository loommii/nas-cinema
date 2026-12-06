// SPDX-License-Identifier: AGPL-3.0-or-later
// 文本输入契约。
//
// 平台口径（2026-12-01 主机实测订正，别再按「纯 CoreWindow 召不出系统键盘」写）：
//   系统虚拟键盘在纯 CoreWindow（无 XAML）UWP 里也能弹出来，条件是两步同时做：
//   ① `CoreTextEditContext` 已聚焦（`NotifyFocusEnter`）② 显式请求输入面板（`InputPane::TryShow`）。
//   判据只看截图：`TryShow()` 的返回值只表示「请求被受理」，`InputPane.Visible` / `OccludedRect`
//   在主机上恒为 false / 0×0（键盘明明在屏幕上）。屏不要依赖任何「键盘可见性」信号。
//
// 重入约束（t98 卡死事故，改实现前必读）：
//   TSF 回调（TextUpdating / SelectionRequested / LayoutRequested / SelectionUpdating / FocusRemoved）
//   是文本服务在 UI 线程上同步调进来的。回调里再调 TSF（`Notify*`）、`InputPane`
//   （`TryHide` / `OccludedRect`）或 `CoreWindow::GetForCurrentThread()`，会与文本服务互相等待：
//   主机实测编辑会话一开就冻住，5 秒后看门狗报「主线程未推进」，画面与手柄全部无响应。
//   所以实现必须把回调里攒下的动作（通知屏、同步布局、重算遮挡、结束会话）推迟到 `Frame()`
//   落地；sink 回调也一律从 `Frame()` 发出 —— 屏在 `OnTextUpdated` 里再调 `UpdateCaretRect`
//   才是安全的（那次调用发生在应用线程，而不是 TSF 的栈上）。
//
// 输入通道（两条，互斥）：字符要么经 TSF（`TextUpdating`，含 IME/拼音候选）到达，
//   要么经窗口字符事件（`InputKind::Char`）到达。本会话收到过 TextUpdating，或系统键盘
//   已被受理（`TryShow` 返回 true）时，窗口字符一律丢弃；两者都不成立（PC 桌面无软键盘）
//   才用窗口字符。两条都取会重复插入，只取 TSF 则 PC 上完全打不出字。
//
// 后端（由宿主注入，屏不感知；本应用只有一个）：
//   `SystemTextInput`（`TextInputBackend::SystemOsk`）—— 系统虚拟键盘 + TSF，见其头文件。
//
// 遮挡区单位换算（OnOccluded）：回调里的 Rect 一律是设计画布单位（1920×1080 dip）。
// 实现内部拿到的 `InputPane.OccludedRect` 是窗口 DIP，按 letterbox 同一套变换换算后再交给 sink
// （`scale = min(sw/1920, sh/1080)`、`offset` 居中；与 `IDrawContext` 建立坐标时一致）。
// 主机上 `OccludedRect` 恒为 0 → 回调空 Rect → 屏不让位（系统键盘是覆盖层，收起后即可见）。
#pragma once

#include "ui/contracts/IInputSource.h"
#include "ui/contracts/UiTypes.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace ui
{

enum class TextInputBackend
{
  None = 0,       // 无可用后端（文本域应禁用）
  SystemOsk = 1,  // 系统虚拟键盘 + 窗口字符兜底（本应用唯一实现）
};

struct TextInputState
{
  std::wstring text;
  size_t caret = 0;              // 光标位置（0..text.size()）
  size_t selectionLength = 0;    // 选区长度（0 = 无选区）
  bool composing = false;        // IME 组合中
  std::wstring composition;      // IME 组合串（composing=true 时有效）
};

// 结束编辑的原因：地址/搜索需要区分「用户按了完成」与「被取消/被系统关掉」
enum class TextInputCloseReason
{
  Submitted = 0,        // 提交（回车 / 系统键盘的完成键 / 菜单键）→ 屏应当提交
  Cancelled,            // 用户取消（B / Escape）
  SystemDismissed,      // 系统键盘收起后又收到按键，或实现主动换会话
  FocusLost,            // FocusRemoved：系统收走焦点
};

// UI 侧（屏/控件）实现，接收编辑结果与遮挡信息
class ITextInputSink
{
public:
  virtual ~ITextInputSink() = default;

  virtual void OnTextUpdated(TextInputState const& state) = 0;
  virtual void OnCompositionChanged(std::wstring_view composition) = 0;
  // 编辑会话结束；屏据此决定「提交」还是「保持输入框并把焦点还回去」。
  // 可能由 `Frame()`（TSF 提交/失焦）、`EndEdit()` 或 `SetSink`（换会话）触发，全部在应用线程。
  virtual void OnClosed(TextInputCloseReason reason) = 0;
  // 键盘遮挡的设计画布区域（见上方单位换算；空 Rect = 无遮挡）。
  // 屏要据此让位（上移输入框/缩短列表），否则输入行会被键盘盖住。
  virtual void OnOccluded(Rect const& occluded) = 0;
};

class ITextInput
{
public:
  virtual ~ITextInput() = default;

  virtual TextInputBackend Backend() const = 0;
  virtual bool IsAvailable() const = 0;  // false → 屏应禁用文本域并给替代路径
  // 是否处于编辑会话中（宿主据此决定按键先交给谁）
  virtual bool Editing() const = 0;

  // 绑定接收方。换 sink 会先结束旧会话（OnClosed 打到旧 sink），再换成新的 ——
  // 这样「A 框还在编辑就切到 B 框」不会让 B 收到不属于它的关闭通知（t98 审查 #4）。
  virtual void SetSink(ITextInputSink* sink) = 0;

  // 进入编辑：caretRect 用设计画布坐标（IME 候选窗/遮挡计算都基于它）。
  // password=true 时后端要关掉 IME 学习/联想（TSF 的 Password 输入范围），
  // 并且不得把内容写进任何日志 —— playback.log 会被 Device Portal 整份拉走。
  virtual bool BeginEdit(Rect const& caretRect, std::wstring_view initialText,
                         bool password = false) = 0;
  // 光标移动/内容变化后上报，驱动候选窗定位与遮挡区重算
  virtual void UpdateCaretRect(Rect const& caretRect) = 0;
  // commit=true 提交、false 取消；之后的文本以 sink 收到的最新一次为准。
  // 系统键盘路径不回滚（字符已逐字同步给屏），屏不要假设取消会还原文本。
  virtual void EndEdit(bool commit) = 0;

  // 编辑期间宿主把按键/字符事件先交给实现（返回 true = 已消费）。
  // 系统键盘接管时实现会返回 false 并结束编辑：那时按键属于应用。
  virtual bool OnKey(InputEvent const& ev) = 0;

  // 宿主每帧调用一次（应用线程）。实现把 TSF 回调攒下的状态在此落地：通知屏、
  // 同步布局、重算遮挡、执行待结束的会话。平台调用只能在这里或屏的主动调用里发生，
  // 不能发生在 TSF 回调栈上（见文件头的重入约束）。
  virtual void Frame(double dtSeconds) = 0;
};

} // namespace ui
