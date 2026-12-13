// SPDX-License-Identifier: AGPL-3.0-or-later
// 导航栈：Push/Pop/Replace + OnEnter/OnLeave + 焦点记忆 + 帧驱动转场（160 ms 淡入+位移）。
//
// 关键语义：
//   · Push 时保存当前屏焦点 id、清空焦点；新屏 OnEnter；转场期间焦点框不画（host 负责）。
//   · Pop 时先清焦点、再 OnLeave；屏对象延迟到帧末才析构（见下）；恢复上一屏保存的焦点 id。
//   · 根屏 Pop 返回 false，调用方（UiHost）据此退出应用。
//   · 屏实例在栈里保持存活（返回时滚动位置/焦点序号自然保留）；UiHost 只让栈顶收输入。
//
// 延迟析构的由来（issue #12 / 实机 0.1.0.150 崩溃）：
//   导航可以由屏自己的 Frame/焦点回调触发（`Frame` 里倒计时切集、`Activate` 里 Pop），
//   而 `Navigation::Frame` 是用裸指针调 `top->Frame(...)` 的。若 Pop 当场 delete，
//   调用栈上还压着那个屏的方法，返回后继续碰 `this` 就是 use-after-free。
//   与 Qt `QObject::deleteLater`、Android `Handler.post` 同一语义：离场立刻 OnLeave
//   （拆桥、作废 token 不能拖），内存释放推到派发栈清空之后。
//
// 对屏的约束：收尾一律写在 OnLeave，析构函数只许释放成员。析构晚一帧执行，
// 任何「必须在离场瞬间完成」的动作都不能指望它（当前 40 个屏均无自定义析构，保持这样）。
#pragma once

#include "ui/framework/Focus.h"
#include "ui/framework/Screen.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ui
{

class ScreenRegistry;
class RenderFrame;
class TextMetrics;

class Navigation
{
public:
  Navigation(ScreenRegistry& registry, ScreenHost& host, FocusManager& focus);

  // 屏切换前回调：host 用来结束文本编辑（键盘不能把按键喂给已离开的屏）。
  void SetBeforeScreenChange(std::function<void()> callback) { m_beforeChange = std::move(callback); }

  bool Push(std::string_view id, ScreenParams params = {}, bool animate = true);
  bool PushRoot(std::unique_ptr<Screen> screen, ScreenParams params = {});
  bool Pop(); // false = 栈底（调用方退出应用）
  bool Replace(std::string_view id, ScreenParams params = {});
  // 清空整栈后以 id 重建根屏（等价官方登录成功后 finish()+startActivity 重建界面栈）。
  // 账号页「添加用户 / 切换服务器」用它把栈收敛成单屏，避免旧屏压在新首页底下。
  bool ResetRoot(std::string_view id, ScreenParams params = {});

  Screen* Top();
  Screen const* Top() const;
  Screen* Below();
  Screen const* Below() const;
  size_t Depth() const { return m_stack.size(); }

  bool InTransition() const { return m_transition; }
  void FinishTransition();

  void Frame(double dtSeconds);
  // 顺序由 host 保证：Layout → 焦点解析（FocusManager::EndFrame）→ Render。
  void Layout(TextMetrics& tm, Size canvas);
  void Render(RenderFrame& rf, Size canvas);

  void Shutdown();

  // 帧末调用：此时栈上没有任何屏的方法在执行，可以安全释放已离场的屏。
  // host 必须每帧调一次（见 UiHostImpl::Frame 末尾）；Shutdown 内部也会调。
  void DrainRetired();

  std::string const& TopId() const;
  std::string const& BelowId() const;

private:
  struct Entry
  {
    std::unique_ptr<Screen> screen;
    ScreenParams params;
    std::string focusId; // 离开本屏时的焦点 id（返回时恢复）
    std::string id;
  };

  bool Enter(Entry& entry, bool animate);
  void StoreFocusOfTop();
  void BeginTransition(bool push);

  ScreenRegistry& m_registry;
  ScreenHost& m_host;
  FocusManager& m_focus;
  std::function<void()> m_beforeChange;
  std::vector<Entry> m_stack;
  // 已 OnLeave、等待帧末析构的屏（延迟析构，理由见文件头）。
  std::vector<std::unique_ptr<Screen>> m_retired;
  bool m_transition = false;
  float m_transitionT = 0.0f;
  bool m_transitionPush = true;
};

} // namespace ui
