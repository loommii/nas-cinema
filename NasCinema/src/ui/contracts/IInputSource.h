// SPDX-License-Identifier: AGPL-3.0-or-later
// 输入契约。
//
// 输入只在 UI 线程（= CoreWindow 线程）采集，不跨线程：App 的按键回调把事件塞进
// framework 的待处理队列，host->Input() 时由框架消费。重复键由宿主产生（按住 500 ms 后
// 每 100 ms 一次，与 C# 版 Xbox 手柄语义一致），框架不再自行计时。
#pragma once

#include "ui/contracts/UiTypes.h"

#include <cstdint>
#include <string_view>

namespace ui
{

// Xbox 手柄 / 键盘（PC 调试）统一映射；数值稳定，便于日志与自测
enum class Key : int
{
  None = 0,
  A = 1,          // 确认（CoreWindow 的 VirtualKey::GamepadA）
  B = 2,          // 返回 / 层级返回（GamepadB）
  X = 3,          // 次要动作（搜索、切换视图）
  Y = 4,          // 预留（收藏等）
  DPadUp = 10,
  DPadDown = 11,
  DPadLeft = 12,
  DPadRight = 13,
  LeftThumbUp = 20,
  LeftThumbDown = 21,
  LeftThumbLeft = 22,
  LeftThumbRight = 23,
  LeftShoulder = 30,   // 上一个 tab
  RightShoulder = 31,  // 下一个 tab
  View = 40,           // 视图切换（C# 版：播放信息/设置 tab）
  Menu = 41,           // 菜单（C# 版：设置入口）
  Escape = 50,         // 键盘调试用
  Enter = 51,
  Backspace = 52,
  Up = 60, Down = 61, Left = 62, Right = 63, // 键盘方向键
  Tab = 70,                                   // 焦点序兜底（键盘调试/自动化用）；数值固定，不得重编号
};

enum class InputKind : int
{
  KeyDown = 0,
  KeyUp = 1,
  Repeat = 2,    // 按住产生的重复（宿主产生）
  Thumb = 3,     // 摇杆移动（连续量，dx/dy ∈ [-1,1]）
  // 字符输入：系统虚拟键盘（Xbox）与 PC 硬件键盘的统一入口，也是 Xbox 上文本域的主通道
  // （系统键盘弹出后，字符经 CoreTextEditContext 的 TextUpdating 或这里的 Char 事件送达，
  // 见 ITextInput；不是「仅 PC 调试用」）。
  Char = 4,
};

struct InputEvent
{
  InputKind kind = InputKind::KeyDown;
  Key key = Key::None;
  float dx = 0.0f;
  float dy = 0.0f;
  uint32_t codepoint = 0;  // InputKind::Char 时有效（UTF-32）
  // 非重复键的 KeyUp 丢失兜底（issue #68）：InputSource 在按住过期（1500ms）时会补发一条
  // 该键的 KeyUp 并置此标记。消费者按普通 KeyUp 同等对待（让按下状态机确定性复位）；
  // 区分它只为日志/自测断言。
  bool synthetic = false;
};

// 文本输入的两条来源（都在 UI 线程送达，不需要额外同步）：
//   · 系统虚拟键盘（Xbox）→ ITextInput 的 CoreTextEditContext 回调（首选路径）；
//   · 硬件键盘（PC / 主机插 USB 键盘）→ 这里的 Char 事件或 ITextInput::OnKey。
// 屏只认 ITextInput；IInputSource 只负责把原始事件送到宿主。

// 宿主采集来源：App.cpp 的 CoreWindow 事件回调 → Push → host->Input() 消费
class IInputSource
{
public:
  virtual ~IInputSource() = default;

  // 生产者（App/CoreWindow 回调）调用；实现必须线程安全、非阻塞、队列满则丢最旧
  virtual void Push(InputEvent const& ev) = 0;

  // 消费者（UI 线程）调用；无事件返回 false
  virtual bool Poll(InputEvent& out) = 0;

  // 清空（切屏/弹窗时丢弃过期按键，避免「返回键在下一屏生效」）
  virtual void Flush() = 0;
};

} // namespace ui
