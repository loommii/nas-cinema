// SPDX-License-Identifier: AGPL-3.0-or-later
// 关于（C# AboutPage）：返回按钮 + 标题 + logo + 版本号 + 说明。
//
// 官方这一页有「用户协议」「隐私政策」两个按钮（点了弹 Dialog）。第三方客户端不移植：
// 那两份协议是飞牛官方的，我们既无权转发，也不能代表官方作出承诺；本项目自己的授权与
// 数据说明在仓库 LICENSE 与 README 里，不重复搬到应用内。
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

class AboutScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "about"; }
  char const* DebugName() const override { return "关于"; }
  std::string_view InitialFocusId() const override { return "about-back"; }

  void OnEnter(ScreenContext&, ScreenParams const&) override {}
  void OnLeave(ScreenContext&) override {}

  void Layout(ScreenContext&, TextMetrics&, Size) override
  {
    m_backRect = Rect{560.0f, 96.0f, 60.0f, 60.0f};
    Host().Focus().Add("about-back", m_backRect, true, [this]() { Host().Nav().Pop(); }, {}, 30.0f);
  }

  void Render(ScreenContext& ctx, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent1);

    const bool backFocused = Host().Focus().IsFocused("about-back");
    dc.FillRoundedRect(m_backRect, 30.0f,
                       backFocused ? style::bgTabFocus : style::fillFill2);
    TextStyle back = Text(34.0f, backFocused ? style::textTitleFix : style::textTitle, 400.0f,
                          HAlign::Center, VAlign::Middle);
    dc.DrawText(L"‹", m_backRect, back);

    TextStyle title = Text(48.0f, style::textTitle, style::weightBold);
    dc.DrawText(L"关于", Rect{660.0f, 96.0f, 400.0f, 60.0f}, title);
    auto logo = Asset(Host().Context(), kAssetLogo);
    if (!DrawAssetFit(dc, logo, Rect{560.0f, 196.0f, 540.0f, 120.0f}))
    {
      TextStyle logoText = Text(56.0f, style::textTitle, style::weightBold);
      dc.DrawText(L"飞牛XBOX", Rect{560.0f, 196.0f, 800.0f, 120.0f}, logoText);
    }

    TextStyle version = Text(28.0f, style::textDesc);
    dc.DrawText(VersionText(ctx), Rect{560.0f, 336.0f, 1100.0f, 40.0f}, version);

    TextStyle body = Text(28.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Top,
                          Overflow::Wrap);
    body.lineSpacing = 1.6f;
    dc.DrawText(L"飞牛XBOX 是基于飞牛影视（fnOS）的第三方 Xbox 客户端，由社区开发与维护，"
                L"与飞牛官方无隶属关系。应用本身不含任何影视内容，播放内容均来自用户自己的"
                L"飞牛 fnOS 服务器。",
                Rect{560.0f, 400.0f, 1100.0f, 220.0f}, body);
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

  Rect m_backRect{};
};

UI_REGISTER_SCREEN("about", AboutScreen, false);

} // namespace
} // namespace ui::screens
