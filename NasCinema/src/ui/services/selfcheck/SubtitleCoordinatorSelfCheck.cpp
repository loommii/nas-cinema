// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/services/SubtitleCoordinator.h"

#include <cstdio>
#include <string>

using ui::SubtitleCoordinator;
using ui::SubtitleSnapshot;
using ui::SubtitleStage;
using ui::SubtitleTarget;
using ui::SubtitleTargetKind;

namespace
{
int g_failed = 0;
int g_passed = 0;

void Check(bool ok, char const* name)
{
  if (ok)
  {
    ++g_passed;
    std::printf("PASS %s\n", name);
  }
  else
  {
    ++g_failed;
    std::printf("FAIL %s\n", name);
  }
}

SubtitleTarget Embedded(std::string guid, int stream)
{
  SubtitleTarget t;
  t.kind = SubtitleTargetKind::Embedded;
  t.guid = std::move(guid);
  t.streamId = stream;
  return t;
}

SubtitleTarget External(std::string guid)
{
  SubtitleTarget t;
  t.kind = SubtitleTargetKind::External;
  t.guid = std::move(guid);
  t.format = "srt";
  return t;
}

void TestNormalAndFailure()
{
  SubtitleCoordinator c;
  c.Reset();
  const uint64_t sid = c.BeginPlayback(101);
  Check(sid != 0 && c.MarkMediaReady(sid), "normal: session becomes ready");
  const uint64_t a = c.SetDesired(Embedded("A", 2));
  Check(c.Snapshot().applied.kind == SubtitleTargetKind::Closed, "normal: applied waits for ack");
  Check(c.MarkStage(a, SubtitleStage::Applying), "normal: stage applying");
  Check(c.AckApplied(a, Embedded("A", 2)), "normal: ack commits");
  Check(c.Snapshot().applied.guid == "A" && !c.Snapshot().pending, "normal: applied is A, idle");

  const uint64_t b = c.SetDesired(External("bad"));
  Check(c.Snapshot().applied.guid == "A", "fail: desired does not overwrite applied");
  Check(c.AckFailed(b, "parse failed"), "fail: current op accepted");
  Check(c.Snapshot().applied.guid == "A" && c.Snapshot().desired.guid == "A",
        "fail: desired reverts to confirmed A");
  Check(c.Snapshot().lastError == "parse failed", "fail: error recorded");
  Check(!c.AckApplied(b, External("bad")), "fail: stale success after failure ignored");
  Check(!c.ObserveApplied(b, External("bad")),
        "fail: failed op is not eligible for late actual-state sync");
  Check(c.Snapshot().applied.guid == "A", "fail: stale success leaves applied unchanged");
}

void TestSupersedeAndStale()
{
  SubtitleCoordinator c;
  c.Reset();
  const uint64_t sid = c.BeginPlayback(102);
  c.MarkMediaReady(sid);
  const uint64_t a = c.SetDesired(Embedded("A", 2));
  c.MarkStage(a, SubtitleStage::Applying);
  c.AckApplied(a, Embedded("A", 2));
  const uint64_t b = c.SetDesired(External("slow"));
  c.MarkStage(b, SubtitleStage::Downloading);
  const uint64_t close = c.SetDesired(SubtitleTarget::Closed());
  Check(!c.IsCurrent(b), "supersede: old download is no longer current");
  Check(!c.AckApplied(b, External("slow")), "supersede: old download success rejected");
  Check(c.Snapshot().applied.guid == "A" && c.Snapshot().pendingTarget.kind == SubtitleTargetKind::Closed,
        "supersede: close pending, A still applied");
  c.MarkStage(close, SubtitleStage::Applying);
  Check(c.AckApplied(close, SubtitleTarget::Closed()), "supersede: close commits");
  Check(c.Snapshot().applied.kind == SubtitleTargetKind::Closed && c.Snapshot().desired.kind == SubtitleTargetKind::Closed,
        "supersede: final applied closed");
}

void TestRapidPicks()
{
  SubtitleCoordinator c;
  c.Reset();
  const uint64_t sid = c.BeginPlayback(103);
  c.MarkMediaReady(sid);
  const uint64_t a = c.SetDesired(Embedded("A", 2));
  const uint64_t b = c.SetDesired(Embedded("B", 4));
  const uint64_t d = c.SetDesired(Embedded("C", 6));
  Check(!c.AckApplied(a, Embedded("A", 2)), "rapid: A stale");
  Check(!c.AckFailed(b, "stale fail"), "rapid: B stale failure ignored");
  Check(c.Snapshot().pending && c.Snapshot().pendingOpId == d, "rapid: C remains pending");
  Check(c.AckApplied(d, Embedded("C", 6)), "rapid: C commits");
  Check(c.Snapshot().applied.guid == "C", "rapid: final is C");
}

void TestInitialFailureAndFallback()
{
  SubtitleCoordinator c;
  c.Reset();
  const uint64_t sid = c.BeginPlayback(104);
  c.MarkMediaReady(sid);
  const uint64_t bad = c.SetDesired(Embedded("bad", 99));
  c.MarkStage(bad, SubtitleStage::Applying);
  Check(c.AckFailed(bad, "stream not found"), "initial-fail: failure accepted");
  Check(c.Snapshot().applied.kind == SubtitleTargetKind::Closed && c.Snapshot().desired.kind == SubtitleTargetKind::Closed,
        "initial-fail: reverts to closed, never the bad target");
  const uint64_t fallback = c.SetDesired(Embedded("good", 2));
  Check(fallback != bad, "initial-fail: fallback uses fresh opId");
  c.AckApplied(fallback, Embedded("good", 2));
  Check(c.Snapshot().applied.guid == "good", "initial-fail: fallback commits");
}

void TestSessionGeneration()
{
  SubtitleCoordinator c;
  c.Reset();
  const uint64_t s1 = c.BeginPlayback(105);
  c.MarkMediaReady(s1);
  const uint64_t a = c.SetDesired(Embedded("A", 2));
  c.MarkStage(a, SubtitleStage::Applying);
  const uint64_t s2 = c.BeginPlayback(106);
  Check(s2 != s1, "session: new open gets new session id");
  Check(!c.IsCurrent(a), "session: old pending invalidated on reopen");
  Check(!c.MarkMediaReady(s1), "session: old ready event ignored");
  Check(!c.AckApplied(a, Embedded("A", 2)), "session: old ack ignored");
  Check(c.Snapshot().desired.guid == "A" && c.Snapshot().pending, "session: desired A replays in new session");
  Check(!c.Snapshot().mediaReady, "session: new session waits for ready");
  Check(c.MarkMediaReady(s2), "session: new ready accepted");
  const uint64_t a2 = c.CurrentOp();
  Check(a2 != a && c.AckApplied(a2, Embedded("A", 2)), "session: replayed op commits on new session");
  c.EndPlayback();
  Check(!c.IsCurrent(a2) && !c.MarkMediaReady(s2), "session: end invalidates current callbacks");
}

void TestAutoAndClose()
{
  SubtitleCoordinator c;
  c.Reset();
  const uint64_t sid = c.BeginPlayback(107);
  c.MarkMediaReady(sid);
  const uint64_t autoid = c.SetDesired(SubtitleTarget::Auto());
  SubtitleTarget actual = Embedded("", 7);
  Check(c.AckApplied(autoid, actual), "auto: actual embedded target commits");
  Check(c.Snapshot().applied.kind == SubtitleTargetKind::Embedded && c.Snapshot().applied.streamId == 7,
        "auto: snapshot uses actual target from playback ack");
  const uint64_t close = c.SetDesired(SubtitleTarget::Closed());
  c.MarkStage(close, SubtitleStage::Applying);
  Check(c.AckApplied(close, SubtitleTarget::Closed()), "close: close ack commits");
  Check(c.Snapshot().applied.kind == SubtitleTargetKind::Closed, "close: applied closed");
}

void TestStageGuard()
{
  SubtitleCoordinator c;
  c.Reset();
  const uint64_t sid = c.BeginPlayback(108);
  c.MarkMediaReady(sid);
  const uint64_t a = c.SetDesired(Embedded("A", 2));
  c.MarkStage(a, SubtitleStage::Applying);
  Check(!c.MarkStage(a, SubtitleStage::Downloading), "stage: applying cannot go backwards");
  Check(c.Snapshot().stage == SubtitleStage::Applying, "stage: stays applying");
  Check(!c.MarkStage(a + 1000, SubtitleStage::Resetting), "stage: wrong op ignored");
}

void TestStaleActualAndEffective()
{
  SubtitleCoordinator c;
  c.Reset();
  const uint64_t sid = c.BeginPlayback(109);
  c.MarkMediaReady(sid);
  const uint64_t a = c.SetDesired(Embedded("A", 2));
  c.AckApplied(a, Embedded("A", 2));
  const uint64_t old = c.SetDesired(Embedded("old", 4));
  const uint64_t current = c.SetDesired(Embedded("new", 6));
  Check(c.ObserveApplied(old, Embedded("old", 4)),
        "actual: superseded op that really applied updates applied");
  Check(c.Snapshot().applied.guid == "old" && c.Snapshot().desired.guid == "new" &&
            c.IsCurrent(current),
        "actual: updated applied does not complete the newer pending intent");
  Check(!c.ObserveApplied(old - 1, Embedded("older", 8)),
        "actual: an older actual event cannot overwrite a newer applied state");
  Check(c.AckFailed(current, "new failed"), "actual: current failure accepted");
  Check(c.Snapshot().applied.guid == "old" && c.Snapshot().desired.guid == "old",
        "actual: failure falls back to the real source, not the coordinator's stale guess");

  c.NoteEffective(SubtitleTarget::Closed());
  Check(c.Snapshot().applied.kind == SubtitleTargetKind::Closed,
        "effective: temporary teardown updates actual state");
  Check(c.Snapshot().desired.kind == SubtitleTargetKind::Closed && !c.Snapshot().pending,
        "effective: with no pending left, desired follows the actual teardown");
  Check(c.BeginPlayback(0) == 0 && c.SessionId() == sid,
        "session: invalid bridge id does not replace active session");
  c.EndPlayback();
  Check(!c.ObserveApplied(old + 1, Embedded("late", 10)),
        "actual: late result cannot revive ended session");
}

void TestLateActualAfterNewerFailure()
{
  SubtitleCoordinator c;
  c.Reset();
  uint64_t sid = c.BeginPlayback(110);
  c.MarkMediaReady(sid);
  const uint64_t a = c.SetDesired(Embedded("A", 2));
  c.AckApplied(a, Embedded("A", 2));

  // 旧操作 B 已实际开始但回执慢；用户又选 C，C 先失败清掉 pending。
  // 随后 B 才生效/报告实际状态：desired 必须跟到 B 的真实结果，不能停在 A 等重开复活。
  const uint64_t b = c.SetDesired(Embedded("B", 4));
  const uint64_t latest = c.SetDesired(Embedded("C", 6));
  Check(c.AckFailed(latest, "C failed"), "reverse: newer intent fails first");
  Check(c.Snapshot().applied.guid == "A" && c.Snapshot().desired.guid == "A",
        "reverse: before old result arrives, failure falls back to A");
  Check(c.ObserveApplied(b, SubtitleTarget::Closed()),
        "reverse: old accepted op reports its actual result after pending cleared");
  Check(c.Snapshot().applied.kind == SubtitleTargetKind::Closed &&
            c.Snapshot().desired.kind == SubtitleTargetKind::Closed,
        "reverse: desired follows late actual when no pending remains");
  c.EndPlayback();
  sid = c.BeginPlayback(111);
  Check(c.Snapshot().pending && c.Snapshot().pendingTarget.kind == SubtitleTargetKind::Closed,
        "reverse: replay uses late actual (Closed), not stale A");
  c.MarkMediaReady(sid);
  Check(c.AckApplied(c.CurrentOp(), SubtitleTarget::Closed()), "reverse: replay closed commits");

  // 中间真实状态（HLS 撤下旧源）也可能在后一个意图先失败之后才到。
  const uint64_t b2 = c.SetDesired(External("B2"));
  const uint64_t c2 = c.SetDesired(External("C2"));
  c.AckFailed(c2, "C2 failed");
  c.NoteEffective(Embedded("B2-actual", 8));
  Check(c.Snapshot().applied.guid == "B2-actual" && c.Snapshot().desired.guid == "B2-actual",
        "reverse: effective change with no pending also updates desired");
  Check(b2 != c2 && c.IsActiveSession(111), "reverse: ids remain unique in same session");
  c.EndPlayback();
}

} // namespace

int main()
{
  TestNormalAndFailure();
  TestSupersedeAndStale();
  TestRapidPicks();
  TestInitialFailureAndFallback();
  TestSessionGeneration();
  TestAutoAndClose();
  TestStageGuard();
  TestStaleActualAndEffective();
  TestLateActualAfterNewerFailure();
  std::printf("subtitle coordinator selfcheck: %d passed, %d failed\n", g_passed, g_failed);
  return g_failed == 0 ? 0 : 1;
}
