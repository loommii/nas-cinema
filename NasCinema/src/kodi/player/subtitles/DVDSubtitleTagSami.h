// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleTagSami.h/.cpp（b 类：复制 + 补丁）。
//
// 已实现：ConvertLine / CloseTag（<b>/<i>/<u>/<s>/<font color>/<br> → libass 覆盖标签，
// 内嵌 SRT 与外挂 SAMI 共用）+ LoadHead / m_Langclass（外挂 SAMI 的多语言 class 表）。
//
// 【与 Kodi 的偏离】
//  1. CRegExp → std::regex（我们没有 Kodi 的 CRegExp；模式串按上游原样保留）。
//  2. 去掉了 charsetConverter + HTMLUtil 的 UTF-8↔wide 转换（Kodi 用它把 HTML 实体
//     &amp; 等转回字符）。这里用一个函数替换常见实体；完整 HTML 实体表没接。
#pragma once

#include <string>
#include <vector>

#define FLAG_BOLD 0
#define FLAG_ITALIC 1
#define FLAG_UNDERLINE 2
#define FLAG_STRIKETHROUGH 3
#define FLAG_COLOR 4
#define FLAG_LANGUAGE 5

class CDVDSubtitleStream;

class CDVDSubtitleTagSami
{
public:
  CDVDSubtitleTagSami();
  virtual ~CDVDSubtitleTagSami();
  bool Init();
  void ConvertLine(std::string& strUTF8, const char* langClassID = nullptr);
  void CloseTag(std::string& text);
  // 读 SAMI 文件头 <STYLE> 段，填充多语言 class 表（外挂 SAMI 用；内嵌字幕不调）。
  void LoadHead(CDVDSubtitleStream* samiStream);

  typedef struct
  {
    std::string ID;
    std::string Name;
    std::string Lang;
    std::string SAMIType;
  } SLangclass;

  std::vector<SLangclass> m_Langclass;

private:
  // 对应 Kodi 的 CRegExp 成员（用 std::regex 实现，见 .cpp）
  void* m_tags;
  void* m_tagOptions;
  bool m_flag[6];
};
