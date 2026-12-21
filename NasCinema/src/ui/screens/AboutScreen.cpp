// SPDX-License-Identifier: AGPL-3.0-or-later
// 关于（issue #81 重排）：标题「关于」左上 48sp（同账号管理页）+ 居中 logo/版本/说明 +
// 「隐私政策」胶囊 + 右下角手柄提示条。
//
// 官方这一页有「用户协议」「隐私政策」两个按钮（点了 WebView 打开飞牛官网）。本应用不移植
// 飞牛官方协议（既无权转发也不能代官方承诺），改为打开本站自己的隐私政策：
// 应用内原生页 `privacy`（PrivacyScreen，与官网中文隐私政策同源），不嵌网页、不跳浏览器。
// 官方默认焦点落隐私政策按钮，这里沿用（InitialFocusId = about-privacy）。
#include "ui/framework/Focus.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AssetView.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"

#include <string>

namespace ui::screens
{
namespace
{

constexpr float kTitleX = 96.0f;
constexpr float kTitleTop = 92.0f;
constexpr float kTitleH = 64.0f;
// logo 可见内容居中：logo.png 是 1024×170，右侧 x>732 全透明（可见 733×170）；
// 按可见内容比例摆 414×96 的盒子，中心落在 x=960（与 1.5.4 启动校验屏同一算法）。
constexpr int kLogoPixelW = 1024;
constexpr int kLogoPixelH = 170;
constexpr int kLogoVisibleW = 733;
constexpr float kLogoW = 414.0f;
constexpr float kLogoH = 96.0f;
constexpr float kLogoTop = 206.0f;
constexpr float kVersionTop = 334.0f;
constexpr float kVersionH = 40.0f;
constexpr float kDescTop = 396.0f;
constexpr float kDescW = 1100.0f;
constexpr float kDescH = 220.0f;
constexpr float kPrivacyTop = 640.0f;
constexpr float kPrivacyW = 320.0f;
constexpr float kPrivacyH = 80.0f;

// 手柄提示条（同账号管理页：右缘 1824、底边 1000；40 徽标 / 26sp 常规字重）。
constexpr float kHintBadge = 40.0f;
constexpr float kHintBadgeGap = 12.0f;
constexpr float kHintItemGap = 40.0f;
constexpr float kHintRowH = 48.0f;
constexpr float kHintRight = 1824.0f;
constexpr float kHintBottom = 1000.0f;

class AboutScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "about"; }
  char const* DebugName() const override { return "关于"; }
  std::string_view InitialFocusId() const override { return "about-privacy"; }

  void OnEnter(ScreenContext&, ScreenParams const&) override {}
  void OnLeave(ScreenContext&) override {}

  void Layout(ScreenContext&, TextMetrics&, Size) override
  {
    m_logoRect = Rect{(kDesignWidth - kLogoW) * 0.5f, kLogoTop, kLogoW, kLogoH};
    m_privacyRect = Rect{(kDesignWidth - kPrivacyW) * 0.5f, kPrivacyTop, kPrivacyW, kPrivacyH};
    Host().Focus().Add("about-privacy", m_privacyRect, true,
                       [this]() { Host().Nav().Push("privacy"); }, {}, -1.0f);
  }

  void Render(ScreenContext& ctx, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent1);

    TextStyle title = Text(48.0f, color::textProse, style::weightRegular);
    dc.DrawText(L"关于", Rect{kTitleX, kTitleTop, 400.0f, kTitleH}, title);

    auto logo = Asset(Host().Context(), kAssetLogo);
    if (logo && logo->Width() > 0 && logo->Height() > 0)
    {
      Rect src{};
      if (logo->Width() == kLogoPixelW && logo->Height() == kLogoPixelH)
        src = Rect{0.0f, 0.0f, static_cast<float>(kLogoVisibleW), static_cast<float>(kLogoPixelH)};
      dc.DrawBitmap(logo, m_logoRect, src);
    }
    else
    {
      TextStyle logoText = Text(56.0f, style::textTitle, style::weightBold, HAlign::Center,
                                VAlign::Middle);
      dc.DrawText(L"NAS 影院", Rect{0.0f, kLogoTop, kDesignWidth, kLogoH}, logoText);
    }

    TextStyle version = Text(28.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top);
    dc.DrawText(VersionText(ctx), Rect{0.0f, kVersionTop, kDesignWidth, kVersionH}, version);

    TextStyle body = Text(28.0f, color::textProse, 400.0f, HAlign::Center, VAlign::Top,
                          Overflow::Wrap);
    body.lineSpacing = 1.6f;
    dc.DrawText(L"NAS 影院 是适配飞牛媒体服务器（fnOS）的 Xbox 大屏应用，由社区开发与维护，"
                L"与飞牛官方无隶属关系。应用本身不含任何影视内容，播放内容均来自用户自己的"
                L"飞牛 fnOS 服务器。",
                Rect{(kDesignWidth - kDescW) * 0.5f, kDescTop, kDescW, kDescH}, body);

    // 隐私政策：官方默认焦点即落这里；常态胶囊 + 聚焦白底黑字（与 1.5.4 启动校验屏同款）。
    DrawPill(dc, m_privacyRect, L"隐私政策", Host().Focus().IsFocused("about-privacy"), false,
             32.0f);

    DrawHintBar(dc, ctx);
  }

  std::string DebugState() const override { return "about"; }

private:
  // 桌面自测拿不到包信息时只写「版本」，不显示假版本号。
  static std::wstring VersionText(ScreenContext& ctx)
  {
    const std::string v = ctx.services.AppVersion();
    if (v.empty()) return L"版本";
    std::wstring w(v.begin(), v.end());
    return L"版本 v" + w;
  }

  void DrawHintBar(IDrawContext& dc, ScreenContext& ctx)
  {
    struct Item
    {
      std::string asset;
      wchar_t const* glyph;
      Color fill;
      std::wstring_view label;
      float labelW = 0.0f;
    };
    TextStyle labelStyle = Text(26.0f, style::textDesc, style::weightRegular, HAlign::Left,
                                VAlign::Middle, Overflow::Clip);
    Item items[] = {
        {kAssetGamepadA, L"A", Color::FromBytes(0x10, 0x7C, 0x10), L"打开", 0.0f},
        {kAssetGamepadB, L"B", Color::FromBytes(0xE8, 0x11, 0x23), L"返回", 0.0f},
    };
    float totalW = 0.0f;
    for (Item& item : items)
    {
      item.labelW = dc.MeasureText(item.label, labelStyle).w;
      totalW += kHintBadge + kHintBadgeGap + item.labelW;
    }
    totalW += kHintItemGap * (static_cast<float>(sizeof(items) / sizeof(items[0])) - 1.0f);
    const float rowY = kHintBottom - kHintRowH;
    const float badgeY = rowY + (kHintRowH - kHintBadge) * 0.5f;
    float x = kHintRight - totalW;
    for (Item const& item : items)
    {
      const Rect badge{x, badgeY, kHintBadge, kHintBadge};
      const Rect text{x + kHintBadge + kHintBadgeGap, rowY, item.labelW, kHintRowH};
      auto bitmap = Asset(ctx, item.asset);
      if (bitmap)
      {
        dc.DrawBitmap(bitmap, badge, Rect{}, 1.0f);
      }
      else
      {
        // 徽标资源缺失（自测替身/裁剪包）：彩色圆 + 白色字母，保证提示条仍可读。
        dc.FillRoundedRect(badge, 20.0f, item.fill);
        TextStyle glyph = Text(26.0f, style::textTitle, style::weightBold, HAlign::Center,
                               VAlign::Middle);
        dc.DrawText(item.glyph, badge, glyph);
      }
      dc.DrawText(item.label, text, labelStyle);
      x = text.Right() + kHintItemGap;
    }
  }

  Rect m_logoRect{};
  Rect m_privacyRect{};
};

UI_REGISTER_SCREEN("about", AboutScreen, false);

} // namespace
} // namespace ui::screens
