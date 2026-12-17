// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/webvtt/WebVTTHandler.h（b 类：复制 + 补丁）。
//
// 【偏离清单】(相对上游，逐条对应改动，便于日后比对)
//   1. CRegExp → CRegExpCompat（std::regex；模式串照上游原样，语义由 selfcheck 固定向量锁住）。
//   2. CGUIColorManager + colors.xml → 内置颜色小表（LoadColors）。上游从
//      `special://xbmc/system/colors.xml` 读 147 个 CSS 颜色名；我们只内置常见颜色，
//      未命中的颜色名忽略（不影响文本与时间，只丢颜色）。
//   3. CServiceBroker/SettingsComponent 的 overrideStyles → 固定 DISABLED：
//      我们不接 Kodi 的「强制覆盖字幕样式」设置，按 WebVTT 原样渲染。
//   4. HTML::CHTMLUtil::RemoveTags → 不需要：它只用于 bidi 判断前的去标签，而我们恒按 LTR 处理。
//   5. CCharsetConverter::utf8IsRTLBidiDirection → 恒 false（不接 bidi）。
//   6. WebVTTISOHandler（fMP4 封装）不移植：调用方只走文本文件 / HLS 文本 WebVTT。
#pragma once

#include "kodi/player/subtitles/RegExpCompat.h"

#include <deque>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

enum class WebvttSection
{
  UNDEFINED = 0,
  STYLE,
  STYLE_CONTENT,
  REGION,
  CUE,
  CUE_TEXT,
  CUE_METADATA,
  NOTE
};

enum class WebvttAlign
{
  AUTO = 0,
  LEFT,
  CENTER,
  RIGHT,
  START,
  END
};

enum class WebvttVAlign
{
  HORIZONTAL = 0,
  VERTICAL_RL,
  VERTICAL_LR,
};

enum class TextAlignment
{
  TOP_LEFT = 0,
  TOP_CENTER,
  TOP_RIGHT,
  SUB_LEFT,
  SUB_CENTER,
  SUB_RIGHT
};

struct webvttAutoValue
{
  double value = 0;
  bool isAuto = true;
};

struct webvttCueSettings
{
  std::string id;
  std::string regionId;
  WebvttVAlign verticalAlign;
  bool snapToLines;
  webvttAutoValue line;
  webvttAutoValue position;
  WebvttAlign positionAlign;
  double size;
  WebvttAlign align;

  bool operator==(webvttCueSettings const& other) const
  {
    return this->verticalAlign == other.verticalAlign && this->snapToLines == other.snapToLines &&
           this->line.isAuto == other.line.isAuto && this->line.value == other.line.value &&
           this->position.isAuto == other.position.isAuto &&
           this->position.value == other.position.value &&
           this->positionAlign == other.positionAlign && this->size == other.size &&
           this->align == other.align;
  }
};

struct subtitleData
{
  std::string text;
  std::string textRaw; // Text without tags
  webvttCueSettings cueSettings;
  double startTime;
  double stopTime;
  bool useMargins;
  int marginLeft;
  int marginRight;
  int marginVertical;
  TextAlignment textAlign;
};

enum class WebvttSelector
{
  ANY = 0,
  ID,
  TYPE,
  CLASS,
  ATTRIBUTE,
  UNSUPPORTED
};

struct webvttCssStyle
{
  webvttCssStyle() {}
  webvttCssStyle(WebvttSelector selectorType,
                 const std::string& selectorName,
                 const std::string& colorHexRGB)
    : m_selectorType{selectorType},
      m_selectorName{selectorName},
      // Color hex values need to be in BGR format
      m_color(colorHexRGB.substr(4, 2) + colorHexRGB.substr(2, 2) + colorHexRGB.substr(0, 2))
  {
  }

  WebvttSelector m_selectorType = WebvttSelector::ANY;
  std::string m_selectorName;
  std::string m_color;
  bool m_isFontBold = false;
  bool m_isFontItalic = false;
  bool m_isFontUnderline = false;
};

struct tagToken
{
  std::string m_token; // Entire tag
  std::string m_tag;
  std::string m_timestampTag;
  std::string m_annotation;
  std::vector<std::string> m_classes;
  bool m_isClosing;
};

class CWebVTTHandler
{
public:
  CWebVTTHandler(){};
  ~CWebVTTHandler(){};

  /*!
  * \brief Prepare the handler to the decoding
  */
  bool Initialize();

  /*
   * \brief Reset handler data
   */
  void Reset();

  // 丢弃跨包重复 cue 的去重历史。Flush 清空事件表后必须调用：否则重新解码同一段时
  // 首条 cue 与上一条相同会被去重逻辑丢掉（事件表已空，没有旧事件可依赖）。
  void ForgetLastCue() { m_lastSubtitleData.reset(); }

  /*!
  * \brief Verify the validity of the WebVTT signature
  */
  bool CheckSignature(const std::string& data);

  /*!
   * \brief To be used when packages dont have the CUE timing string.
   *        Initialize the decoder with following CUE timing,
   *        after this call the decoder is prepared to read the
   *        CUE text area by using DecodeLine method.
   * \param startTime The start time
   * \param endTime The end time
   */
  void InitDecoderCue(double startTime, double endTime);

  /*!
  * \brief Decode a line of the WebVTT text data
  * \param line The line to decode
  * \param subList The list to be filled with decoded subtitles
  */
  void DecodeLine(std::string line, std::vector<subtitleData>* subList);

  /*
   * \brief Return true if the margins are handled by the parser.
   */
  bool IsForcedMargins() const { return !m_overridePositions; }

  /*
   * \brief Set the period start pts to sync subtitles
   */
  void SetPeriodStart(double pts) { m_offset = pts; }

  // X-TIMESTAMP-MAP 的绝对时间归一（HLS 字幕旁路用，默认不启用）：
  //   · MPEGTS 在 33 位 PES 时钟上，按与 FFmpeg hls 补丁 nearest_period 相同的规则
  //     展开到离 mediaRefRawUs 最近的周期；
  //   · 再减去容器起始偏移 containerStartUs（与解封装 ConvertTimestamp 的归一同源，
  //     播放时钟从片内 0 开始）。
  // 没有 X-TIMESTAMP-MAP 的分片不受影响（cue 时间按 LOCAL/相对时间保持原样）。
  void SetTimestampMapAlignment(double containerStartUs, double mediaRefRawUs)
  {
    m_tsMapAlign = true;
    m_containerStartUs = containerStartUs;
    m_mediaRefRawUs = mediaRefRawUs;
  }

protected:
  void CalculateTextPosition(std::string& subtitleText);
  void ConvertSubtitle(std::string& text);
  void GetCueSettings(std::string& cueSettings);
  subtitleData m_subtitleData;

private:
  bool IsCueLine(std::string& line);
  void GetCueData(std::string& cueText);
  std::string GetCueSettingValue(const std::string& propName,
                                 std::string& text,
                                 const std::string& defaultValue);
  std::string GetCueCssValue(const std::string& cssPropName, std::string& line);
  void AddDefaultCssClasses();
  void InsertCssStyleStartTag(const tagToken& tag,
                              std::string& text,
                              int& pos,
                              int flagTags[],
                              std::deque<std::pair<std::string, webvttCssStyle*>>& cssTagsOpened);
  void InsertCssStyleCloseTag(const tagToken& tag,
                              std::string& text,
                              int& pos,
                              int flagTags[],
                              std::deque<std::pair<std::string, webvttCssStyle*>>& cssTagsOpened,
                              webvttCssStyle& baseStyle);
  bool GetBaseStyle(webvttCssStyle& style);
  void ConvertAddSubtitle(std::vector<subtitleData>* subList);
  void LoadColors();
  double GetTimeFromRegexTS(CRegExpCompat& regex, int indexStart = 1);

  // Last subtitle data added, must persist and be updated between all demuxer packages
  std::unique_ptr<subtitleData> m_lastSubtitleData;

  std::string m_previousLines[3];
  bool m_overrideStyle{false};
  bool m_overridePositions{false};
  WebvttSection m_currentSection{WebvttSection::UNDEFINED};
  CRegExpCompat m_cueTimeRegex;
  CRegExpCompat m_timeRegex;
  std::map<std::string, CRegExpCompat> m_cuePropsMapRegex;
  // 偏离项 2：内置颜色表 (name, BGR hex)。上游是 CGUIColorManager + colors.xml。
  std::vector<std::pair<std::string, std::string>> m_cssColors;
  CRegExpCompat m_tagsRegex;
  CRegExpCompat m_cueCssTagRegex;
  std::map<std::string, CRegExpCompat> m_cueCssStyleMapRegex;
  std::vector<std::string> m_feedCssSelectorNames;
  webvttCssStyle m_feedCssStyle;
  std::map<WebvttSelector, std::map<std::string, webvttCssStyle>> m_cssSelectors;

  bool m_CSSColorsLoaded{false};
  double m_offset{0.0};
  bool m_tsMapAlign{false};
  double m_containerStartUs{0.0};
  double m_mediaRefRawUs{0.0};
};
