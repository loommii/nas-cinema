// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/webvtt/WebVTTHandler.cpp（b 类：复制 + 补丁）。
// 偏离清单见 WebVTTHandler.h 头注释（正则替身 / 内置颜色表 / 不接 overrideStyles / 不接 bidi / 无 fMP4）。
//
// This code follow W3C standard https://www.w3.org/TR/webvtt1/
// Due to some Libass rendering limits some feature are not fully implemented
// all these have been documented in the code (like CSS parsing)
// Other special cases are not supported:
// - Cue region (text will be displayed at the bottom)
// - Cue "line" setting as number value
// - Vertical text (used for some specific asian languages only)

#include "kodi/player/subtitles/webvtt/WebVTTHandler.h"

#include "kodi/player/subtitles/SubtitlesStyle.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/StringUtils.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>

using namespace KODI::SUBTITLES::STYLE;

namespace
{
// WebVTT signature
constexpr const char* signatureCharsBOM = "\xEF\xBB\xBF\x57\x45\x42\x56\x54\x54";
constexpr const char* signatureChars = "\x57\x45\x42\x56\x54\x54";
constexpr char signatureLastChars[] = {'\x0A', '\x0D', '\x20', '\x09'};

// 上游用 PCRE 的原子组 `(?>...)`；std::regex(ECMAScript) 不支持，改为非捕获组 `(?:...)`，
// 对这几条模式语义等价（只用于定位/取组，不依赖回溯性能）。
constexpr char tagPattern[] = "<(\\/)?([^a-zA-Z >]+)?([^\\d:. >]+)?(\\.[^ >]+)?(?: ([^>]+))?>";

constexpr char cueTimePattern[] = "^(?:(\\d{2,}):)?(\\d{2}):(\\d{2}\\.\\d{3})"
                                  "[ \\t]*-->[ \\t]*"
                                  "(?:(\\d{2,}):)?(\\d{2}):(\\d{2}\\.\\d{3})";

constexpr char timePattern[] = "<(?:(\\d{2,}):)?(\\d{2}):(\\d{2}\\.\\d{3})>";

// Regex patterns for cue properties
const std::map<std::string, std::string> cuePropsPatterns = {
    {"position", "position\\:(\\d+|\\d+\\.\\d+|auto)%"},
    {"positionAlign", "position\\:\\d+\\.\\d+%,([a-z]+)"},
    {"size", "size\\:((\\d+\\.)?\\d+%?)"},
    {"line", "line\\:(\\d+%|\\d+\\.\\d+%|-?\\d+|auto)(,|\\s|$)"},
    {"align", "align\\:([a-z]+)"},
    {"vertical", "vertical\\:(rl|lr)"},
    {"snapToLines", "snapToLines\\:(true|false)"}};

constexpr char cueCssTagPattern[] = "::cue\\(([^\\(]+)\\)|(?:(::cue)\\(?\\)?)[ ]*\\{";

const std::map<std::string, std::string> cueCssPatterns = {
    {"colorName", "color:\\s*([a-zA-Z]+)($|;|\\s|\\})"},
    {"colorRGB", "color:\\s?rgba?\\((\\d{1,3},\\d{1,3},\\d{1,3})(,\\d{1,3})?\\)"},
    {"fontStyle", "font-style:\\s*(italic)($|;|\\s|\\})"},
    {"fontWeight", "font-weight:\\s*(bold)($|;|\\s|\\})"},
    {"textDecoration", "text-decoration:\\s*(underline)($|;|\\s|\\})"}};

const std::map<std::string, webvttCssStyle> cueCssDefaultColorClasses = {
    {".white", {WebvttSelector::CLASS, ".white", "FFFFFF"}},
    {".lime", {WebvttSelector::CLASS, ".lime", "00FF00"}},
    {".cyan", {WebvttSelector::CLASS, ".cyan", "00FFFF"}},
    {".red", {WebvttSelector::CLASS, ".red", "FF0000"}},
    {".yellow", {WebvttSelector::CLASS, ".yellow", "FFFF00"}},
    {".magenta", {WebvttSelector::CLASS, ".magenta", "FF00FF"}},
    {".blue", {WebvttSelector::CLASS, ".blue", "0000FF"}},
    {".black", {WebvttSelector::CLASS, ".black", "000000"}}};

enum FlagTags
{
  FLAG_TAG_BOLD = 0,
  FLAG_TAG_ITALIC,
  FLAG_TAG_UNDERLINE,
  FLAG_TAG_CLASS,
  FLAG_TAG_COLOR,
  FLAG_TAG_COUNT
};

bool ValidateSignature(const std::string& data, const char* signature)
{
  const size_t signatureLen = std::strlen(signature);
  if (data.size() > signatureLen)
  {
    if (data.compare(0, signatureLen, signature) == 0)
    {
      // Check if last char is valid
      if (std::memchr(signatureLastChars, data[signatureLen], sizeof(signatureLastChars)) !=
          nullptr)
        return true;
    }
  }
  return false;
}

void InsertTextPos(std::string& text, const std::string& insert, int& pos)
{
  text.insert(pos, insert);
  pos += static_cast<int>(insert.length());
}

std::string ConvertStyleToOpenTags(int flagTags[], webvttCssStyle& style)
{
  std::string tags;
  if (style.m_isFontBold)
  {
    if (flagTags[FLAG_TAG_BOLD] == 0)
      tags += "{\\b1}";
    flagTags[FLAG_TAG_BOLD] += 1;
  }
  if (style.m_isFontItalic)
  {
    if (flagTags[FLAG_TAG_ITALIC] == 0)
      tags += "{\\i1}";
    flagTags[FLAG_TAG_ITALIC] += 1;
  }
  if (style.m_isFontUnderline)
  {
    if (flagTags[FLAG_TAG_UNDERLINE] == 0)
      tags += "{\\u1}";
    flagTags[FLAG_TAG_UNDERLINE] += 1;
  }
  if (!style.m_color.empty())
  {
    if (flagTags[FLAG_TAG_COLOR] > 0)
      tags += "{\\c}";
    flagTags[FLAG_TAG_COLOR] += 1;
    tags += "{\\c&H" + style.m_color + "&}";
  }
  return tags;
}

std::string ConvertStyleToCloseTags(int flagTags[],
                                    webvttCssStyle* style,
                                    webvttCssStyle* baseStyle)
{
  std::string tags;
  if (style->m_isFontBold)
  {
    flagTags[FLAG_TAG_BOLD] = flagTags[FLAG_TAG_BOLD] > 0 ? (flagTags[FLAG_TAG_BOLD] - 1) : 0;
    if (flagTags[FLAG_TAG_BOLD] == 0)
      tags += "{\\b0}";
  }
  if (style->m_isFontItalic)
  {
    flagTags[FLAG_TAG_ITALIC] = flagTags[FLAG_TAG_ITALIC] > 0 ? (flagTags[FLAG_TAG_ITALIC] - 1) : 0;
    if (flagTags[FLAG_TAG_ITALIC] == 0)
      tags += "{\\i0}";
  }
  if (style->m_isFontUnderline)
  {
    flagTags[FLAG_TAG_UNDERLINE] =
        flagTags[FLAG_TAG_UNDERLINE] > 0 ? (flagTags[FLAG_TAG_UNDERLINE] - 1) : 0;
    if (flagTags[FLAG_TAG_UNDERLINE] == 0)
      tags += "{\\u0}";
  }
  if (!style->m_color.empty())
  {
    flagTags[FLAG_TAG_COLOR] = flagTags[FLAG_TAG_COLOR] > 0 ? (flagTags[FLAG_TAG_COLOR] - 1) : 0;
    tags += "{\\c}";
    if (flagTags[FLAG_TAG_COLOR] > 0 && !baseStyle->m_color.empty())
      tags += "{\\c&H" + baseStyle->m_color + "&}";
  }
  return tags;
}

void TranslateEscapeChars(std::string& text)
{
  if (text.find('&') != std::string::npos)
  {
    // The specs says to use unicode
    // U+200E for "&lrm;" and U+200F for "&rlm;"
    // but libass rendering assume the text as left-to-right,
    // to display text in the right order we have to use embedded codes
    StringUtils::Replace(text, "&lrm;", "\xE2\x80\xAA");  // U+202A LRE
    StringUtils::Replace(text, "&rlm;", "\xE2\x80\xAB");  // U+202B RLE
    StringUtils::Replace(text, "&#x2068;", "\xE2\x81\xA8");  // U+2068 FSI
    StringUtils::Replace(text, "&#x2069;", "\xE2\x81\xA9");  // U+2069 PDI
    StringUtils::Replace(text, "&amp;", "&");
    StringUtils::Replace(text, "&lt;", "<");
    StringUtils::Replace(text, "&gt;", ">");
    StringUtils::Replace(text, "&nbsp;", " ");
  }
}

// 偏离项 3：上游从 SettingsComponent 读 overrideStyles；我们不接该设置，固定「不覆盖」。
constexpr bool kOverrideStyle = false;
constexpr bool kOverridePositions = false;

std::string ToLowerCopy(std::string str)
{
  for (char& c : str)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return str;
}

std::string ToHex6(unsigned int value)
{
  constexpr char kHex[] = "0123456789abcdef";
  std::string s(6, '0');
  for (int i = 5; i >= 0; --i)
  {
    s[i] = kHex[value & 0xF];
    value >>= 4;
  }
  return s;
}

constexpr int MICROS_PER_SECOND = 1000000;
constexpr int MPEG_TIMESCALE = 90000;

// 畸形/截断的 WebVTT 设置值不能让 stod 的异常逃出播放线程：解析失败用兜底值。
double ParseNumberOr(const std::string& text, double fallback)
{
  if (text.empty())
    return fallback;
  char* end = nullptr;
  const double value = std::strtod(text.c_str(), &end);
  if (end == text.c_str() || !std::isfinite(value))
    return fallback;
  return value;
}

// MPEGTS（微秒）按 33 位 PES 时钟（90 kHz）展开到离 refUs 最近的周期，返回微秒。
// 与 FFmpeg hls 补丁 nearest_period 同式：周期 2^33 ticks，半周期 2^32 ticks。
double UnwrapMpegTicksUs(double tsUs, double refUs)
{
  auto toTicks = [](double us) { return std::llround(us * MPEG_TIMESCALE / MICROS_PER_SECOND); };
  auto toUs = [](int64_t ticks) {
    return static_cast<double>(ticks) * MICROS_PER_SECOND / MPEG_TIMESCALE;
  };
  constexpr int64_t kPeriod = 1LL << 33;
  constexpr int64_t kHalf = 1LL << 32;
  const int64_t ts = toTicks(tsUs);
  const int64_t ref = toTicks(refUs);
  const int64_t d = ts - ref;
  return toUs(ts - (d >= 0 ? (d + kHalf) : (d - kHalf)) / kPeriod * kPeriod);
}

} // unnamed namespace

bool CWebVTTHandler::Initialize()
{
  m_currentSection = WebvttSection::UNDEFINED;

  // Load default CSS Style values
  AddDefaultCssClasses();

  // Compile regex patterns
  if (!m_tagsRegex.RegComp(tagPattern))
    return false;
  if (!m_cueTimeRegex.RegComp(cueTimePattern))
    return false;
  if (!m_timeRegex.RegComp(timePattern))
    return false;
  if (!m_cueCssTagRegex.RegComp(cueCssTagPattern))
    return false;
  for (auto const& item : cuePropsPatterns)
  {
    CRegExpCompat reg;
    if (!reg.RegComp(item.second))
      return false;
    m_cuePropsMapRegex.insert({item.first, reg});
  }
  for (auto const& item : cueCssPatterns)
  {
    CRegExpCompat reg;
    if (!reg.RegComp(item.second))
      return false;
    m_cueCssStyleMapRegex.insert({item.first, reg});
  }

  m_overridePositions = kOverridePositions;
  m_overrideStyle = kOverrideStyle;

  return true;
}

void CWebVTTHandler::Reset()
{
  m_previousLines[0].clear();
  m_previousLines[1].clear();
  m_previousLines[2].clear();
  m_currentSection = WebvttSection::UNDEFINED;
  m_offset = 0;
  m_tsMapAlign = false;
  m_containerStartUs = 0.0;
  m_mediaRefRawUs = 0.0;
}

bool CWebVTTHandler::CheckSignature(const std::string& data)
{
  // Check the sequence of chars to identify WebVTT signature
  if (ValidateSignature(data, signatureCharsBOM) || ValidateSignature(data, signatureChars))
    return true;

  CLog::LogF(LOGERROR, "WebVTT signature not valid");
  return false;
}

void CWebVTTHandler::InitDecoderCue(double startTime, double endTime)
{
  // Prepare for a new subtitle data
  m_subtitleData = subtitleData();

  m_subtitleData.startTime = startTime + m_offset;
  m_subtitleData.stopTime = endTime + m_offset;

  // Load default settings by parsing an empty string
  std::string settings;
  GetCueSettings(settings);

  // From the next lines we should have the text area
  // so set the section to CUE_TEXT to prepare decoder
  // to read the text area with DecodeLine method
  m_currentSection = WebvttSection::CUE_TEXT;
}

void CWebVTTHandler::DecodeLine(std::string line, std::vector<subtitleData>* subList)
{
  // Keep lines values history, needed to identify the cue ID
  m_previousLines[0] = m_previousLines[1];
  m_previousLines[1] = m_previousLines[2];
  m_previousLines[2] = line;

  if (m_currentSection == WebvttSection::UNDEFINED)
  {
    if (line == "STYLE" || line == "Style:") // "Style:" Youtube spec
    {
      m_currentSection = WebvttSection::STYLE;
      return;
    }
    else if (line == "REGION")
    {
      m_currentSection = WebvttSection::REGION;
      return;
    }
    else if (line == "NOTE")
    {
      m_currentSection = WebvttSection::NOTE;
    }
    else if (StringUtils::StartsWith(line, "X-TIMESTAMP-MAP")) // HLS streaming spec
    {
      // Get the HLS timestamp values to sync the subtitles with video
      CRegExpCompat regLocal;
      CRegExpCompat regMpegTs;

      if (regLocal.RegComp("LOCAL:((?:(\\d{1,}):)?(\\d{2}):(\\d{2}\\.\\d{3}))") &&
          regMpegTs.RegComp("MPEGTS:(\\d+)"))
      {
        double tsLocalUs{0.0};
        double tsMpegUs{0.0};

        if ((regLocal.RegFind(line) >= 0 && regLocal.GetSubCount() == 4) &&
            regMpegTs.RegFind(line) >= 0)
        {
          tsLocalUs = GetTimeFromRegexTS(regLocal, 2);
          // Converts a 90 kHz clock timestamp to a timestamp in microseconds.
          // 值由正则限制为数字，strtod 不抛异常；超出 33 位范围按无效/回绕交给对齐逻辑。
          tsMpegUs = ParseNumberOr(regMpegTs.GetMatch(1), 0.0) * MICROS_PER_SECOND / MPEG_TIMESCALE;
        }
        else
        {
          CLog::LogF(LOGERROR,
                     "Failed to get X-TIMESTAMP-MAP values, subtitles could be out of sync");
        }

        if (m_tsMapAlign)
        {
          // 33 位 PES 时钟展开 + 减去容器起始偏移：与 FFmpeg hls 补丁的 nearest_period 对齐。
          tsMpegUs = UnwrapMpegTicksUs(tsMpegUs, m_mediaRefRawUs);
          m_offset -= m_containerStartUs;
        }

        // offset = periodStart + tsMpegUs - tsLocalUs
        m_offset += tsMpegUs - tsLocalUs;
      }
      else
      {
        CLog::LogF(LOGERROR,
                   "Failed to compile X-TIMESTAMP-MAP regexes, subtitles could be out of sync");
      }
    }
    else if (IsCueLine(line))
    {
      // From here we start the cue conversions,
      // other sections should not be allowed with exception of "NOTE"
      m_currentSection = WebvttSection::CUE;
    }
  }

  if (m_currentSection == WebvttSection::CUE || m_currentSection == WebvttSection::CUE_TEXT)
  {
    if (IsCueLine(line))
    {
      if (m_currentSection == WebvttSection::CUE_TEXT && !m_subtitleData.text.empty())
      {
        CLog::LogF(LOGWARNING,
                   "Malformed cue, is missing the empty line for the end of cue section");

        // Recover the current cue, add the subtitle to the list
        ConvertAddSubtitle(subList);

        // Change to a new cue section
        m_currentSection = WebvttSection::CUE;
      }
      else if (m_currentSection == WebvttSection::CUE_TEXT)
      {
        CLog::LogF(LOGWARNING, "Malformed cue, the cue is within the text area");
        return; // Continue to try again for possible subtitle text after this line
      }

      // Create new subtitle data
      if (m_currentSection == WebvttSection::CUE)
        m_subtitleData = subtitleData();

      // Get and store the cue data
      GetCueData(line);

      // The cue ID is optional, can be a number or a text,
      // used to identify chapters or to apply a specific CSS Style
      if (m_previousLines[0].empty() && !m_previousLines[1].empty())
        m_subtitleData.cueSettings.id = m_previousLines[1];

      // From the next line we should have the text area
      // NOTE: The cue properties will be computed at the first subtitle text line
      m_currentSection = WebvttSection::CUE_TEXT;
      return; // Start read the cue text area from the next line
    }

    if (m_currentSection == WebvttSection::CUE_TEXT)
    {
      if (line.empty()) // An empty line means the end of the current cue
      {
        if (m_subtitleData.text.empty())
        {
          CLog::LogF(LOGWARNING, "Malformed cue, is missing the subtitle text");
          m_currentSection = WebvttSection::UNDEFINED;
          return; // This cue will be skipped
        }

        ConvertAddSubtitle(subList);

        m_currentSection = WebvttSection::CUE;
      }
      else
      {
        if (line == "{")
        {
          // Starting point for JSON metadata
          m_currentSection = WebvttSection::CUE_METADATA;
          return;
        }
        // Collect and convert all subtitle text lines
        if (!m_subtitleData.text.empty())
          m_subtitleData.text += "\n";

        TranslateEscapeChars(line);

        // We need to calculate the text position right here,
        // when we have the first subtitle text line
        if (m_subtitleData.text.empty())
          CalculateTextPosition(line);

        m_subtitleData.text += line;
      }
    }
  }
  else if (m_currentSection == WebvttSection::CUE_METADATA)
  {
    // Cue metadata is not supported (is for scripted apps)
    if (line.empty()) // End of section
      m_currentSection = WebvttSection::UNDEFINED;
  }
  else if (m_currentSection == WebvttSection::STYLE ||
           m_currentSection == WebvttSection::STYLE_CONTENT)
  {
    // Non-implemented CSS selector features:
    // - Attribute selector [lang="xx-yy"] for applicable language
    // - Pseudo-classes
    // - Cue region
    // - Cascading classes for color-background (takes only first color)

    if (line.empty()) // End of section
    {
      m_feedCssSelectorNames.clear();
      m_currentSection = WebvttSection::UNDEFINED;
    }

    if (m_currentSection == WebvttSection::STYLE)
    {
      if (m_feedCssSelectorNames.empty())
        m_feedCssStyle = webvttCssStyle();

      // Collect cue selectors (also handle multiple inline selectors)
      for (std::string& cueSelector : StringUtils::Split(line, ","))
      {
        if (m_cueCssTagRegex.RegFind(cueSelector) >= 0)
        {
          // 上游取最后一个被命中的捕获组（`GetSubCount()` 在 Kodi 里是 PCRE 返回的最高组号）。
          // 我们的替身同样返回最高被置位的组号；模式里 group1 = `::cue(x)` 内容、
          // group2 = 裸 `::cue`，可选组没参与时不能取到空串。
          std::string selectorName = m_cueCssTagRegex.GetMatch(m_cueCssTagRegex.GetSubCount());
          if (selectorName.empty())
            continue; // 命中的是空捕获组（退化的 `::cue()`）：不落到错误的 selector key 下
          // 上游 UTILS::CSS::Escape 只转义非法选择器字符；保留原样对查找够用。
          m_feedCssSelectorNames.emplace_back(selectorName);
        }
      }

      if (line.find('{') != std::string::npos && !m_feedCssSelectorNames.empty() &&
          !m_feedCssSelectorNames[0].empty())
      {
        // Detect the selector type, from the first selector name
        std::string_view selectorName = m_feedCssSelectorNames[0];

        if (selectorName == "::cue")
          m_feedCssStyle.m_selectorType = WebvttSelector::ANY;
        else if (selectorName[0] == '#')
          m_feedCssStyle.m_selectorType = WebvttSelector::ID;
        else if (selectorName.find('.') != std::string::npos)
          m_feedCssStyle.m_selectorType = WebvttSelector::CLASS;
        else if (selectorName.compare(0, 9, "lang[lang") == 0 ||
                 selectorName.compare(0, 7, "v[voice") == 0)
          m_feedCssStyle.m_selectorType = WebvttSelector::ATTRIBUTE;
        else if (selectorName[0] == ':') // Pseudo-classes not implemented
          m_feedCssStyle.m_selectorType = WebvttSelector::UNSUPPORTED;
        else
          m_feedCssStyle.m_selectorType = WebvttSelector::TYPE;

        if (m_feedCssStyle.m_selectorType == WebvttSelector::UNSUPPORTED)
        {
          m_feedCssSelectorNames.clear();
          m_currentSection = WebvttSection::UNDEFINED;
          return;
        }

        // Go through to recover possible data inline with the selector
        m_currentSection = WebvttSection::STYLE_CONTENT;
      }
    }

    if (m_currentSection == WebvttSection::STYLE_CONTENT)
    {
      // Get and store the CSS Style properties
      // Font color
      const std::string colorName = GetCueCssValue("colorName", line);
      if (!colorName.empty()) // From CSS Color name
      {
        if (!m_CSSColorsLoaded) // Load colors in lazy way
          LoadColors();
        auto colorInfo =
            std::find_if(m_cssColors.begin(), m_cssColors.end(),
                         [&](const std::pair<std::string, std::string>& item) {
                           return StringUtils::CompareNoCase(item.first, colorName) == 0;
                         });
        if (colorInfo != m_cssColors.end())
          m_feedCssStyle.m_color = colorInfo->second;
      }
      std::string colorRGB = GetCueCssValue("colorRGB", line);
      if (!colorRGB.empty()) // From CSS Color numeric R,G,B values
      {
        const auto intValues = StringUtils::Split(colorRGB, ",");
        if (intValues.size() == 3)
        {
          // 上游 COLOR::ConvertIntToRGB(r,g,b) 组装 BGR32；这里直接拼 BGR 6 位 hex。
          // 数字由正则限制为 1-3 位，用 strtoul 容错（异常不能逃出播放线程）。
          const unsigned int b =
              static_cast<unsigned int>(std::strtoul(intValues[2].c_str(), nullptr, 10));
          const unsigned int g =
              static_cast<unsigned int>(std::strtoul(intValues[1].c_str(), nullptr, 10));
          const unsigned int r =
              static_cast<unsigned int>(std::strtoul(intValues[0].c_str(), nullptr, 10));
          m_feedCssStyle.m_color = ToHex6((b << 16) | (g << 8) | r);
        }
      }
      // Font bold
      if (!GetCueCssValue("fontWeight", line).empty())
        m_feedCssStyle.m_isFontBold = true;
      // Font italic
      if (!GetCueCssValue("fontStyle", line).empty())
        m_feedCssStyle.m_isFontItalic = true;
      // Font underline
      if (!GetCueCssValue("textDecoration", line).empty())
        m_feedCssStyle.m_isFontUnderline = true;

      if (line.find('}') != std::string::npos || line.empty()) // End of current style
      {
        // Store the style
        // Overwrite existing selectors to allow authors to change default classes
        auto& selectorTypeMap = m_cssSelectors[m_feedCssStyle.m_selectorType];
        // For multiple selectors, copy the style for each one
        for (std::string_view selectorName : m_feedCssSelectorNames)
        {
          webvttCssStyle cssStyleCopy = m_feedCssStyle;
          // Convert CSS syntax to WebVTT syntax selector
          std::string selectorNameConv{selectorName};
          if (m_feedCssStyle.m_selectorType == WebvttSelector::ATTRIBUTE)
          {
            selectorNameConv = selectorNameConv.substr(0, selectorNameConv.find('['));
            selectorNameConv += " ";
            const size_t attribPosStart = selectorNameConv.find('"');
            const size_t attribPosEnd = selectorNameConv.find_last_of('"');
            if (attribPosEnd > attribPosStart)
            {
              selectorNameConv +=
                  std::string(selectorName.substr(attribPosStart + 1, attribPosEnd - 1 - attribPosStart));
            }
          }
          else if (m_feedCssStyle.m_selectorType == WebvttSelector::ID)
            selectorNameConv.erase(0, 1); // Remove # char

          cssStyleCopy.m_selectorName = selectorNameConv;
          selectorTypeMap[selectorNameConv] = cssStyleCopy;
        }
        m_feedCssSelectorNames.clear();

        // Let's go back to "STYLE" to parse multiple "::cue" on the same section
        m_currentSection = WebvttSection::STYLE;
      }
    }
  }
  else if (m_currentSection == WebvttSection::REGION)
  {
    // Regions are not supported
    if (line.empty()) // End of section
      m_currentSection = WebvttSection::UNDEFINED;
  }
  else if (m_currentSection == WebvttSection::NOTE)
  {
    if (line.empty()) // End of section
      m_currentSection = WebvttSection::UNDEFINED;
  }
}

bool CWebVTTHandler::IsCueLine(std::string& line)
{
  return m_cueTimeRegex.RegFind(line) >= 0;
}

void CWebVTTHandler::GetCueData(std::string& cueText)
{
  std::string cueSettings;
  // Valid time formats: (included with or without spaces near -->)
  // 00:00.000 --> 00:00.000
  // 00:00:00.000 --> 00:00:00.000
  if (m_cueTimeRegex.GetSubCount() == 6)
  {
    m_subtitleData.startTime = GetTimeFromRegexTS(m_cueTimeRegex) + m_offset;
    m_subtitleData.stopTime = GetTimeFromRegexTS(m_cueTimeRegex, 4) + m_offset;
    cueSettings =
        cueText.substr(m_cueTimeRegex.GetFindLen(), cueText.length() - m_cueTimeRegex.GetFindLen());
    StringUtils::Trim(cueSettings);
  }
  else // This should never happen
  {
    CLog::LogF(LOGERROR, "Cue timing not found");
  }

  // Parse the cue settings
  GetCueSettings(cueSettings);
}

void CWebVTTHandler::GetCueSettings(std::string& cueSettings)
{
  webvttCueSettings settings;
  // settings.regionId = ""; // "region" is not supported

  const std::string cueVertical =
      GetCueSettingValue("vertical", cueSettings, ""); // Ref. Writing direction
  if (cueVertical == "lr")
    settings.verticalAlign = WebvttVAlign::VERTICAL_LR;
  else if (cueVertical == "rl")
    settings.verticalAlign = WebvttVAlign::VERTICAL_RL;
  else
    settings.verticalAlign = WebvttVAlign::HORIZONTAL;

  const std::string cuePos = GetCueSettingValue("position", cueSettings, "auto");
  if (cuePos == "auto")
    settings.position.isAuto = true;
  else
  {
    settings.position.isAuto = false;
    settings.position.value = ParseNumberOr(cuePos, 50.0);
    if (settings.position.value > 100) // Not valid
      settings.position.value = 50;
  }

  const std::string cuePosAlign = GetCueSettingValue("positionAlign", cueSettings, "auto");
  if (cuePosAlign == "line-left")
    settings.positionAlign = WebvttAlign::LEFT;
  else if (cuePosAlign == "line-right")
    settings.positionAlign = WebvttAlign::RIGHT;
  else if (cuePosAlign == "center" || cuePosAlign == "middle") // "middle" undocumented
    settings.positionAlign = WebvttAlign::CENTER;
  else if (cuePosAlign == "start") // Undocumented
    settings.positionAlign = WebvttAlign::START;
  else if (cuePosAlign == "end") // Undocumented
    settings.positionAlign = WebvttAlign::END;
  else
    settings.positionAlign = WebvttAlign::AUTO;

  const std::string cueSize = GetCueSettingValue("size", cueSettings, "100.00");
  settings.size = ParseNumberOr(cueSize, 100.0);
  if (settings.size > 100.0) // Not valid
    settings.size = 100.0;

  const std::string cueSnapToLines = GetCueSettingValue("snapToLines", cueSettings, "true");
  settings.snapToLines = cueSnapToLines == "true";

  std::string cueLine = GetCueSettingValue("line", cueSettings, "auto");
  settings.line.isAuto = false;
  auto cueLinePercPos = cueLine.find('%');
  if (cueLine == "auto")
  {
    settings.line.isAuto = true;
    cueLine = "0";
  }
  else if (cueLinePercPos != std::string::npos || !settings.snapToLines)
  {
    settings.snapToLines = false;
    if (cueLinePercPos != std::string::npos)
      cueLine.pop_back(); // Remove % at the end
  }
  settings.line.value = ParseNumberOr(cueLine, 0.0);

  // The optional "alignment" property of "line" setting is not supported.

  const std::string cueAlign = GetCueSettingValue("align", cueSettings, "");
  if (cueAlign == "left")
    settings.align = WebvttAlign::LEFT;
  else if (cueAlign == "right")
    settings.align = WebvttAlign::RIGHT;
  else if (cueAlign == "center" || cueAlign == "middle") // Middle undocumented
    settings.align = WebvttAlign::CENTER;
  else if (cueAlign == "start")
    settings.align = WebvttAlign::START;
  else if (cueAlign == "end")
    settings.align = WebvttAlign::END;
  else
    settings.align = WebvttAlign::CENTER;

  m_subtitleData.cueSettings = settings;
}

void CWebVTTHandler::CalculateTextPosition(std::string& subtitleText)
{
  // Here we cannot handle a kind of cue box, to simulate it we use the margins
  // to position the text on the screen, the subtitle text (horizontal)
  // alignment will be also computed.

  int marginLeft = 0;
  int marginRight = 0;
  int marginVertical = 0;
  TextAlignment textAlign;

  webvttCueSettings* settings = &m_subtitleData.cueSettings;

  // Compute cue box "align" value
  // 偏离项 5：上游用 bidi 判断改写 START/END；我们不接 bidi，恒按 LTR 处理。
  if (settings->align == WebvttAlign::START)
    settings->align = WebvttAlign::LEFT;
  else if (settings->align == WebvttAlign::END)
    settings->align = WebvttAlign::RIGHT;

  // Compute cue box "position" value
  if (settings->position.isAuto)
  {
    // Position of cue box depends from text alignment
    if (settings->align == WebvttAlign::LEFT)
      settings->position.value = 0;
    else if (settings->align == WebvttAlign::RIGHT)
      settings->position.value = 100;
    else
      settings->position.value = 50;
  }
  const int cuePosPixel = static_cast<int>((VIEWPORT_WIDTH / 100) * settings->position.value);

  // Compute cue box "position alignment" value
  if (settings->positionAlign == WebvttAlign::AUTO)
  {
    if (settings->align == WebvttAlign::LEFT)
      settings->positionAlign = WebvttAlign::LEFT; // line-left
    else if (settings->align == WebvttAlign::RIGHT)
      settings->positionAlign = WebvttAlign::RIGHT; // line-right
    else
      settings->positionAlign = WebvttAlign::CENTER;
  }
  else if (settings->positionAlign == WebvttAlign::START) // Undocumented
    settings->positionAlign = WebvttAlign::LEFT;           // line-left
  else if (settings->positionAlign == WebvttAlign::END)     // Undocumented
    settings->positionAlign = WebvttAlign::RIGHT;           // line-right

  // Compute cue box "size" value
  const int cueSizePixel = static_cast<int>((VIEWPORT_WIDTH / 100) * settings->size);

  // Calculate Left/Right margins,
  // by taking into account cue box "position alignment" and cue box "size"
  if (settings->positionAlign == WebvttAlign::LEFT) // line-left
  {
    marginLeft = cuePosPixel;
    marginRight = static_cast<int>(VIEWPORT_WIDTH - (cuePosPixel + cueSizePixel));
  }
  else if (settings->positionAlign == WebvttAlign::RIGHT) // line-right
  {
    marginLeft = static_cast<int>(cuePosPixel - cueSizePixel);
    marginRight = static_cast<int>(VIEWPORT_WIDTH - cuePosPixel);
  }
  else if (settings->positionAlign == WebvttAlign::CENTER)
  {
    const int cueHalfSize = static_cast<int>(static_cast<double>(cueSizePixel) / 2);
    marginLeft = cuePosPixel - cueHalfSize;
    marginRight = static_cast<int>(VIEWPORT_WIDTH - (cuePosPixel + cueHalfSize));
  }

  // Compute cue box "line"
  double cueLinePerc = 100.00;
  if (settings->snapToLines) // Numeric line value
  {
    // "line" as numeric value is not supported.
    // From docs is specified to calculate the line position
    // by the height of the first line of text, but is not clear:
    // 1) how we can calculate the position when the text size is not fixed
    // 2) what is the max value and if can change between webvtt files
    // ref. https://www.w3.org/TR/webvtt1/#webvtt-line-cue-setting
  }
  else // Percentage line value
  {
    if (settings->line.value < 0.00)
      cueLinePerc = 0;
    else if (settings->line.value > 100.00)
      cueLinePerc = 100;
    else
      cueLinePerc = settings->line.value;
  }

  // The vertical margin should always referred from the top to simulate
  // the current cue box position without a cue box.
  // But if the vertical margin is too high and the text size is very large,
  // in some cases the text could go off-screen.
  // To try ensure that the text does not go off-screen,
  // above a certain threshold of vertical margin we align from bottom.
  bool useAlignBottom = false;
  if (cueLinePerc >= 90)
  {
    useAlignBottom = true;
    marginVertical = MARGIN_VERTICAL;
  }
  else
    marginVertical = static_cast<int>((VIEWPORT_HEIGHT / 100) * cueLinePerc);

  if (settings->align == WebvttAlign::LEFT)
    textAlign = useAlignBottom ? TextAlignment::SUB_LEFT : TextAlignment::TOP_LEFT;
  else if (settings->align == WebvttAlign::RIGHT)
    textAlign = useAlignBottom ? TextAlignment::SUB_RIGHT : TextAlignment::TOP_RIGHT;
  else
    textAlign = useAlignBottom ? TextAlignment::SUB_CENTER : TextAlignment::TOP_CENTER;

  m_subtitleData.textAlign = textAlign;
  m_subtitleData.useMargins = !m_overridePositions;
  m_subtitleData.marginLeft = std::max(marginLeft, 0);
  m_subtitleData.marginRight = std::max(marginRight, 0);
  m_subtitleData.marginVertical = marginVertical;
}

std::string CWebVTTHandler::GetCueSettingValue(const std::string& propName,
                                               std::string& text,
                                               const std::string& defaultValue)
{
  if (m_cuePropsMapRegex[propName].RegFind(text) >= 0)
    return m_cuePropsMapRegex[propName].GetMatch(1);

  return defaultValue;
}

std::string CWebVTTHandler::GetCueCssValue(const std::string& cssPropName, std::string& line)
{
  if (m_cueCssStyleMapRegex[cssPropName].RegFind(line) >= 0)
    return m_cueCssStyleMapRegex[cssPropName].GetMatch(1);

  return "";
}

void CWebVTTHandler::AddDefaultCssClasses()
{
  m_cssSelectors[WebvttSelector::CLASS] = cueCssDefaultColorClasses;
}

bool CWebVTTHandler::GetBaseStyle(webvttCssStyle& style)
{
  // Get the style applied to all cue's
  bool isBaseStyleFound = false;
  if (!m_overrideStyle)
  {
    auto& selectorAnyMap = m_cssSelectors[WebvttSelector::ANY];
    auto itBaseStyle = selectorAnyMap.find("::cue");
    if (itBaseStyle != selectorAnyMap.end())
    {
      style = itBaseStyle->second;
      isBaseStyleFound = true;
    }
  }

  // Try find the CSS Style by cue ID
  // and merge it to the base style
  if (!m_subtitleData.cueSettings.id.empty())
  {
    auto& selectorIdMap = m_cssSelectors[WebvttSelector::ID];
    auto itCssStyle = selectorIdMap.find(m_subtitleData.cueSettings.id);
    if (itCssStyle != selectorIdMap.end())
    {
      webvttCssStyle& idStyle = itCssStyle->second;
      style.m_isFontBold = style.m_isFontBold || idStyle.m_isFontBold;
      style.m_isFontItalic = style.m_isFontItalic || idStyle.m_isFontItalic;
      style.m_isFontUnderline = style.m_isFontUnderline || idStyle.m_isFontUnderline;
      style.m_color = idStyle.m_color.empty() ? style.m_color : idStyle.m_color;
      return true;
    }
  }
  return isBaseStyleFound;
}

void CWebVTTHandler::ConvertSubtitle(std::string& text)
{
  int pos = 0;
  int flagTags[FLAG_TAG_COUNT] = {0};

  std::string textRaw;
  int lastPos{0};
  webvttCssStyle baseStyle;
  bool isBaseStyleSet = GetBaseStyle(baseStyle);

  if (isBaseStyleSet)
  {
    const std::string baseStyleTag = ConvertStyleToOpenTags(flagTags, baseStyle);
    text.insert(0, baseStyleTag);
    lastPos = static_cast<int>(baseStyleTag.length());
  }

  // Map to store opened CSS tags [tag name]+[style selector]
  std::deque<std::pair<std::string, webvttCssStyle*>> cssTagsOpened;
  // Scan all tags。
  // 【与上游的写法差异】上游的 CRegExp::RegFind 接受起始偏移（`RegFind(text, pos)`），
  // 我们的 std::regex 替身没有这个重载；这里对 `text.substr(pos)` 匹配后再把偏移加回去，
  // 语义等价（std::regex_search 从头部搜，不会引入「从中间开始」的差异）。
  while (static_cast<size_t>(pos) <= text.size())
  {
    const std::string remaining = text.substr(static_cast<size_t>(pos));
    const int relativePos = m_tagsRegex.RegFind(remaining);
    if (relativePos < 0)
      break;
    pos += relativePos;

    tagToken tag;
    tag.m_token = ToLowerCopy(m_tagsRegex.GetMatch(0));
    tag.m_isClosing = m_tagsRegex.GetMatch(1) == "/";
    if (!m_tagsRegex.GetMatch(2).empty())
      tag.m_timestampTag = tag.m_token;
    tag.m_tag = ToLowerCopy(m_tagsRegex.GetMatch(3));
    tag.m_classes = StringUtils::Split(m_tagsRegex.GetMatch(4).erase(0, 1), ".");
    tag.m_annotation = m_tagsRegex.GetMatch(5);

    text.erase(static_cast<size_t>(pos), tag.m_token.length());
    // Keep a copy of the text without tags
    textRaw += text.substr(static_cast<size_t>(lastPos), static_cast<size_t>(pos - lastPos));

    if (tag.m_isClosing)
      InsertCssStyleCloseTag(tag, text, pos, flagTags, cssTagsOpened, baseStyle);

    if (tag.m_tag == "b")
    {
      if (!tag.m_isClosing)
      {
        if (flagTags[FLAG_TAG_BOLD] == 0)
          InsertTextPos(text, "{\\b1}", pos);
        flagTags[FLAG_TAG_BOLD] += 1;
      }
      else if (flagTags[FLAG_TAG_BOLD] > 0)
      { // Closing tag (if previously opened)
        flagTags[FLAG_TAG_BOLD] = flagTags[FLAG_TAG_BOLD] > 0 ? (flagTags[FLAG_TAG_BOLD] - 1) : 0;
        if (flagTags[FLAG_TAG_BOLD] == 0)
          InsertTextPos(text, "{\\b0}", pos);
      }
    }
    else if (tag.m_tag == "i")
    {
      if (!tag.m_isClosing)
      {
        if (flagTags[FLAG_TAG_ITALIC] == 0)
          InsertTextPos(text, "{\\i1}", pos);
        flagTags[FLAG_TAG_ITALIC] += 1;
      }
      else if (flagTags[FLAG_TAG_ITALIC] > 0)
      { // Closing tag (if previously opened)
        flagTags[FLAG_TAG_ITALIC] =
            flagTags[FLAG_TAG_ITALIC] > 0 ? (flagTags[FLAG_TAG_ITALIC] - 1) : 0;
        if (flagTags[FLAG_TAG_ITALIC] == 0)
          InsertTextPos(text, "{\\i0}", pos);
      }
    }
    else if (tag.m_tag == "u")
    {
      if (!tag.m_isClosing)
      {
        if (flagTags[FLAG_TAG_UNDERLINE] == 0)
          InsertTextPos(text, "{\\u1}", pos);
        flagTags[FLAG_TAG_UNDERLINE] += 1;
      }
      else if (flagTags[FLAG_TAG_ITALIC] > 0)
      { // Closing tag (if previously opened)
        flagTags[FLAG_TAG_UNDERLINE] =
            flagTags[FLAG_TAG_UNDERLINE] > 0 ? (flagTags[FLAG_TAG_UNDERLINE] - 1) : 0;
        if (flagTags[FLAG_TAG_UNDERLINE] == 0)
          InsertTextPos(text, "{\\u0}", pos);
      }
    }

    if (!tag.m_isClosing)
      InsertCssStyleStartTag(tag, text, pos, flagTags, cssTagsOpened);

    lastPos = pos;
  }
  // Keep a copy of the text without tags
  textRaw += text.substr(static_cast<size_t>(lastPos));

  m_subtitleData.textRaw = textRaw;

  if (isBaseStyleSet)
  {
    webvttCssStyle emptyStyle{};
    text += ConvertStyleToCloseTags(flagTags, &baseStyle, &emptyStyle);
  }

  // Check for malformed tags still opened
  if (!cssTagsOpened.empty() || flagTags[FLAG_TAG_BOLD] > 0 || flagTags[FLAG_TAG_ITALIC] > 0 ||
      flagTags[FLAG_TAG_UNDERLINE] > 0)
  {
    text += "{\\r}"; // Cancel all opened tags
  }

  // Add text alignment (based on cue settings)
  if (!m_overridePositions)
  {
    if (m_subtitleData.textAlign == TextAlignment::TOP_LEFT)
      text.insert(0, "{\\an7}");
    else if (m_subtitleData.textAlign == TextAlignment::TOP_RIGHT)
      text.insert(0, "{\\an9}");
    else if (m_subtitleData.textAlign == TextAlignment::TOP_CENTER)
      text.insert(0, "{\\an8}");
    else if (m_subtitleData.textAlign == TextAlignment::SUB_LEFT)
      text.insert(0, "{\\an1}");
    else if (m_subtitleData.textAlign == TextAlignment::SUB_RIGHT)
      text.insert(0, "{\\an3}");
    else if (m_subtitleData.textAlign == TextAlignment::SUB_CENTER)
      text.insert(0, "{\\an2}");
  }
}

void CWebVTTHandler::InsertCssStyleStartTag(
    const tagToken& tag,
    std::string& text,
    int& pos,
    int flagTags[],
    std::deque<std::pair<std::string, webvttCssStyle*>>& cssTagsOpened)
{
  if (!tag.m_timestampTag.empty())
  {
    // Timestamp tag will be interpreded as karaoke effect
    if (m_timeRegex.RegFind(tag.m_timestampTag) >= 0)
    {
      const double timeStart = GetTimeFromRegexTS(m_timeRegex) + m_offset;
      // Libass works with duration instead of timestamp
      // so we need to find the next timestamp
      double timeEnd = m_subtitleData.stopTime;
      if (m_timeRegex.RegFind(text) >= 0)
        timeEnd = GetTimeFromRegexTS(m_timeRegex) + m_offset;

      if (timeStart <= timeEnd)
      {
        const int duration = static_cast<int>(timeEnd - timeStart) / 10000;
        std::string assTag = "{\\k" + std::to_string(duration) + "}";
        text.insert(static_cast<size_t>(pos), assTag);
        pos += static_cast<int>(assTag.length());
      }
      else
        CLog::LogF(LOGERROR, "Unable to get duration from timestamp: {}", tag.m_timestampTag);
    }
    else
      CLog::LogF(LOGERROR, "Error parsing timestamp tag: {}", tag.m_timestampTag);

    return;
  }

  const bool hasAttribute = !tag.m_annotation.empty() && (tag.m_tag == "lang" || tag.m_tag == "v");

  webvttCssStyle* cssStyle{nullptr};
  if (hasAttribute)
  {
    auto& selectorMap = m_cssSelectors[WebvttSelector::ATTRIBUTE];
    auto itCssStyle = selectorMap.find(tag.m_tag + " " + tag.m_annotation);
    if (itCssStyle != selectorMap.end())
      cssStyle = &itCssStyle->second;
  }
  else if (!tag.m_classes.empty())
  {
    auto& selectorMap = m_cssSelectors[WebvttSelector::CLASS];
    // Cascading classes not implemented
    const std::string className = "." + tag.m_classes[0];
    // Class selector that target a specific element have the priority
    auto itCssStyle = selectorMap.find(tag.m_tag + className);
    if (itCssStyle != selectorMap.end())
      cssStyle = &itCssStyle->second;

    if (!cssStyle)
    {
      auto itCssStyle = selectorMap.find(className);
      if (itCssStyle != selectorMap.end())
        cssStyle = &itCssStyle->second;
    }
  }
  else
  {
    auto& selectorMap = m_cssSelectors[WebvttSelector::TYPE];
    auto itCssStyle = selectorMap.find(tag.m_tag);
    if (itCssStyle != selectorMap.end())
      cssStyle = &itCssStyle->second;
  }

  if (cssStyle)
  {
    // Insert the CSS Style converted as tags
    const std::string tags = ConvertStyleToOpenTags(flagTags, *cssStyle);
    text.insert(static_cast<size_t>(pos), tags);
    pos += static_cast<int>(tags.length());
    // Keep track of the opened tags
    cssTagsOpened.emplace_front(tag.m_tag, cssStyle);
  }
}

void CWebVTTHandler::InsertCssStyleCloseTag(
    const tagToken& tag,
    std::string& text,
    int& pos,
    int flagTags[],
    std::deque<std::pair<std::string, webvttCssStyle*>>& cssTagsOpened,
    webvttCssStyle& baseStyle)
{
  if (cssTagsOpened.empty())
    return;

  std::pair<std::string, webvttCssStyle*> stylePair = cssTagsOpened.front();
  if (stylePair.first == tag.m_tag)
  {
    cssTagsOpened.pop_front();
    webvttCssStyle* style = &baseStyle;
    if (!cssTagsOpened.empty())
      style = cssTagsOpened.front().second;
    const std::string tags = ConvertStyleToCloseTags(flagTags, stylePair.second, style);
    text.insert(static_cast<size_t>(pos), tags);
    pos += static_cast<int>(tags.length());
  }
}

void CWebVTTHandler::ConvertAddSubtitle(std::vector<subtitleData>* subList)
{
  // Convert tags and apply the CSS Styles converted
  ConvertSubtitle(m_subtitleData.text);

  if (m_lastSubtitleData)
  {
    // Check for same subtitle data
    if (m_lastSubtitleData->startTime == m_subtitleData.startTime &&
        m_lastSubtitleData->stopTime == m_subtitleData.stopTime &&
        m_lastSubtitleData->textRaw == m_subtitleData.textRaw &&
        m_lastSubtitleData->cueSettings == m_subtitleData.cueSettings)
    {
      if (subList->empty())
      {
        // On segmented WebVTT, it can happen that the last subtitle entry is sent
        // on consecutive demux packet. Hence we avoid showing overlapping subs.
        return;
      }
      else
      {
        // Youtube WebVTT can have multiple cues with same time, text and position
        // sometimes with different css color but only last cue will be visible
        // this cause unexpected results on screen, so we keep only the current one
        // and delete the previous one.
        subList->pop_back();
      }
    }
  }

  subList->emplace_back(m_subtitleData);
  m_lastSubtitleData = std::make_unique<subtitleData>(m_subtitleData);
}

void CWebVTTHandler::LoadColors()
{
  // 偏离项 2：上游从 colors.xml 读全部 CSS 颜色名；这里内置常见颜色（BGR 6 位 hex）。
  static const std::pair<const char*, const char*> kColors[] = {
      {"white", "ffffff"},   {"black", "000000"},   {"red", "0000ff"},
      {"lime", "00ff00"},    {"blue", "ff0000"},    {"yellow", "00ffff"},
      {"cyan", "ffff00"},    {"magenta", "ff00ff"}, {"silver", "c0c0c0"},
      {"gray", "808080"},    {"grey", "808080"},    {"orange", "00a5ff"},
      {"purple", "800080"},  {"green", "008000"},   {"olive", "008080"},
      {"navy", "800000"},    {"maroon", "000080"},  {"teal", "808000"},
      {"fuchsia", "ff00ff"}, {"aqua", "ffff00"},
  };
  m_cssColors.clear();
  for (auto const& c : kColors)
    m_cssColors.emplace_back(c.first, c.second);
  m_CSSColorsLoaded = true;
}

double CWebVTTHandler::GetTimeFromRegexTS(CRegExpCompat& regex, int indexStart /* = 1 */)
{
  // 正则本身保证只捕获数字；这里用 strtol/strtod 并容错，畸形外部 .vtt 不能把
  // std::stoi/std::stod 的异常抛到播放线程。小时按 double 算，避免 int 乘法溢出。
  const std::string hoursText = regex.GetMatch(static_cast<size_t>(indexStart));
  const double sHours = hoursText.empty() ? 0.0 : std::strtod(hoursText.c_str(), nullptr);
  const double sMinutes =
      std::strtod(regex.GetMatch(static_cast<size_t>(indexStart + 1)).c_str(), nullptr);
  const double sSeconds =
      std::strtod(regex.GetMatch(static_cast<size_t>(indexStart + 2)).c_str(), nullptr);
  return (sHours * 3600.0 + sMinutes * 60.0 + sSeconds) * DVD_TIME_BASE;
}
