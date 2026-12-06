// SPDX-License-Identifier: AGPL-3.0-or-later
// 详情页共用组件：元信息流、简介按行切、按钮行、季卡、错误态重试、背景淡入淡出。
//
// TV / Season / 电影三个详情屏若各写一份 DrawButtons、各写一份固定矩形，
// 「按钮 76 还是 80」「简介 160 还是 3 行」就会三处各说各话。官方这三处用的是同一批
// 自定义 View（MediaButtonView / IntroduceFlowView / ProfileView / item_movies），
// 这里按同一批组件收口：几何来自 DetailStyle.h（tokens），文案来自 DetailText.h。
//
// 头文件实现（inline）：这些组件只被 3 个屏引用，不值得为它们加 vcxproj 源文件。
#pragma once

#include "ui/contracts/IDrawContext.h"
#include "ui/contracts/UiHost.h"
#include "ui/framework/Focus.h"
#include "ui/framework/FocusZoom.h"
#include "ui/framework/RenderFrame.h"
#include "ui/screens/CardPaint.h"
#include "ui/screens/DetailCommon.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/detail/DetailStyle.h"
#include "ui/screens/detail/DetailText.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace ui::screens::detail
{

// 官方 `icon_media_bg`：默认 #B2525459（btn_default），聚焦 #FFFFFF（btn_focus）。
inline constexpr Color kButtonDefault = Color::FromBytes(0x52, 0x54, 0x59, 0xB2);
inline constexpr Color kButtonFocus = Color::FromBytes(0xFF, 0xFF, 0xFF);

// ---------------- 元信息流（官方 IntroduceFlowView）----------------

struct MetaRunRect
{
  Rect rect;
  std::wstring text;
  bool separator = false;
};

// 按 width 宽贪心摆段：最多 maxLines 行，超了丢段并在行尾补「…」；换行时丢掉悬空分隔符。
inline std::vector<MetaRunRect> LayoutMetaRuns(TextMetrics& tm,
                                               std::vector<DetailMetaRun> const& runs, float x,
                                               float y, float width, int maxLines,
                                               float lineHeight)
{
  std::vector<MetaRunRect> out;
  TextStyle metaStyle = Text(28.0f, style::textTitle);
  float cx = x;
  float cy = y;
  int row = 1;
  bool truncated = false;

  for (auto const& run : runs)
  {
    const float w = tm.MeasureText(run.text, metaStyle).w;
    bool wrapped = false;
    if (cx > x + 0.5f && cx + w > x + width)
    {
      if (row >= maxLines)
      {
        truncated = true;
        break;
      }
      ++row;
      cx = x;
      cy += lineHeight;
      wrapped = true;
    }
    if (wrapped && run.separator) continue;  // 分隔符留在上一行行尾
    if (cx + w > x + width)
    {
      truncated = true;  // 单段就超过整行
      break;
    }
    out.push_back(MetaRunRect{Rect{cx, cy, w, lineHeight}, run.text, run.separator});
    cx += w;
  }

  if (truncated)
  {
    while (!out.empty() && out.back().separator)
    {
      cx -= out.back().rect.w;
      out.pop_back();
    }
    const float w = tm.MeasureText(L"\u2026", metaStyle).w;
    out.push_back(MetaRunRect{Rect{cx, cy, w, lineHeight}, L"\u2026", false});
  }
  return out;
}

inline void DrawMetaRuns(IDrawContext& dc, std::vector<MetaRunRect> const& runs)
{
  for (auto const& run : runs)
  {
    // 段宽是量好的：用 Clip，别让 Ellipsis 给「刚好等宽」的段补「…」。
    TextStyle runStyle = Text(28.0f, run.separator ? color::divider : style::textTitle, 400.0f,
                              HAlign::Left, VAlign::Middle, Overflow::Clip);
    dc.DrawText(run.text, run.rect, runStyle);
  }
}

// 行高：DWrite 单行 metrics.height 是字形高、不含 lineSpacing，两行相减才是真实行距。
inline float LineHeight(TextMetrics& tm, TextStyle const& style)
{
  TextStyle probe = style;
  probe.overflow = Overflow::Clip;
  const float two = tm.MeasureText(L"国\n国", probe).h;
  return two > 0.0f ? two * 0.5f : style.size * style.lineSpacing;
}

// ---------------- 简介（官方 TextView：自动换行 + maxLines + ellipsize=END）----------------

// DWrite 的 trimming 在「换行 + 限高」下不会在末行补「…」（离屏自检实测），所以逐行切：
// 用单行 Ellipsize 找每行最长前缀，最后一行保留它带「…」的版本。
inline std::vector<std::wstring> SplitLines(TextMetrics& tm, std::wstring const& text,
                                            TextStyle style, float width, int maxLines)
{
  std::vector<std::wstring> lines;
  if (text.empty() || maxLines <= 0 || width <= 0.0f) return lines;

  std::wstring rest = text;
  style.overflow = Overflow::Clip;
  for (int line = 0; line < maxLines && !rest.empty(); ++line)
  {
    std::wstring fit;
    tm.Ellipsize(rest, style, width, fit);
    if (fit.empty()) break;
    const bool truncated = fit.back() == L'\u2026';
    if (truncated && line + 1 < maxLines)
    {
      fit.pop_back();
      if (fit.empty()) break;
      rest = rest.substr(fit.size() < rest.size() ? fit.size() : rest.size());
    }
    else
    {
      rest.clear();
    }
    lines.push_back(std::move(fit));
  }
  return lines;
}

inline void DrawLines(IDrawContext& dc, std::vector<std::wstring> const& lines,
                      Rect const& box, TextStyle style, float lineHeight)
{
  if (lines.empty()) return;
  style.overflow = Overflow::Clip;
  float y = box.y;
  for (auto const& line : lines)
  {
    dc.DrawText(line, Rect{box.x, y, box.w, lineHeight}, style);
    y += lineHeight;
  }
}

// ---------------- 按钮行（官方 MediaButtonView）----------------

struct ActionButtonIds
{
  std::string play;
  std::string fav;
  std::string watched;
};

struct ActionButtonLayout
{
  Rect play{};
  Rect fav{};
  Rect watched{};
};

inline ActionButtonLayout LayoutActionButtons(TextMetrics& tm, float x, float y,
                                              std::wstring const& label)
{
  const TextStyle text = Text(tokens::buttonFont, style::textTitle, style::weightBold);
  const float labelW = tm.MeasureText(label, text).w;
  const float playW = std::max(tokens::buttonMinWidth,
                               tokens::buttonPadH * 2.0f + tokens::buttonIcon + 10.0f + labelW);

  ActionButtonLayout out;
  out.play = Rect{x, y, playW, tokens::buttonHeight};
  out.fav = Rect{out.play.Right() + tokens::buttonGap, y, tokens::buttonHeight,
                 tokens::buttonHeight};
  out.watched = Rect{out.fav.Right() + tokens::buttonGap, y, tokens::buttonHeight,
                     tokens::buttonHeight};
  return out;
}

inline void DrawActionButtons(IDrawContext& dc, FocusManager& focus,
                              ActionButtonIds const& ids, ActionButtonLayout const& rects,
                              std::wstring const& label, bool favorite, bool watched)
{
  // 播放：白胶囊（聚焦）/ #B2525459，图标 40dp + 文案 40dp（官方是一整个 IconView 文本）。
  {
    const bool focused = focus.IsFocused(ids.play);
    FocusZoomScope zoom(dc, focus, ids.play, rects.play);
    dc.FillRoundedRect(rects.play, rects.play.h * 0.5f, focused ? kButtonFocus : kButtonDefault);
    IconStyle icon;
    icon.size = tokens::buttonIcon;
    icon.color = focused ? style::textTitleFix : style::textTitle;
    dc.DrawIcon(kIconPlayFill,
                Rect{rects.play.x + tokens::buttonPadH,
                     rects.play.y + (rects.play.h - tokens::buttonIcon) * 0.5f,
                     tokens::buttonIcon, tokens::buttonIcon},
                icon);
    TextStyle playText =
        Text(tokens::buttonFont, focused ? style::textTitleFix : style::textTitle,
             style::weightBold, HAlign::Left, VAlign::Middle, Overflow::Clip);
    const float textX = rects.play.x + tokens::buttonPadH + tokens::buttonIcon + 10.0f;
    dc.DrawText(label,
                Rect{textX, rects.play.y, rects.play.Right() - tokens::buttonPadH - textX,
                     rects.play.h},
                playText);
  }

  // 收藏：心形（已收藏为红，官方 `error_default`）。
  {
    const bool focused = focus.IsFocused(ids.fav);
    FocusZoomScope zoom(dc, focus, ids.fav, rects.fav);
    dc.FillRoundedRect(rects.fav, rects.fav.h * 0.5f, focused ? kButtonFocus : kButtonDefault);
    IconStyle heart;
    heart.size = tokens::buttonIcon;
    heart.color = favorite ? color::errorRed
                           : (focused ? style::textTitleFix : style::textTitle);
    dc.DrawIcon(favorite ? kIconHeartFill : kIconHeart, rects.fav, heart);
  }

  // 已看：眼睛（官方默认 state_selected=true，图标同样是 40dp）。
  {
    const bool focused = focus.IsFocused(ids.watched);
    FocusZoomScope zoom(dc, focus, ids.watched, rects.watched);
    dc.FillRoundedRect(rects.watched, rects.watched.h * 0.5f,
                       focused ? kButtonFocus : kButtonDefault);
    IconStyle eye;
    eye.size = tokens::buttonIcon;
    eye.color = watched ? style::textTitle : (focused ? style::textTitleFix : style::textTitle);
    dc.DrawIcon(kIconEyeCheck, rects.watched, eye);
  }
}

// ---------------- 季卡（官方 item_movies）----------------

// 官方季卡标题 = `C2536vN.g()`：季号 > 0 →「第 N 季」，0 →「特别篇」，-1 →「未知季」；
// 服务端标题只当兜底（官方根本不读 title）。
inline std::wstring SeasonTitle(MediaCard const& season)
{
  if (season.seasonNumber > 0) return TxtSeasonNumber(season.seasonNumber);
  if (season.seasonNumber == 0) return kSpecialChapter;
  if (season.seasonNumber == -1) return kUnknownSeason;
  return Wide(season.title);
}

// 官方季卡副标题 = `C2638wb0.h()` 的 Season 分支：本地集数 > 0 给「共 N 集」，
// 否则退回季名（`Wk0.D`），再接 `air_date` 的年份（`Wk0.E`），段间「 · 」，全空给「未知」。
// 服务端季条目的 `local_number_of_episodes` 常见为 0，线上看到的就是「第 1 季 · 2023」。
inline std::wstring SeasonSubtitle(MediaCard const& season)
{
  std::wstring out;
  auto append = [&out](std::wstring part) {
    if (part.empty()) return;
    if (!out.empty()) out += L" · ";
    out += std::move(part);
  };
  append(season.numberOfEpisodes > 0 ? TxtEpisodeCount(season.numberOfEpisodes) : SeasonTitle(season));
  if (season.year > 0) append(std::to_wstring(season.year));
  return out.empty() ? std::wstring(kUnknown) : out;
}

inline void DrawSeasonCard(IDrawContext& dc, ScreenContext& ctx, FocusManager& focus,
                           std::string const& focusId, MediaCard const& season, Rect const& rect,
                           std::shared_ptr<IBitmap> const& poster)
{
  const bool focused = focus.IsFocused(focusId);
  const Rect card{rect.x, rect.y, tokens::cardWidth, tokens::cardPosterH};
  FocusZoomScope zoom(dc, focus, focusId, card);

  dc.FillRoundedRect(card, 16.0f, style::bgPlaceholder);
  DrawCover(dc, poster, card, 16.0f, style::bgPlaceholder);
  DrawCardShadow(dc, card, 16.0f, size::shadowH);
  DrawScoreBadge(dc, card, season.rating);
  // 清晰度角标（官方 `ll_resolutions`）：44 高、右对齐、底距 5；季条目通常没有分辨率，空则跳过。
  DrawResolutionBadges(dc, ctx, season, card, size::resRowH, true);
  // 已看眼睛（官方 `ic_watch`）：36dp、左下、与角标行同底。
  DrawWatchedBadge(dc, card, season.watched, size::resRowH, 5.0f);
  dc.StrokeRoundedRect(card, 16.0f, focused ? tokens::cardFocusBorder : 1.0f,
                       focused ? style::borderBorder4 : style::borderBorder0);

  TextStyle title = Text(28.0f, focused ? style::textTitle : color::textProse, 400.0f,
                         HAlign::Center, VAlign::Top, Overflow::Ellipsis);
  dc.DrawText(SeasonTitle(season),
              Rect{rect.x, card.Bottom() + tokens::cardTitleTop, rect.w, tokens::cardTitleH},
              title);

  const std::wstring subtitle = SeasonSubtitle(season);
  if (!subtitle.empty())
  {
    TextStyle sub = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top,
                         Overflow::Ellipsis);
    dc.DrawText(subtitle,
                Rect{rect.x, card.Bottom() + tokens::cardTitleTop + tokens::cardTitleH, rect.w,
                     tokens::cardSubH},
                sub);
  }
}

// ---------------- 错误态（官方 MultipleStatusView + 重试）----------------

inline Rect LayoutRetryButton(float centerX, float y)
{
  constexpr float w = 264.0f;
  constexpr float h = 88.0f;
  return Rect{centerX - w * 0.5f, y, w, h};
}

inline void DrawRetryButton(IDrawContext& dc, Rect const& rect, bool focused)
{
  DrawPill(dc, rect, kRetry, focused);
}

// ---------------- 背景随焦点淡入淡出（官方 BgCoverView.setGoneBlurImage）----------------

// 官方在焦点落到「小控件」（按钮/简介）时淡入封面，落到季卡上时淡出（fade_in/fade_out）。
struct BackdropFade
{
  float opacity = 1.0f;

  void Update(double dtSeconds, bool dimmed)
  {
    const float target = dimmed ? 0.0f : 1.0f;
    const float factor = std::min(1.0f, static_cast<float>(dtSeconds) * 6.0f);
    opacity += (target - opacity) * factor;
    if (std::abs(opacity - target) < 0.01f) opacity = target;
  }
};

} // namespace ui::screens::detail
