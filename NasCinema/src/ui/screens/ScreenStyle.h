// SPDX-License-Identifier: AGPL-3.0-or-later
// 屏幕层专用令牌：C# XAML 里逐屏出现、但 framework/Style.h 未收的少量值。
//
// 纪律：只放有出处的数字/颜色（注释写清章节或 C# 行号），不发明观感值。
#pragma once

#include "ui/contracts/UiTypes.h"

namespace ui::screens
{

namespace color
{
// 卡片正文 #CCFFFFFF（HomePage.xaml.cs:36 TextProse）
inline constexpr Color textProse = Color::FromBytes(0xFF, 0xFF, 0xFF, 0xCC);
// 收藏心形 / 错误红 #FFBF0023（HomePage.xaml.cs:38 ErrorRedHome）
// 注意 `Color::FromBytes` 的参数序是 (r,g,b,a)，不是 (a,r,g,b)：四参时最后一位是透明度。
inline constexpr Color errorRed = Color::FromBytes(0xBF, 0x00, 0x23);
// 评分角标文字 #FFFFC700（官方 colors.xml `function_yellow`）
inline constexpr Color scoreGold = Color::FromBytes(0xFF, 0xC7, 0x00);
// 评分角标底 #B2000000（官方 drawable/bg_score：solid #b2000000、圆角 8）
inline constexpr Color scoreBg = Color::FromBytes(0x00, 0x00, 0x00, 0xB2);
inline constexpr Color badgeBg = Color::FromBytes(0x00, 0x00, 0x00, 0xB3);
// 库卡名称条 #E6111418（HomePage.xaml.cs:708）
inline constexpr Color nameBar = Color::FromBytes(0x11, 0x14, 0x18, 0xE6);
// 服务器卡 / 菜单底 #1B1D22 / #1C1D21（ServerListPage.xaml.cs:30、HomePage.xaml:147）
inline constexpr Color cardBg = Color::FromBytes(0x1B, 0x1D, 0x22);
inline constexpr Color menuBg = Color::FromBytes(0x1C, 0x1D, 0x21);
// 播放页选中 tab #B2525459（PlayerPage.xaml:63 InfoCloseButton 同色）
inline constexpr Color tabSelected = Color::FromBytes(0x52, 0x54, 0x59, 0xB2);
// 顶栏分隔线 #4DFFFFFF（HomePage.xaml:123）
inline constexpr Color divider = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x4D);
// 转场/遮罩 #80000000（简介弹窗）
inline constexpr Color scrim = Color::FromBytes(0x00, 0x00, 0x00, 0x80);

} // namespace color

namespace size
{
inline constexpr float font30 = 30.0f;   // 顶栏「局域网连接」/ 播放 tab（PlayerPage.xaml:22）
inline constexpr float font34 = 34.0f;   // 顶栏图标（HomePage.xaml:90）
inline constexpr float font22 = 22.0f;   // 角标小字（预留）
inline constexpr float radiusChip = 8.0f;   // 类型标签/角标圆角（DetailPage.xaml.cs:861）
inline constexpr float radiusQR = 24.0f;    // 二维码圆角（LoginPage.xaml:246）
inline constexpr float radiusTabHost = 48.0f; // 登录 tab 容器（LoginPage.xaml:199）
inline constexpr float posterW = 316.0f;    // 详情海报（DetailPage.xaml.cs:287）
inline constexpr float posterH = 474.0f;
inline constexpr float wideCardW = 398.0f;  // 继续播放横卡（官方 item_movies_play 398×224）
inline constexpr float wideCardH = 224.0f;
inline constexpr float libraryCardW = 410.0f; // 媒体库折叠卡（item_main_list_item_media_library 410×298）
inline constexpr float libraryCardH = 298.0f;
// 库卡内部的设计值只有这三个：外层 padding 8、`tv_media_name` 60、poster2/3 的 marginStart 2。
// 海报高度不是设计值：`iv_media_poster*` 是 `layout_height=0dp`（MATCH_CONSTRAINT），高度由
// 「父顶 → 倒影顶」求解，而倒影 60 贴父底、与名称条完全重叠，所以 = 内高 − 60。
// 写成常量必错：把倒影带和名称条当成上下两段就会扣两次 60。
inline constexpr float libraryPad = 8.0f;
inline constexpr float libraryNameBarH = 60.0f;
inline constexpr float libraryPosterGap = 2.0f;
inline constexpr int libraryColumns = 3;
// 内层 `cl_media` 的裁切圆角（RI.java:27 `setOutlineProvider(dp2px(10))` + setClipToOutline）：
// 海报与名称条的角按 10 切，外层卡片背景/描边仍是 16。
inline constexpr float libraryInnerRadius = 10.0f;
inline constexpr float LibraryPosterH(float cardH)
{
  return cardH - 2.0f * libraryPad - libraryNameBarH;
}
inline constexpr float LibraryPosterW(float cardW)
{
  return (cardW - 2.0f * libraryPad - static_cast<float>(libraryColumns - 1) * libraryPosterGap) /
         static_cast<float>(libraryColumns);
}
// 官方 410×298 卡：海报 222 = 282 − 60、列宽 130 = (394 − 4)/3。常量被改动会在这里断编译。
static_assert(LibraryPosterH(libraryCardH) == 222.0f, "库卡海报高 = 298 − 16 − 60 = 222");
static_assert(LibraryPosterW(libraryCardW) == 130.0f, "库卡列宽 = (410 − 16 − 4)/3 = 130");
// ---- 首页行几何（官方 activity_main + item_main_*）----
// 行布局根是 FrameLayout：标题与列表叠放，所以列表顶 = 行顶 + 84（不是标题底 + 84）。
inline constexpr float homeContentTop = 180.0f; // tbg_list_view paddingTop
inline constexpr float homeTitleGap = 84.0f;    // tb_list_view layout_marginTop
inline constexpr float homeRowGap = 52.0f;      // 分类行/库行 marginTop、续播行列表 marginBottom
inline constexpr float homeCardGap = 40.0f;     // HY ItemDecoration（drawable_main_list_divider 40dp）
inline constexpr float homeSideInset = 80.0f;   // 标题 paddingLeft/Right + 首末项 margin
inline constexpr float classifyCardW = 410.0f;  // item_main_item_classify
inline constexpr float classifyCardH = 180.0f;  // ic_home_*_type 图 821×360 @2x → 410×180
inline constexpr float classifyRadius = 20.0f;
inline constexpr float seeAllCardW = 252.0f;    // item_movies_more（比电影卡窄 8、矮 12）
inline constexpr float seeAllCardH = 378.0f;
// 卡片文字行盒：官方是 wrap_content（含字体上下留白），实测两行合计 76dp
// （28sp 行盒 38 + 24sp 行盒 38）。行距由它决定，不要按字号的 1.17 倍去估：
// 估小了每行都短一截，滚到后面越差越多（实测 448/614 两个行距）。
inline constexpr float cardTitleH = 38.0f;
inline constexpr float cardSubH = 38.0f;
inline constexpr float cardTitleTop = 12.0f;
inline constexpr float shadowH = 96.0f;         // item_movies 底部渐变
inline constexpr float resRowH = 44.0f;         // ll_resolutions
inline constexpr float episodeCardW = 544.0f; // 剧集卡 large（DetailPage.xaml.cs:47-48）
inline constexpr float episodeCardH = 308.0f;
} // namespace size

// 常用图标码位（登录页 · 常用码位）
inline constexpr wchar_t const* kIconSearch = L"\uEB23";
inline constexpr wchar_t const* kIconRefresh = L"\uEB1C";
inline constexpr wchar_t const* kIconUser = L"\uEBA5";
inline constexpr wchar_t const* kIconSettings = L"\uE9F1";
inline constexpr wchar_t const* kIconFolder = L"\uE9BE";
// 详情页类型徽标：官方 `icon_tv`（U+E93F）+ `ancestor_name`。
inline constexpr wchar_t const* kIconTv = L"\uE93F";
inline constexpr wchar_t const* kIconEyeCheck = L"\uE673";
inline constexpr wchar_t const* kIconEyeCheckFill = L"\uE679";
inline constexpr wchar_t const* kIconHeart = L"\uEA0F";
inline constexpr wchar_t const* kIconHeartFill = L"\uEA0E";
inline constexpr wchar_t const* kIconPlayFill = L"\uEA8A";
inline constexpr wchar_t const* kIconEyeClosed = L"\uEAF9";
inline constexpr wchar_t const* kIconEyeOpen = L"\uEAFC";
inline constexpr wchar_t const* kIconFilter = L"\uEB03";
inline constexpr wchar_t const* kIconSortAsc = L"\uE9EC";
inline constexpr wchar_t const* kIconSortDesc = L"\uE9EF";
// 勾选：官方 `icon_check` = U+EAC5（strings.xml）。U+E73E 不在 TrimIcons 里，会画成豆腐块。
inline constexpr wchar_t const* kIconCheck = L"\uEAC5";
// icon_download = U+EAF4 (official strings.xml).
inline constexpr wchar_t const* kIconDownload = L"\uEAF4";
// icon_arrow_right_s = U+E85F (official strings.xml).
inline constexpr wchar_t const* kIconArrowRight = L"\uE85F";
// 下拉箭头（官方 icon_arrow_down = U+E84D）
inline constexpr wchar_t const* kIconArrowDown = L"\uE84D";
// 设置页 tab 图标（官方 icon_play_circle / icon_palette）
inline constexpr wchar_t const* kIconPlayCircle = L"\uEA85";
inline constexpr wchar_t const* kIconPalette = L"\uE8CD";
// 搜索页：清空 = icon_trash(U+EB58)，退格 = icon_delete_back(U+EAE1)
inline constexpr wchar_t const* kIconTrash = L"\uEB58";
inline constexpr wchar_t const* kIconBackspace = L"\uEAE1";
// 布局胶囊：官方 `icon_dashboard` = U+EADF（view_filter_tab.xml 的 ic_layout_view）。
inline constexpr wchar_t const* kIconLayout = L"\uEADF";
inline constexpr wchar_t const* kIconAbout = L"\uE946";
// 更多页三张卡的图标用官方 `*_fill` 码位（MoreActivity 布局里是 ic_setting/tv_check_update/
// ic_about 三个 IconView）：kIconSettings(E9F1) 是线框版，卡片上官方用的是实心版。
inline constexpr wchar_t const* kIconSettingFill = L"\uEB28";   // icon_setting_fill
inline constexpr wchar_t const* kIconRocketFill = L"\uEA24";    // icon_rocket_fill（版本更新）

// 包内静态资源名（IAssetLoader 约定：相对包根、正斜杠、屏不拼安装路径）
inline constexpr char const* kAssetLogo = "Assets/fn/logo.png";
inline constexpr char const* kAssetSmallLogo = "Assets/fn/small_logo.png";
// 空库/无海报时的占位图（官方 mipmap/big_video_placeholder，1632×924 centerCrop）。
inline constexpr char const* kAssetBigVideoPlaceholder = "Assets/fn/big_video_placeholder.png";
inline constexpr char const* kAssetQrHint = "Assets/fn/qr_hint.png";
inline constexpr char const* kAssetQrLogo = "Assets/fn/qr_logo.png";
inline constexpr char const* kAssetServerIcon = "Assets/fn/server_icon.png";
// 更多页「关于 NAS 影院」卡图标：images/logo.png 去掉蓝色圆角底板后的 225px 版本（3× 75dp）。
// 官方的 mipmap/ic_about 是白色 65% 的单色剪影，那是飞牛官方 logo，本应用不适用。
// 底板去掉是为了让图标落在深色卡片上时没有方形色块（原图是蓝底圆角方块）。
inline constexpr char const* kAssetMoreAboutIcon = "Assets/fn/more_about_icon.png";
// 首页「分类」行 6 张卡的背景图（官方 mipmap/ic_favorite + ic_home_*_type，410×180 @2x）。
inline constexpr char const* kAssetClassifyFavorite = "Assets/fn/classify_favorite.png";
inline constexpr char const* kAssetClassifyAll = "Assets/fn/classify_all.png";
inline constexpr char const* kAssetClassifyMovie = "Assets/fn/classify_movie.png";
inline constexpr char const* kAssetClassifyTv = "Assets/fn/classify_tv.png";
inline constexpr char const* kAssetClassifyLive = "Assets/fn/classify_live.png";
inline constexpr char const* kAssetClassifyOther = "Assets/fn/classify_other.png";
// 清晰度角标（官方 mipmap/resolution_quality_*，xhdpi 高 88px = 44dp）。
inline constexpr char const* kAssetRes480 = "Assets/fn/res_480.png";
inline constexpr char const* kAssetRes720 = "Assets/fn/res_720.png";
inline constexpr char const* kAssetRes1080 = "Assets/fn/res_1080.png";
inline constexpr char const* kAssetRes4k = "Assets/fn/res_4k.png";
inline constexpr char const* kAssetRes8k = "Assets/fn/res_8k.png";
// 快进/快退气泡里的左右箭头（官方 mipmap `player_icon_back/forward`，240px = 60dp）。
inline constexpr char const* kAssetSeekBack = "Assets/fn/player_icon_back.png";
inline constexpr char const* kAssetSeekForward = "Assets/fn/player_icon_forward.png";
// 暂停时的中央播放图标（官方 mipmap `player_icon_play_big`，720px = 180dp）。
// 图里已烘好「Ø180 的 50% 黑圆盘 + 白色圆角三角（外接 55×68，重心居中）」，按整图贴，
// 不要自己再画圆盘；官方 `player_icon_pause_big` 是死资源（全 APK 零引用）。
inline constexpr char const* kAssetPausePlay = "Assets/fn/player_icon_play_big.png";
// 播放加载转圈（官方 mipmap `player_icon_loading`，xxxhdpi 400px = 100dp；
// `view_trim_player.xml` 的 `iv_loading` / `iv_play_state`，`C1511jT.e()/d()` 显示隐藏、
// 1000 ms 线性旋转 0→360°）。
inline constexpr char const* kAssetPlayerLoading = "Assets/fn/player_icon_loading.png";
// 播放器错误页的图标（官方 mipmap `ic_player_error2`，280dp）。
inline constexpr char const* kAssetPlayerError = "Assets/fn/player_error.png";
// 启动校验屏：网络不可用图标（官方 mipmap `ic_net_unavailable`，`dialog_net_unavailable.xml`
// 按 180dp 用，启动屏按 160dp）与加载转圈（官方 mipmap `ic_loading`，启动屏按 96dp 旋转）。
inline constexpr char const* kAssetNetUnavailable = "Assets/fn/net_unavailable.png";
inline constexpr char const* kAssetLoading = "Assets/fn/loading.png";
// 播放器抽屉列表的「已选中」勾（官方 mipmap `player_icon_selected`，148px = 37dp；
// `item_routine_resolution.xml` 按 32dp 用，选中态由 `TrimListTile` 的 check 模式显示）。
inline constexpr char const* kAssetSelectedCheck = "Assets/fn/player_icon_selected.png";
// 播放页云盘 tab 的图标（issue #95/#98）：
//   · cloud_strm.png / cloud_strm_black.png：官方 drawable/ic_cloud_strm（40dp 矢量）按 120px
//     栅格化；官方 TT.g 对聚焦态把图标 tint 成 black、常态 tint 成 white，位图无 tint 能力，
//     所以各烘一份。只看 alpha 形状，颜色在素材里定死；
//   · cloud_{baidu,ali,115,123,quark}.png：官方 mipmap-xxhdpi/ic_cloud_*（145×144 ≈ 48dp，多色原样）；
//   · cloud_vip.png / cloud_no_vip.png：官方 ic_cloud_vip / ic_cloud_no_vip（168×84，模式弹窗用）。
inline constexpr char const* kAssetCloudStrm = "Assets/fn/cloud_strm.png";
inline constexpr char const* kAssetCloudStrmBlack = "Assets/fn/cloud_strm_black.png";
inline constexpr char const* kAssetCloudBaidu = "Assets/fn/cloud_baidu.png";
inline constexpr char const* kAssetCloudAli = "Assets/fn/cloud_ali.png";
inline constexpr char const* kAssetCloud115 = "Assets/fn/cloud_115.png";
inline constexpr char const* kAssetCloud123 = "Assets/fn/cloud_123.png";
inline constexpr char const* kAssetCloudQuark = "Assets/fn/cloud_quark.png";
inline constexpr char const* kAssetCloudVip = "Assets/fn/cloud_vip.png";
inline constexpr char const* kAssetCloudNoVip = "Assets/fn/cloud_no_vip.png";
// 账号管理页手柄提示条的 ABXY / 方向徽标：Fluent UI System Icons（MIT，© Microsoft Corporation）
// 20×20 filled 图标预渲染为 80px PNG（色已烘入；许可证与来源见 Assets/fn/FluentUI-Icons-LICENSE.txt）。
inline constexpr char const* kAssetGamepadA = "Assets/fn/gamepad_a.png";
inline constexpr char const* kAssetGamepadB = "Assets/fn/gamepad_b.png";
inline constexpr char const* kAssetGamepadX = "Assets/fn/gamepad_x.png";
inline constexpr char const* kAssetGamepadArrows = "Assets/fn/gamepad_arrows.png";
// 应用内隐私政策正文（issue #81）：与官网 `website/pages/zh/privacy.md` 同源，由
// `tools/gen-privacy-asset.js` 生成的纯文本（极简 Markdown：`## `/`### ` 标题、`- ` 列表、段落）。
// 文本资源不经过 LoadBitmap，读取走 IAssetLoader::Read；仍登记在此以纳入载荷三方一致性校验。
inline constexpr char const* kAssetPrivacyPolicy = "Assets/fn/privacy_zh.txt";

} // namespace ui::screens
