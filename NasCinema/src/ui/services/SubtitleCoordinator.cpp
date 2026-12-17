// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/services/SubtitleCoordinator.h"

#include <atomic>

namespace ui
{
namespace
{
// 跨 PlayerScreen/Coordinator 实例全局递增。会话号仍由播放桥分配；二者一起构成
// 回执的唯一身份，避免旧屏的慢任务撞上新屏从 1 开始的编号。
std::atomic<uint64_t> g_nextSubtitleOp{0};
} // namespace

char const* SubtitleCoordinator::KindName(SubtitleTargetKind kind)
{
  switch (kind)
  {
  case SubtitleTargetKind::Closed: return "closed";
  case SubtitleTargetKind::Auto: return "auto";
  case SubtitleTargetKind::Embedded: return "embedded";
  case SubtitleTargetKind::External: return "external";
  default: return "none";
  }
}

char const* SubtitleCoordinator::StageName(SubtitleStage stage)
{
  switch (stage)
  {
  case SubtitleStage::Queued: return "queued";
  case SubtitleStage::Downloading: return "downloading";
  case SubtitleStage::Resetting: return "resetting";
  case SubtitleStage::Applying: return "applying";
  default: return "idle";
  }
}

uint64_t SubtitleCoordinator::NextOp()
{
  uint64_t op = g_nextSubtitleOp.fetch_add(1, std::memory_order_relaxed) + 1;
  if (op == 0) op = g_nextSubtitleOp.fetch_add(1, std::memory_order_relaxed) + 1;
  return op;
}

void SubtitleCoordinator::Reset()
{
  m_sessionId = 0;
  m_desired = {};
  m_applied = SubtitleTarget::Closed();
  m_pending = false;
  m_pendingOpId = 0;
  m_lastAppliedOp = 0;
  m_supersededOps.clear();
  m_pendingTarget = {};
  m_stage = SubtitleStage::Idle;
  m_mediaReady = false;
  m_sessionSuccess = false;
  m_seq = 0;
  m_lastError.clear();
  m_lastErrorSeq = 0;
}

uint64_t SubtitleCoordinator::BeginPlayback(uint64_t sessionId)
{
  if (sessionId == 0) return 0;
  m_sessionId = sessionId;
  m_seq = 0;
  m_mediaReady = false;
  m_sessionSuccess = false;
  m_applied = SubtitleTarget::Closed();
  m_pending = false;
  m_pendingOpId = 0;
  m_lastAppliedOp = 0;
  m_supersededOps.clear();
  m_pendingTarget = {};
  m_stage = SubtitleStage::Idle;
  m_lastError.clear();
  m_lastErrorSeq = 0;
  if (m_desired.kind != SubtitleTargetKind::None)
    StartPending(m_desired);
  return m_sessionId;
}

void SubtitleCoordinator::EndPlayback()
{
  m_pending = false;
  m_pendingOpId = 0;
  m_stage = SubtitleStage::Idle;
  m_mediaReady = false;
  // 会话号由桥分配并跨屏唯一；置 0 让退出前的迟到回执立即失效。
  m_sessionId = 0;
  m_supersededOps.clear();
}

bool SubtitleCoordinator::MarkMediaReady(uint64_t sessionId)
{
  if (!IsActiveSession(sessionId)) return false;
  m_mediaReady = true;
  return true;
}

void SubtitleCoordinator::StartPending(SubtitleTarget target)
{
  ++m_seq;
  m_pending = true;
  m_pendingOpId = NextOp();
  m_pendingTarget = std::move(target);
  m_stage = SubtitleStage::Queued;
}

uint64_t SubtitleCoordinator::SetDesired(SubtitleTarget target)
{
  if (m_pending && m_pendingOpId != 0) m_supersededOps.insert(m_pendingOpId);
  m_desired = target;
  m_lastError.clear();
  m_lastErrorSeq = 0;
  StartPending(std::move(target));
  return m_pendingOpId;
}

bool SubtitleCoordinator::MarkStage(uint64_t opId, SubtitleStage stage)
{
  if (!IsCurrent(opId)) return false;
  // Applying 是最后一个阶段；更迟的单调标记不能把已完成语义倒回去。
  if (m_stage == SubtitleStage::Applying && stage != SubtitleStage::Applying) return false;
  m_stage = stage;
  return true;
}

bool SubtitleCoordinator::ObserveApplied(uint64_t opId, SubtitleTarget actual)
{
  if (m_sessionId == 0 || opId == 0 || opId < m_lastAppliedOp) return false;
  if (m_supersededOps.erase(opId) == 0) return false;
  m_lastAppliedOp = opId;
  m_applied = std::move(actual);
  m_sessionSuccess = true;
  // 如果当前已经没有任何 pending（例如后一个意图先失败了），迟到的旧操作生效
  // 就是最终实际状态；desired 必须跟上，否则下次 BeginPlayback 会恢复成更早的轨。
  if (!m_pending) m_desired = m_applied;
  return true;
}

void SubtitleCoordinator::NoteEffective(SubtitleTarget actual)
{
  m_applied = std::move(actual);
  if (!m_pending) m_desired = m_applied;
}

bool SubtitleCoordinator::AckApplied(uint64_t opId, SubtitleTarget actual)
{
  if (!IsCurrent(opId)) return false;
  m_lastAppliedOp = opId;
  m_applied = actual;
  m_desired = actual;
  m_pending = false;
  m_pendingOpId = 0;
  m_pendingTarget = {};
  m_stage = SubtitleStage::Idle;
  m_sessionSuccess = true;
  m_lastError.clear();
  return true;
}

bool SubtitleCoordinator::AckFailed(uint64_t opId, std::string const& error)
{
  if (!IsCurrent(opId)) return false;
  m_lastError = error;
  m_lastErrorSeq = m_seq;
  m_pending = false;
  m_pendingOpId = 0;
  m_pendingTarget = {};
  m_stage = SubtitleStage::Idle;
  // 当前会话已经确认的 applied 才是真实回退点；UI 不再保存上一轨快照或重放旧轨。
  m_desired = m_applied;
  return true;
}

void SubtitleCoordinator::CancelPending()
{
  m_pending = false;
  m_pendingOpId = 0;
  m_pendingTarget = {};
  m_stage = SubtitleStage::Idle;
}

SubtitleSnapshot SubtitleCoordinator::Snapshot() const
{
  SubtitleSnapshot s;
  s.sessionId = m_sessionId;
  s.seq = m_seq;
  s.mediaReady = m_mediaReady;
  s.desired = m_desired;
  s.applied = m_applied;
  s.pending = m_pending;
  s.pendingOpId = m_pendingOpId;
  s.pendingTarget = m_pendingTarget;
  s.stage = m_stage;
  s.lastError = m_lastError;
  s.lastErrorSeq = m_lastErrorSeq;
  s.sessionHasSuccess = m_sessionSuccess;
  return s;
}

std::string SubtitleCoordinator::DebugString() const
{
  std::string s = "sid=" + std::to_string(m_sessionId) + " seq=" + std::to_string(m_seq) +
                  " ready=" + (m_mediaReady ? "1" : "0") +
                  " applied=" + KindName(m_applied.kind) + ":" + m_applied.guid +
                  "/" + std::to_string(m_applied.streamId) +
                  " desired=" + KindName(m_desired.kind) + ":" + m_desired.guid +
                  "/" + std::to_string(m_desired.streamId);
  if (m_pending)
    s += " pending=" + std::to_string(m_pendingOpId) + ":" + KindName(m_pendingTarget.kind) +
         ":" + m_pendingTarget.guid + "/" + std::to_string(m_pendingTarget.streamId) +
         "@" + StageName(m_stage);
  else
    s += " pending=0";
  s += " ok=" + std::string(m_sessionSuccess ? "1" : "0");
  if (!m_lastError.empty()) s += " err=" + m_lastError;
  return s;
}

} // namespace ui
