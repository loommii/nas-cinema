// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/framework/InputSource.h"

namespace ui
{

bool InputSource::IsRepeatable(Key key)
{
  switch (key)
  {
  case Key::DPadUp:
  case Key::DPadDown:
  case Key::DPadLeft:
  case Key::DPadRight:
  case Key::LeftThumbUp:
  case Key::LeftThumbDown:
  case Key::LeftThumbLeft:
  case Key::LeftThumbRight:
  case Key::Up:
  case Key::Down:
  case Key::Left:
  case Key::Right:
  case Key::Tab:
  case Key::Backspace:
    return true;
  default:
    return false;
  }
}

void InputSource::Push(InputEvent const& ev)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  const auto now = std::chrono::steady_clock::now();

  if (ev.kind == InputKind::KeyDown)
  {
    auto heldIt = m_held.find(static_cast<int>(ev.key));
    if (heldIt != m_held.end())
    {
      // 非重复键的 KeyUp 丢失时，到点自动解除（见 HeldKey::expireAt）。
      if (!heldIt->second.repeatable && now >= heldIt->second.expireAt)
        m_held.erase(heldIt);
      else
        return;
    }
    HeldKey held;
    held.repeatable = IsRepeatable(ev.key);
    held.nextRepeat = held.repeatable
                          ? now + std::chrono::milliseconds(kRepeatDelayMs)
                          : std::chrono::steady_clock::time_point::max();
    held.expireAt = now + std::chrono::milliseconds(1500);
    m_held[static_cast<int>(ev.key)] = held;
  }
  else if (ev.kind == InputKind::KeyUp)
  {
    m_held.erase(static_cast<int>(ev.key));
  }

  if (m_queue.size() >= kCapacity)
  {
    m_queue.pop_front();
    ++m_dropped;
  }
  m_queue.push_back(ev);
}

bool InputSource::Poll(InputEvent& out)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!m_queue.empty())
  {
    out = m_queue.front();
    m_queue.pop_front();
    return true;
  }

  // 没有新事件：清理「KeyUp 丢失」的非重复键，再看是否有按住到点的方向键。
  const auto now = std::chrono::steady_clock::now();
  for (auto it = m_held.begin(); it != m_held.end();)
  {
    if (!it->second.repeatable && now >= it->second.expireAt)
      it = m_held.erase(it);
    else
      ++it;
  }
  for (auto& pair : m_held)
  {
    if (!pair.second.repeatable) continue;
    if (now < pair.second.nextRepeat) continue;
    out = InputEvent{};
    out.kind = InputKind::Repeat;
    out.key = static_cast<Key>(pair.first);
    pair.second.nextRepeat = now + std::chrono::milliseconds(kRepeatIntervalMs);
    return true;
  }
  return false;
}

void InputSource::Flush()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_queue.clear();
  m_held.clear();
}

size_t InputSource::Pending() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_queue.size();
}

uint64_t InputSource::Dropped() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_dropped;
}

std::unique_ptr<IInputSource> CreateInputSource()
{
  return std::make_unique<InputSource>();
}

} // namespace ui
