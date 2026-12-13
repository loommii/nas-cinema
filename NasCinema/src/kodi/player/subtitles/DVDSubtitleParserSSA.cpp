// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleParserSSA.cpp（b 类：复制 + 补丁）。
//
// 外挂 .ass/.ssa 文件解析器：整份文件交给 libass 建 track（CreateTrack），
// 再往行集合里放一个持有 track 的 CDVDOverlaySSA。渲染时按文件里的原始样式（NATIVE）。
//
// 【与 Kodi 的偏离（全部）】
//  1. Kodi 从 CSettings 读 overrideStyles 决定 forced margins；我们没有设置系统，
//     固定按默认 DISABLED（= forced margins true）。
//  2. 锁/日志/工具类换成本仓库的等价物（无 CSpecialProtocol/CSettings）。
#include "kodi/player/subtitles/DVDSubtitleParserSSA.h"

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/player/overlay/DVDOverlaySSA.h"

using namespace KODI;

CDVDSubtitleParserSSA::CDVDSubtitleParserSSA(std::unique_ptr<CDVDSubtitleStream>&& pStream,
                                             const std::string& strFile)
  : CDVDSubtitleParserText(std::move(pStream), strFile, "SSA Subtitle Parser"),
    m_libass(std::make_shared<CDVDSubtitlesLibass>())
{
  m_libass->Configure();
}

bool CDVDSubtitleParserSSA::Open(CDVDStreamInfo& /*hints*/)
{
  if (!CDVDSubtitleParserText::Open())
    return false;

  const std::string& data = m_pStream->GetData();
  if (!m_libass->CreateTrack(const_cast<char*>(data.c_str()), data.length()))
    return false;

  auto overlay = std::make_shared<CDVDOverlaySSA>(m_libass);
  overlay->iPTSStartTime = 0.0;
  overlay->iPTSStopTime = DVD_NOPTS_VALUE;
  // 默认 OverrideStyles::DISABLED（同 CDVDOverlayCodecSSA::GetOverlay）。
  overlay->SetForcedMargins(true);
  m_collection.Add(overlay);

  return true;
}
