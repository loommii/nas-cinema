// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleTagSami.cpp（b 类：复制 + 补丁）。
// 偏离说明见头文件顶部。
#include "kodi/player/subtitles/DVDSubtitleTagSami.h"

#include "kodi/player/subtitles/DVDSubtitleStream.h"
#include "kodi/platform/StringUtils.h"

#include <algorithm>
#include <cctype>
#include <regex>

namespace
{

// Kodi 的 TranslateColorValue：支持 #RRGGBB、6 位 hex、少量 CSS 颜色名。
// 这里保留 #RRGGBB 与 6 位 hex（内嵌字幕最常见的两种）；颜色名只列 SRT 里实际会出现的几个，
// 完整表留到外挂字幕（P1）。
std::string TranslateColorValue(std::string value)
{
  if (!value.empty() && value[0] == '#' && value.size() >= 7)
    return value.substr(1, 6);

  StringUtils::ToLower(value);

  struct NamedColor
  {
    const char* name;
    const char* hex;
  };
  static const NamedColor kColors[] = {
      {"white", "FFFFFF"}, {"black", "000000"}, {"red", "FF0000"},   {"green", "008000"},
      {"blue", "0000FF"},  {"yellow", "FFFF00"}, {"cyan", "00FFFF"}, {"magenta", "FF00FF"},
      {"gray", "808080"},  {"grey", "808080"},   {"silver", "C0C0C0"}, {"maroon", "800000"},
      {"navy", "000080"},  {"olive", "808000"},  {"purple", "800080"}, {"teal", "008080"},
  };
  for (const auto& c : kColors)
  {
    if (value == c.name)
      return c.hex;
  }

  // Try validate hex color value
  if (value.size() == 6)
  {
    bool isHex = true;
    for (size_t i = 0; i < 6; i++)
    {
      const char currChar = value[i];
      if (!(('0' <= currChar && currChar <= '9') || ('a' <= currChar && currChar <= 'f') ||
            ('A' <= currChar && currChar <= 'F')))
      {
        isHex = false;
        break;
      }
    }
    if (isHex)
      return value;
  }

  // Fallback to white
  return "FFFFFF";
}

// Kodi 用 charsetConverter + HTMLUtil 处理 &amp; 这类实体。这里只替换常见实体
// （内嵌 SRT 里实体很少见，完整表留到外挂字幕）。
void ConvertHtmlEntities(std::string& text)
{
  struct Entity
  {
    const char* from;
    const char* to;
  };
  static const Entity kEntities[] = {
      {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"},
      {"&nbsp;", " "},
  };
  for (const auto& e : kEntities)
    StringUtils::Replace(text, e.from, e.to);
}

} // unnamed namespace

CDVDSubtitleTagSami::CDVDSubtitleTagSami()
{
  m_tags = nullptr;
  m_tagOptions = nullptr;
  m_flag[FLAG_BOLD] = false;
  m_flag[FLAG_ITALIC] = false;
  m_flag[FLAG_UNDERLINE] = false;
  m_flag[FLAG_STRIKETHROUGH] = false;
  m_flag[FLAG_COLOR] = false;
  m_flag[FLAG_LANGUAGE] = false; // set to true when classID != lang
}

CDVDSubtitleTagSami::~CDVDSubtitleTagSami()
{
  delete static_cast<std::regex*>(m_tags);
  delete static_cast<std::regex*>(m_tagOptions);
}

bool CDVDSubtitleTagSami::Init()
{
  delete static_cast<std::regex*>(m_tags);
  delete static_cast<std::regex*>(m_tagOptions);

  try
  {
    // Kodi 原文：RegComp("(<[^>]*>|\\[nh])")
    // CRegExp 是 POSIX 风格，`\[nh]` 里未转义的 `[` 合法；std::regex 的 ECMAScript 语法要求
    // 显式转义方括号 `\]`，否则报 error_brack。语义相同（匹配 "<...>" 或 "[nh]"）。
    m_tags = new std::regex("(<[^>]*>|\\[nh\\])");
    // Kodi 原文：RegComp("([a-z]+)[ \t]*=[ \t]*(?:[\"'])?([^\"'> ]+)(?:[\"'])?(?:>)?")
    m_tagOptions =
        new std::regex("([a-z]+)[ \t]*=[ \t]*(?:[\"'])?([^\"'> ]+)(?:[\"'])?(?:>)?");
  }
  catch (const std::regex_error&)
  {
    return false;
  }
  return true;
}

void CDVDSubtitleTagSami::ConvertLine(std::string& strUTF8, const char* langClassID)
{
  StringUtils::Trim(strUTF8);

  auto* tags = static_cast<std::regex*>(m_tags);
  auto* tagOptions = static_cast<std::regex*>(m_tagOptions);
  if (!tags)
    return;

  // Kodi 用 CRegExp 的「从 pos 起找下一个匹配 + GetMatch」循环；这里用 regex_search
  // 的迭代器形式逐段扫描，语义等价。
  std::string result;
  result.reserve(strUTF8.size());
  size_t pos = 0;
  std::smatch match;

  while (pos <= strUTF8.size() &&
         std::regex_search(strUTF8.cbegin() + static_cast<std::ptrdiff_t>(pos), strUTF8.cend(),
                           match, *tags))
  {
    const size_t matchPos = pos + static_cast<size_t>(match.position(0));
    result.append(strUTF8, pos, matchPos - pos);

    std::string fullTag = match.str(0);
    StringUtils::ToLower(fullTag);

    std::string replacement;
    if (fullTag == "<b>")
    {
      m_flag[FLAG_BOLD] = true;
      replacement = "{\\b1}";
    }
    else if ((fullTag == "</b>") && m_flag[FLAG_BOLD])
    {
      m_flag[FLAG_BOLD] = false;
      replacement = "{\\b0}";
    }
    else if (fullTag == "<i>")
    {
      m_flag[FLAG_ITALIC] = true;
      replacement = "{\\i1}";
    }
    else if ((fullTag == "</i>") && m_flag[FLAG_ITALIC])
    {
      m_flag[FLAG_ITALIC] = false;
      replacement = "{\\i0}";
    }
    else if (fullTag == "<u>")
    {
      m_flag[FLAG_UNDERLINE] = true;
      replacement = "{\\u1}";
    }
    else if ((fullTag == "</u>") && m_flag[FLAG_UNDERLINE])
    {
      m_flag[FLAG_UNDERLINE] = false;
      replacement = "{\\u0}";
    }
    else if (fullTag == "<s>")
    {
      m_flag[FLAG_STRIKETHROUGH] = true;
      replacement = "{\\s1}";
    }
    else if ((fullTag == "</s>") && m_flag[FLAG_STRIKETHROUGH])
    {
      m_flag[FLAG_STRIKETHROUGH] = false;
      replacement = "{\\s0}";
    }
    else if ((fullTag == "</font>") && m_flag[FLAG_COLOR])
    {
      m_flag[FLAG_COLOR] = false;
      replacement = "{\\c}";
    }
    else if (StringUtils::StartsWith(fullTag, "<font"))
    {
      if (tagOptions)
      {
        std::smatch optMatch;
        auto begin = fullTag.cbegin() + 5;
        while (std::regex_search(begin, fullTag.cend(), optMatch, *tagOptions))
        {
          const std::string tagOptionName = optMatch.str(1);
          const std::string tagOptionValue = optMatch.str(2);
          if (tagOptionName == "color")
          {
            m_flag[FLAG_COLOR] = true;

            std::string colorHex = TranslateColorValue(tagOptionValue);
            // Convert RGB to BGR
            if (colorHex.size() >= 6)
            {
              std::swap(colorHex[0], colorHex[4]);
              std::swap(colorHex[1], colorHex[5]);
            }
            replacement = "{\\c&H" + colorHex + "&}";
            break;
          }
          begin = optMatch[0].second;
        }
      }
    }
    else if (langClassID && StringUtils::StartsWith(fullTag, "<p "))
    {
      // SAMI 多语言段落：内嵌字幕用不到，按原文逻辑留空（不删除语言段）。
      // m_Langclass / LoadHead 留到外挂 SAMI 时再做（见头文件）。
      replacement = "";
    }
    else if (fullTag == "\\n" ||
             (StringUtils::StartsWith(fullTag, "<br") && !result.empty()))
    {
      replacement = "\n";
    }
    // SubRip (.srt) hard space
    else if (fullTag == "\\h")
    {
      // Unicode no-break space
      replacement = "\xC2\xA0";
    }
    // 其它标签（如 <p>、<span>）原样丢弃 —— 与 Kodi 一致（erase 掉不重新插入）

    result += replacement;
    pos = matchPos + match.length(0);
  }

  if (pos < strUTF8.size())
    result.append(strUTF8, pos, std::string::npos);

  ConvertHtmlEntities(result);
  strUTF8 = std::move(result);
}

void CDVDSubtitleTagSami::CloseTag(std::string& text)
{
  if (m_flag[FLAG_BOLD])
  {
    m_flag[FLAG_BOLD] = false;
    text += "{\\b0}";
  }
  if (m_flag[FLAG_ITALIC])
  {
    m_flag[FLAG_ITALIC] = false;
    text += "{\\i0}";
  }
  if (m_flag[FLAG_UNDERLINE])
  {
    m_flag[FLAG_UNDERLINE] = false;
    text += "{\\u0}";
  }
  if (m_flag[FLAG_STRIKETHROUGH])
  {
    m_flag[FLAG_STRIKETHROUGH] = false;
    text += "{\\s0}";
  }
  if (m_flag[FLAG_COLOR])
  {
    m_flag[FLAG_COLOR] = false;
    text += "{\\c}";
  }
  m_flag[FLAG_LANGUAGE] = false;
}

void CDVDSubtitleTagSami::LoadHead(CDVDSubtitleStream* samiStream)
{
  bool inSTYLE = false;
  std::regex reg;
  try
  {
    // Kodi 原文：RegComp("\\.([a-z]+)[ \t]*\\{[ \t]*name:([^;]*?);[ \t]*lang:([^;]*?);[ "
    //                    "\t]*SAMIType:([^;]*?);[ \t]*\\}")
    reg = std::regex(
        "\\.([a-z]+)[ \t]*\\{[ \t]*name:([^;]*?);[ \t]*lang:([^;]*?);[ "
        "\t]*SAMIType:([^;]*?);[ \t]*\\}");
  }
  catch (const std::regex_error&)
  {
    return;
  }

  std::string line;
  while (samiStream->ReadLine(line))
  {
    StringUtils::Trim(line);

    if (StringUtils::EqualsNoCase(line, "<BODY>"))
      break;
    if (inSTYLE)
    {
      if (StringUtils::EqualsNoCase(line, "</STYLE>"))
        break;

      std::smatch m;
      if (std::regex_search(line, m, reg))
      {
        SLangclass lc;
        lc.ID = m[1].str();
        lc.Name = m[2].str();
        lc.Lang = m[3].str();
        lc.SAMIType = m[4].str();
        StringUtils::Trim(lc.Name);
        StringUtils::Trim(lc.Lang);
        StringUtils::Trim(lc.SAMIType);
        m_Langclass.push_back(lc);
      }
    }
    else
    {
      if (StringUtils::EqualsNoCase(line, "<STYLE TYPE=\"text/css\">"))
        inSTYLE = true;
    }
  }
}
