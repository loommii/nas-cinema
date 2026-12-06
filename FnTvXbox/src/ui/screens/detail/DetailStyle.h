// SPDX-License-Identifier: AGPL-3.0-or-later
// 详情页尺寸令牌：把官方 XML/Java 里的数字收在一处（等价官方 layouts + dimens 的角色）。
//
// 纪律与 ScreenStyle.h 相同：只收有出处的值，注释写清来源；屏代码里不要再出现裸数字。
// 1dp = 1px（设计画布 1920×1080）。
// 命名空间叫 tokens（不叫 style）：`ui::screens::style` 已经有颜色/字重令牌，同名会互相遮蔽。
#pragma once

namespace ui::screens::detail
{

namespace tokens
{
// ---- 页面骨架（fragment_teleplay.xml / fragment_movie.xml）----
inline constexpr float pagePadTv = 104.0f;      // TeleplayRootView padding 104dp
// 滚到底时最后一项与视口底边的距离（官方内边距，各页不同）：
//   剧集页 `fragment_season.xml:5` 根 paddingTop/Bottom=96dp，另有 `:4` ScrollView paddingBottom=100dp
//   电影   `fragment_movie.xml:5` root padding=80dp
inline constexpr float pagePadMovie = 80.0f;
inline constexpr float pagePadSeason = 96.0f;
inline constexpr float seasonScrollPadBottom = 100.0f;  // ScrollView 自身的 paddingBottom（不属于内容区）
inline constexpr float bottomInsetTv = 104.0f;          // 同 pagePadTv（四边 104）
inline constexpr float bottomInsetMovie = pagePadMovie;
// 剧集页：`fragment_season.xml:4` 的 ScrollView 同时写了 paddingBottom=100 与 clipToPadding=false，
// 也就是说这 100 不是「可视区缩小」，而是能滚进可见区的额外留白 —— 它属于内容高度，不属于视口。
// 算成视口内缩会少滚 100，最后一行被屏幕底边裁住（这就是「滚不够 / 有遮挡」）。
inline constexpr float bottomInsetSeason = pagePadSeason + seasonScrollPadBottom;
// 焦点项落在视口的位置（Compose `BringIntoViewSpec.parentFraction` 官方示例 0.3）
inline constexpr float focusFraction = 0.30f;
inline constexpr float infoWidth = 1000.0f;     // media_detail_view 1000dp
inline constexpr float logoHeight = 165.0f;     // iv_logo layout_height 165dp
inline constexpr float logoGap = 36.0f;         // iv_logo layout_marginBottom 36dp
inline constexpr float titleHeight = 76.0f;     // tv_title 56sp 的行盒（无 logo 时的占位）

// ---- 元信息流（IntroduceFlowView）----
inline constexpr float metaGap = 16.0f;         // 段 setMarginEnd(16)：AbstractC0860bz.u(16)
inline constexpr float metaBottom = 20.0f;      // 段 bottomMargin：AbstractC0860bz.u(20)
inline constexpr int metaMaxLines = 2;          // flexbox 最多两行（d() 溢出判断），超了补「…」
inline constexpr float typeRowH = 44.0f;        // 分类行：图标 40 + 行高 44

// ---- 简介（ProfileView / TextView maxLines）----
inline constexpr int overviewLinesTv = 3;       // T9.java:200 `TV ? 3 : 4`
inline constexpr int overviewLinesOther = 4;
inline constexpr float overviewLineSpacing = 1.45f;  // 28sp 行盒 ≈ 40.6（官方 28sp 行盒 38，近似）

// ---- 按钮行（view_media_button.xml）----
inline constexpr float buttonHeight = 80.0f;    // IconView layout_height 80dp
inline constexpr float buttonGap = 28.0f;       // layout_marginEnd 28dp
inline constexpr float buttonPadH = 44.0f;      // paddingLeft/Right 44dp
inline constexpr float buttonIcon = 40.0f;      // textSize 40dp（图标字体与文案同字号）
inline constexpr float buttonFont = 40.0f;
inline constexpr float buttonMinWidth = 80.0f;  // minWidth 80dp

// ---- 季数行 + 季卡网格（fragment_teleplay.xml / item_movies.xml / R9.java:304）----
inline constexpr float seasonCountTop = 32.0f;   // tv_seasons_count marginTop 32
inline constexpr float seasonCountH = 44.0f;     // 32sp 行盒
inline constexpr float gridTop = 32.0f;          // rl_seasons paddingTop 32
inline constexpr float cardWidth = 260.0f;       // item_movies layout_width 260dp
inline constexpr int gridColumns = 6;            // E70.java:64 setSpanCount(6)
inline constexpr float cardPosterH = 390.0f;     // 260:390
inline constexpr float cardTitleTop = 12.0f;     // tv_title layout_marginTop 12
inline constexpr float cardTitleH = 38.0f;       // 28sp 行盒
inline constexpr float cardSubH = 38.0f;         // 24sp 行盒
// 行距 526 = 卡内容 478（390+12+38+38）+ divider 48；官方 R9.java:304 直接写 rows*526。
inline constexpr float gridRowPitch = 526.0f;
// 列距 30：6 列 × 260 在 (1920-208) 内均分，(1712-1560)/5 ≈ 30.4（实测）。
inline constexpr float gridColGap = 30.0f;
inline constexpr float cardFocusBorder = 4.0f;   // NiceImageView border_width 1 → 聚焦 4（border_border_4）

// ---- 焦点放大（Leanback BrowseItemFocusHighlight）----
inline constexpr float focusZoom = 1.1f;

// ---- 简介弹窗（dialog_profile：padding 104、logo 540×180、标题 56sp、正文 36sp）----
inline constexpr float profilePanelW = 1500.0f;
inline constexpr float profilePanelH = 920.0f;
inline constexpr float profilePad = 96.0f;
inline constexpr float profileLogoW = 540.0f;
inline constexpr float profileLogoH = 180.0f;
inline constexpr float profileTitleH = 76.0f;      // 标题 56sp 行盒（Layout 与 Render 共用）
inline constexpr float profileCloseW = 220.0f;
inline constexpr float profileCloseH = 72.0f;

} // namespace tokens

} // namespace ui::screens::detail
