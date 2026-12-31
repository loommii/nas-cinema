// SPDX-License-Identifier: AGPL-3.0-or-later
// 选择影视服务器（官方 ScanDeviceActivity / activity_scan_device.xml，issue #133）：
//   logo 96/60、标题 40sp @96,195，标题右侧 56dp 加载转圈（1000ms 线性）；
//   网格 5 列、横 32 / 纵 40、卡 320×440；第 0 位固定「添加服务器」，
//   其后只预填手动添加的历史服务器，再并入 mDNS `_trim_media._tcp.local` 发现项。
//   发现项按 host:port 去重，卡片显示「解码名 + IP:端口」，解不出名字显示「未命名服务器」。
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
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ui::screens
{
namespace
{

constexpr float kGridLeft = 96.0f;
constexpr float kGridTop = 285.0f;
constexpr float kCardW = 320.0f;
constexpr float kCardH = 440.0f;
constexpr float kGapX = 32.0f;
constexpr float kGapY = 40.0f;
constexpr int kColumns = 5;
constexpr float kTitleX = 96.0f;
constexpr float kTitleY = 195.0f;
constexpr float kTitleH = 56.0f;
constexpr float kSpinnerSize = 56.0f;
constexpr float kSpinnerGap = 12.0f;
constexpr double kSpinnerPeriodSec = 1.0;
constexpr float kPi = 3.14159265358979323846f;

constexpr char kUnknownServerName[] = "未命名服务器";

struct ServerItem
{
  std::string name;
  std::string host; // 连接地址 ip[:port]，与 focusId/focus 去重同一口径
  uint16_t port = 0;
  bool fromLocal = false;
  Rect rect;
  std::string focusId;
};

void SplitHostPortText(std::string_view addr, std::string& host, uint16_t& port)
{
  host = NormalizeScreenHost(std::string(addr));
  port = 0;
  const size_t colon = host.rfind(':');
  if (colon == std::string::npos || colon + 1 >= host.size())
    return;
  long value = 0;
  for (size_t i = colon + 1; i < host.size(); ++i)
  {
    if (!std::isdigit(static_cast<unsigned char>(host[i])))
      return;
    value = value * 10 + (host[i] - '0');
    if (value > 65535)
      return;
  }
  port = static_cast<uint16_t>(value);
  host.resize(colon);
}

std::string DisplayName(ServerItem const& item)
{
  return item.name.empty() ? std::string(kUnknownServerName) : item.name;
}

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
    m_loadingAngle = 0.0f;
    m_connecting = false;
    m_connectSeq = 0;
    m_servers.clear();
    m_addRect = Rect{};

    // 官方只预填手动添加（isFromLocal）的服务器；发现后保存的不预填，等本轮扫描重新发现。
    for (auto const& entry : ctx.servers.List())
    {
      if (!entry.fromLocal)
        continue;
      const std::string addr = ui::JoinHostPortText(entry.host, entry.port);
      if (addr.empty())
        continue;
      AddServer(addr, entry.name, true, entry.port);
    }
    m_initialFocus = "srv-add";

    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.services.Discovery().DiscoverAsync(
        4500, [this, queue, token, epoch](std::vector<DiscoveredServer> found) {
          queue->Post(0, [this, token, epoch, found = std::move(found)]() {
            if (!token->alive || epoch != m_epoch)
              return;
            for (auto const& server : found)
            {
              if (server.host.empty())
                continue;
              const std::string addr = ui::JoinHostPortText(server.host, server.port);
              if (addr.empty())
                continue;
              AddServer(addr, server.name, false, server.port);
            }
            m_discoveryDone = true;
            FnTv::Log("UI 服务器列表：mDNS 返回 %zu 台（合并后 %zu 台）", found.size(),
                      m_servers.size());
          });
        });

    FnTv::Log("UI 服务器列表：进入（手动历史 %zu 台），开始 mDNS 扫描", m_servers.size());
  }

  void OnLeave(ScreenContext& ctx) override
  {
    if (m_token)
      m_token->alive = false;
    ++m_epoch;
    m_connecting = false;
    // 离屏立即停扫描：关 socket，迟到回调即使进来也会被 alive/epoch 挡掉。
    ctx.services.Discovery().Cancel();
  }

  void Frame(ScreenContext& ctx, double dtSeconds) override
  {
    (void)ctx;
    if (!m_discoveryDone)
    {
      m_loadingAngle = std::fmod(m_loadingAngle + 2.0f * kPi *
                                                    static_cast<float>(dtSeconds) /
                                                    static_cast<float>(kSpinnerPeriodSec),
                                 2.0f * kPi);
    }
    else
    {
      m_loadingAngle = 0.0f;
    }
    // ServerAdd 成功会写 Pending 并 Pop；回到本屏后由这里再退一层回登录屏。
    if (Pending().valid)
    {
      Host().Nav().Pop();
      return;
    }
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    // 官方 LoadingView：56dp，marginStart 12，对齐 tv_tips 上下边。
    const TextStyle title = Text(40.0f, style::textTitle, style::weightBold);
    const float titleW = tm.MeasureText(L"选择影视服务器", title).w;
    m_spinnerRect = Rect{kTitleX + titleW + kSpinnerGap, kTitleY + (kTitleH - kSpinnerSize) * 0.5f,
                         kSpinnerSize, kSpinnerSize};

    const int total = static_cast<int>(m_servers.size()) + 1;
    for (int slot = 0; slot < total; ++slot)
    {
      const Rect rect{kGridLeft + static_cast<float>(slot % kColumns) * (kCardW + kGapX),
                      kGridTop + static_cast<float>(slot / kColumns) * (kCardH + kGapY), kCardW,
                      kCardH};
      if (slot == 0)
      {
        m_addRect = rect;
        Host().Focus().Add("srv-add", rect, true, [this]() { AddServerManually(); }, {}, -1.0f);
        continue;
      }
      const size_t index = static_cast<size_t>(slot - 1);
      m_servers[index].rect = rect;
      const Rect r = rect;
      Host().Focus().Add(m_servers[index].focusId, r, true, [this, index]() { Activate(index); },
                         {}, -1.0f);
    }
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent1);

    auto logo = Asset(Host().Context(), kAssetSmallLogo);
    if (!DrawAssetFit(dc, logo, Rect{96.0f, 60.0f, 512.0f, 85.0f}))
    {
      TextStyle logoText = Text(46.0f, style::textTitle, style::weightBold);
      dc.DrawText(L"NAS 影院", Rect{96.0f, 60.0f, 512.0f, 85.0f}, logoText);
    }

    TextStyle title = Text(40.0f, style::textTitle, style::weightBold);
    dc.DrawText(L"选择影视服务器", Rect{kTitleX, kTitleY, 800.0f, kTitleH}, title);

    if (!m_discoveryDone)
      DrawLoading(dc);

    DrawAddCard(dc, m_addRect);
    for (auto const& item : m_servers)
      DrawServerCard(dc, item, item.rect);
  }

  std::string DebugState() const override
  {
    std::string out = "servers=" + std::to_string(m_servers.size()) +
                      " discoveryDone=" + (m_discoveryDone ? "1" : "0") +
                      " connecting=" + (m_connecting ? "1" : "0") + " cards=";
    for (auto const& item : m_servers)
    {
      out += item.host;
      out += '|';
      out += DisplayName(item);
      out += '|';
      out += item.fromLocal ? '1' : '0';
      out += ';';
    }
    return out;
  }

private:
  void DrawLoading(IDrawContext& dc)
  {
    const std::shared_ptr<IBitmap> bmp = Asset(Host().Context(), kAssetLoading);
    if (!bmp || bmp->Width() <= 0 || bmp->Height() <= 0)
      return;
    dc.PushRotate(m_loadingAngle, m_spinnerRect.Center());
    dc.DrawBitmap(bmp, m_spinnerRect, Rect{});
    dc.PopRotate();
  }

  void AddServer(std::string addr, std::string name, bool fromLocal, uint16_t portHint)
  {
    addr = NormalizeScreenHost(addr);
    if (addr.empty())
      return;
    for (auto& item : m_servers)
    {
      // 官方去重键 (host, port)；这里 host 已带端口，按不区分大小写的连接地址比较。
      if (!SameHost(item.host, addr))
        continue;
      // 官方 C1947oZ：手动添加的卡被 mDNS 扫到时去掉「手动添加」标记；空名补上发现到的名字。
      item.fromLocal = item.fromLocal && fromLocal;
      if (item.name.empty() && !name.empty())
        item.name = std::move(name);
      return;
    }
    std::string bare;
    uint16_t port = 0;
    SplitHostPortText(addr, bare, port);
    if (port == 0)
      port = portHint;
    (void)bare;
    ServerItem item;
    item.name = std::move(name);
    item.host = addr;
    item.port = port;
    item.fromLocal = fromLocal;
    item.focusId = "srv-" + item.host;
    m_servers.push_back(std::move(item));
  }

  // 点击卡片：先按官方 ConnectDeviceActivity 做 /sys/config 预校验（同时补全服务器名），
  // 成功写 ServerBook 并带 host:port 进登录页；失败留在本页提示（不写簿记）。
  void Activate(size_t index)
  {
    if (index >= m_servers.size() || m_connecting)
      return;
    const ServerItem item = m_servers[index];
    m_connecting = true;
    ++m_connectSeq;
    const unsigned seq = m_connectSeq;

    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    FnTv::Log("UI 服务器列表：校验服务器 %s", item.host.c_str());
    Host().Context().vod.GetServerConfigAsync(
        item.host, [this, queue, token, epoch, seq, host = item.host, name = item.name,
                    fromLocal = item.fromLocal](ApiResult result, std::string serverName) {
          queue->Post(0, [this, token, epoch, seq, host, name, fromLocal, result,
                          serverName = std::move(serverName)]() {
            if (!token->alive || epoch != m_epoch || seq != m_connectSeq)
              return;
            m_connecting = false;
            if (!result.transportOk || result.code != 0)
            {
              FnTv::Log("UI 服务器列表：连接校验失败 %s（transport=%d code=%d）", host.c_str(),
                        result.transportOk ? 1 : 0, result.code);
              Host().ShowToast(L"连接失败");
              return;
            }
            std::string resolved = serverName.empty() ? name : serverName;
            std::string bare;
            uint16_t port = 0;
            SplitHostPortText(host, bare, port);
            Host().Context().servers.Add(ServerEntry{resolved, bare, port, {}, fromLocal});
            SetPendingServer(host, resolved);
            FnTv::Log("UI 服务器列表：连接校验成功 %s（%s），写 ServerBook 并进登录页",
                      host.c_str(), resolved.c_str());
            Host().Nav().Pop();
          });
        });
  }

  void AddServerManually() { Host().Nav().Push("server-add", ScreenParams{}); }

  void DrawServerCard(IDrawContext& dc, ServerItem const& item, Rect const& rect)
  {
    if (rect.IsEmpty())
      return;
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
    dc.DrawText(Wide(DisplayName(item)), Rect{rect.x + 24.0f, rect.y + 246.0f, rect.w - 48.0f, 44.0f},
                name);

    TextStyle host = Text(26.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top);
    dc.DrawText(Wide(item.host), Rect{rect.x + 24.0f, rect.y + 294.0f, rect.w - 48.0f, 70.0f},
                host);

    // 官方 item_video_server.xml tv_tag：136×50、顶部/右侧 margin 2、右上与左下圆角 22、
    // 背景 fill_fill_4(#59FFFFFF)，仅手动添加的服务器显示。
    if (item.fromLocal)
    {
      const Rect tag{rect.x + rect.w - 136.0f - 2.0f, rect.y + 2.0f, 136.0f, 50.0f};
      const Color tagBg = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x59);
      dc.FillRoundedRect(tag, 22.0f, tagBg);
      dc.FillRect(Rect{tag.x, tag.y, 22.0f, 22.0f}, tagBg);
      dc.FillRect(Rect{tag.x + tag.w - 22.0f, tag.y + tag.h - 22.0f, 22.0f, 22.0f}, tagBg);
      TextStyle tagText = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"手动添加", tag, tagText);
    }
  }

  void DrawAddCard(IDrawContext& dc, Rect const& rect)
  {
    if (rect.IsEmpty())
      return;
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
  Rect m_addRect{};
  Rect m_spinnerRect{};
  std::string m_initialFocus{"srv-add"};
  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  unsigned m_connectSeq = 0;
  bool m_discoveryDone = false;
  bool m_connecting = false;
  float m_loadingAngle = 0.0f;
};

UI_REGISTER_SCREEN("server-list", ServerListScreen, false);

} // namespace
} // namespace ui::screens
