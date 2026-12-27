// SPDX-License-Identifier: AGPL-3.0-or-later
// 详情页尺寸令牌：把官方 XML/Java 里的数字收在一处（等价官方 layouts + dimens 的角色）。
//
// 纪律与 ScreenStyle.h 相同：只收有出处的值，注释写清来源；屏代码里不要再出现裸数字。
// 1dp = 1px（设计画布 1920×1080）。
// 命名空间叫 tokens（不叫 style）：`ui::screens::style` 已经有颜色/字重令牌，同名会互相遮蔽。
#pragma once

#include "ui/contracts/UiTypes.h"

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
// 官方 view_media_detail_info.xml：tv_sub_title 32sp、layout_marginTop 8、maxLines 1；
// introduce_view layout_marginTop 8（无元信息时高度 0，但 margin 仍占位）。
inline constexpr float seasonSubtitleTop = 8.0f;
inline constexpr float seasonSubtitleFont = 32.0f;
inline constexpr float seasonSubtitleH = 44.0f;         // 32sp 行盒
inline constexpr float introduceTopGap = 8.0f;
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

// ---- 按钮行（view_media_button.xml）----
inline constexpr float buttonHeight = 80.0f;    // IconView layout_height 80dp
inline constexpr float buttonGap = 28.0f;       // layout_marginEnd 28dp
inline constexpr float buttonPadH = 44.0f;      // paddingLeft/Right 44dp
inline constexpr float buttonIcon = 40.0f;      // textSize 40dp（图标字体与文案同字号）
inline constexpr float buttonFont = 40.0f;
inline constexpr float buttonMinWidth = 80.0f;  // minWidth 80dp
// 电影页按钮行底 → 字幕 / 音轨下拉行顶（沿用既有版面 70；官方 fragment_movie.xml
// media_btn_view marginBottom 是 48dp）。
inline constexpr float buttonToSelectGap = 70.0f;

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

// ---- 简介弹窗（dialog_profile.xml：全屏 BgCoverView + NestedScrollView）----
// 根 BgCoverView 铺满 1920×1080（弹窗底图是模糊变体 + 遮罩，见 BgCover 一节），内容区四边 padding 104：
inline constexpr float profilePad = 104.0f;            // LinearLayoutCompat android:padding="104.0dp"
inline constexpr float profileLogoW = 540.0f;          // riv_logo layout_width 540dp
inline constexpr float profileLogoH = 180.0f;          // riv_logo layout_height 180dp
inline constexpr float profileLogoGap = 60.0f;         // tv_content layout_marginTop 60（标题/logo 底 → 正文）
inline constexpr float profileTitleSize = 56.0f;       // tv_title android:textSize="56.0sp"（bold）
inline constexpr float profileSubtitleSize = 36.0f;    // tv_subtitle android:textSize="36.0sp"
inline constexpr float profileBodySize = 36.0f;        // tv_content android:textSize="36.0sp"
// 副标题与正文的行高：官方实测「正文 36 / 行高 52」（36sp × 1.444）。我们的 TextStyle 用像素
// 绝对行高（DWrite UNIFORM），不随字体自然行高漂移；标题行盒 76 复用 titleHeight。
inline constexpr float profileBodyLine = 52.0f;
// 模糊变体（官方 `BgCoverView.a(sampling, url)`）：整张底图解码到 1920×1080 后下采样 sampling 倍
// （默认 3 → 640×360；人物页传 10 → 192×108）再模糊，半径固定 25（BlurTransformation(radius = 25)）。
// 只用于简介弹窗背景、季详情底图（`C1989p00` 用 `a(null, url)` 盖掉清晰图）与人物页底图；
// 电影 / 电视节目详情页的底图是 `setAllImage` 的清晰 1920×1080，不模糊。
inline constexpr int bgBlurRadius = 25;
inline constexpr int bgBlurSampling = 3;

// ---- 详情页底图（BgCoverView / view_bg_cover.xml：riv_cover + ivBlur，bg_details / bg_details_trans）----
// bg_details.xml：竖向线性渐变 startColor #181e28 → centerColor #14181f → endColor #101217。
inline constexpr Color bgDetailsTop = Color::FromBytes(0x18, 0x1e, 0x28);
inline constexpr Color bgDetailsMid = Color::FromBytes(0x14, 0x18, 0x1f);
inline constexpr Color bgDetailsBottom = Color::FromBytes(0x10, 0x12, 0x17);
// bg_details_trans_deep.xml：横向 startColor #ff000000 → centerColor #b3000000 → endColor #4d000000。
// view_bg_cover.xml 的 ivBlur 写死这张（`bg_details_trans` 全仓零引用，是死资源）——
// 详情页与 dialog_profile 弹窗背景共用同一份 BgCoverView，遮罩只有这一组值。
inline constexpr Color bgTransDeepLeft = Color::FromBytes(0x00, 0x00, 0x00, 0xFF);
inline constexpr Color bgTransDeepMid = Color::FromBytes(0x00, 0x00, 0x00, 0xB3);
inline constexpr Color bgTransDeepRight = Color::FromBytes(0x00, 0x00, 0x00, 0x4D);

// ---- 简介预览（ProfileView / view_profile.xml）----
// 根 RelativeLayout：width=match_parent、marginStart=-16dp、focusable=true；背景 profile_border_selector：
//   常态 padding 16（无底无框）；聚焦态 padding 16 + fill_fill_3 底 + 2dp border_border_1 描边 + 圆角 20。
// 内层 tv_content 28sp、text_title、ellipsize=end，行高按 28sp × 1.45 ≈ 40.6（28sp 行盒）。
inline constexpr float profileTextSize = 28.0f;
inline constexpr float profileLineHeight = 40.6f;
inline constexpr float profileRootInset = -16.0f;      // layout_marginStart="-16.0dp"
inline constexpr float profilePadH = 16.0f;            // selector padding left/top/right/bottom 16dp
inline constexpr float profileFocusRadius = 20.0f;     // corners radius 20dp
inline constexpr float profileFocusStroke = 2.0f;      // stroke width 2dp
// ProfileView 的聚焦放大档：`new C1865nb0(4)` → lb_focus_zoom_factor_xsmall = 105.999756%
inline constexpr float profileFocusZoom = 1.06f;
// 详情页各页简介区上边距（view_media_detail_info.xml：ProfileView layout_marginTop="8.0dp"）；
// 人物页 profile_view layout_marginTop="16.0dp" 在 PersonDetailScreen 里保留自己的值。
inline constexpr float profileTopGap = 8.0f;

// ---- 续播进度条（fragment_movie.xml：ll_progress / pb_view / tv_play_record）----
// 只挂在电影页（Movie / Video / Episode）；fragment_teleplay.xml 与 fragment_season.xml 没有这一块。
// media_detail_view marginBottom=16 → ll_progress（marginBottom=12）→ media_btn_view。
inline constexpr float progressInfoGap = 16.0f;    // media_detail_view layout_marginBottom 16dp
inline constexpr float progressTrackW = 400.0f;    // pb_view layout_width 400dp
inline constexpr float progressTrackH = 6.0f;      // pb_view layout_height 6dp
inline constexpr float progressRadius = 6.0f;      // progress_remain_time corners radius 6dp
inline constexpr float progressTextGap = 8.0f;     // tv_play_record layout_marginStart 8dp
inline constexpr float progressTextSize = 26.0f;   // tv_play_record textSize 26.0dp
inline constexpr float progressRowBottom = 12.0f;  // ll_progress layout_marginBottom 12dp
// progress_remain_time.xml：background = bg_progress_0 #59FFFFFF；progress = brand_default #FF3374DB。
// 文字色 text_prose #CCFFFFFF 复用 `color::textProse`。
inline constexpr Color progressTrack = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x59);
inline constexpr Color progressFill = Color::FromBytes(0x33, 0x74, 0xDB);

// ---- 季页剧集区（fragment_season.xml / item_episode_group.xml / item_episode_card_large.xml）----
inline constexpr float seasonSidePad = 80.0f;         // fragment_season 内容左右 padding / rl_episode padding
inline constexpr float episodeStripTop = 26.0f;       // LinearLayout paddingTop 26
inline constexpr float episodeStripH = 64.0f;         // item_episode_group 根高 64
inline constexpr float episodeCapsuleH = 56.0f;       // tv_view 高 56
inline constexpr float episodeCapsulePadH = 28.0f;    // paddingLeft/Right 28
inline constexpr float episodeCapsuleFont = 28.0f;    // textSize 28sp
inline constexpr float seasonSelectFont = 28.0f;      // tv_select_text textSize 28sp
inline constexpr float episodeCapsuleRadius = 12.0f;  // shape_12_corners_*
inline constexpr float episodeCapsuleGap = 14.0f;     // 区间胶囊间距（C0968d40(…,14,…)）
inline constexpr float allEpisodeMargin = 28.0f;      // view_type_switcher marginStart 28（「全部」在它左）
// 选中态文字色 `fn_text_brand`（#FF0066FF）；聚焦态用 `text_prose_fix` #CC101114。
inline constexpr Color capsuleSelectedText = Color::FromBytes(0x00, 0x66, 0xFF);
inline constexpr Color capsuleFocusedText = Color::FromBytes(0x10, 0x11, 0x14, 0xCC);
inline constexpr float episodeListTop = 34.0f;        // rl_episode marginTop 34
inline constexpr float episodeCardW = 544.0f;         // item_episode_card_large
inline constexpr float episodeCardPosterH = 308.0f;
inline constexpr float episodeCardGap = 40.0f;        // C0968d40(40, …)
inline constexpr float episodeCardRadius = 16.0f;     // iv_poster corner_radius 16
inline constexpr float episodeCardFocusBorder = 4.0f; // NiceImageView 聚焦边框 4dp
inline constexpr float episodeCardShadowH = 93.0f;    // bg_shadow 高 93
inline constexpr float episodeDescTop = 16.0f;        // ll_down_card marginTop 16
inline constexpr float episodeDescPadH = 16.0f;       // paddingLeft/Right 16
inline constexpr float episodeDescPadV = 8.0f;        // paddingTop/Bottom 8
inline constexpr float episodeDescRadius = 12.0f;     // bg_episode_card_desc_selector 圆角 12
inline constexpr float episodeTitleFont = 32.0f;      // tv_title 32sp
inline constexpr float episodeOverviewFont = 26.0f;   // tv_overview 26sp
inline constexpr float episodeOverviewTop = 8.0f;     // tv_overview marginTop 8
inline constexpr int episodeOverviewMaxLines = 2;     // tv_overview maxLines 2
inline constexpr float episodeTimeFont = 24.0f;       // tv_time 24sp
inline constexpr float episodeTimeTop = 16.0f;        // tv_time marginTop 16
inline constexpr float episodeResH = 44.0f;           // ll_resolutions 图标高 44
inline constexpr float episodeResPadH = 16.0f;        // ll_resolutions paddingLeft/Right 16
inline constexpr float episodeResGap = 12.0f;         // 图标 marginStart 12
inline constexpr int episodeResMax = 3;               // F0(n0(resolutions), 3)
inline constexpr float episodeResBottomGap = 10.0f;   // ll_resolutions marginBottom 10（到 pb_episode 顶）
inline constexpr float episodeWatchIcon = 36.0f;      // ic_watch textSize 36dp
inline constexpr float episodeWatchStart = 16.0f;     // ic_watch marginStart 16
inline constexpr float episodeProgressH = 6.0f;       // pb_episode 高 6
inline constexpr float episodeProgressPadH = 16.0f;   // pb_episode 左右 margin 16
inline constexpr float episodeProgressBottom = 12.0f; // pb_episode marginBottom 12
inline constexpr float episodeProgressRadius = 10.0f; // custom_progress_drawable corners 10
inline constexpr float episodeSubFocusScale = 1.04f;  // O4.a(view, 1.04f)

// ---- 季页演职人员（fragment_season.xml tv_members/rl_members + item_actor.xml + Rg0.W）----
inline constexpr float castTitleTop = 70.0f;          // tv_members marginTop 70
inline constexpr float castTitleFont = 32.0f;         // textSize 32sp
inline constexpr float castTitleH = 44.0f;            // 32sp 行盒
inline constexpr float castListTop = 24.0f;           // rl_members marginTop 24
inline constexpr float castCardW = 200.0f;            // item_actor width 200
inline constexpr float castAvatarSize = 200.0f;       // iv_actor 200×200
inline constexpr float castAvatarRadius = 100.0f;     // riv_radius 200/2
inline constexpr float castNameTop = 20.0f;           // tv_actor_name marginTop 20
inline constexpr float castNameFont = 28.0f;          // textSize 28sp
inline constexpr float castRoleTop = 4.0f;            // tv_actor_role marginTop 4
inline constexpr float castRoleFont = 24.0f;          // textSize 24sp
inline constexpr float castItemGap = 50.0f;           // Rg0.W 项间距 50
inline constexpr float castFocusBorder = 4.0f;        // b(): 聚焦圆弧描边 4

} // namespace tokens

} // namespace ui::screens::detail
