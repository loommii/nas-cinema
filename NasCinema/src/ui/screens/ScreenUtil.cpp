// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/screens/ScreenUtil.h"

#include "ui/contracts/UiHost.h"
#include "ui/framework/Style.h"

#include <windows.h>
#ifdef DrawText
#undef DrawText
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ui::screens
{

std::wstring Wide(std::string const& utf8)
{
  if (utf8.empty()) return {};
  const int length = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                         nullptr, 0);
  if (length <= 0) return {};
  std::wstring out(static_cast<size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), length);
  return out;
}

std::string Narrow(std::wstring const& text)
{
  if (text.empty()) return {};
  const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
  if (length <= 0) return {};
  std::string out(static_cast<size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), length,
                      nullptr, nullptr);
  return out;
}

std::wstring FmtTime(int64_t ms)
{
  if (ms < 0) ms = 0;
  const int64_t totalSeconds = ms / 1000;
  const int hours = static_cast<int>(totalSeconds / 3600);
  const int minutes = static_cast<int>((totalSeconds / 60) % 60);
  const int seconds = static_cast<int>(totalSeconds % 60);
  wchar_t buffer[32] = {};
  if (hours > 0)
    swprintf_s(buffer, L"%d:%02d:%02d", hours, minutes, seconds);
  else
    swprintf_s(buffer, L"%02d:%02d", minutes, seconds);
  return buffer;
}

std::wstring FmtDuration(int seconds)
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

std::wstring FmtScore(double score)
{
  if (!std::isfinite(score) || score <= 0.0) return {};
  wchar_t buffer[32] = {};
  swprintf_s(buffer, L"%.1f", score);
  return buffer;
}

bool ReadBoolPref(ui::ScreenContext& ctx, char const* key, bool fallback)
{
  std::string value;
  if (!ctx.services.Storage().GetString(key, value)) return fallback;
  return value != "0";
}

TextStyle Text(float size, Color textColor, float weight, HAlign hAlign, VAlign vAlign,
               Overflow overflow)
{
  TextStyle style;
  style.size = size;
  style.weight = weight;
  style.color = textColor;
  style.hAlign = hAlign;
  style.vAlign = vAlign;
  style.overflow = overflow;
  return style;
}

Rect CoverSrc(std::shared_ptr<IBitmap> const& bitmap, Rect const& dst)
{
  if (!bitmap || bitmap->Width() <= 0 || bitmap->Height() <= 0 || dst.IsEmpty()) return Rect{};
  const float bw = static_cast<float>(bitmap->Width());
  const float bh = static_cast<float>(bitmap->Height());
  const float dstAspect = dst.w / dst.h;
  const float srcAspect = bw / bh;
  if (dstAspect > srcAspect)
  {
    const float srcH = bw / dstAspect;
    return Rect{0.0f, (bh - srcH) * 0.5f, bw, srcH};
  }
  const float srcW = bh * dstAspect;
  return Rect{(bw - srcW) * 0.5f, 0.0f, srcW, bh};
}

void DrawCover(IDrawContext& dc, std::shared_ptr<IBitmap> const& bitmap, Rect const& dst,
               float radius, Color placeholder, float opacity)
{
  if (dst.IsEmpty()) return;
  if (!bitmap)
  {
    dc.FillRoundedRect(dst, radius, placeholder);
    return;
  }
  dc.PushClipRounded(dst, radius);
  const Rect src = CoverSrc(bitmap, dst);
  dc.DrawBitmap(bitmap, dst, src, opacity);
  dc.PopClip();
}

void DrawPill(IDrawContext& dc, Rect const& r, std::wstring_view caption, bool focused,
              bool selected, float fontSize)
{
  const bool light = focused || selected;
  const Color background = light ? style::bgTabFocus : style::bgTabDefault;
  const Color textColor = light ? style::textTitleFix : style::textDesc;
  dc.FillRoundedRect(r, style::radiusPill, background);
  TextStyle text = Text(fontSize, textColor, style::weightSemiBold, HAlign::Center,
                        VAlign::Middle);
  dc.DrawText(caption, r, text);
}

void DrawStateMessage(IDrawContext& dc, Rect const& area, std::wstring_view message,
                      std::wstring_view detail, bool error)
{
  TextStyle title = Text(32.0f, error ? Color::FromBytes(0xFF, 0xBF, 0x00, 0x23) : style::textDesc,
                         style::weightBold, HAlign::Center, VAlign::Middle);
  dc.DrawText(message, Rect{area.x, area.y + area.h * 0.5f - 60.0f, area.w, 48.0f}, title);
  if (!detail.empty())
  {
    TextStyle sub = Text(26.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top);
    dc.DrawText(detail, Rect{area.x, area.y + area.h * 0.5f + 4.0f, area.w, 80.0f}, sub);
  }
}

} // namespace ui::screens
