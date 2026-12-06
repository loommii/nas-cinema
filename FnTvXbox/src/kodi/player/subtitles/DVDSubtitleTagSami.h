// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleTagSami.h/.cpp（b 类：复制 + 补丁）。
//
// 【只实现 ConvertLine / CloseTag】—— CDVDOverlayCodecText（内嵌 SRT/文本）用它把
// <b>/<i>/<u>/<s>/<font color>/<br> 转成 libass 覆盖标签。LoadHead（SAMI 文件头 CSS 解析）
// 与 m_Langclass 依赖 CDVDSubtitleStream + 文件读取，内嵌字幕路径用不到，等接外挂
// SAMI 字幕时再做。
//
// 【与 Kodi 的偏离】
//  1. CRegExp → std::regex（我们没有 Kodi 的 CRegExp；模式串按上游原样保留）。
//  2. 去掉了 charsetConverter + HTMLUtil 的 UTF-8↔wide 转换（Kodi 用它把 HTML 实体
//     &amp; 等转回字符）。这里在 regex 之外用一个函数替换常见实体；完整 HTML
//     实体表留到外挂字幕再做（内嵌 SRT 里实体很少见）。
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

private:
  // 对应 Kodi 的 CRegExp 成员（用 std::regex 实现，见 .cpp）
  void* m_tags;
  void* m_tagOptions;
  bool m_flag[6];
};
