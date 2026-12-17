// SPDX-License-Identifier: AGPL-3.0-or-later
//
// 字幕控制面的唯一逻辑状态。只做状态转移，不碰线程、网络或播放器：
//   · UI 只读快照，并发送服务端/用户意图；
//   · 播放层只执行命令，按 opId 回报实际结果；
//   · 新意图递增 seq/opId，旧任务的迟到结果不再对应当前 opId，直接丢弃；
//   · applied 只在播放层确认后改变，失败退回当前会话已经确认的状态。
#pragma once

#include <cstdint>
#include <string>
#include <unordered_set>

namespace ui
{

enum class SubtitleTargetKind
{
  None = 0,
  Closed,
  // 没有可用字幕列表时的兜底：由播放层选第一条能打开的字幕流。
  Auto,
  Embedded,
  External,
};

struct SubtitleTarget
{
  SubtitleTargetKind kind = SubtitleTargetKind::None;
  std::string guid;   // 服务端轨道 guid；Auto 的实际轨由 Applied 回执补出（匹配不到列表轨时保持 Auto）
  int streamId = -1;  // Embedded：服务端给出的内嵌轨号（demux uniqueId / 转码档的服务端序号）
  std::string format; // External 下载缓存文件扩展名

  static SubtitleTarget Closed() { return SubtitleTarget{SubtitleTargetKind::Closed, {}, -1, {}}; }
  static SubtitleTarget Auto() { return SubtitleTarget{SubtitleTargetKind::Auto, {}, -1, {}}; }
};

enum class SubtitleStage
{
  Idle = 0,
  Queued,      // 等媒体就绪，或等适配层发起任务
  Downloading, // 外挂文件下载/缓存检查中
  Resetting,   // 转码会话等待 resetSubtitle 回包
  Applying,    // 已交给播放层，等待 applied/error 回执
};

struct SubtitleSnapshot
{
  uint64_t sessionId = 0;
  uint64_t seq = 0;
  bool mediaReady = false;
  SubtitleTarget desired;
  SubtitleTarget applied;
  bool pending = false;
  uint64_t pendingOpId = 0;
  SubtitleTarget pendingTarget;
  SubtitleStage stage = SubtitleStage::Idle;
  std::string lastError;
  uint64_t lastErrorSeq = 0;
  bool sessionHasSuccess = false;
};

class SubtitleCoordinator
{
public:
  // 新屏实例：清掉期望、错误与旧会话引用；真实播放会话号只能由播放桥分配。
  void Reset();
  // 每次实际打开播放器（首次/重开/换档/重试）都是新会话。保留 desired，
  // 把 applied 重置为 Closed（播放层按托管方式打开时不自动开任何字幕）。
  // 非空 desired 会生成新的 pending opId，等媒体就绪后由适配层发起。
  // 由播放桥分配并激活的会话号进入新播放会话；0 表示无效，不改变当前会话。
  uint64_t BeginPlayback(uint64_t sessionId);
  void EndPlayback();

  uint64_t SessionId() const { return m_sessionId; }
  bool IsActiveSession(uint64_t sessionId) const { return sessionId != 0 && sessionId == m_sessionId; }
  // 播放层报告本次会话已经可以安全开字幕（解封装与首组流就绪）。
  bool MarkMediaReady(uint64_t sessionId);

  // 设置期望（用户点击、起播记住的选择、回退默认）。新意图立即递增 seq 与 opId，
  // 旧 pending 作废；applied 保持不变直到新回执。返回新 opId。
  uint64_t SetDesired(SubtitleTarget target);

  // 当前待执行的 opId；0 = 无 pending。
  uint64_t CurrentOp() const { return m_pending ? m_pendingOpId : 0; }
  bool IsCurrent(uint64_t opId) const
  {
    return opId != 0 && m_pending && opId == m_pendingOpId;
  }
  bool MarkStage(uint64_t opId, SubtitleStage stage);
  // 播放层确认实际生效。只有当前 opId 才提交；返回 true 表示已提交。
  bool AckApplied(uint64_t opId, SubtitleTarget actual);
  // 旧意图已经被新意图取代，但它此前真的在播放层生效了。只同步 applied 这个事实，
  // 不清 pending、不改 desired；之后当前意图失败时才有正确的回退点。
  bool ObserveApplied(uint64_t opId, SubtitleTarget actual);
  // 播放层撤下旧源、新操作尚未完成时的中间真实状态。只更新 applied 与成功计数。
  void NoteEffective(SubtitleTarget actual);
  // 播放层/任务失败。只有当前 opId 才生效：清除 pending，期望退回当前会话
  // 已确认的 applied（初始为 Closed；已有成功轨时保持旧轨）。返回 true 表示已受理。
  bool AckFailed(uint64_t opId, std::string const& error);
  // 放弃当前 pending，不改 applied；用于页面退出/会话切换后停止派发。
  void CancelPending();

  SubtitleSnapshot Snapshot() const;
  std::string DebugString() const;

private:
  uint64_t NextOp();
  void StartPending(SubtitleTarget target);
  static char const* KindName(SubtitleTargetKind kind);
  static char const* StageName(SubtitleStage stage);

  uint64_t m_sessionId = 0;
  uint64_t m_seq = 0;
  bool m_pending = false;
  uint64_t m_pendingOpId = 0;
  uint64_t m_lastAppliedOp = 0;
  // 曾被新意图取代、但可能已经在播放层真实生效的旧操作。只有它们迟到的成功
  // 才能同步 applied；已失败/已提交的操作和陌生编号都不能借这条路径覆盖状态。
  std::unordered_set<uint64_t> m_supersededOps;
  SubtitleTarget m_pendingTarget;
  SubtitleStage m_stage = SubtitleStage::Idle;
  SubtitleTarget m_desired;
  SubtitleTarget m_applied = SubtitleTarget::Closed();
  bool m_mediaReady = false;
  bool m_sessionSuccess = false;
  std::string m_lastError;
  uint64_t m_lastErrorSeq = 0;
};

} // namespace ui
