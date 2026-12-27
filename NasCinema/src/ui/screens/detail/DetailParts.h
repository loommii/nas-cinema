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
#include "ui/screens/TextWrap.h"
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
                                              std::wstring const& label, bool showFavorite = true)
{
  const TextStyle text = Text(tokens::buttonFont, style::textTitle, style::weightBold);
  const float labelW = tm.MeasureText(label, text).w;
  const float playW = std::max(tokens::buttonMinWidth,
                               tokens::buttonPadH * 2.0f + tokens::buttonIcon + 10.0f + labelW);

  ActionButtonLayout out;
  out.play = Rect{x, y, playW, tokens::buttonHeight};
  if (!showFavorite)
  {
    out.fav = Rect{};
    out.watched = Rect{out.play.Right() + tokens::buttonGap, y, tokens::buttonHeight,
                       tokens::buttonHeight};
    return out;
  }
  out.fav = Rect{out.play.Right() + tokens::buttonGap, y, tokens::buttonHeight,
                 tokens::buttonHeight};
  out.watched = Rect{out.fav.Right() + tokens::buttonGap, y, tokens::buttonHeight,
                     tokens::buttonHeight};
  return out;
}

inline void DrawActionButtons(IDrawContext& dc, FocusManager& focus,
                              ActionButtonIds const& ids, ActionButtonLayout const& rects,
                              std::wstring const& label, bool favorite, bool watched,
                              bool showFavorite = true)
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

  // 收藏：心形（已收藏为红，官方 `error_default`）。季页官方隐藏收藏按钮
  // （`C1417i20.V` 把 ic_collect 置 GONE），只有「播放 + 已看」两枚。
  if (showFavorite)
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

// 官方 `TeleplayRootView.dispatchKeyEvent`（电影 `MoviesDetailRootView` 继承它）：焦点在
// `IconView`（播放 / 收藏 / 已看按钮）或 `RelativeLayout`（简介 `ProfileView`）上时淡入封面，
// 其余可聚焦控件（季卡、演员卡、下拉等）淡出。两段都是 300ms、Alpha 0.3 ↔ 1.0
// （`res/anim/fade_in.xml` / `fade_out.xml`）。
struct BackdropFade
{
  float opacity = 1.0f;

  void Update(double dtSeconds, bool dimmed)
  {
    const float target = dimmed ? 0.3f : 1.0f;
    const float factor = std::min(1.0f, static_cast<float>(dtSeconds) * 6.0f);
    opacity += (target - opacity) * factor;
    if (std::abs(opacity - target) < 0.01f) opacity = target;
  }
};

// ---------------- 背景层（官方 BgCoverView / view_bg_cover.xml）----------------
//
// FrameLayout 两层：
//   · riv_cover：match_parent、centerCrop，src 是 `bg_details`（三段竖向渐变）；加载到 URL 时
//     有两个入口：`setAllImage(url)` → `Oh0.g(1920, url)` 清晰 1920×1080（电影 / 电视节目详情页，
//     `T9.X`）；`a(sampling, url)` → 下采样 sampling 倍后 `BlurTransformation(radius 25)` 模糊
//     （简介弹窗、季详情 `C1989p00`、人物页 `C0997dS` sampling 10）。加载失败/空 URL 时保留
//     下面的 bg_details 渐变；
//   · ivBlur：match_parent、fitXY，src 是 bg_details_trans_deep：横向三段遮罩（详情页与
//     dialog_profile 用同一份 view_bg_cover.xml，代码不改它，始终在最上层）。
// 电影 / 电视节目详情页的 riv_cover 随焦点淡入淡出（0.3 ↔ 1.0，见 DetailShared.h 的
// BackdropStaysBright）；季详情（C1989p00：setGoneBlurImage(false)）与人物页不淡出；弹窗背景不动。
inline void DrawBgDetailsGradient(IDrawContext& dc, float opacity = 1.0f)
{
  Color const top = tokens::bgDetailsTop.WithAlpha(tokens::bgDetailsTop.a * opacity);
  Color const mid = tokens::bgDetailsMid.WithAlpha(tokens::bgDetailsMid.a * opacity);
  Color const bottom = tokens::bgDetailsBottom.WithAlpha(tokens::bgDetailsBottom.a * opacity);
  dc.FillGradientRect3(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight}, top, mid, bottom,
                       Gradient::Vertical);
}

// 官方所有 BgCoverView（详情页与 dialog_profile 同一份 view_bg_cover.xml）的 ivBlur 都用
// bg_details_trans_deep（layout 里写死，搜索不到 bg_details_trans 的引用）—— 所以这里只有
// 一个遮罩，不再分 deep 与否。
inline void DrawBgCover(IDrawContext& dc, std::shared_ptr<IBitmap> const& cover,
                        float coverOpacity = 1.0f)
{
  DrawBgDetailsGradient(dc);
  if (cover) DrawCover(dc, cover, Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight}, 0.0f,
                       tokens::bgDetailsTop, coverOpacity);
  dc.FillGradientRect3(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight}, tokens::bgTransDeepLeft,
                       tokens::bgTransDeepMid, tokens::bgTransDeepRight, Gradient::Horizontal);
}

// ---------------- 简介弹窗（官方 ProfileDialog / dialog_profile.xml）----------------
//
// 调用方式（每个详情屏一份成员）：
//   Layout 里：打开时 m_profile.ApplyProfile(tm, spec)，并注册一个全屏模态条目
//              （Host().Focus().AddModal("detail-profile-body", 全屏, true, 空激活, {}, -1)）。
//   Frame 里：m_profile.Update(dt)。
//   OnInput：if (m_profile.IsOpen()) return m_profile.OnDirection(ev);
//   Render 里：整页画完之后 if (m_profile.IsOpen()) m_profile.Draw(dc, rf)。
//   OnBack：if (m_profile.IsOpen()) { CloseProfile(); return true; }
//   OnLeave：若仍打开必须 Close + PopModal（模态作用域不能留到下一屏）。
// 打开/关闭：m_profile.Open() + Host().Focus().PushModal(ProfileDialog::kModalId)；关闭为
// m_profile.Close() + PopModal()（PopModal 会把打开者焦点记回 pending，B 关窗后焦点回简介）。
//
// 结构（dialog_profile.xml）：
//   BgCoverView（match_parent；cover = 背景图模糊变体，空则退回 bg_details 渐变）
//     └ NestedScrollView（match_parent，可滚动）
//         └ LinearLayoutCompat vertical padding 104
//             ├ riv_logo  540×180 center_horizontal（有 logoUrl 时显示；标题 GONE）
//             ├ tv_title  56sp bold center_horizontal（无 logo 时显示）
//             ├ tv_subtitle 36sp center_horizontal（为空时 GONE）
//             └ tv_content 36sp start，layout_marginTop 60
// 内容宽度 = 1920 − 2×104 = 1712，正文 36sp 行高 52 按宽度折行（WrapTextLines）；整页随滚动
// 偏移平移，所以「整块内容高度」= 104 + logo/标题 + 副标题 + 60 + 正文高 + 104（底部 padding
// 也能滚进来）。无关闭按钮：B 关闭（官方 Dialog 靠系统返回键 dismiss）。
// 打开时用模态作用域 `detail-profile` 挡住底页条目；方向键由 OnDirection 消费（上下滚、
// 左右吞掉），不移动底页焦点。
struct ProfileSpec
{
  std::wstring title;      // tv_title（无 logo 时显示；有 logo 时忽略）
  std::wstring subtitle;   // tv_subtitle（电影/季/人物不传）
  std::wstring body;       // tv_content（完整正文）
  bool hasLogo = false;    // logoUrl 非空（官方 `sn0.E0(logoUrl)`）：显示 riv_logo 而不是标题
  std::shared_ptr<IBitmap> logo;
};

// 排版结果（内容坐标，y 从 0 起：0 是 padding 104 之后的第一项）。
struct ProfileLayout
{
  float contentHeight = 0.0f;  // 整块内容高度（含上下 padding）
  float bodyTop = 0.0f;        // 正文顶（内容坐标）
  float bodyHeight = 0.0f;     // 正文总高（Wrap）
  float headerHeight = 0.0f;   // logo 或 标题 占的高
  float titleHeight = 0.0f;    // 标题/logo 行高（居中排版用）
  float subtitleHeight = 0.0f; // 副标题行高（0 = 没有）
  std::vector<std::wstring> bodyLines; // 按 1712 宽折好的正文行
};

// 正文行（按 1712 宽折好；规则见 TextWrap.h，与隐私政策页共用一份）。
inline std::vector<std::wstring> BodyLines(TextMetrics& tm, std::wstring const& text,
                                           TextStyle const& style, float width)
{
  return WrapTextLines(tm, text, style, width);
}

inline TextStyle ProfileBodyStyle()
{
  TextStyle style = Text(tokens::profileBodySize, style::textTitle, 400.0f, HAlign::Left,
                         VAlign::Top, Overflow::Clip);
  style.lineHeight = tokens::profileBodyLine;
  return style;
}

inline ProfileLayout MeasureProfile(TextMetrics& tm, ProfileSpec const& spec)
{
  ProfileLayout out;
  const float width = kDesignWidth - tokens::profilePad * 2.0f;
  const TextStyle bodyStyle = ProfileBodyStyle();

  // 标题 56sp 行盒 76（`titleHeight`，与页面标题共用）；副标题与正文同为 36sp、行高 52
  // （`profileBodyLine`，官方 TextView 36sp 行高 52）。
  out.titleHeight = tokens::titleHeight;
  if (spec.hasLogo)
    out.headerHeight = tokens::profileLogoH;
  else if (!spec.title.empty())
    out.headerHeight = out.titleHeight;
  if (!spec.subtitle.empty()) out.subtitleHeight = tokens::profileBodyLine;

  // tv_content 的 marginTop 60 固定（LinearLayout 里 logo/标题/副标题都 GONE 时也生效）。
  out.bodyTop = tokens::profilePad + out.headerHeight + out.subtitleHeight + tokens::profileLogoGap;
  out.bodyLines = BodyLines(tm, spec.body, bodyStyle, width);
  out.bodyHeight = static_cast<float>(out.bodyLines.size()) * bodyStyle.lineHeight;
  out.contentHeight = out.bodyTop + out.bodyHeight + tokens::profilePad;
  return out;
}

class ProfileDialog
{
public:
  // 模态作用域名（推入/弹出成对；屏 OnLeave 若仍打开必须 Close）。
  static constexpr char const* kModalId = "detail-profile";
  // 打开时占一个模态作用域；焦点条目由调用屏在 Layout 里用 AddModal 装一个全屏「滚动接收器」
  // （激活为空操作），等价官方「弹窗内没有可聚焦控件、只有滚动」。
  void Open()
  {
    if (m_open) return;
    m_open = true;
    m_scroll = ScrollModel{};
    m_measured = false;
  }

  void Close() { m_open = false; }

  bool IsOpen() const { return m_open; }

  // Layout 阶段：spec 变化或尺寸变化时重新测量并设置滚动范围。
  void ApplyProfile(TextMetrics& tm, ProfileSpec spec)
  {
    const bool changed = spec.title != m_spec.title || spec.subtitle != m_spec.subtitle ||
                         spec.body != m_spec.body || spec.hasLogo != m_spec.hasLogo ||
                         spec.logo != m_spec.logo;
    if (changed || !m_measured)
    {
      m_spec = std::move(spec);
      m_measured = true;
      m_remeasure = true;
    }
    if (m_remeasure)
    {
      m_layout = MeasureProfile(tm, m_spec);
      m_scroll.SetExtents(kDesignHeight, std::max(kDesignHeight, m_layout.contentHeight));
      m_remeasure = false;
    }
  }

  void SetBackground(std::shared_ptr<IBitmap> background) { m_background = std::move(background); }

  void Update(double dtSeconds) { m_scroll.Update(dtSeconds); }

  // 方向键：Up/Down（手柄 DPad、摇杆、键盘）滚 1/4 视口（NestedScrollView 的 arrowScroll
  // 量级）。弹窗打开期间方向键全部由弹窗消费（左右吞掉、上下滚正文），不移动底页焦点。
  // 返回 true = 已消费。
  bool OnDirection(InputEvent const& ev)
  {
    if (!m_open) return false;
    if (ev.kind != InputKind::KeyDown && ev.kind != InputKind::Repeat) return false;
    switch (ev.key)
    {
    case Key::Up:
    case Key::DPadUp:
    case Key::LeftThumbUp:
      if (m_scroll.MaxOffset() > 0.5f) m_scroll.ScrollBy(-kStep);
      return true;
    case Key::Down:
    case Key::DPadDown:
    case Key::LeftThumbDown:
      if (m_scroll.MaxOffset() > 0.5f) m_scroll.ScrollBy(kStep);
      return true;
    case Key::Left:
    case Key::Right:
    case Key::DPadLeft:
    case Key::DPadRight:
    case Key::LeftThumbLeft:
    case Key::LeftThumbRight:
      return true;
    default:
      return false;
    }
  }

  void Draw(IDrawContext& dc, RenderFrame&)
  {
    if (!m_open || !m_measured) return;
    DrawBgCover(dc, m_background, 1.0f);

    const float width = kDesignWidth - tokens::profilePad * 2.0f;
    dc.PushClip(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight});
    dc.PushTransform(0.0f, -m_scroll.offset, 1.0f, Point{0.0f, 0.0f});

    float y = tokens::profilePad;
    const float contentLeft = tokens::profilePad;
    if (m_spec.hasLogo)
    {
      if (m_spec.logo && m_spec.logo->Width() > 0 && m_spec.logo->Height() > 0)
      {
        const float scale = std::min(tokens::profileLogoW / static_cast<float>(m_spec.logo->Width()),
                                     tokens::profileLogoH / static_cast<float>(m_spec.logo->Height()));
        const float w = static_cast<float>(m_spec.logo->Width()) * scale;
        const float h = static_cast<float>(m_spec.logo->Height()) * scale;
        const float x = (kDesignWidth - w) * 0.5f;
        const float ly = y + (tokens::profileLogoH - h) * 0.5f;
        dc.DrawBitmap(m_spec.logo, Rect{x, ly, w, h}, Rect{}, 1.0f);
      }
      y += tokens::profileLogoH;
    }
    else if (!m_spec.title.empty())
    {
      TextStyle title = Text(tokens::profileTitleSize, style::textTitle, style::weightBold,
                             HAlign::Center, VAlign::Top, Overflow::Clip);
      title.lineHeight = m_layout.titleHeight;
      dc.DrawText(m_spec.title, Rect{contentLeft, y, width, m_layout.titleHeight}, title);
      y += m_layout.titleHeight;
    }
    if (!m_spec.subtitle.empty())
    {
      TextStyle sub = Text(tokens::profileSubtitleSize, style::textTitle, 400.0f, HAlign::Center,
                           VAlign::Top, Overflow::Clip);
      sub.lineHeight = m_layout.subtitleHeight;
      dc.DrawText(m_spec.subtitle, Rect{contentLeft, y, width, m_layout.subtitleHeight}, sub);
      y += m_layout.subtitleHeight;
    }
    y += tokens::profileLogoGap;
    if (!m_layout.bodyLines.empty())
    {
      const TextStyle body = ProfileBodyStyle();
      float lineY = y;
      for (auto const& line : m_layout.bodyLines)
      {
        if (!line.empty())
          dc.DrawText(line, Rect{contentLeft, lineY, width, tokens::profileBodyLine}, body);
        lineY += tokens::profileBodyLine;
      }
    }
    dc.PopTransform();
    dc.PopClip();
  }

  // 自测/日志用一行状态。
  std::string StateText() const
  {
    if (!m_open) return "profile=closed";
    return "profile=open scroll=" + std::to_string(static_cast<int>(std::lround(m_scroll.offset))) +
           " max=" + std::to_string(static_cast<int>(std::lround(m_scroll.MaxOffset()))) +
           " content=" + std::to_string(static_cast<int>(std::lround(m_layout.contentHeight))) +
           " body=" + std::to_string(static_cast<int>(std::lround(m_layout.bodyHeight))) +
           " logo=" + (m_spec.hasLogo ? "1" : "0") +
           " subtitle=" + (m_spec.subtitle.empty() ? "0" : "1");
  }

private:
  static constexpr float kStep = kDesignHeight / 4.0f;  // NestedScrollView 一屏步长的量级（≈270）
  bool m_open = false;
  bool m_measured = false;
  bool m_remeasure = false;
  ProfileSpec m_spec;
  ProfileLayout m_layout;
  ScrollModel m_scroll;
  std::shared_ptr<IBitmap> m_background;
};

// ---------------- 简介预览（官方 ProfileView / view_profile.xml + profile_border_selector）----
//
// 结构（ProfileView.java）：外层 ProfileView 包住 view_profile.xml 的根 RelativeLayout
// （focusable、background=profile_border_selector、layout_marginStart=-16、padding 16）：
//   · 根宽 = 父宽 + 16（负 marginStart 撑宽）− marginEnd（只有人物页给了 104）；
//   · 内层 tv_content 28sp text_title、ellipsize=end，最多 maxLines 行；
//   · 聚焦态：整块 fill_fill_3 + 2dp border_border_1 描边 + 圆角 20，并做 Leanback 小档放大 1.06
//     （`ProfileView.q = C1865nb0(4)` → lb_focus_zoom_factor_xsmall = 105.999756%）。
// 因为根 marginStart=-16 + padding 16，常态下文字左缘 = 父布局左缘；高亮块左缘比文字左缘多 16。
struct ProfileViewMetrics
{
  Rect textBox{};   // 文字矩形（内容坐标，等价 tv_content 的绘制区）
  Rect focusBox{};  // 根 RelativeLayout（wrap_content 宽）：命中/高亮/放大中心都用它
};

// 文字样式（28sp text_title、行高 40.6，行数/省略号由调用方 SplitLines 决定）。
inline TextStyle ProfileTextStyle()
{
  TextStyle style = Text(tokens::profileTextSize, style::textTitle, 400.0f, HAlign::Left,
                         VAlign::Top, Overflow::Clip);
  style.lineHeight = tokens::profileLineHeight;
  return style;
}

// 内层 tv_content 的可用宽度：根 RelativeLayout wrap_content、marginStart -16、padding 16×2，
// 父宽 parentWidth、根 marginEnd endMargin 时 = parentWidth + 16 − endMargin − 32。
inline float ProfileTextWidth(float parentWidth, float endMargin)
{
  return std::max(0.0f, parentWidth - endMargin + (-tokens::profileRootInset) -
                            tokens::profilePadH * 2.0f);
}

// parentX / parentWidth：父容器（信息列）的内容区左上与宽度；endMargin：根 layout_marginEnd；
// y：ProfileView 根的顶（不含 marginTop，由调用方先加自己的间距）。
// 根宽是 wrap_content（最长一行文字 + 两侧 padding 16），所以高亮框跟随文字宽度，
// 不是整列宽（官方 view_profile.xml 内层 tv_content 也是 wrap_content）。
inline ProfileViewMetrics LayoutProfileView(TextMetrics& tm, float parentX, float y,
                                            float parentWidth, float endMargin,
                                            std::vector<std::wstring> const& lines)
{
  ProfileViewMetrics out;
  const float linesH = tokens::profileLineHeight * static_cast<float>(lines.size());
  float maxLineW = 0.0f;
  const TextStyle style = ProfileTextStyle();
  for (auto const& line : lines)
    maxLineW = std::max(maxLineW, tm.MeasureText(line, style).w);
  out.textBox = Rect{parentX, y + tokens::profilePadH,
                     ProfileTextWidth(parentWidth, endMargin), linesH};
  out.focusBox = Rect{parentX + tokens::profileRootInset, y, maxLineW + tokens::profilePadH * 2.0f,
                      linesH + tokens::profilePadH * 2.0f};
  return out;
}

// 按行绘制（高亮在文字之下先画）。focused 时按官方 profile_border_selector 画底与描边，
// 并按 ProfileView 的 Leanback 小档放大 1.06（FocusZoomScope；AddFocus 传 zoom = profileFocusZoom）。
inline void DrawProfileView(IDrawContext& dc, FocusManager& focus, std::string_view focusId,
                            ProfileViewMetrics const& metrics,
                            std::vector<std::wstring> const& lines)
{
  if (lines.empty()) return;
  const bool focused = focus.IsFocused(focusId);
  FocusZoomScope zoom(dc, focus, focusId, metrics.focusBox);
  if (focused)
  {
    // 高亮框画在文字盒外扩 16 上（= 根 RelativeLayout：marginStart -16 + padding 16）。
    const Rect highlight = Rect{metrics.textBox.x - tokens::profilePadH,
                                metrics.textBox.y - tokens::profilePadH,
                                metrics.textBox.w + tokens::profilePadH * 2.0f,
                                metrics.textBox.h + tokens::profilePadH * 2.0f};
    dc.FillRoundedRect(highlight, tokens::profileFocusRadius, style::fillFill3);
    dc.StrokeRoundedRect(highlight, tokens::profileFocusRadius, tokens::profileFocusStroke,
                         style::borderBorder1);
  }
  DrawLines(dc, lines, metrics.textBox, ProfileTextStyle(), tokens::profileLineHeight);
}

} // namespace ui::screens::detail
