// SPDX-License-Identifier: AGPL-3.0-or-later
// 播放会话的上报节拍器：决定「什么时候发一次 play/record」。
//
// 独立成文件：这 5 条节拍规则（起播/暂停/恢复/seek 立即发、15 s 周期、退出补发、
// 播完只发一次 item/watched）是官方 `PlayerViewModel.v()` + `C1092eb.java:82-96` 的行为规格，
// 与 HUD 绘制无关。放在这里可以用假时钟在 selfcheck 里逐条断言，不必起真播放器。
//
// 不负责发请求：发送动作由调用方以 `int ts` 返回值取走（屏里转成
// IVodApi::ReportPlayRecordAsync）。上报失败不重试 —— 下一次心跳自然覆盖。
//
// 状态直接取 `IPlaybackBridge::Info()` 的即时值（不是迟一帧的镜像）：暂停/恢复/seek
// 都在当帧动作、当帧判定，测试里「按一下 → 发一次」才可断言。
#pragma once

#include "ui/contracts/IPlaybackBridge.h"

#include <cstdint>
#include <string>

namespace ui::screens
{

class PlaybackSessionReporter
{
public:
  // 官方 `PlayerViewModel.z = 15000`（`C1092eb.java` 的 Timer.schedule 周期）。
  static constexpr double kHeartbeatSeconds = 15.0;
  // 片尾 5 秒内算「播完」（官方 COMPLETED 分支把 Item.watchedTs 置 0 并发 item/watched）。
  static constexpr int64_t kEndWatchThresholdMs = 5000;

  struct Outcome
  {
    int reportTs = 0;        // >0 = 本帧发一次进度上报；0 = 不发
    bool completed = false;  // true = 本帧要发一次 item/watched（恰好一次）
  };

  void Begin(std::string itemGuid)
  {
    m_itemGuid = std::move(itemGuid);
    m_lastState = PlaybackState::Opening;
    m_sinceLastSend = 0.0;
    m_everSent = false;
    m_lastSentTs = -1;
    m_completed = false;
  }

  bool Completed() const { return m_completed; }

  // 片尾跳过等「提前播完」路径由屏主动置位：之后不再发进度、退出也不补发
  // （否则会用 ts=duration 覆盖服务端刚写好的记录）。与 Tick 里的自然播完同一语义。
  void MarkCompleted() { m_completed = true; }

  // 每帧调用一次。state/positionMs/durationMs 用 Info() 的即时值；
  // seekJustHappened 由屏在「松手 seek 后」的下一帧传 true。
  Outcome Tick(double dtSeconds, PlaybackState state, int64_t positionMs, int64_t durationMs,
               bool seekJustHappened)
  {
    Outcome out;
    const bool wasPlaying = m_lastState == PlaybackState::Playing;
    const bool wasPaused = m_lastState == PlaybackState::Paused;
    m_lastState = state;

    // 播完：官方 `C1092eb.java` 的 STATE_PLAYBACK_COMPLETED 分支停定时器、发 item/watched。
    // 之后一律不再发（否则会用 ts=duration 覆盖服务端刚写好的记录）。
    if (!m_completed && state == PlaybackState::Stopped && durationMs > 0 &&
        positionMs >= durationMs - kEndWatchThresholdMs)
    {
      m_completed = true;
      out.completed = true;
      return out;
    }
    if (m_completed) return out;

    // 起播/恢复：立即发一次（官方 case 1：进入 PLAYING 先发、再起 15 s 定时器）。
    if (state == PlaybackState::Playing && (!wasPlaying || wasPaused))
    {
      m_sinceLastSend = 0.0;
      out.reportTs = MaybeSend(positionMs, true);
      return out;
    }
    // 暂停：立即发一次（官方 case 2）。
    if (state == PlaybackState::Paused && wasPlaying)
    {
      m_sinceLastSend = 0.0;
      out.reportTs = MaybeSend(positionMs, true);
      return out;
    }
    // seek：松手即发（官方 PlayerActivity.java:848，跳过「位置没变」去重）。
    if (seekJustHappened)
    {
      m_sinceLastSend = 0.0;
      out.reportTs = MaybeSend(positionMs, true);
      return out;
    }
    if (state != PlaybackState::Playing) return out;

    m_sinceLastSend += dtSeconds;
    if (m_sinceLastSend >= kHeartbeatSeconds)
    {
      m_sinceLastSend = 0.0;
      out.reportTs = MaybeSend(positionMs, false);
    }
    return out;
  }

  // 退出：补发一次最终进度（官方 onDestroy → `playerViewModel.v(false)`）。
  // 播完过的补发没有意义（会覆盖已看状态），返回 0。
  int FinalTick(int64_t positionMs) { return m_completed ? 0 : MaybeSend(positionMs, true); }

private:
  // force = 起播/暂停/恢复/seek/退出的立即发；否则是 15 s 周期。
  // ts>0 守卫照 C# `ReportAsync`：位置 0 上报会把续播点清成 0（官方也是 ts>0 才发）；
  // 强制发只跳过「位置没变」去重，不跳过 ts>0。
  int MaybeSend(int64_t positionMs, bool force)
  {
    const int ts = static_cast<int>(positionMs / 1000);
    if (ts <= 0) return 0;
    if (!force && m_everSent && ts == m_lastSentTs) return 0;
    m_lastSentTs = ts;
    m_everSent = true;
    return ts;
  }

  std::string m_itemGuid;
  PlaybackState m_lastState = PlaybackState::Opening;
  double m_sinceLastSend = 0.0;
  bool m_everSent = false;
  bool m_completed = false;
  int m_lastSentTs = -1;
};

} // namespace ui::screens
