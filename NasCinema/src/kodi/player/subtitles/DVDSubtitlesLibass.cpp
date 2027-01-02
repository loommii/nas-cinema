// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitlesLibass.cpp（b 类：复制 + 补丁），
// 22.0rc2 对齐（#138 S5d）：RenderImage 按样式对象变化（m_appliedStyle）重新 ApplyStyle、
// ApplyStyle 补 PlayRes 缺失回退与 lineSpacing（22.0 新增 SubtitleStyle::lineSpacing）。
//
// RenderImage / ApplyStyle（ADAPTED 文本路径）与 ConfigureAssOverride（NATIVE 样式覆盖）均实现。
// 未移植：22.0 Configure 的 Android fontconfig provider 与 overrideFonts 设置门控
// （UWP 用 libass DirectWrite provider，见 Configure；无设置系统，固定提取内嵌字体）。

// Kodi 原文用 strdup/strcpy/strcat（libass 的 ASS_Event::Text 是裸 char*，必须手工管理）。
// UWP 工程开了 /WX，C4996 会变 error；必须在任何 CRT 头之前定义。
// strdup 是 POSIX 名，需要 _CRT_NONSTDC_NO_DEPRECATE；strcpy/strcat 需要 _CRT_SECURE_NO_WARNINGS。
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef _CRT_NONSTDC_NO_DEPRECATE
#define _CRT_NONSTDC_NO_DEPRECATE
#endif

#include "kodi/player/subtitles/DVDSubtitlesLibass.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/platform/StringUtils.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>

using namespace KODI::SUBTITLES::STYLE;

namespace
{
constexpr int ASS_BORDER_STYLE_OUTLINE = 1; // Outline + drop shadow
constexpr int ASS_BORDER_STYLE_BOX = 3; // Box + drop shadow
constexpr int ASS_BORDER_STYLE_SQUARE_BOX = 4; // Square box + outline

// 把 RGB/ARGB 转成 RGBA 并应用不透明度（Kodi 原文；只用到 ColorUtils 的这两个纯函数，
// 不为此移植整个 ColorUtils.cpp）。
uint32_t ChangeOpacity(uint32_t argb, float opacity)
{
  const int newAlpha = static_cast<int>(std::ceil(((argb >> 24) & 0xff) * opacity));
  return (argb & 0x00FFFFFF) | (static_cast<uint32_t>(newAlpha) << 24);
}

uint32_t ConvertToRGBA(uint32_t argb)
{
  return ((argb & 0x00FF0000) << 8) | // RR______
         ((argb & 0x0000FF00) << 8) | // __GG____
         ((argb & 0x000000FF) << 8) | // ____BB__
         ((argb & 0xFF000000) >> 24); // ______AA
}

uint32_t ConvColor(uint32_t argbColor, int opacity = 100)
{
  return ConvertToRGBA(ChangeOpacity(argbColor, (100.0f - opacity) / 100.0f));
}
} // namespace

static void libass_log(int level, const char* fmt, va_list args, void* data)
{
  if (level >= 5)
    return;
  // Kodi 用 StringUtils::FormatV；我们的 StringUtils 有同签名实现。
  const std::string log = StringUtils::FormatV(fmt, args);
  CLog::Log(LOGDEBUG, "CDVDSubtitlesLibass: [ass] {}", log);
}

CDVDSubtitlesLibass::CDVDSubtitlesLibass()
{
  // Kodi 原文是 "Using libass version {0:x}"（fmt 的位置参数语法），我们的 Format 不支持
  // 位置参数，会原样输出。改成先格式化再拼，输出与 Kodi 一致（十六进制版本号）。
  char verBuf[32];
  std::snprintf(verBuf, sizeof(verBuf), "%x", ass_library_version());
  CLog::Log(LOGINFO, "CDVDSubtitlesLibass: Using libass version {}", verBuf);
  CLog::Log(LOGINFO, "CDVDSubtitlesLibass: Creating ASS library structure");
  m_library = ass_library_init();
  if (!m_library)
    return;

  ass_set_message_cb(m_library, libass_log, this);

  CLog::Log(LOGINFO, "CDVDSubtitlesLibass: Initializing ASS Renderer");

  m_renderer = ass_renderer_init(m_library);

  if (!m_renderer)
    throw std::runtime_error("Libass render failed to initialize");
}

CDVDSubtitlesLibass::~CDVDSubtitlesLibass()
{
  if (m_track)
    ass_free_track(m_track);
  ass_renderer_done(m_renderer);
  ass_library_done(m_library);
}

void CDVDSubtitlesLibass::Configure()
{
  CLog::Log(LOGINFO, "CDVDSubtitlesLibass: Initializing ASS library font settings");

  if (!m_renderer)
  {
    CLog::Log(LOGERROR, "CDVDSubtitlesLibass: Failed to initialize ASS font settings. ASS renderer "
                        "not initialized.");
    return;
  }

  ass_set_margins(m_renderer, 0, 0, 0, 0);
  ass_set_use_margins(m_renderer, 0);

  // Kodi 这里会扫 CSpecialProtocol 的字体目录，把 arial.ttf 读进内存再 ass_add_font。
  // 我们用 libass 自带的 DirectWrite provider（ass_directwrite.c 有 WinRT/UWP 分支：
  // 不 LoadLibrary，直接 DWriteCreateFactory；系统字体经 IDWriteFactory3::GetSystemFontSet）。
  // 因此不需要内置字体，也不需要字体目录。default_font 传 NULL —— DirectWrite 分支
  // 的字体数据经 IDWriteFontFileStream 读，不依赖磁盘路径。
  //
  // 风险：Xbox UWP 沙箱里 DirectWrite 能否枚举系统字体，本机只能证明「编过链过」；
  // 主机上若不可用，退路是 ass_add_font 内置一份开源字体 + ASS_FONTPROVIDER_NONE。
  ass_set_fonts(m_renderer, nullptr, m_defaultFontFamilyName.empty() ? "Arial"
                                                                     : m_defaultFontFamilyName.c_str(),
                ASS_FONTPROVIDER_DIRECTWRITE, nullptr, 1);

  // 必须在加载 ASS/SSA 数据之前设，之后改不了（Kodi 用 settings 的 overrideFonts；
  // 我们没有设置系统，默认开启字体提取，与 Kodi 默认值一致）。
  ass_set_extract_fonts(m_library, 1);
}

bool CDVDSubtitlesLibass::DecodeHeader(char* data, int size)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (!m_library || !data)
    return false;

  CLog::Log(LOGINFO, "CDVDSubtitlesLibass: Creating new ASS track");
  m_track = ass_new_track(m_library);

  ass_process_codec_private(m_track, data, size);
  return true;
}

bool CDVDSubtitlesLibass::DecodeDemuxPkt(const char* data, int size, double start, double duration)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (!m_track)
  {
    CLog::Log(LOGERROR, "{} - No SSA header found.", __FUNCTION__);
    return false;
  }

  //! @bug libass isn't const correct
  ass_process_chunk(m_track, const_cast<char*>(data), size, DVD_TIME_TO_MSEC(start),
                    DVD_TIME_TO_MSEC(duration));
  return true;
}

bool CDVDSubtitlesLibass::CreateTrack()
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (!m_library)
  {
    CLog::Log(LOGERROR, "{} - Failed to create ASS track, library not initialized.", __FUNCTION__);
    return false;
  }

  CLog::Log(LOGINFO, "CDVDSubtitlesLibass: Creating new ASS track");
  m_track = ass_new_track(m_library);
  if (m_track == NULL)
  {
    CLog::Log(LOGERROR, "{} - Failed to allocate ASS track.", __FUNCTION__);
    return false;
  }

  m_track->track_type = m_track->TRACK_TYPE_ASS;
  m_track->Timer = 100.;
  // Set fixed values to PlayRes to allow the use of style override code for positioning
  m_track->PlayResX = static_cast<int>(VIEWPORT_WIDTH);
  m_track->PlayResY = static_cast<int>(VIEWPORT_HEIGHT);
  m_track->Kerning = true; // 字距调整，改善字母间距
  m_track->WrapStyle = 1; // \n 不换行只回绕，\N 才换行

  if (ass_track_set_feature(m_track, ASS_FEATURE_BIDI_BRACKETS, 1) != 0)
    CLog::LogF(LOGWARNING, "ASS track ASS_FEATURE_BIDI_BRACKETS feature cannot be set");

  return true;
}

bool CDVDSubtitlesLibass::CreateStyle()
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (!m_library)
  {
    CLog::Log(LOGERROR, "{} - Failed to create ASS style, library not initialized.", __FUNCTION__);
    return false;
  }

  if (!m_track)
  {
    CLog::Log(LOGERROR, "{} - Failed to create ASS style, track not initialized.", __FUNCTION__);
    return false;
  }

  m_defaultKodiStyleId = ass_alloc_style(m_track);
  return true;
}

bool CDVDSubtitlesLibass::CreateTrack(char* buf, size_t size)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (!m_library)
  {
    CLog::Log(LOGERROR, "{} - No ASS library struct (m_library)", __FUNCTION__);
    return false;
  }

  CLog::Log(LOGINFO, "CDVDSubtitlesLibass: Creating m_track from SSA buffer");

  m_track = ass_read_memory(m_library, buf, size, 0);
  if (m_track == NULL)
    return false;

  return true;
}

// ---------------------------------------------------------------------------
// RenderImage / ApplyStyle / ConfigureAssOverride（NATIVE 样式覆盖见函数末尾）
// ---------------------------------------------------------------------------
ASS_Image* CDVDSubtitlesLibass::RenderImage(double pts,
                                            renderOpts opts,
                                            const std::shared_ptr<struct style>& subStyle,
                                            int* changes)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (!m_renderer || !m_track)
  {
    CLog::Log(LOGERROR, "{} - ASS renderer/ASS track not initialized.", __FUNCTION__);
    return nullptr;
  }

  if (!subStyle)
  {
    CLog::Log(LOGERROR, "{} - The subtitle overlay style is not set.", __FUNCTION__);
    return nullptr;
  }

  // 22.0：样式对象换了（指针不同）才重新 ApplyStyle；同一对象重复渲染不再重算样式。
  if (subStyle != m_appliedStyle)
  {
    ApplyStyle(subStyle, opts);
    m_appliedStyle = subStyle;
  }

  // par 取反：原语义是 >1 像素更紧、<1 更宽，取反后 <1 更紧、>1 更宽
  float par = (opts.m_par - 2.0f) * -1;
  ass_set_pixel_aspect(m_renderer, static_cast<double>(par));

  // frame size = view 尺寸（Kodi OverlayRenderer.cpp:418-419），不是片源尺寸。
  ass_set_frame_size(m_renderer, static_cast<int>(opts.frameWidth),
                     static_cast<int>(opts.frameHeight));

  bool useFrameMargins = false;

  if (m_subtitleType == NATIVE)
  {
    ass_set_storage_size(m_renderer, static_cast<int>(opts.sourceWidth),
                         static_cast<int>(opts.sourceHeight));
    useFrameMargins =
        opts.marginsMode == MarginsMode::DISABLED || opts.marginsMode == MarginsMode::INSIDE_VIDEO;
  }
  else
  {
    // storage 保持默认，视频播放中分辨率变化时字幕特效（如边框）保持一致
    ass_set_storage_size(m_renderer, 0, 0);
    useFrameMargins = opts.marginsMode == MarginsMode::INSIDE_VIDEO;
  }

  int marginTop{0};
  int marginLeft{0};
  if (useFrameMargins)
  {
    marginTop =
        static_cast<int>((opts.frameHeight - std::min(opts.videoHeight, opts.frameHeight)) / 2);
    marginLeft =
        static_cast<int>((opts.frameWidth - std::min(opts.videoWidth, opts.frameWidth)) / 2);
  }

  ass_set_margins(m_renderer, marginTop, marginTop, marginLeft, marginLeft);
  ass_set_use_margins(m_renderer, 0);

  float fontScale{1.0f};
  if (opts.marginsMode == MarginsMode::INSIDE_VIDEO)
  {
    // 字号相对窗口而不是视频，这样视频没铺满窗口（裁切、缩放、黑边）时字号不变。
    fontScale *= std::max(opts.frameHeight / opts.videoHeight, 1.0f);
  }

  // 用户字号倍率（UI 的「调整字幕大小」，1.0 = 100%）。Kodi 把字号写进 style->fontSize，
  // 这里额外乘一层：两者语义相同（相对 100% 的倍率），但独立于样式系统，UI 直接调。
  fontScale *= static_cast<float>(opts.fontScale > 0.0 ? opts.fontScale : 1.0);

  ass_set_font_scale(m_renderer, static_cast<double>(fontScale));

  ass_set_line_position(m_renderer, opts.position);

  // changes：给纹理缓存用（Kodi OverlayRenderer.cpp:517-527）。0 = 与上一帧相同，
  // 调用方可复用缓存；非 0 = 需要重建（CSubtitleRenderer 的纹理缓存靠它）。
  return ass_render_frame(m_renderer, m_track, DVD_TIME_TO_MSEC(pts), changes);
}

void CDVDSubtitlesLibass::ApplyStyle(const std::shared_ptr<struct style>& subStyle,
                                     const renderOpts& opts)
{
  // 对应 Kodi DVDSubtitlesLibass.cpp:344-535 的 ApplyStyle。
  // ADAPTED（文本/SubRip）走 track 里我们自建的 KodiDefault 样式；
  // NATIVE（内嵌/外挂 ASS）只在启用了样式覆盖时才写样式，其余情况原样用文件自带样式
  // （ConfigureAssOverride 里把 selective override 显式关掉）。
  CLog::Log(LOGDEBUG, "{} - Start setting up the LibAss style", __FUNCTION__);

  if (!subStyle)
  {
    CLog::Log(LOGERROR, "{} - The subtitle overlay style is not set.", __FUNCTION__);
    return;
  }

  // ASS_Style 是 POD，必须 {} 初始化；NATIVE 覆盖用局部副本，不动 track 里的样式表。
  ASS_Style defaultStyle{};
  ASS_Style* style = nullptr;

  if (m_subtitleType == ADAPTED ||
      (m_subtitleType == NATIVE &&
       (subStyle->assOverrideStyles != OverrideStyles::DISABLED || subStyle->assOverrideFont)))
  {
    m_currentDefaultStyleId = m_defaultKodiStyleId;

    if (m_subtitleType == NATIVE)
    {
      style = &defaultStyle;
    }
    else
    {
      if (!m_track || m_defaultKodiStyleId < 0)
      {
        CLog::Log(LOGERROR, "{} - track/style not initialized", __FUNCTION__);
        return;
      }
      style = &m_track->styles[m_currentDefaultStyleId];
    }

    free(style->Name);
    style->Name = strdup("KodiDefault");

    // PlayResY and PlayResX are mandatory but some out-of-spec files do not specify them
    // if both PlayRes are not specified libass fallback to 288x384 (22.0)
    double playResY = static_cast<double>(m_track->PlayResY);
    if (m_track->PlayResY == 0 && m_track->PlayResX == 0)
    {
      CLog::LogF(LOGWARNING, "PlayResX and PlayResY are not defined in subtitle file. This may "
                             "cause unexpected rendering issues.");
      playResY = 288.0;
    }
    else if (m_track->PlayResY == 0 && m_track->PlayResX > 0)
    {
      // This use case depend strictly on library implementation anyway
      // the common behavior of the library is to calculate with an aspect ratio of 4/3
      CLog::LogF(
          LOGWARNING,
          "PlayResY is not defined in subtitle file. This may cause unexpected rendering issues.");
      playResY = std::max(1.0, static_cast<double>(m_track->PlayResX) * 3 / 4);
    }

    // 缩放：字号/边框等按 720 像素高度定义，要换算到本 track 的 PlayResY
    double scaleDefault{playResY / 720};
    double scale{scaleDefault};
    if (m_subtitleType == NATIVE &&
        (subStyle->assOverrideStyles == OverrideStyles::STYLES ||
         subStyle->assOverrideStyles == OverrideStyles::STYLES_POSITIONS ||
         subStyle->assOverrideFont))
    {
      // 启用覆盖后 libass 把 PlayResY 改为 288（Kodi 同）
      scale = 288.0 / 720;
    }

    // FontName 必须设置，名字区分大小写
    free(style->FontName);
    if (subStyle->fontName.empty() || subStyle->fontName == "Default")
      style->FontName = strdup(m_defaultFontFamilyName.empty() ? "Arial"
                                                               : m_defaultFontFamilyName.c_str());
    else
      style->FontName = strdup(subStyle->fontName.c_str());

    // Configure the font properties
    style->FontSize = subStyle->fontSize * scale;

    // Modifies the width/height of the font (1 = 100%)
    style->ScaleX = 1.0;
    style->ScaleY = 1.0;
    style->Spacing = 0;

    bool isFontBold =
        (subStyle->fontStyle == FontStyle::BOLD || subStyle->fontStyle == FontStyle::BOLD_ITALIC);
    bool isFontItalic =
        (subStyle->fontStyle == FontStyle::ITALIC || subStyle->fontStyle == FontStyle::BOLD_ITALIC);
    style->Bold = isFontBold * -1;
    style->Italic = isFontItalic * -1;

    // Set default subtitles color
    style->PrimaryColour = ConvColor(subStyle->fontColor, subStyle->fontOpacity);
    // 卡拉 OK 用的次要颜色
    style->SecondaryColour = ConvColor(0xFF000000 /*COLOR::BLACK*/);

    // Configure the effects
    if (subStyle->borderStyle == BorderType::OUTLINE ||
        subStyle->borderStyle == BorderType::OUTLINE_NO_SHADOW)
    {
      style->BorderStyle = ASS_BORDER_STYLE_OUTLINE;
      style->Outline = (10.00 / 100 * subStyle->fontBorderSize) * scale;
      style->OutlineColour = ConvColor(subStyle->fontBorderColor, subStyle->fontOpacity);
      if (subStyle->borderStyle == BorderType::OUTLINE_NO_SHADOW)
      {
        style->BackColour = ConvColor(0x00000000 /*COLOR::NONE*/, 0);
        style->Shadow = 0;
      }
      else
      {
        style->BackColour = ConvColor(subStyle->shadowColor, subStyle->shadowOpacity);
        style->Shadow = (10.00 / 100 * subStyle->shadowSize) * scale;
      }
    }
    else if (subStyle->borderStyle == BorderType::BOX)
    {
      style->BorderStyle = ASS_BORDER_STYLE_BOX;
      style->Outline = 4 * scale;
      style->OutlineColour = ConvColor(subStyle->backgroundColor, subStyle->backgroundOpacity);
      style->BackColour = ConvColor(subStyle->shadowColor, subStyle->shadowOpacity);
      style->Shadow = (10.00 / 100 * subStyle->shadowSize) * scale;
    }
    else if (subStyle->borderStyle == BorderType::SQUARE_BOX)
    {
      style->BorderStyle = ASS_BORDER_STYLE_SQUARE_BOX;
      style->Outline = (10.00 / 100 * subStyle->fontBorderSize) * scale;
      style->OutlineColour = ConvColor(subStyle->fontBorderColor, subStyle->fontOpacity);
      style->BackColour = ConvColor(subStyle->backgroundColor, subStyle->backgroundOpacity);
      style->Shadow = 4 * scale;
    }

    // 22.0：行距由 subStyle->lineSpacing 统一控制（设置 subtitles.linespacing；21.1 只在 BOX
    // 背景下固定加 8.0*scale 行距）。计算照 22.0 ApplyStyle：
    // 先按 PlayResY 的 1/4 高度百分比换算成脚本单位，再除以 4 缩到帧像素；
    // ass_set_line_spacing 不缩放，要按 frame 尺寸自己换算。
    double lineSpacing = (static_cast<double>(subStyle->lineSpacing) * (playResY / 4)) / 100;
    if (subStyle->assOverrideFont)
      lineSpacing *= scaleDefault;
    else
      lineSpacing *= scale;
    ass_set_line_spacing(m_renderer,
                         lineSpacing / playResY * static_cast<double>(opts.frameHeight / 4));

    style->Blur = (10.00 / 100 * subStyle->blur);

    // Set the margins (in pixel)
    if (opts.marginsMode == MarginsMode::DISABLED)
    {
      style->MarginL = 0;
      style->MarginR = 0;
      style->MarginV = 0;
    }
    else
    {
      double marginLR = 20;
      if (opts.horizontalAlignment != HorizontalAlign::DISABLED)
        marginLR += static_cast<double>(opts.frameWidth) / 10;
      style->MarginL = static_cast<int>(marginLR * scaleDefault);
      style->MarginR = static_cast<int>(marginLR * scaleDefault);
      style->MarginV = static_cast<int>(subStyle->marginVertical * scaleDefault);
    }

    // Set the vertical alignment
    if (subStyle->alignment == FontAlign::TOP_LEFT ||
        subStyle->alignment == FontAlign::TOP_CENTER || subStyle->alignment == FontAlign::TOP_RIGHT)
      style->Alignment = VALIGN_TOP;
    else if (subStyle->alignment == FontAlign::MIDDLE_LEFT ||
             subStyle->alignment == FontAlign::MIDDLE_CENTER ||
             subStyle->alignment == FontAlign::MIDDLE_RIGHT)
      style->Alignment = VALIGN_CENTER;
    else if (subStyle->alignment == FontAlign::SUB_LEFT ||
             subStyle->alignment == FontAlign::SUB_CENTER ||
             subStyle->alignment == FontAlign::SUB_RIGHT)
      style->Alignment = VALIGN_SUB;

    // Set the horizontal alignment
    if (opts.horizontalAlignment == HorizontalAlign::LEFT)
      style->Alignment |= HALIGN_LEFT;
    else if (opts.horizontalAlignment == HorizontalAlign::CENTER)
      style->Alignment |= HALIGN_CENTER;
    else if (opts.horizontalAlignment == HorizontalAlign::RIGHT)
      style->Alignment |= HALIGN_RIGHT;
    else if (subStyle->alignment == FontAlign::TOP_LEFT ||
             subStyle->alignment == FontAlign::MIDDLE_LEFT ||
             subStyle->alignment == FontAlign::SUB_LEFT)
      style->Alignment |= HALIGN_LEFT;
    else if (subStyle->alignment == FontAlign::TOP_CENTER ||
             subStyle->alignment == FontAlign::MIDDLE_CENTER ||
             subStyle->alignment == FontAlign::SUB_CENTER)
      style->Alignment |= HALIGN_CENTER;
    else if (subStyle->alignment == FontAlign::TOP_RIGHT ||
             subStyle->alignment == FontAlign::MIDDLE_RIGHT ||
             subStyle->alignment == FontAlign::SUB_RIGHT)
      style->Alignment |= HALIGN_RIGHT;
  }

  if (m_subtitleType == NATIVE)
  {
    ConfigureAssOverride(subStyle, style);
    m_currentDefaultStyleId = m_track->default_style;
  }
}

void CDVDSubtitlesLibass::ConfigureAssOverride(const std::shared_ptr<struct style>& subStyle,
                                               ASS_Style* style)
{
  if (!subStyle)
  {
    CLog::Log(LOGERROR, "{} - The subtitle overlay style is not set.", __FUNCTION__);
    return;
  }

  // 默认不覆盖片源自带样式（Kodi 的默认设置同为 OverrideStyles::DISABLED）。
  int stylesFlags{ASS_OVERRIDE_DEFAULT};
  if (style)
  {
    if (subStyle->assOverrideStyles == OverrideStyles::STYLES)
    {
      stylesFlags = ASS_OVERRIDE_BIT_COLORS | ASS_OVERRIDE_BIT_ATTRIBUTES |
                    ASS_OVERRIDE_BIT_BORDER | ASS_OVERRIDE_BIT_MARGINS;
    }
    else if (subStyle->assOverrideStyles == OverrideStyles::STYLES_POSITIONS)
    {
      stylesFlags = ASS_OVERRIDE_BIT_COLORS | ASS_OVERRIDE_BIT_ATTRIBUTES |
                    ASS_OVERRIDE_BIT_BORDER | ASS_OVERRIDE_BIT_MARGINS | ASS_OVERRIDE_BIT_ALIGNMENT;
    }
    else if (subStyle->assOverrideStyles == OverrideStyles::POSITIONS)
    {
      stylesFlags = ASS_OVERRIDE_BIT_ALIGNMENT | ASS_OVERRIDE_BIT_MARGINS;
    }
    if (subStyle->assOverrideFont)
    {
      stylesFlags |= ASS_OVERRIDE_BIT_FONT_SIZE_FIELDS | ASS_OVERRIDE_BIT_FONT_NAME;
    }
    ass_set_selective_style_override(m_renderer, style);
  }

  ass_set_selective_style_override_enabled(m_renderer, stylesFlags);
}

int CDVDSubtitlesLibass::GetPlayResY()
{
  if (!m_track)
  {
    CLog::Log(LOGERROR, "{} - ASS renderer/ASS track not initialized.", __FUNCTION__);
    return static_cast<int>(VIEWPORT_HEIGHT);
  }
  return m_track->PlayResY;
}

ASS_Event* CDVDSubtitlesLibass::GetEvents()
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (!m_track)
  {
    CLog::Log(LOGERROR, "{} -  Missing ASS structs (m_track)", __FUNCTION__);
    return NULL;
  }
  return m_track->events;
}

int CDVDSubtitlesLibass::GetNrOfEvents() const
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (!m_track)
    return 0;
  return m_track->n_events;
}

int CDVDSubtitlesLibass::AddEvent(const char* text, double startTime, double stopTime)
{
  return AddEvent(text, startTime, stopTime, nullptr);
}

int CDVDSubtitlesLibass::AddEvent(const char* text,
                                  double startTime,
                                  double stopTime,
                                  subtitleOpts* opts)
{
  if (text == NULL || text[0] == '\0')
  {
    CLog::Log(LOGDEBUG,
              "{} - Add event skipped due to empty text (with start time: {}, stop time {})",
              __FUNCTION__, startTime, stopTime);
    return ASS_NO_ID;
  }

  std::unique_lock<CCriticalSection> lock(m_section);
  if (!m_library || !m_track)
  {
    CLog::Log(LOGERROR, "{} - Missing ASS structs (m_library or m_track)", __FUNCTION__);
    return ASS_NO_ID;
  }

  int eventId = ass_alloc_event(m_track);
  if (eventId >= 0)
  {
    ASS_Event* event = m_track->events + eventId;
    event->Start = DVD_TIME_TO_MSEC(startTime);
    event->Duration = DVD_TIME_TO_MSEC(stopTime - startTime);
    event->Style = m_defaultKodiStyleId;
    event->ReadOrder = eventId;
    event->Text = strdup(text);
    if (opts && opts->useMargins)
    {
      event->MarginL = opts->marginLeft;
      event->MarginR = opts->marginRight;
      event->MarginV = opts->marginVertical;
    }
    return eventId;
  }
  else
    CLog::Log(LOGERROR, "{} - Cannot allocate a new event", __FUNCTION__);
  return ASS_NO_ID;
}

void CDVDSubtitlesLibass::AppendTextToEvent(int eventId, const char* text)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (eventId == ASS_NO_ID || text == NULL || text[0] == '\0')
    return;
  if (!m_track)
  {
    CLog::Log(LOGERROR, "{} -  Missing ASS structs (m_track)", __FUNCTION__);
    return;
  }

  ASS_Event* assEvents = m_track->events;
  if (!assEvents)
  {
    CLog::Log(LOGERROR, "{} -  Failed append text to Event ID {}, there are no Events",
              __FUNCTION__, eventId);
    return;
  }

  ASS_Event* assEvent = (assEvents + eventId);
  if (assEvent)
  {
    size_t buffSize = strlen(assEvent->Text) + strlen(text) + 1;
    char* appendedText = new char[buffSize];
    strcpy(appendedText, assEvent->Text);
    strcat(appendedText, text);
    free(assEvent->Text);
    assEvent->Text = strdup(appendedText);
    delete[] appendedText;
  }
}

void CDVDSubtitlesLibass::ChangeEventStopTime(int eventId, double stopTime)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (eventId == ASS_NO_ID)
    return;
  if (!m_track)
  {
    CLog::Log(LOGERROR, "{} -  Missing ASS structs (m_track)", __FUNCTION__);
    return;
  }

  ASS_Event* assEvents = m_track->events;
  if (!assEvents)
  {
    CLog::Log(LOGERROR, "{} -  Failed change stop time to Event ID {}, there are no Events",
              __FUNCTION__, eventId);
    return;
  }

  ASS_Event* assEvent = (assEvents + eventId);
  if (assEvent)
    assEvent->Duration = (DVD_TIME_TO_MSEC(stopTime) - assEvent->Start);
}

void CDVDSubtitlesLibass::FlushEvents()
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (!m_library || !m_track)
  {
    CLog::Log(LOGERROR, "{} - Missing ASS structs (m_library or m_track)", __FUNCTION__);
    return;
  }

  ass_flush_events(m_track);
}

int CDVDSubtitlesLibass::DeleteEvents(int nEvents, int threshold)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (!m_library || !m_track)
  {
    CLog::Log(LOGERROR, "{} - Missing ASS structs (m_library or m_track)", __FUNCTION__);
    return ASS_NO_ID;
  }

  if (m_track->n_events == 0)
    return ASS_NO_ID;
  if (m_track->n_events < (threshold - nEvents))
    return m_track->n_events - 1;

  // LibAss 没有删除单个事件的接口，只能释放前 n 个事件，再把后面的整体前移
  int n = 0;
  for (; n < nEvents; n++)
  {
    ass_free_event(m_track, n);
    m_track->n_events--;
  }
  for (int i = 0; n > 0 && i < threshold; i++)
  {
    m_track->events[i] = m_track->events[i + n];
  }
  return m_track->n_events - 1;
}
