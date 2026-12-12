// SPDX-License-Identifier: AGPL-3.0-or-later
// 播放器的三个「整页/浮条」状态页：错误页、播完页、续播提示条。
//
// 独立成文件（与 PlaybackSessionReporter / SeekAccumulator 同一理由）：这三块的几何与文案
// 来自官方布局 XML（`dialog_player_error.xml` / `dialog_play_end.xml` / `view_play_record.xml`），
// 属于要么一比一、要么明显看得出不一样的规格。把它们从 PlayerScreen 的输入/上报逻辑里
// 拆出来，屏里只留「什么时候显示」。
//
// 三个部件都不注册焦点、不接输入：焦点与按键归 PlayerScreen（错误页的「重试/退出」、
// 结束页的三个按钮、续播条的「从头开始/关闭」都由屏注册，见 PlayerScreen::Layout）。
#pragma once

#include "ui/contracts/IDrawContext.h"
#include "ui/contracts/UiTypes.h"
#include "ui/framework/Style.h"
#include "ui/screens/ScreenUtil.h"

#include <cstdio>
#include <memory>
#include <string>

namespace ui::screens
{

namespace playeroverlay
{
// 官方 `dialog_player_error.xml` 的整页错误态：
//   `bg_content_1` #FF15171A 铺满 + 280dp 图标（ic_player_error2）+ 32sp `text_prose` 文案
//   + 80dp 高、minWidth 184、圆角 16 的胶囊按钮（`btn_default_dim` 常态 / `btn_focus` 聚焦）。
inline constexpr float kErrorIconSize = 280.0f;
inline constexpr float kErrorMsgTop = 40.0f;
inline constexpr float kErrorButtonTop = 80.0f;
inline constexpr float kErrorButtonH = 80.0f;
inline constexpr float kErrorButtonMinW = 184.0f;
inline constexpr float kErrorButtonPadH = 60.0f;

// 官方 `dialog_play_end.xml`：`bg_mask_1` #CC000000 整页压暗 + 48sp 标题 + 490×280 封面
// （圆角 16、2dp 白边）+ 28sp bold 名称 + 24sp 时长 + 三个 80 高胶囊。
inline constexpr float kEndCoverW = 490.0f;
inline constexpr float kEndCoverH = 280.0f;
inline constexpr float kEndTitleSp = 48.0f;

// 官方 `view_play_record.xml`（续播提示条）：28sp 文案 + 两个 64 高胶囊（「从头开始」「关闭 5s」），
// 胶囊底色 `btn_default` #B2525459、圆角 62。
inline constexpr float kResumeBarH = 64.0f;

// 时长文案照官方 `C2638wb0.b(int seconds)`：
//   <60「N 秒」、==60「1 分钟」、<3600「N 分钟 M 秒」/「N 分钟」、==3600「60 分钟」、
//   否则「N 小时 M 分钟」/「N 小时」。空串表示不知道时长（不画这一行）。
inline std::wstring FmtDuration(int seconds)
{
  if (seconds <= 0) return {};
  wchar_t buf[64] = {};
  if (seconds < 60)
  {
    swprintf_s(buf, L"%d 秒", seconds);
    return buf;
  }
  if (seconds == 60)
  {
    swprintf_s(buf, L"1 分钟");
    return buf;
  }
  if (seconds < 3600)
  {
    const int m = seconds / 60;
    const int s = seconds % 60;
    if (s > 0) swprintf_s(buf, L"%d 分钟 %d 秒", m, s);
    else swprintf_s(buf, L"%d 分钟", m);
    return buf;
  }
  if (seconds == 3600)
  {
    swprintf_s(buf, L"60 分钟");
    return buf;
  }
  const int h = seconds / 3600;
  const int m = (seconds % 3600) / 60;
  if (m == 0) swprintf_s(buf, L"%d 小时", h);
  else swprintf_s(buf, L"%d 小时 %d 分钟", h, m);
  return buf;
}

// 错误页：整页不透明底 + 图标 + 文案。按钮由屏注册焦点后自绘（DrawPill）。
// icon 为空（资源缺失）时只画文案，不画占位方块。
inline void DrawErrorPage(IDrawContext& dc, std::shared_ptr<IBitmap> const& icon,
                          std::wstring_view message)
{
  dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight},
              Color::FromBytes(0x15, 0x17, 0x1A));
  // 官方是「图标 + 40gap + 文案」的竖直链并整体居中：文案块在 y 480 附近。
  const float iconY = 300.0f;
  const float msgY = iconY + kErrorIconSize + kErrorMsgTop;
  if (icon)
  {
    dc.DrawBitmap(icon,
                  Rect{(kDesignWidth - kErrorIconSize) * 0.5f, iconY, kErrorIconSize,
                       kErrorIconSize},
                  Rect{});
  }
  TextStyle msg = Text(32.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top,
                       Overflow::Wrap);
  dc.DrawText(message,
              Rect{420.0f, msgY, kDesignWidth - 840.0f, 200.0f},
              msg);
}

// 播完页：整页 `bg_mask_1` 压暗 + 标题 + 封面 + 名称 + 时长。按钮由屏负责。
// 结束页的竖直链（官方 ConstraintLayout 的 packed chain，自上而下）：
//   标题(48sp, 64) → 36 → 封面(490×280) → 16 → 名称(28sp, 48) → 16 → 时长(24sp, 40) → 60 → 按钮(80)
// 成品总高 640，在 1080 里居中（顶 = 220）；`EndButtonsTop()` 给屏注册焦点用同一份常量。
inline constexpr float kEndTitleH = 64.0f;
inline constexpr float kEndTitleToCover = 36.0f;
inline constexpr float kEndCoverToName = 16.0f;
inline constexpr float kEndNameH = 48.0f;
inline constexpr float kEndNameToTime = 16.0f;
inline constexpr float kEndTimeH = 40.0f;
inline constexpr float kEndTimeToButtons = 60.0f;
inline constexpr float kEndStackH = kEndTitleH + kEndTitleToCover + kEndCoverH +
                                     kEndCoverToName + kEndNameH + kEndNameToTime + kEndTimeH +
                                     kEndTimeToButtons + 80.0f;
inline constexpr float kEndStackTop = (1080.0f - kEndStackH) * 0.5f;
inline constexpr float EndButtonsTop() { return kEndStackTop + kEndStackH - 80.0f; }

inline void DrawEndPage(IDrawContext& dc, std::shared_ptr<IBitmap> const& cover,
                        bool hasNext, std::wstring_view name, int durationSec)
{
  dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight},
              Color::FromBytes(0x00, 0x00, 0x00, 0xCC));
  float y = kEndStackTop;
  TextStyle title = Text(kEndTitleSp, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
  dc.DrawText(hasNext ? L"下个视频" : L"播放结束", Rect{0, y, kDesignWidth, kEndTitleH}, title);
  y += kEndTitleH + kEndTitleToCover;

  const Rect coverRect{(kDesignWidth - kEndCoverW) * 0.5f, y, kEndCoverW, kEndCoverH};
  if (cover)
  {
    dc.PushClipRounded(coverRect, 16.0f);
    dc.DrawBitmap(cover, coverRect, Rect{});
    dc.PopClip();
  }
  else
  {
    dc.FillRoundedRect(coverRect, 16.0f, style::bgPlaceholder);
  }
  dc.StrokeRoundedRect(coverRect, 16.0f, 2.0f, style::textTitle);
  y = coverRect.Bottom() + kEndCoverToName;

  TextStyle nameStyle = Text(28.0f, style::textDesc, style::weightBold, HAlign::Center,
                             VAlign::Middle);
  dc.DrawText(name, Rect{200.0f, y, kDesignWidth - 400.0f, kEndNameH}, nameStyle);
  y += kEndNameH + kEndNameToTime;

  const std::wstring time = FmtDuration(durationSec);
  if (!time.empty())
  {
    TextStyle timeStyle = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
    dc.DrawText(time, Rect{200.0f, y, kDesignWidth - 400.0f, kEndTimeH}, timeStyle);
  }
}

} // namespace playeroverlay

} // namespace ui::screens
