// SPDX-License-Identifier: AGPL-3.0-or-later
// 设计令牌：数值全部来自 dp（1080p 下 1dp = 1px），只在这里定义一次。
//
// 屏幕层只引用令牌，不写十六进制颜色与字号字面量 —— 这样改一处即全站一致，也便于与官方 dp
// 逐项核对。新增令牌必须先在官方资源里找到出处，别凭观感发明。
#pragma once

#include "ui/contracts/UiTypes.h"

namespace ui::style
{

// ---------------- 颜色 ----------------
inline constexpr Color bgContent0 = Color::FromBytes(0x10, 0x11, 0x14);
inline constexpr Color bgContent1 = Color::FromBytes(0x15, 0x17, 0x1A);
inline constexpr Color bgContent2 = Color::FromBytes(0x1C, 0x1D, 0x21);
inline constexpr Color bgPlaceholder = Color::FromBytes(0x23, 0x24, 0x2B);

inline constexpr Color textTitle = Color::FromBytes(0xFF, 0xFF, 0xFF);
inline constexpr Color textDesc = Color::FromBytes(0xFF, 0xFF, 0xFF, 0xA6);
inline constexpr Color textTips = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x59);
inline constexpr Color textTitleFix = Color::FromBytes(0x10, 0x11, 0x14);
// 官方 `text_desc_fix` #99101114：白底弹窗行里的暗色文字（排序/布局弹窗聚焦行）。
inline constexpr Color textDescFix = Color::FromBytes(0x10, 0x11, 0x14, 0x99);
// 官方 `text_prose_fix`（#CC101114）：白底聚焦行里的次要文字（列表版式的时长）。
inline constexpr Color textProseFix = Color::FromBytes(0x10, 0x11, 0x14, 0xCC);

inline constexpr Color bgTabDefault = Color::FromBytes(0x2F, 0x30, 0x35, 0xCC);
inline constexpr Color bgTabFocus = Color::FromBytes(0xFF, 0xFF, 0xFF);
// 官方 `bg_pop` #FF2F3035：排序/布局弹窗与设置浮层底色。
inline constexpr Color popBg = Color::FromBytes(0x2F, 0x30, 0x35);
// 官方 `btn_default` #B2525459：深底上的胶囊/菜单按钮常态底色（续播卡长按菜单、播放信息关闭胶囊等）。
inline constexpr Color btnDefault = Color::FromBytes(0x52, 0x54, 0x59, 0xB2);
// 品牌蓝 #FF3374DB（官方 colors.xml `brand_default`）：筛选标签选中态的文字色。
inline constexpr Color textBrand = Color::FromBytes(0x33, 0x74, 0xDB);
inline constexpr Color btnDefaultDim = Color::FromBytes(0x23, 0x25, 0x2B);

inline constexpr Color borderBorder0 = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x14);
// 官方 `border_border_1` #26FFFFFF：卡片/描边控件的常态边框（更多页卡片、bg_border_32）。
inline constexpr Color borderBorder1 = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x26);
inline constexpr Color borderBorder4 = Color::FromBytes(0xFF, 0xFF, 0xFF);
inline constexpr Color fillFill1 = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x08);
inline constexpr Color fillFill2 = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x14);
inline constexpr Color fillFill3 = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x26);
// 官方 `fill_fill_5` = 纯白：列表版式的聚焦行底色（`selector_item_list_movies`，r20）。
inline constexpr Color fillFill5 = Color::FromBytes(0xFF, 0xFF, 0xFF, 0xFF);
// 官方 `btn_selected` #1AFFFFFF：收藏页 tab 条的常态胶囊底色（`bg_main_tab_default`）。
inline constexpr Color btnSelected = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x1A);

// 焦点态三种表达：
//  1) 边框式：卡片/服务器卡 —— 2dp borderBorder1 → 4dp borderBorder4，自身即焦点态，ringRadius = -1；
//  2) 填充式：白胶囊按钮 —— 聚焦填 bgTabFocus，ringRadius = -1；
//  3) 外框式：没有自身视觉变化的控件（输入框、圆钮）—— 才用 DrawFocusRing。
// 默认 ringRadius = -1（见 Focus.h），要外框必须显式传值：忘了传不会长出一圈多余的框。
inline constexpr Color focusRing = Color::FromBytes(0xFF, 0xFF, 0xFF);
inline constexpr float focusRingWidth = 4.0f;
// 半透明遮罩/浮层：全屏压暗 80% 黑、对话框 60% 黑、浮条 90% 的 #2F3035。
inline constexpr Color overlayDim = Color::FromBytes(0x00, 0x00, 0x00, 0xCC);
inline constexpr Color dialogScrim = Color::FromBytes(0x00, 0x00, 0x00, 0x99);
inline constexpr Color toastDark = Color::FromBytes(0x2F, 0x30, 0x35, 0xE6);
// 20% 白（登录页 tab 常态底、选中态弱底）。
inline constexpr Color white20 = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x33);
// 聚焦放大档位（官方 Leanback `lb_focus_zoom_factor_*`）：
// 海报卡（item_movies 系列）在列表/网格页走 medium；更多页 106%；设置页 102%。
// 屏按控件类型选一档传给 FocusManager::Add 的 zoom 参数，并用 FocusZoomScope 包住绘制。
inline constexpr float focusZoomSmall = 1.10f;
inline constexpr float focusZoomMedium = 1.14f;
// 列表版式的行放大幅度（官方 `MoviesListAdapter.v = 1.025f`，整行只轻微放大）。
inline constexpr float focusZoomListRow = 1.025f;
inline constexpr float focusZoomXSmall = 1.06f;
inline constexpr float focusZoomXXSmall = 1.04f;
inline constexpr float focusZoomXXXSmall = 1.02f;

// ---------------- 字号（已还原界面的 sp 值） ----------------
inline constexpr float fontTitle56 = 56.0f;
inline constexpr float fontTitle48 = 48.0f;
inline constexpr float fontTitle40 = 40.0f;
inline constexpr float fontBody36 = 36.0f;
inline constexpr float fontBody32 = 32.0f;
inline constexpr float fontDesc28 = 28.0f;
inline constexpr float fontDesc26 = 26.0f;
inline constexpr float fontDesc24 = 24.0f;

inline constexpr float weightRegular = 400.0f;
inline constexpr float weightSemiBold = 600.0f;
inline constexpr float weightBold = 700.0f;

// ---------------- 圆角 / 尺寸 ----------------
inline constexpr float radiusCard = 16.0f;   // item_movies 圆角 16
inline constexpr float radiusPill = 40.0f;   // 胶囊按钮 圆角 40 / 999
inline constexpr float radiusInput = 16.0f;  // TvEditView 圆角 16
inline constexpr float radiusButton = 12.0f; // 登录按钮圆角 12
inline constexpr float radiusDialog = 24.0f; // 弹窗圆角 24

inline constexpr float buttonHeight = 80.0f;      // 胶囊按钮高 80dp
inline constexpr float buttonPaddingX = 52.0f;    // 胶囊左右内边距 52dp
inline constexpr float inputHeight = 88.0f;       // 输入框高 88dp
inline constexpr float pageMargin = 80.0f;        // 页面左右 80dp
inline constexpr float pageMarginTop = 60.0f;     // 顶栏 top 60dp
inline constexpr float cardWidth = 260.0f;        // item_movies 260×390
inline constexpr float cardHeight = 390.0f;
inline constexpr float cardGap = 28.0f;
inline constexpr float cardTitleTop = 12.0f;

// ---------------- 动效 ----------------
// 转场「淡入 + 轻微位移」160 ms（量级）。帧驱动，不 sleep。
inline constexpr double screenTransitionSeconds = 0.160;
inline constexpr float screenTransitionOffset = 36.0f; // 画布 dip

// ---------------- 安全边距 ----------------
// 电视 overscan：底部留 24dp 给播放控制条与系统键盘边缘（未单列，取手柄 UI 常用值）。
inline constexpr float safeBottom = 24.0f;

} // namespace ui::style
