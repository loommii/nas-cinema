// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/framework/Animator.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace ui
{

uint64_t Animator::Add(Step step)
{
  if (!step) return 0;
  const uint64_t id = m_nextId++;
  m_items.push_back(Item{id, std::move(step)});
  return id;
}

void Animator::Remove(uint64_t id)
{
  for (auto it = m_items.begin(); it != m_items.end(); ++it)
  {
    if (it->id == id)
    {
      m_items.erase(it);
      return;
    }
  }
}

void Animator::Update(double dtSeconds)
{
  if (dtSeconds < 0.0) dtSeconds = 0.0;
  // 先把本帧要跑的快照下来：Step 里 Add/Remove 不影响本帧遍历。
  std::vector<Item> running = m_items;
  for (auto& item : running)
  {
    bool done = false;
    try
    {
      done = item.step ? item.step(dtSeconds) : true;
    }
    catch (...)
    {
      done = true;
    }
    if (done) Remove(item.id);
  }
}

void Animator::Clear()
{
  m_items.clear();
}

float Animator::Clamp01(float t)
{
  return std::clamp(t, 0.0f, 1.0f);
}

float Animator::EaseOutCubic(float t)
{
  t = Clamp01(t);
  const float inv = 1.0f - t;
  return 1.0f - inv * inv * inv;
}

float Animator::EaseOutQuad(float t)
{
  t = Clamp01(t);
  const float inv = 1.0f - t;
  return 1.0f - inv * inv;
}

float Animator::EaseOutQuart(float t)
{
  t = Clamp01(t);
  const float inv = 1.0f - t;
  const float inv2 = inv * inv;
  return 1.0f - inv2 * inv2;
}

float Animator::EaseOutQuint(float t)
{
  t = Clamp01(t);
  const float inv = 1.0f - t;
  const float inv2 = inv * inv;
  return 1.0f - inv2 * inv2 * inv;
}

float Animator::EaseInOutQuad(float t)
{
  t = Clamp01(t);
  return (t < 0.5f) ? (2.0f * t * t) : (1.0f - 2.0f * (1.0f - t) * (1.0f - t));
}

float Animator::EaseInOutSine(float t)
{
  t = Clamp01(t);
  return 0.5f - 0.5f * std::cos(3.14159265358979f * t);
}

} // namespace ui
