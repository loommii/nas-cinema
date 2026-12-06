// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/PTSTracker.{h,cpp}（GPL-2.0-or-later）。
#pragma once

// pts 差分模式追踪：从时间戳里推真实帧时长（容器报的 fps 常常不准），并检出 VFR。
// 用途见 VideoPlayerVideo::CalcFrameRate —— 它决定「允许不允许丢帧」（m_bAllowDrop），
// 这条链断了，4K 高码率下就会越来越晚。
//
// 与 Kodi 的唯一有意偏离：m_nonPositiveDiffs 计数器（Kodi 没有这个成员）。
// 它只统计「≤0 的 pts 差分」（同一 pts 重复出现或倒退）的次数，不参与任何判定，
// 只把前 3 次打成 DEBUG —— t31 排查「实测帧率翻倍成 47.952/95.904」时，
// 就是靠它发现上游重复帧（后续由 codec 侧 t36 修掉 m_decoderPts 的重复赋值）。
// 用 3 次：够定位一次起播/seek 附近的重复，又不至于把日志刷满。

#include <string>
#include <vector>

#define DIFFRINGSIZE 120
#define VFR_DETECTION_THRESHOLD 3
#define VFR_PATTERN_THRESHOLD 2

class CPtsTracker
{
public:
  CPtsTracker();
  void Add(double pts);
  void Flush(); // 清空保存的模式与环形缓冲
  void ResetVFRDetection(void);

  int GetPatternLength() { return m_patternlength; }
  double GetFrameDuration() { return m_frameduration; }
  double GetMaxFrameDuration(void) { return m_maxframeduration; }
  double GetMinFrameDuration(void) { return m_minframeduration; }
  bool HasFullBuffer() { return m_ringfill == DIFFRINGSIZE; }
  bool VFRDetection(void)
  {
    return ((m_VFRCounter >= VFR_DETECTION_THRESHOLD) &&
            (m_patternCounter >= VFR_PATTERN_THRESHOLD));
  }

private:
  double m_prevpts;                // 上一个加入的 pts
  double m_diffring[DIFFRINGSIZE]; // 相邻 pts 差的环形缓冲
  int m_ringpos;                   // 最后加入的差的位置
  int m_ringfill;                  // 环形缓冲里有多少个差
  double GetDiff(int diffnr);      // 从当前往回取第 diffnr 个差

  void GetPattern(std::vector<double>& pattern); // 取当前模式

  static bool MatchDiff(double diff1, double diff2);              // 两个差是否在 MAXERR 内相等
  static bool MatchDifftype(int diffs1[], int diffs2[], int nrdiffs); // 差类型序列是否相同

  bool CheckPattern(std::vector<double>& pattern); // 当前模式是否匹配已保存的模式
  double CalcFrameDuration();                      // 从模式算帧时长

  std::vector<double> m_pattern, m_lastPattern; // 最后保存的模式
  double m_frameduration;                       // 暴露给播放控制，用来算 fps
  double m_maxframeduration;                    // 检出过的最大帧时长（VFR）
  double m_minframeduration;                    // 检出过的最小帧时长（VFR）
  bool m_haspattern;
  int m_patternlength; // 播放信息里显示
  int m_VFRCounter;    // VFR 检出的重试计数
  int m_patternCounter;
  // t31 诊断：非正差（重复 pts / 倒退 pts）的次数。只用于日志，不参与任何判定。
  int m_nonPositiveDiffs = 0; // 仅诊断：≤0 的 pts 差分计数（Kodi 无此成员，见文件头）
  std::string GetPatternStr(); // 日志用
};
