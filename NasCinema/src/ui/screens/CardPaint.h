// SPDX-License-Identifier: AGPL-3.0-or-later
// 海报卡的公共绘制：底部渐变 + 清晰度角标。
//
// 官方 `item_movies` / `item_grid_movies` 的角标是 44 高的图片（`resolution_quality_*`），
// 首页与列表页要画同一套；自绘「1080P」文字胶囊会与首页不一致。两份实现合并在这里。
#pragma once

#include "ui/contracts/IVodApi.h"
#include "ui/contracts/UiHost.h"
#include "ui/framework/Style.h"
#include "ui/screens/AccountPrefs.h"
#include "ui/screens/AssetView.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"

#include <algorithm>
#include <cctype>
#include <string>

namespace ui::screens
{

// 设置页「卡片样式」三个开关的唯一读取口。首页/媒体库/人物页共用，
// 否则又会出现「设置里预览变了、列表卡没变」的分叉。
struct CardBadgeStyle
{
  bool score = true;
  bool watched = true;
  bool resolution = true;
};

inline CardBadgeStyle ReadCardBadgeStyle(ScreenContext& ctx)
{
  CardBadgeStyle style;
  style.score = accountpref::ReadScopedBoolPref(ctx, "pref_card_score");
  style.watched = accountpref::ReadScopedBoolPref(ctx, "pref_card_watched");
  style.resolution = accountpref::ReadScopedBoolPref(ctx, "pref_card_resolution");
  return style;
}

// 官方 `view_bottom_shadow`：海报内底部 96 高渐变（`bg_shadow` #00000000 → #4D000000），
// 圆角只切下方，所以用圆角裁剪包住。
inline void DrawCardShadow(IDrawContext& dc, Rect const& poster, float radius, float height)
{
  if (poster.IsEmpty() || height <= 0.0f) return;
  dc.PushClipRounded(poster, radius);
  dc.FillGradientRect(Rect{poster.x, poster.Bottom() - height, poster.w, height},
                      Color::FromBytes(0, 0, 0, 0x00), Color::FromBytes(0, 0, 0, 0x4D),
                      Gradient::Vertical);
  dc.PopClip();
}

// 评分角标（官方 `tv_score`）：22sp `function_yellow`、高 40、paddingH 8、`bg_score` 圆角 8，
// 默认距海报左上 14（`item_movies` / `item_grid_movies`；`view_movies` 是 12）。
// 宽度按文本实际测量 + 左右 padding，和官方 `wrap_content` 一致，不再按字符数估算。
inline void DrawScoreBadge(IDrawContext& dc, Rect const& poster, double rating, float margin = 14.0f)
{
  if (rating <= 0.0 || poster.IsEmpty()) return;
  const std::wstring score = FmtScore(rating);
  if (score.empty()) return;

  TextStyle style = Text(22.0f, color::scoreGold, 400.0f, HAlign::Center, VAlign::Middle);
  const Size textSize = dc.MeasureText(score, style);
  const Rect badge{poster.x + margin, poster.y + margin, textSize.w + 16.0f, 40.0f};
  dc.FillRoundedRect(badge, size::radiusChip, color::scoreBg);
  dc.DrawText(score, badge, style);
}

// 已观看眼睛（官方 `item_movies` / `item_grid_movies` 的 `ic_watch`）：
// 36dp、`text_desc`、左下角、距左 16、与 44 高清晰度行同底（底距 5）。
// LiveChannel 不调用；列表版式官方没有眼睛，也不调用。
inline void DrawWatchedBadge(IDrawContext& dc, Rect const& poster, bool watched,
                             float rowH = 44.0f, float bottomGap = 5.0f)
{
  if (!watched || poster.IsEmpty()) return;
  IconStyle eye;
  eye.size = 36.0f;
  eye.color = style::textDesc;
  dc.DrawIcon(kIconEyeCheck,
              Rect{poster.x + 16.0f, poster.Bottom() - bottomGap - rowH, 36.0f, rowH}, eye);
}

// 清晰度角标：44 高的图片右对齐在 44 高的行里，底距海报底 5、右内距 16，最多两张
// （官方 `AbstractC0117Ee.F0(list, 2)`）。
// alignRight = true：角标右对齐在矩形内（海报卡）；false：从矩形左边开始排（列表版式的
// `ll_bottom` 行，官方 `ll_resolutions` 是 `gravity=end|bottom` 但只有 wrap_content 宽）。
// 返回最后一个角标右沿的 x（没有画角标时返回 x），供调用方紧跟着画时长。
inline float DrawResolutionBadges(IDrawContext& dc, ScreenContext& ctx, MediaCard const& card,
                                  Rect const& poster, float rowH, bool alignRight = true)
{
  if (card.resolutions.empty() || rowH <= 0.0f) return poster.x;
  float cursor = alignRight ? poster.Right() - 16.0f : poster.x;
  const float y = alignRight ? poster.Bottom() - 5.0f - rowH : poster.y;
  int drawn = 0;
  for (auto const& raw : card.resolutions)
  {
    if (drawn >= 2) break;
    std::string lower = raw;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    char const* asset = lower == "4k"      ? kAssetRes4k
                        : lower == "8k"    ? kAssetRes8k
                        : lower == "1080p" ? kAssetRes1080
                        : lower == "720p"  ? kAssetRes720
                        : lower == "480p"  ? kAssetRes480
                                           : nullptr;
    if (!asset) continue;
    auto bitmap = Asset(ctx, asset);
    if (!bitmap || bitmap->Height() <= 0) continue;
    const float w =
        rowH * static_cast<float>(bitmap->Width()) / static_cast<float>(bitmap->Height());
    const Rect dst{alignRight ? cursor - w : cursor, y, w, rowH};
    dc.DrawBitmap(bitmap, dst, Rect{}, 1.0f);
    cursor = alignRight ? dst.x - 8.0f : dst.Right() + 8.0f;
    ++drawn;
  }
  return alignRight ? cursor + 8.0f : cursor - 8.0f;
}

} // namespace ui::screens
