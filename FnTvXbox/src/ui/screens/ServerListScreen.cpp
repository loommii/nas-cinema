// SPDX-License-Identifier: AGPL-3.0-or-later
// 选择影视服务器（C# ServerListPage + ServerDiscovery）。
// 布局照 ServerListPage.xaml：logo 96/60、标题 96/195 40sp、网格 96/285、卡 320×440、间距 60×50。
#include "ui/framework/Focus.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AssetView.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"

#include "Log.h"

#include <algorithm>
#include <string>
#include <vector>

namespace ui::screens
{
namespace
{

struct ServerItem
{
  std::string host;
  std::string name;
  Rect rect;
  std::string focusId;
};

class ServerListScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "server-list"; }
  char const* DebugName() const override { return "选择服务器"; }
  std::string_view InitialFocusId() const override { return m_initialFocus; }

  void OnEnter(ScreenContext& ctx, ScreenParams const&) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_discoveryDone = false;
    m_searchSeconds = 0.0;
    m_servers.clear();

    for (auto const& entry : ctx.servers.List())
    {
      AddServer(entry.host, entry.name);
    }

    // 当前会话的 host 也要列出来（第一次进这个页时它可能还不在 ServerBook 里）。
    if (!ctx.session.Host().empty()) AddServer(ctx.session.Host(), ctx.session.User());

    m_initialFocus = m_servers.empty() ? "srv-add" : m_servers.front().focusId;

    auto token = m_token;
    unsigned const epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.services.Discovery().DiscoverAsync(4000, [this, queue, token, epoch](std::vector<DiscoveredServer> found) {
      queue->Post(0, [this, token, epoch, found = std::move(found)]() {
        if (!token->alive || epoch != m_epoch) return;
        for (auto const& server : found)
        {
          if (server.host.empty()) continue;
          AddServer(server.host, server.name);
        }
        m_discoveryDone = true;
        FnTv::Log("UI 登录：mDNS 返回 %zu 台（合并后 %zu）", found.size(), m_servers.size());
        if (!m_servers.empty() && m_initialFocus == "srv-add")
          m_initialFocus = m_servers.front().focusId;
      });
    });

    FnTv::Log("UI 登录：进入服务器列表（历史 %zu 台），开始 mDNS 扫描", m_servers.size());
  }

  void OnLeave(ScreenContext& ctx) override
  {
    (void)ctx;
    if (m_token) m_token->alive = false;
    ++m_epoch;
  }

  void Frame(ScreenContext& ctx, double dtSeconds) override
  {
    (void)ctx;
    m_searchSeconds += dtSeconds;
    // ServerAdd 成功会写 Pending 并 Pop；回到本屏后由这里再退一层回登录屏。
    if (Pending().valid)
    {
      Host().Nav().Pop();
      return;
    }
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    (void)tm;
    m_layout.clear();
    const float cardW = 320.0f;
    const float cardH = 440.0f;
    const float gapX = 60.0f;
    const float gapY = 50.0f;
    const float originX = 96.0f;
    const float originY = 285.0f;
    const int columns = 4;

    for (size_t i = 0; i < m_servers.size(); ++i)
    {
      const int index = static_cast<int>(i);
      Rect rect{originX + static_cast<float>(index % columns) * (cardW + gapX),
                originY + static_cast<float>(index / columns) * (cardH + gapY), cardW, cardH};
      m_layout.push_back(rect);
      std::string id = m_servers[i].focusId;
      Rect const r = rect;
      // 卡片自绘 2dp/4dp 边框（官方 bg_border_24），不再叠焦点框。
      Host().Focus().Add(id, r, true, [this, i]() { Activate(i); }, {}, -1.0f);
    }

    const int addIndex = static_cast<int>(m_servers.size());
    Rect addRect{originX + static_cast<float>(addIndex % columns) * (cardW + gapX),
                 originY + static_cast<float>(addIndex / columns) * (cardH + gapY), cardW, cardH};
    m_addRect = addRect;
    Host().Focus().Add("srv-add", addRect, true, [this]() { AddServerManually(); }, {}, -1.0f);
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent1);

    auto logo = Asset(Host().Context(), kAssetSmallLogo);
    if (!DrawAssetFit(dc, logo, Rect{96.0f, 60.0f, 512.0f, 85.0f}))
    {
      TextStyle logoText = Text(46.0f, style::textTitle, style::weightBold);
      dc.DrawText(L"飞牛XBOX", Rect{96.0f, 60.0f, 512.0f, 85.0f}, logoText);
    }

    TextStyle title = Text(40.0f, style::textTitle, style::weightBold);
    dc.DrawText(L"选择影视服务器", Rect{96.0f, 195.0f, 800.0f, 56.0f}, title);

    if (!m_discoveryDone)
    {
      const int dots = static_cast<int>(m_searchSeconds * 2.0) % 4;
      std::wstring status = L"正在搜索局域网服务器";
      status.append(static_cast<size_t>(dots), L'.');
      TextStyle hint = Text(style::fontDesc28, style::textDesc);
      dc.DrawText(status, Rect{96.0f, 245.0f, 700.0f, 34.0f}, hint);
    }
    else if (m_servers.empty())
    {
      TextStyle hint = Text(style::fontDesc28, style::textDesc);
      dc.DrawText(L"未发现局域网服务器，请选择「添加服务器」手动输入地址",
                  Rect{96.0f, 245.0f, 1400.0f, 34.0f}, hint);
    }

    for (size_t i = 0; i < m_servers.size() && i < m_layout.size(); ++i)
      DrawServerCard(dc, m_servers[i], m_layout[i]);

    DrawAddCard(dc, m_addRect);
  }

  std::string DebugState() const override
  {
    std::string out = "servers=" + std::to_string(m_servers.size()) +
                      " discoveryDone=" + (m_discoveryDone ? "1" : "0");
    return out;
  }

private:
  void AddServer(std::string host, std::string name)
  {
    if (host.empty()) return;
    for (auto const& item : m_servers)
    {
      if (item.host == host) return;
    }
    std::string cleanHost = host;
    const std::string http = "http://";
    const std::string https = "https://";
    if (cleanHost.rfind(http, 0) == 0) cleanHost = cleanHost.substr(http.size());
    else if (cleanHost.rfind(https, 0) == 0) cleanHost = cleanHost.substr(https.size());
    if (name.empty()) name = cleanHost;
    m_servers.push_back(ServerItem{std::move(host), std::move(name), Rect{}, "srv-" + cleanHost});
  }

  void Activate(size_t index)
  {
    if (index >= m_servers.size()) return;
    SetPendingServer(m_servers[index].host, m_servers[index].name);
    FnTv::Log("UI 登录：选择服务器 %s", m_servers[index].host.c_str());
    Host().Nav().Pop();
  }

  void AddServerManually()
  {
    Host().Nav().Push("server-add", ScreenParams{});
  }

  void DrawServerCard(IDrawContext& dc, ServerItem const& item, Rect const& rect)
  {
    const bool focused = Host().Focus().IsFocused(item.focusId);
    dc.FillRoundedRect(rect, 24.0f, color::cardBg);
    dc.StrokeRoundedRect(rect, 24.0f, 2.0f,
                         focused ? style::borderBorder4 : style::borderBorder1);

    auto serverIcon = Asset(Host().Context(), kAssetServerIcon);
    if (!DrawAssetFit(dc, serverIcon,
                      Rect{rect.x + (rect.w - 130.0f) * 0.5f, rect.y + 84.0f, 130.0f, 130.0f}))
    {
      IconStyle icon;
      icon.size = 110.0f;
      icon.color = Color::FromBytes(0xFF, 0xFF, 0xFF, 0xCC);
      dc.DrawIcon(kIconFolder, Rect{rect.x + (rect.w - 130.0f) * 0.5f, rect.y + 84.0f, 130.0f,
                                    130.0f},
                  icon);
    }

    TextStyle name = Text(32.0f, style::textTitle, style::weightBold, HAlign::Center,
                          VAlign::Top);
    dc.DrawText(Wide(item.name), Rect{rect.x + 24.0f, rect.y + 246.0f, rect.w - 48.0f, 44.0f},
                name);

    TextStyle host = Text(26.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top);
    dc.DrawText(Wide(item.host), Rect{rect.x + 24.0f, rect.y + 294.0f, rect.w - 48.0f, 70.0f},
                host);
  }

  void DrawAddCard(IDrawContext& dc, Rect const& rect)
  {
    if (rect.IsEmpty()) return;
    const bool focused = Host().Focus().IsFocused("srv-add");
    dc.FillRoundedRect(rect, 24.0f, color::cardBg);
    dc.StrokeRoundedRect(rect, 24.0f, 2.0f,
                         focused ? style::borderBorder4 : style::borderBorder1);

    TextStyle plus = Text(96.0f, style::textTitle, style::weightRegular, HAlign::Center,
                          VAlign::Middle);
    dc.DrawText(L"+", Rect{rect.x, rect.y + 90.0f, rect.w, 120.0f}, plus);

    TextStyle label = Text(32.0f, style::textTitle, style::weightBold, HAlign::Center,
                           VAlign::Top);
    dc.DrawText(L"添加服务器", Rect{rect.x, rect.y + 246.0f, rect.w, 44.0f}, label);
  }

  std::vector<ServerItem> m_servers;
  std::vector<Rect> m_layout;
  Rect m_addRect{};
  std::string m_initialFocus{"srv-add"};
  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  bool m_discoveryDone = false;
  double m_searchSeconds = 0.0;
};

UI_REGISTER_SCREEN("server-list", ServerListScreen, false);

} // namespace
} // namespace ui::screens
