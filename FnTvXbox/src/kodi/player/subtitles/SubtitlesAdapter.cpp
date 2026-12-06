// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/SubtitlesAdapter.cpp（b 类：复制 + 补丁）。
//
// 剪裁：无。
#include "kodi/player/subtitles/SubtitlesAdapter.h"

#include "kodi/player/overlay/DVDOverlay.h"
#include "kodi/player/overlay/DVDOverlayText.h"
#include "kodi/player/subtitles/DVDSubtitlesLibass.h"

#include <memory>

CSubtitlesAdapter::CSubtitlesAdapter() : m_libass(std::make_shared<CDVDSubtitlesLibass>())
{
  m_libass->Configure();
}

CSubtitlesAdapter::~CSubtitlesAdapter()
{
}

bool CSubtitlesAdapter::Initialize()
{
  m_libass->SetSubtitleType(ADAPTED);
  return m_libass->CreateTrack() && m_libass->CreateStyle();
}

int CSubtitlesAdapter::AddSubtitle(std::string& text, double startTime, double stopTime)
{
  return AddSubtitle(text, startTime, stopTime, nullptr);
}

int CSubtitlesAdapter::AddSubtitle(std::string& text,
                                   double startTime,
                                   double stopTime,
                                   KODI::SUBTITLES::STYLE::subtitleOpts* opts)
{
  PostProcess(text);
  int ret = m_libass->AddEvent(text.c_str(), startTime, stopTime, opts);
  if (ret == ASS_NO_ID)
    return NO_SUBTITLE_ID;
  return ret;
}

void CSubtitlesAdapter::AppendToSubtitle(int subtitleId, const char* text)
{
  if (subtitleId == NO_SUBTITLE_ID)
    subtitleId = ASS_NO_ID;
  return m_libass->AppendTextToEvent(subtitleId, text);
}

int CSubtitlesAdapter::DeleteSubtitles(int nSubtitles, int threshold)
{
  int ret = m_libass->DeleteEvents(nSubtitles, threshold);
  if (ret == ASS_NO_ID)
    return NO_SUBTITLE_ID;
  return ret;
}

void CSubtitlesAdapter::ChangeSubtitleStopTime(int subtitleId, double stopTime)
{
  if (subtitleId == NO_SUBTITLE_ID)
    subtitleId = ASS_NO_ID;
  return m_libass->ChangeEventStopTime(subtitleId, stopTime);
}

void CSubtitlesAdapter::FlushSubtitles()
{
  // seek 等场景下清掉事件，避免同一句字幕重复出现
  m_libass->FlushEvents();
}

std::shared_ptr<CDVDOverlay> CSubtitlesAdapter::CreateOverlay()
{
  // libass 的 overlay 不含图像或文本，也就不绑定任何 Libass Event；改它的 Start/Stop PTS
  // 会干扰渲染。所以只建一个不带 PTS 结束时间的 overlay，将来再改善。

  // 若按每个 Libass Event 各建一个 overlay，会出两类问题：
  // - 切换 overlay 渲染开关时有一小段延迟，事件时间挨得近时字幕会闪；
  //   原因可能是 overlay 管理链是异步的。
  // - overlay 关掉渲染器后，libass 没机会把文字动画渲染完，屏上会出现残缺动画。
  auto overlay = std::make_shared<CDVDOverlayText>(m_libass);
  overlay->iPTSStartTime = 0.0;
  overlay->iPTSStopTime = DVD_NOPTS_VALUE;
  return overlay;
}
