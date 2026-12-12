// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/PTSTracker.cpp（GPL-2.0-or-later）。

#include "kodi/player/PTSTracker.h"

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/player/FrameDuration.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/StringUtils.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#define MAXERR DVD_MSEC_TO_TIME(2.5)

CPtsTracker::CPtsTracker()
{
  ResetVFRDetection();
  Flush();
}

void CPtsTracker::ResetVFRDetection(void)
{
  m_minframeduration = DVD_NOPTS_VALUE;
  m_maxframeduration = DVD_NOPTS_VALUE;
  m_VFRCounter = 0;
  m_patternCounter = 0;
  m_lastPattern.clear();
}

void CPtsTracker::Flush()
{
  m_pattern.clear();
  m_ringpos = 0;
  m_prevpts = DVD_NOPTS_VALUE;
  m_ringfill = 0;
  m_haspattern = false;
  m_patternlength = 0;
  m_frameduration = DVD_NOPTS_VALUE;
  memset(m_diffring, 0, sizeof(m_diffring));
}

void CPtsTracker::Add(double pts)
{
  // 只有一个 pts 算不出差
  if (m_prevpts == DVD_NOPTS_VALUE)
  {
    m_prevpts = pts;
    return;
  }

  // 环形缓冲前进一格，写入当前差
  m_ringpos = (m_ringpos + 1) % DIFFRINGSIZE;
  m_diffring[m_ringpos] = pts - m_prevpts;

  // t31 诊断：非正差 = 相同 pts 重复出现或 pts 倒退。它会污染差分模式，
  // 让实测帧率变成 1/2、1/4（47.952/95.904）。只记前 3 次，DEBUG 级，不参与判定。
  if (m_diffring[m_ringpos] <= 0.0 && m_nonPositiveDiffs < 3)
  {
    CLog::LogF(LOGDEBUG, "CPtsTracker: non-positive pts diff {:.0f} (prev {:.0f} -> {:.0f})",
               m_diffring[m_ringpos], m_prevpts, pts);
  }
  if (m_diffring[m_ringpos] <= 0.0)
    m_nonPositiveDiffs++;

  m_prevpts = pts;

  if (m_ringfill < DIFFRINGSIZE)
    m_ringfill++;

  // 只有缓冲填满才找模式
  if (m_ringfill < DIFFRINGSIZE)
    return;

  // 取环形缓冲里的当前模式
  std::vector<double> pattern;
  GetPattern(pattern);

  // 当前模式是否与已保存的模式一致、且确实构成模式
  if (!CheckPattern(pattern))
  {
    if (m_haspattern)
    {
      m_VFRCounter++;
      m_lastPattern = m_pattern;
      CLog::LogF(LOGDEBUG, "CPtsTracker: pattern lost on diff {:f}, number of losses {}", GetDiff(0),
                 m_VFRCounter);
      Flush();
    }

    // 没检出模式，或模式被打断：先存下当前模式，下一轮再比
    m_pattern = pattern;

    return;
  }

  if (!m_haspattern)
  {
    m_haspattern = true;
    m_patternlength = static_cast<int>(m_pattern.size());

    if (!m_lastPattern.empty() && !CheckPattern(m_lastPattern))
    {
      m_patternCounter++;
    }

    double frameduration = CalcFrameDuration();
    CLog::LogF(LOGDEBUG, "CPtsTracker: detected pattern of length {}: {}, frameduration: {:f}",
               static_cast<int>(pattern.size()), GetPatternStr(), frameduration);
  }

  m_frameduration = CalcFrameDuration();
}

// 取往回第 diffnr 个差
double CPtsTracker::GetDiff(int diffnr)
{
  // m_ringpos 是最后加入的差，往回走要绕环形缓冲
  int pos = m_ringpos - diffnr;
  if (pos < 0)
    pos += DIFFRINGSIZE;

  return m_diffring[pos];
}

// 算环形缓冲里的当前模式
void CPtsTracker::GetPattern(std::vector<double>& pattern)
{
  // difftypesbuff[0] 是最后加入的差的类型，[1] 是再往前一个……
  int difftypesbuff[DIFFRINGSIZE];

  // 先把差归类
  std::vector<double> difftypes;
  for (int i = 0; i < m_ringfill; i++)
  {
    bool hasmatch = false;
    for (unsigned int j = 0; j < difftypes.size(); j++)
    {
      if (MatchDiff(GetDiff(i), difftypes[j]))
      {
        hasmatch = true;
        break;
      }
    }

    if (!hasmatch)
      difftypes.push_back(GetDiff(i));
  }

  // 标记每个差属于哪一类
  for (int i = 0; i < m_ringfill; i++)
  {
    for (unsigned int j = 0; j < difftypes.size(); j++)
    {
      if (MatchDiff(GetDiff(i), difftypes[j]))
      {
        difftypesbuff[i] = static_cast<int>(j);
        break;
      }
    }
  }

  bool checkexisting = !m_pattern.empty();

  // 模式长度最多试到 DIFFRINGSIZE / 2
  for (int i = 1; i <= m_ringfill / 2; i++)
  {
    // 已保存的模式长度优先
    int length = checkexisting ? static_cast<int>(m_pattern.size()) : i;

    bool hasmatch = true;
    for (int j = 1; j <= m_ringfill / length; j++)
    {
      int nrdiffs = length;
      // 想把整个缓冲校验一遍，但不能越过缓冲
      if (j * length + length > m_ringfill)
        nrdiffs = m_ringfill - j * length;

      if (nrdiffs < 1) // 缓冲能被 i 整除时到此结束
        break;

      if (!MatchDifftype(difftypesbuff, difftypesbuff + j * length, nrdiffs))
      {
        hasmatch = false;
        break;
      }
    }

    if (checkexisting)
    {
      checkexisting = false;
      i--;
    }

    if (hasmatch)
    {
      for (int k = 0; k < length; k++)
      {
        double avgdiff = 0.0;
        for (int j = 0; j < m_ringfill / length; j++)
          avgdiff += GetDiff(j * length + k);

        avgdiff /= m_ringfill / length;
        pattern.push_back(avgdiff);
      }
      break;
    }
  }
  std::sort(pattern.begin(), pattern.end());
}

bool CPtsTracker::MatchDiff(double diff1, double diff2)
{
  return std::fabs(diff1 - diff2) < MAXERR;
}

// diffs1 与 diffs2 的差类型序列是否相同
bool CPtsTracker::MatchDifftype(int diffs1[], int diffs2[], int nrdiffs)
{
  for (int i = 0; i < nrdiffs; i++)
  {
    if (diffs1[i] != diffs2[i])
      return false;
  }
  return true;
}

// 当前检出的模式是否与保存的一致
bool CPtsTracker::CheckPattern(std::vector<double>& pattern)
{
  // 没检出模式，或长度不同，都算不匹配
  if (pattern.empty() || pattern.size() != m_pattern.size())
    return false;

  if (pattern.size() == 1)
  {
    if (pattern[0] < MAXERR)
      return false; // 所有差都太接近 0，不能用
  }

  for (unsigned int i = 0; i < m_pattern.size(); i++)
  {
    if (!MatchDiff(pattern[i], m_pattern[i]))
      return false;
  }

  return true;
}

// 从保存的模式算每帧应该多长，同时记录 VFR 的最大/最小帧时长
double CPtsTracker::CalcFrameDuration()
{
  if (!m_pattern.empty())
  {
    double frameduration;
    double current, currentmin, currentmax;

    currentmin = m_pattern[0];
    currentmax = currentmin;
    frameduration = currentmin;
    for (unsigned int i = 1; i < m_pattern.size(); i++)
    {
      current = m_pattern[i];
      if (current > currentmax)
        currentmax = current;
      if (current < currentmin)
        currentmin = current;
      frameduration += current;
    }
    frameduration /= m_pattern.size();

    // VFR 的最小/最大帧时长，只接受能归一化到标准的
    bool standard = false;
    double tempduration = PlayerUtils::NormalizeFrameduration(currentmin, &standard);
    if (m_minframeduration == DVD_NOPTS_VALUE)
    {
      if (standard)
        m_minframeduration = tempduration;
    }
    else
    {
      if (standard && (tempduration < m_minframeduration))
        m_minframeduration = tempduration;
    }

    tempduration = PlayerUtils::NormalizeFrameduration(currentmax, &standard);
    if (m_maxframeduration == DVD_NOPTS_VALUE)
    {
      if (standard)
        m_maxframeduration = tempduration;
    }
    else
    {
      if (standard && (tempduration > m_maxframeduration))
        m_maxframeduration = tempduration;
    }

    // 算出的帧时长不精确，接近标准值就吸附过去
    return PlayerUtils::NormalizeFrameduration(frameduration);
  }

  return DVD_NOPTS_VALUE;
}

// 日志用
std::string CPtsTracker::GetPatternStr()
{
  std::string patternstr;

  for (unsigned int i = 0; i < m_pattern.size(); i++)
    patternstr += KodiCompat::Format("{:.2f} ", m_pattern[i]);

  if (!patternstr.empty())
    patternstr.pop_back(); // Kodi 用 StringUtils::Trim 去掉尾部空格，平台层没有 Trim

  return patternstr;
}
