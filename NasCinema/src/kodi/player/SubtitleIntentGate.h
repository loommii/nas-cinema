// SPDX-License-Identifier: AGPL-3.0-or-later
//
// 播放层字幕意图的会话归属与最新意图栅栏。独立成纯策略对象，便于桌面自测固定：
//   · 开始新会话立即使旧会话失效；重复登记同一会话不重置栅栏；
//   · 同一会话只接受最大的 opId，后来但编号更小的迟到意图不能倒退栅栏；
//   · 只有当前会话且 opId 恰好等于最新栅栏的请求才允许修改播放状态。
#pragma once

#include <cstdint>
#include <mutex>

class CSubtitleIntentGate
{
public:
  void Begin(uint64_t sessionId)
  {
    if (sessionId == 0) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_sessionId == sessionId) return;
    m_sessionId = sessionId;
    m_opId = 0;
  }

  void End(uint64_t sessionId)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (sessionId == 0 || m_sessionId == sessionId)
    {
      m_sessionId = 0;
      m_opId = 0;
    }
  }

  void Supersede(uint64_t sessionId, uint64_t opId)
  {
    if (sessionId == 0 || opId == 0) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (sessionId != m_sessionId) return;
    if (opId > m_opId) m_opId = opId;
  }

  bool IsCurrent(uint64_t sessionId, uint64_t opId) const
  {
    if (sessionId == 0 || opId == 0) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sessionId == sessionId && m_opId == opId;
  }

  uint64_t Session() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sessionId;
  }

private:
  mutable std::mutex m_mutex;
  uint64_t m_sessionId{0};
  uint64_t m_opId{0};
};
