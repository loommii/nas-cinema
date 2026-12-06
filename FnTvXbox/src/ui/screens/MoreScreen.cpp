// SPDX-License-Identifier: AGPL-3.0-or-later
// 更多（官方 MoreActivity + activity_more_layout.xml）：
// 标题「更多」+ 一行 3 张卡（设置/版本更新/关于飞牛XBOX）+ 底部版本行。
//
// 官方是 4 张卡一行 + 关于卡另起一行，其中「意见反馈」「帮助中心」指向的是飞牛官方的微信群、
// 公众号与 help.fnnas.com —— 第三方客户端没有这些渠道，两屏已删除，剩下的三张卡并成一行并整体
// 水平居中（(1920 − 3×348 − 2×100) / 2 = 338）。
//
// 几何量按官方模拟器（1600×900）uiautomator 边界 ×1.2 换算成设计 px（1dp = 1 设计 px）：
// 标题字形 [114,95]、卡片行 y=191、卡 348×340、卡间距 100、版本行 y=990。
// 文字矩形顶比官方字形顶高几个像素（本框架按矩形顶排字，偏移见各常量处的注释）。
// 卡片背景就是 `bg_border_32`：无填充，常态 2dp `border_border_1`、聚焦 4dp 白描边、圆角 24，
// 所以这里 ringRadius = -1（屏自己画描边），与添加服务器页的协议开关同一套令牌。
// 图标 90sp、标题 32sp、版本状态 20sp、图标+标题纵向居中。
//
// 官方 5 张卡在聚焦时放大到 106%（MoreActivity 的 `C1865nb0(4)`）：档位传给
// `FocusManager::Add(..., zoom)`，绘制用 `FocusZoomScope` 包住。三张卡沿用同一档位。
//
// 官方版本状态来自 AppUpgrade（查官方 APK 的更新接口）；本项目是第三方客户端、没有该接口，
// 卡片副标题如实写「未实现」，激活时在底部提示同样的结论，不假装「已是最新版本」。
//
// 底部版本行显示清单里的真实版本号（`IUiServices::AppVersion`，运行时读包清单），不写死。
#include "ui/framework/Focus.h"
#include "ui/framework/FocusZoom.h"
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

constexpr float kCardW = 348.0f;
constexpr float kCardH = 340.0f;
constexpr float kCardGap = 100.0f;
// 三张卡一行居中：官方 4 张卡时左边距 114，减掉两张后按 (1920 − 3×348 − 2×100) / 2 = 338 居中。
constexpr float kLeft = (kDesignWidth - 3.0f * kCardW - 2.0f * kCardGap) * 0.5f;
constexpr float kRowTop = 191.0f;
constexpr float kIconSize = 90.0f;

class MoreScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "more"; }
  char const* DebugName() const override { return "更多"; }
  std::string_view InitialFocusId() const override { return "more-settings"; }

  void OnEnter(ScreenContext&, ScreenParams const&) override
  {
    m_status.clear();
    m_statusSeconds = 0.0;
  }
  void OnLeave(ScreenContext&) override {}

  void Frame(ScreenContext&, double dtSeconds) override
  {
    if (m_status.empty()) return;
    m_statusSeconds += dtSeconds;
    if (m_statusSeconds > 3.0) m_status.clear();
  }

  void Layout(ScreenContext&, TextMetrics&, Size) override
  {
    for (int i = 0; i < 3; ++i)
      m_cards[i] = Rect{kLeft + static_cast<float>(i) * (kCardW + kCardGap), kRowTop, kCardW,
                        kCardH};

    AddCard("more-settings", m_cards[0], [this]() { Host().Nav().Push("settings"); });
    AddCard("more-update", m_cards[1], [this]() {
      m_status = L"版本更新：第三方客户端没有官方更新接口";
      m_statusSeconds = 0.0;
    });
    AddCard("more-about", m_cards[2], [this]() { Host().Nav().Push("about"); });
  }

  void Render(ScreenContext& ctx, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight}, style::bgContent1);

    TextStyle title = Text(48.0f, color::textProse, style::weightBold);
    dc.DrawText(L"更多", Rect{114.0f, 87.0f, 400.0f, 71.0f}, title);

    DrawCard(dc, m_cards[0], "more-settings", kIconSettingFill, L"设置", L"");
    DrawCard(dc, m_cards[1], "more-update", kIconRocketFill, L"版本更新",
             L"未实现（无更新接口）");
    DrawAboutCard(dc, ctx);

    TextStyle version = Text(26.0f, style::textTips, 400.0f, HAlign::Center, VAlign::Top);
    if (m_status.empty())
    {
      dc.DrawText(VersionLine(ctx), Rect{0.0f, 990.0f, kDesignWidth, 40.0f}, version);
    }
    else
    {
      TextStyle status = Text(26.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top);
      dc.DrawText(m_status, Rect{0.0f, 990.0f, kDesignWidth, 40.0f}, status);
    }
  }

  std::string DebugState() const override
  {
    return "status=" + std::to_string(m_status.empty() ? 0 : 1);
  }

private:
  // 空版本号（桌面自测拿不到 Package）时退回不带版本号的文案，不显示假版本。
  static std::wstring VersionLine(ScreenContext& ctx)
  {
    const std::string v = ctx.services.AppVersion();
    if (v.empty()) return L"飞牛XBOX · 第三方客户端";
    std::wstring w(v.begin(), v.end());
    return L"飞牛XBOX · 第三方客户端 v" + w;
  }

  void AddCard(std::string const& id, Rect rect, std::function<void()> activate)
  {
    // 三张卡是一行（左右走位 + 行末不环绕）。
    Host().Focus().Add(id, rect, true, std::move(activate), {}, -1.0f, "more-cards", false,
                       style::focusZoomXSmall);
  }

  // 官方卡片：图标 90 + 33 间距 + 标题 48 的竖向 packed chain，整组在 340 高里居中；
  // 有副标题时副标题再往下 8（20sp）。
  void DrawCard(IDrawContext& dc, Rect const& rect, std::string const& id, wchar_t const* icon,
                std::wstring_view label, std::wstring_view status)
  {
    FocusZoomScope zoom(dc, Host().Focus(), id, rect);
    DrawFrame(dc, rect, Host().Focus().IsFocused(id));
    IconStyle iconStyle;
    iconStyle.size = kIconSize;
    iconStyle.color = style::textDesc;
    // +7.5：官方 IconView 是 gravity=center + includeFontPadding=false，字形几何居中；
    // 本框架 DrawIcon 按行高居中（行高约 1.4 em），字形整体偏上约 8% 字号，这里按实测补回。
    dc.DrawIcon(icon, Rect{rect.x + (rect.w - kIconSize) * 0.5f, rect.y + 92.0f, kIconSize,
                           kIconSize},
                iconStyle);
    TextStyle text = Text(32.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Top);
    dc.DrawText(label, Rect{rect.x, rect.y + 212.2f, rect.w, 48.0f}, text);
    if (!status.empty())
    {
      TextStyle sub = Text(20.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top);
      dc.DrawText(status, Rect{rect.x, rect.y + 267.2f, rect.w, 30.0f}, sub);
    }
  }

  // 图标与另两张卡同尺寸（90）、同基线（+92）：这是彩色方图，比官方的 75dp 剪影大一圈，
  // 尺寸不统一会显得小。资源来由见 ScreenStyle.h 的 kAssetMoreAboutIcon。
  void DrawAboutCard(IDrawContext& dc, ScreenContext& ctx)
  {
    Rect const& rect = m_cards[2];
    FocusZoomScope zoom(dc, Host().Focus(), "more-about", rect);
    DrawFrame(dc, rect, Host().Focus().IsFocused("more-about"));
    auto icon = Asset(ctx, kAssetMoreAboutIcon);
    const Rect iconRect{rect.x + (rect.w - kIconSize) * 0.5f, rect.y + 92.0f, kIconSize,
                        kIconSize};
    if (icon)
    {
      DrawAssetFit(dc, icon, iconRect);
    }
    else
    {
      IconStyle fallback;
      fallback.size = kIconSize;
      fallback.color = style::textDesc;
      dc.DrawIcon(kIconAbout, iconRect, fallback);
    }
    TextStyle text = Text(32.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Top);
    dc.DrawText(L"关于飞牛XBOX", Rect{rect.x, rect.y + 212.2f, rect.w, 48.0f}, text);
  }

  void DrawFrame(IDrawContext& dc, Rect const& rect, bool focused)
  {
    dc.StrokeRoundedRect(rect, 24.0f, focused ? 4.0f : 2.0f,
                         focused ? style::borderBorder4 : style::borderBorder1);
  }

  Rect m_cards[3]{};
  std::wstring m_status;
  double m_statusSeconds = 0.0;
};

UI_REGISTER_SCREEN("more", MoreScreen, false);

} // namespace
} // namespace ui::screens
