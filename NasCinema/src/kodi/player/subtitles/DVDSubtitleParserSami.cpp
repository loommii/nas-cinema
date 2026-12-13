// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleParserSami.cpp（b 类：复制 + 补丁）。
// 格式：`<SYNC START=毫秒>` 起一条字幕，下一条 SYNC 截断它；无 SYNC 的行追加到上一条。
// 多语言文件按文件名语言挑 class ID（Kodi 同逻辑）。
//
// 【与 Kodi 的偏离（全部）】
//  1. CRegExp → CRegExpCompat（std::regex，模式串照上游）。
//  2. URIUtils::GetFileName → 内联实现（取最后一段路径），不新引 URIUtils 模块。
#include "kodi/player/subtitles/DVDSubtitleParserSami.h"

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/player/subtitles/DVDSubtitleTagSami.h"
#include "kodi/player/subtitles/RegExpCompat.h"
#include "kodi/platform/StringUtils.h"

#include <cstdlib>

namespace
{
std::string FileNameOf(std::string const& path)
{
  const size_t pos = path.find_last_of("/\\");
  return pos == std::string::npos ? path : path.substr(pos + 1);
}
} // namespace

CDVDSubtitleParserSami::CDVDSubtitleParserSami(std::unique_ptr<CDVDSubtitleStream>&& pStream,
                                               const std::string& strFile)
  : CDVDSubtitleParserText(std::move(pStream), strFile, "SAMI Subtitle Parser")
{
}

bool CDVDSubtitleParserSami::Open(CDVDStreamInfo& hints)
{
  (void)hints;
  if (!CDVDSubtitleParserText::Open())
    return false;

  if (!Initialize())
    return false;

  CRegExpCompat regLine;
  if (!regLine.RegComp("<SYNC START=\"?([0-9]+)\"?>(.+)?"))
    return false;
  CRegExpCompat regClassID;
  if (!regClassID.RegComp("<P Class=\"?([\\w\\d]+)\"?>"))
    return false;

  std::string strFileName;
  std::string strClassID;
  strFileName = FileNameOf(m_filename);
  StringUtils::ToLower(strFileName);

  CDVDSubtitleTagSami TagConv;
  if (!TagConv.Init())
    return false;

  TagConv.LoadHead(m_pStream.get());

  // 多语言文件：按文件名里的语言名挑 class ID；挑不到就用第一个 class。
  if (TagConv.m_Langclass.size() >= 2)
  {
    for (unsigned int i = 0; i < TagConv.m_Langclass.size(); i++)
    {
      std::string langName = TagConv.m_Langclass[i].Name;
      StringUtils::ToLower(langName);
      if (strFileName.find(langName) != std::string::npos)
      {
        strClassID = TagConv.m_Langclass[i].ID;
        break;
      }
    }
    if (strClassID.empty() && !(TagConv.m_Langclass.empty()))
      strClassID = TagConv.m_Langclass[0].ID;
  }

  const char* langClassID{nullptr};
  if (!strClassID.empty())
  {
    StringUtils::ToLower(strClassID);
    langClassID = strClassID.c_str();
  }

  int prevSubId = NO_SUBTITLE_ID;
  double lastPTSStartTime = 0;
  std::string lastLangClassID;
  // SAMI 只有起点：结束时间由下一条 SYNC 给出；最后一条用默认 4 秒。
  int defaultDuration = 4 * DVD_TIME_BASE;
  std::string line;

  while (m_pStream->ReadLine(line))
  {
    // 当前行里的语言 class（若有）
    if (regClassID.RegFind(line) > -1)
    {
      lastLangClassID = regClassID.GetMatch(1);
      StringUtils::ToLower(lastLangClassID);
    }

    int pos = regLine.RegFind(line);
    if (pos > -1) // 找到 SYNC
    {
      double currStartTime = static_cast<double>(std::atoi(regLine.GetMatch(1).c_str()));
      double currPTSStartTime = currStartTime * DVD_TIME_BASE / 1000;

      // 用当前 SYNC 的起点截断上一条
      ChangeSubtitleStopTime(prevSubId, currPTSStartTime);

      // SYNC 后面的正文（若有）
      std::string text = regLine.GetMatch(2);
      if (text.empty())
      {
        prevSubId = NO_SUBTITLE_ID;
      }
      else
      {
        TagConv.ConvertLine(text, langClassID);
        TagConv.CloseTag(text);
        prevSubId = AddSubtitle(text, currPTSStartTime, currPTSStartTime + defaultDuration);
      }

      lastPTSStartTime = currPTSStartTime;
    }
    else
    {
      // 没有 SYNC 的行（多行样式/续行）追加到上一条；但必须匹配当前语言 class。
      if (!strClassID.empty() && strClassID != lastLangClassID)
        continue;

      std::string text(line);
      TagConv.ConvertLine(text, langClassID);
      TagConv.CloseTag(text);
      if (prevSubId != NO_SUBTITLE_ID)
      {
        text.insert(0, "\n");
        AppendToSubtitle(prevSubId, text.c_str());
      }
      else
      {
        prevSubId = AddSubtitle(text, lastPTSStartTime, lastPTSStartTime + defaultDuration);
      }
    }
  }

  m_collection.Add(CreateOverlay());

  return true;
}
