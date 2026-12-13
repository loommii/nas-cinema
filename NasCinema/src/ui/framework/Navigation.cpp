// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/framework/Navigation.h"

#include "ui/framework/Animator.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"

#include <utility>

namespace ui
{

Navigation::Navigation(ScreenRegistry& registry, ScreenHost& host, FocusManager& focus)
    : m_registry(registry), m_host(host), m_focus(focus)
{
}

void Navigation::StoreFocusOfTop()
{
  if (!m_stack.empty()) m_stack.back().focusId = m_focus.FocusedId();
}

void Navigation::BeginTransition(bool push)
{
  m_transition = true;
  m_transitionT = 0.0f;
  m_transitionPush = push;
}

void Navigation::FinishTransition()
{
  m_transition = false;
  m_transitionT = 1.0f;
}

bool Navigation::Push(std::string_view id, ScreenParams params, bool animate)
{
  std::unique_ptr<Screen> screen = m_registry.Create(id);
  if (!screen) return false;

  if (m_beforeChange) m_beforeChange();
  StoreFocusOfTop();
  m_focus.Clear();

  Entry entry;
  entry.screen = std::move(screen);
  entry.params = std::move(params);
  entry.id = std::string(id);
  m_stack.push_back(std::move(entry));

  Entry& current = m_stack.back();
  current.screen->Attach(m_host);
  current.screen->OnEnter(m_host.Context(), current.params);
  const std::string_view initial = current.screen->InitialFocusId();
  if (!initial.empty()) m_focus.SetFocusById(initial);
  BeginTransition(animate && m_stack.size() > 1);
  return true;
}

bool Navigation::PushRoot(std::unique_ptr<Screen> screen, ScreenParams params)
{
  if (!screen) return false;
  if (m_beforeChange) m_beforeChange();
  StoreFocusOfTop();
  m_focus.Clear();

  Entry entry;
  entry.id = std::string(screen->Id());
  entry.screen = std::move(screen);
  entry.params = std::move(params);
  m_stack.push_back(std::move(entry));

  Entry& current = m_stack.back();
  current.screen->Attach(m_host);
  current.screen->OnEnter(m_host.Context(), current.params);
  const std::string_view initial = current.screen->InitialFocusId();
  if (!initial.empty()) m_focus.SetFocusById(initial);
  m_transition = false;
  m_transitionT = 1.0f;
  return true;
}

bool Navigation::Pop()
{
  // 根屏不在这里退应用：调用方（UiHost）拿到 false 后走 RequestExit。
  if (m_stack.size() <= 1) return false;

  if (m_beforeChange) m_beforeChange();
  m_focus.Clear();

  Entry leaving = std::move(m_stack.back());
  m_stack.pop_back();
  leaving.screen->OnLeave(m_host.Context());
  m_retired.push_back(std::move(leaving.screen));

  Entry& previous = m_stack.back();
  if (!previous.focusId.empty()) m_focus.SetFocusById(previous.focusId);
  // 露出上一屏：通知它刷新（播放页退出后的续播进度/已看角标不能是离开时的旧值）。
  previous.screen->OnResume(m_host.Context());
  BeginTransition(true);
  return true;
}

bool Navigation::Replace(std::string_view id, ScreenParams params)
{
  if (m_stack.empty()) return Push(id, std::move(params), false);
  if (m_beforeChange) m_beforeChange();
  m_focus.Clear();
  Entry leaving = std::move(m_stack.back());
  m_stack.pop_back();
  leaving.screen->OnLeave(m_host.Context());
  m_retired.push_back(std::move(leaving.screen));
  return Push(id, std::move(params), true);
}

bool Navigation::ResetRoot(std::string_view id, ScreenParams params)
{
  std::unique_ptr<Screen> screen = m_registry.Create(id);
  if (!screen) return false;
  if (m_beforeChange) m_beforeChange();
  m_focus.Clear();
  // 旧屏全部走 OnLeave 再进延迟析构：本函数可能被栈顶屏的激活回调调用，
  // 当场析构会连同调用栈上的屏一起释放（同 Pop 的延迟析构理由，见文件头）。
  while (!m_stack.empty())
  {
    Entry leaving = std::move(m_stack.back());
    m_stack.pop_back();
    leaving.screen->OnLeave(m_host.Context());
    m_retired.push_back(std::move(leaving.screen));
  }
  m_stack.clear();
  Entry entry;
  entry.id = std::string(id);
  entry.screen = std::move(screen);
  entry.params = std::move(params);
  m_stack.push_back(std::move(entry));
  Entry& current = m_stack.back();
  current.screen->Attach(m_host);
  current.screen->OnEnter(m_host.Context(), current.params);
  const std::string_view initial = current.screen->InitialFocusId();
  if (!initial.empty()) m_focus.SetFocusById(initial);
  m_transition = false;
  m_transitionT = 1.0f;
  return true;
}

Screen* Navigation::Top()
{
  return m_stack.empty() ? nullptr : m_stack.back().screen.get();
}

Screen const* Navigation::Top() const
{
  return m_stack.empty() ? nullptr : m_stack.back().screen.get();
}

Screen* Navigation::Below()
{
  return m_stack.size() < 2 ? nullptr : m_stack[m_stack.size() - 2].screen.get();
}

Screen const* Navigation::Below() const
{
  return m_stack.size() < 2 ? nullptr : m_stack[m_stack.size() - 2].screen.get();
}

void Navigation::Frame(double dtSeconds)
{
  if (Screen* top = Top()) top->Frame(m_host.Context(), dtSeconds);
  if (!m_transition) return;
  if (style::screenTransitionSeconds <= 0.0)
  {
    FinishTransition();
    return;
  }
  m_transitionT += static_cast<float>(dtSeconds / style::screenTransitionSeconds);
  if (m_transitionT >= 1.0f) FinishTransition();
}

void Navigation::Layout(TextMetrics& tm, Size canvas)
{
  if (Screen* top = Top()) top->Layout(m_host.Context(), tm, canvas);
}

void Navigation::Render(RenderFrame& rf, Size canvas)
{
  if (m_stack.empty()) return;
  Screen* top = m_stack.back().screen.get();

  if (m_transition && m_stack.size() >= 2)
  {
    Screen* below = m_stack[m_stack.size() - 2].screen.get();
    below->Render(m_host.Context(), rf);

    const float t = Animator::EaseOutCubic(m_transitionT);
    const float offset = (1.0f - t) * style::screenTransitionOffset *
                         (m_transitionPush ? 1.0f : -1.0f);
    rf.Draw().PushOpacity(t);
    rf.Draw().PushTransform(0.0f, offset, 1.0f, Point{0.0f, 0.0f});
    top->Render(m_host.Context(), rf);
    rf.Draw().PopTransform();
    rf.Draw().PopOpacity();
    return;
  }

  top->Render(m_host.Context(), rf);
}

void Navigation::Shutdown()
{
  if (m_beforeChange) m_beforeChange();
  while (!m_stack.empty())
  {
    m_focus.Clear();
    Entry leaving = std::move(m_stack.back());
    m_stack.pop_back();
    leaving.screen->OnLeave(m_host.Context());
    m_retired.push_back(std::move(leaving.screen));
  }
  // 没有下一帧了：必须在这里排空，否则延迟析构变成泄漏（Qt deleteLater 同样要在退出前排）。
  DrainRetired();
  m_transition = false;
}

void Navigation::DrainRetired()
{
  // 先把自己的容器挪出来再析构：屏的析构函数（或成员的析构）若反过来调 Navigation，
  // 遍历中的容器已经清空，不会被二次修改。
  std::vector<std::unique_ptr<Screen>> retired = std::move(m_retired);
  m_retired.clear();
  retired.clear();
}

std::string const& Navigation::TopId() const
{
  static const std::string kEmpty;
  return m_stack.empty() ? kEmpty : m_stack.back().id;
}

std::string const& Navigation::BelowId() const
{
  static const std::string kEmpty;
  return m_stack.size() < 2 ? kEmpty : m_stack[m_stack.size() - 2].id;
}

} // namespace ui
