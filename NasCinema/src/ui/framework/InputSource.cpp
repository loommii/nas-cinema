// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/framework/InputSource.h"

namespace ui
{

InputSource::InputSource(uint32_t repeatDelayMs, uint32_t repeatIntervalMs, uint32_t lostKeyUpMs)
    : m_repeatDelayMs(repeatDelayMs), m_repeatIntervalMs(repeatIntervalMs),
      m_lostKeyUpMs(lostKeyUpMs)
{
}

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

namespace
{
void Enqueue(std::deque<InputEvent>& queue, InputEvent const& ev, size_t& dropped)
{
  if (queue.size() >= InputSource::kCapacity)
  {
    queue.pop_front();
    ++dropped;
  }
  queue.push_back(ev);
}
} // namespace

void InputSource::Push(InputEvent const& ev)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  const auto now = std::chrono::steady_clock::now();

  if (ev.kind == InputKind::KeyDown)
  {
    auto heldIt = m_held.find(static_cast<int>(ev.key));
    if (heldIt != m_held.end())
    {
      // 非重复键的 KeyUp 丢失时，到点自动解除（见 HeldKey::expireAt）；先按序补一条合成
      // KeyUp 让消费者复位按下状态机，再接受这次新的按下。
      if (!heldIt->second.repeatable && now >= heldIt->second.expireAt)
      {
        InputEvent up{};
        up.kind = InputKind::KeyUp;
        up.key = ev.key;
        up.synthetic = true;
        Enqueue(m_queue, up, m_dropped);
        m_held.erase(heldIt);
      }
      else
      {
        return;
      }
    }
    HeldKey held;
    held.repeatable = IsRepeatable(ev.key);
    held.nextRepeat = held.repeatable
                          ? now + std::chrono::milliseconds(m_repeatDelayMs)
                          : std::chrono::steady_clock::time_point::max();
    held.expireAt = now + std::chrono::milliseconds(m_lostKeyUpMs);
    m_held[static_cast<int>(ev.key)] = held;
  }
  else if (ev.kind == InputKind::KeyUp)
  {
    m_held.erase(static_cast<int>(ev.key));
  }

  Enqueue(m_queue, ev, m_dropped);
}

bool InputSource::Poll(InputEvent& out)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  // 先做「KeyUp 丢失」兜底：非重复键到期时向队列补一条合成 KeyUp（issue #68）。
  // 放在弹出队列之前，保证合成 KeyUp 与新事件保持时间先后。
  const auto now = std::chrono::steady_clock::now();
  for (auto it = m_held.begin(); it != m_held.end();)
  {
    if (!it->second.repeatable && now >= it->second.expireAt)
    {
      InputEvent up{};
      up.kind = InputKind::KeyUp;
      up.key = static_cast<Key>(it->first);
      up.synthetic = true;
      Enqueue(m_queue, up, m_dropped);
      it = m_held.erase(it);
    }
    else
    {
      ++it;
    }
  }

  if (!m_queue.empty())
  {
    out = m_queue.front();
    m_queue.pop_front();
    return true;
  }

  for (auto& pair : m_held)
  {
    if (!pair.second.repeatable) continue;
    if (now < pair.second.nextRepeat) continue;
    out = InputEvent{};
    out.kind = InputKind::Repeat;
    out.key = static_cast<Key>(pair.first);
    pair.second.nextRepeat = now + std::chrono::milliseconds(m_repeatIntervalMs);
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
