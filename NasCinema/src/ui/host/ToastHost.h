// SPDX-License-Identifier: AGPL-3.0-or-later
// 窗口级轻提示。样式与官方 APK 的 Toaster/C0156Fr 一致：
//   36sp #EEFFFFFF、最小高 80、左右内边距 32、圆角 10、底色 #FF525459、
//   屏幕居中、单条替换（不排队）、LENGTH_SHORT 约 2 秒。
// 放在 host 而不是各屏：返回上一屏时提示仍在，且不会和屏内错误文案抢生命周期。
#pragma once

#include "ui/contracts/IDrawContext.h"

#include <algorithm>
#include <string>
#include <utility>

namespace ui
{

class ToastHost
{
public:
  void Show(std::wstring text)
  {
    if (text.empty()) return;
    m_text = std::move(text);
    m_remainingSeconds = kShowSeconds;
  }

  void Tick(double dtSeconds)
  {
    if (m_remainingSeconds <= 0.0) return;
    m_remainingSeconds -= dtSeconds;
    if (m_remainingSeconds <= 0.0)
    {
      m_remainingSeconds = 0.0;
      m_text.clear();
    }
  }

  void Draw(IDrawContext& dc) const
  {
    if (m_text.empty() || m_remainingSeconds <= 0.0) return;

    TextStyle style;
    style.size = kTextSize;
    style.color = Color::FromBytes(0xFF, 0xFF, 0xFF, 0xEE);
    style.hAlign = HAlign::Center;
    style.vAlign = VAlign::Middle;
    style.overflow = Overflow::Ellipsis;

    const Size measured = dc.MeasureText(m_text, style);
    const float width = std::min(kMaxWidth, measured.w + 2.0f * kPadX);
    const float height = std::max(kMinHeight, measured.h + 2.0f * kPadY);
    const Rect box{(kDesignWidth - width) * 0.5f, (kDesignHeight - height) * 0.5f, width, height};
    dc.FillRoundedRect(box, kRadius, Color::FromBytes(0x52, 0x54, 0x59, 0xFF));
    dc.DrawText(m_text, box, style);
  }

  bool Visible() const { return !m_text.empty() && m_remainingSeconds > 0.0; }
  std::wstring const& Text() const { return m_text; }
  double RemainingSeconds() const { return m_remainingSeconds; }

  void Clear()
  {
    m_text.clear();
    m_remainingSeconds = 0.0;
  }

private:
  static constexpr float kTextSize = 36.0f;
  static constexpr float kMinHeight = 80.0f;
  static constexpr float kPadX = 32.0f;
  static constexpr float kPadY = 14.0f;
  static constexpr float kRadius = 10.0f;
  static constexpr float kMaxWidth = 1000.0f;
  static constexpr double kShowSeconds = 2.0;

  std::wstring m_text;
  double m_remainingSeconds = 0.0;
};

} // namespace ui
