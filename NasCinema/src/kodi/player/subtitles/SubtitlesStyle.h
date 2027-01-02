// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/SubtitlesStyle.h（a 类：原样复制）。
//
// 剪裁：无结构变化。这是 libass 样式参数的契约结构：AddEvent 只用 subtitleOpts，
// RenderImage 还要用 style / renderOpts，所以整体保留，避免再改头文件。
#pragma once

#include <string>

namespace KODI
{
namespace SUBTITLES
{
namespace STYLE
{

constexpr double VIEWPORT_HEIGHT = 1080.0;
constexpr double VIEWPORT_WIDTH = 1920.0;
constexpr int MARGIN_VERTICAL = 75;

enum class HorizontalAlign
{
  DISABLED = 0,
  LEFT,
  CENTER,
  RIGHT
};

enum class FontAlign
{
  TOP_LEFT = 0,
  TOP_CENTER,
  TOP_RIGHT,
  MIDDLE_LEFT,
  MIDDLE_CENTER,
  MIDDLE_RIGHT,
  SUB_LEFT,
  SUB_CENTER,
  SUB_RIGHT
};

enum class FontStyle
{
  NORMAL = 0,
  BOLD,
  ITALIC,
  BOLD_ITALIC
};

enum class BorderType
{
  OUTLINE_NO_SHADOW,
  OUTLINE,
  BOX,
  SQUARE_BOX
};

enum class OverrideStyles
{
  DISABLED = 0,
  POSITIONS,
  STYLES,
  STYLES_POSITIONS
};

enum class MarginsMode
{
  // Use style margins only
  DEFAULT,
  // Apply margins to position text within the video area (cropped videos)
  INSIDE_VIDEO,
  // Disable any kind of margin
  DISABLED
};

struct style
{
  std::string fontName; // Font family name
  double fontSize; // Font size in pixel
  FontStyle fontStyle = FontStyle::NORMAL;
  uint32_t fontColor = 0xFFFFFFFF; // ARGB
  int fontBorderSize = 15; // In %
  uint32_t fontBorderColor = 0xFF000000; // ARGB
  int fontOpacity = 100; // In %
  BorderType borderStyle = BorderType::OUTLINE;
  uint32_t backgroundColor = 0xFF000000; // ARGB
  int backgroundOpacity = 0; // In %
  int shadowSize = 0; // In %
  uint32_t shadowColor = 0xFF000000; // ARGB
  int shadowOpacity = 100; // In %
  FontAlign alignment = FontAlign::TOP_LEFT;
  // Override styles to native ASS/SSA format type only
  OverrideStyles assOverrideStyles = OverrideStyles::DISABLED;
  // Override fonts to native ASS/SSA format type only
  bool assOverrideFont = false;
  // Vertical margin value in pixels scaled for VIEWPORT_HEIGHT
  int marginVertical = MARGIN_VERTICAL;
  int blur = 0; // In %
  // 22.0：行距（设置 subtitles.linespacing，默认 12；0 = 无额外行距）。
  // 22.0 之前 BOX 背景固定加 8.0*scale 行距，现在统一由该值控制（见 DVDSubtitlesLibass::ApplyStyle）。
  int lineSpacing = 0;
};

struct subtitleOpts
{
  bool useMargins = false;
  int marginLeft;
  int marginRight;
  int marginVertical;
};

struct renderOpts
{
  float frameWidth;
  float frameHeight;
  // Video size width, may be influenced by video settings (e.g. zoom)
  float videoWidth;
  // Video size height, may be influenced by video settings (e.g. zoom)
  float videoHeight;
  float sourceWidth;
  float sourceHeight;
  float m_par; // Set the pixel aspect ratio
  MarginsMode marginsMode = MarginsMode::DEFAULT;
  // Vertical line position of subtitles in percentage
  // only for bottom alignment, 0 = bottom (no change), 100 = on top
  double position = 0;
  HorizontalAlign horizontalAlignment = HorizontalAlign::DISABLED;
  // 用户字号倍率（1.0 = 100%）。Kodi 没有这个字段（它的字号走 style->fontSize），
  // 我们为了 UI 的「调整字幕大小」把它单独传，RenderImage 里乘进 ass_set_font_scale。
  double fontScale = 1.0;
};

} // namespace STYLE
} // namespace SUBTITLES
} // namespace KODI
