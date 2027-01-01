// SPDX-License-Identifier: AGPL-3.0-or-later
// 选择影视服务器（官方 ScanDeviceActivity / activity_scan_device.xml，issue #133）：
//   logo 96/60、标题 40sp @96,195，标题右侧 56dp 加载转圈（1000ms 线性）；
//   网格 5 列、横 32 / 纵 40、卡 320×440；第 0 位固定「添加服务器」，
//   其后只预填手动添加的历史服务器，再并入 mDNS `_trim_media._tcp.local` 发现项。
//   发现项按 host:port 去重，卡片显示「解码名 + IP:端口」，解不出名字显示「未命名服务器」。
//   点卡片先 GET /sys/config 预校验；失败弹官方 ConnectFailDialog（issue #134）：
//   手动添加的历史卡（fromLocal）额外显示「移除服务器」，确认框 RemoveServerDialog 与 #60 E1 共用。
#include "ui/framework/Focus.h"
#include "ui/framework/FocusZoom.h"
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
#include <cstdio>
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

// 弹窗令牌（官方 dialog_connect_fail.xml / dialog_remove_server.xml，issue #134）：
// 534 宽、padding 32、圆角 24、2dp #26FFFFFF 描边、底 bg_pop_1；按钮 68 高圆角 50、26sp。
constexpr float kDialogW = 534.0f;
constexpr float kDialogPad = 32.0f;
constexpr float kDialogBtnH = 68.0f;
constexpr float kDialogBtnRadius = 50.0f;
constexpr float kDialogRadius = 24.0f;
constexpr float kDialogTitleHintGap = 24.0f; // 连接失败：标题 → 提示
constexpr float kDialogHintActionGap = 52.0f; // 提示 → 首按钮
constexpr float kDialogBtnGap = 6.0f;        // 按钮间距
// 移除确认：提示 marginTop=96 相对父（内容区）顶，不是相对标题底。
constexpr float kRemoveHintTop = 96.0f;

struct ServerItem
{
  std::string name;
  std::string host; // 连接地址 ip[:port]，与 focusId/focus 去重同一口径
  uint16_t port = 0;
  bool fromLocal = false;
  Rect rect;
  std::string focusId;
};

// 「无法连接服务器%s，请检查后重试。」：名前非空时 %s = " 名称 "（两侧各一个空格），
// 空名不留空格（官方 ConnectFailDialog 的 `" " + realServerName + " "`）。
std::wstring ConnectFailHint(ServerItem const& item)
{
  std::wstring hint = L"无法连接服务器";
  if (!item.name.empty())
  {
    hint += L' ';
    hint += Wide(item.name);
    hint += L' ';
  }
  hint += L"，请检查后重试。";
  return hint;
}

// 移除确认：「确定移除 %s ?」；空名用「未命名服务器」（官方 RemoveServerDialog）。
std::wstring RemoveConfirmHint(ServerItem const& item)
{
  std::wstring hint = L"确定移除 ";
  hint += item.name.empty() ? std::wstring(L"未命名服务器") : Wide(item.name);
  hint += L" ?";
  return hint;
}

// 连接失败提示没有 maxLines：超宽按「词优先」换行（issue #137 P3）：
// 英文单词尽量整词不拆、折行后的下一行开头不留空格、CJK 逐字可断、UTF-16 代理对不劈开。
// 测量统一走 MeasureText，与 TextBlock 的换行口径一致。
bool IsHintSpace(wchar_t ch) { return ch == L' ' || ch == L'\t'; }

bool IsHintCjk(wchar_t ch)
{
  return ch >= 0x2E80 && !(ch >= 0xD800 && ch <= 0xDFFF);
}

std::vector<std::wstring> SplitHintTokens(std::wstring const& text)
{
  std::vector<std::wstring> tokens;
  size_t i = 0;
  while (i < text.size())
  {
    if (IsHintSpace(text[i]))
    {
      tokens.push_back(L" ");
      while (i < text.size() && IsHintSpace(text[i]))
        ++i;
      continue;
    }
    // 取一个完整码点（UTF-16 代理对作为整体，不拆开）。
    size_t cpLen = 1;
    if (text[i] >= 0xD800 && text[i] <= 0xDBFF && i + 1 < text.size() &&
        text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF)
      cpLen = 2;
    if (cpLen == 2 || IsHintCjk(text[i]) ||
        (text[i] >= 0xD800 && text[i] <= 0xDFFF))
    {
      tokens.emplace_back(text.substr(i, cpLen));
      i += cpLen;
      continue;
    }
    // 拉丁字母/数字/标点聚成一个词单元；遇到空格、CJK 或 emoji 边界再断词。
    const size_t start = i;
    while (i < text.size() && !IsHintSpace(text[i]) && !IsHintCjk(text[i]) &&
           !(text[i] >= 0xD800 && text[i] <= 0xDFFF))
      ++i;
    tokens.push_back(text.substr(start, i - start));
  }
  return tokens;
}

std::vector<std::wstring> WrapHintLines(TextMetrics& tm, std::wstring const& text,
                                        TextStyle const& style, float maxWidth)
{
  auto fits = [&](std::wstring const& s) { return tm.MeasureText(s, style).w <= maxWidth; };
  std::vector<std::wstring> lines;
  std::wstring line;
  auto flushLine = [&]() {
    while (!line.empty() && IsHintSpace(line.back()))
      line.pop_back();
    if (!line.empty())
      lines.push_back(std::move(line));
    line.clear();
  };
  for (auto const& token : SplitHintTokens(text))
  {
    if (token == L" ")
    {
      // 行首不留空格；行尾空格若超宽也直接丢掉，该行就此结束。
      if (!line.empty() && fits(line + token))
        line += token;
      continue;
    }
    if (fits(line + token))
    {
      line += token;
      continue;
    }
    if (!line.empty())
      flushLine();
    if (fits(token))
    {
      line = token;
      continue;
    }
    // 单个超长单词比整行还宽：退化为按码点切分（仍不拆代理对）。
    std::wstring piece;
    for (size_t k = 0; k < token.size();)
    {
      size_t len = 1;
      if (token[k] >= 0xD800 && token[k] <= 0xDBFF && k + 1 < token.size() &&
          token[k + 1] >= 0xDC00 && token[k + 1] <= 0xDFFF)
        len = 2;
      const std::wstring unit = token.substr(k, len);
      k += len;
      if (!piece.empty() && !fits(piece + unit))
      {
        lines.push_back(std::move(piece));
        piece.clear();
      }
      piece += unit;
    }
    line = std::move(piece);
  }
  flushLine();
  return lines;
}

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

  // 列表直接发起「移除服务器」确认（#60 E1 长按手动卡共用的公开入口，issue #137 P2）：
  // 取消/B 只关掉本确认框回列表，不弹「连接失败」；仅对 fromLocal 手动卡开放（官方 G9.isFromLocal）。
  bool RequestRemoveServer(size_t index)
  {
    if (m_dialogKind != DialogKind::None || index >= m_servers.size() ||
        !m_servers[index].fromLocal)
      return false;
    if (Host().Nav().Top() != this)
      return false;
    m_removeReturnToConnectFail = false;
    m_dialogKind = DialogKind::RemoveServer;
    m_dialogIndex = index;
    m_dialogHintLines.clear();
    m_dialogRemoveHint.clear();
    Host().Focus().PushModal("server-remove-server");
    Host().Focus().SetFocusById("srv-remove-confirm");
    FnTv::Log("UI 服务器列表：从列表打开移除确认 %s", m_servers[index].host.c_str());
    return true;
  }

  bool DebugRequestRemoveServer(size_t index) override { return RequestRemoveServer(index); }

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
    ResetDialogState();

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
    // 模态作用域由 Navigation 切屏时统一清掉；这里只清本屏状态，避免回到本屏时带着旧弹窗。
    ResetDialogState();
    // 离屏立即停扫描：关 socket，迟到回调即使进来也会被 alive/epoch 挡掉。
    ctx.services.Discovery().Cancel();
  }

  // B = 返回：弹窗打开时先关弹窗（留在本页），没有弹窗才交给宿主退屏。
  // 移除确认框里 B 等同「取消」：从连接失败进来回连接失败；从列表直接进来回列表。
  bool OnBack(ScreenContext&) override
  {
    if (m_dialogKind == DialogKind::None)
      return false;
    if (m_dialogKind == DialogKind::RemoveServer)
      CancelRemoveServer();
    else
      CloseDialog();
    return true;
  }

  void Frame(ScreenContext& ctx, double dtSeconds) override
  {
    (void)ctx;
    // 防御同步（issue #137 P1）：外部导航 Clear/PopModal 可能已清掉焦点模态栈，
    // 但本屏 m_dialogKind 还在；不复位的话下一帧 LayoutDialog 会走 AddModal 页面层兜底，
    // 造成「画着弹窗却失去模态隔离、方向键穿透背景」。
    if (m_dialogKind != DialogKind::None && !Host().Focus().HasModal())
    {
      FnTv::Log("UI 服务器列表：焦点模态栈已不在，复位残留弹窗状态");
      ResetDialogState();
    }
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
    LayoutDialog(tm);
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
    if (m_dialogKind != DialogKind::None)
      RenderDialog(dc);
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
    const char* dialog = "none";
    std::wstring hint;
    if (m_dialogIndex < m_servers.size())
    {
      if (m_dialogKind == DialogKind::ConnectFail)
      {
        dialog = "connect-fail";
        hint = ConnectFailHint(m_servers[m_dialogIndex]);
      }
      else if (m_dialogKind == DialogKind::RemoveServer)
      {
        dialog = "remove-server";
        hint = RemoveConfirmHint(m_servers[m_dialogIndex]);
      }
    }
    char card[96] = {};
    char title[96] = {};
    char hintRect[96] = {};
    char primary[96] = {};
    char secondary[96] = {};
    auto fmtRect = [](Rect const& r, char* buf, size_t n) {
      std::snprintf(buf, n, "%.1f,%.1f,%.1f,%.1f", r.x, r.y, r.w, r.h);
    };
    fmtRect(m_dialogCardRect, card, sizeof(card));
    fmtRect(m_dialogTitleRect, title, sizeof(title));
    fmtRect(m_dialogHintRect, hintRect, sizeof(hintRect));
    fmtRect(m_dialogPrimaryRect, primary, sizeof(primary));
    fmtRect(m_dialogSecondaryRect, secondary, sizeof(secondary));
    out += " dialog=";
    out += dialog;
    out += " dlgindex=" + std::to_string(m_dialogIndex);
    out += " dlghinttext=" + Narrow(hint);
    out += " dlgcard=" + std::string(card);
    out += " dlgtitle=" + std::string(title);
    out += " dlghintrect=" + std::string(hintRect);
    out += " dlgprimary=" + std::string(primary);
    out += " dlgsecondary=" + std::string(secondary);
    size_t leadSpace = 0;
    for (auto const& l : m_dialogHintLines)
      if (!l.empty() && IsHintSpace(l.front()))
        ++leadSpace;
    out += " dlglinecount=" + std::to_string(m_dialogHintLines.size());
    out += " dlgleadspace=" + std::to_string(leadSpace);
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
  // 成功写 ServerBook 并带 host:port 进登录页；失败弹 ConnectFailDialog（不写簿记、不改会话）。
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
        item.host, [this, queue, token, epoch, seq, index, host = item.host, name = item.name,
                    fromLocal = item.fromLocal](ApiResult result, std::string serverName) {
          queue->Post(0, [this, token, epoch, seq, index, host, name, fromLocal, result,
                          serverName = std::move(serverName)]() {
            if (!token->alive || epoch != m_epoch || seq != m_connectSeq)
              return;
            m_connecting = false;
            // 本屏不在栈顶（如上层又 Push 了别的屏）时绝不压模态或 Pop 栈顶：
            // Navigation::Push 不调下层 OnLeave，仅靠 token/epoch 拦不住跨屏回调（issue #137 P1）。
            if (Host().Nav().Top() != this)
            {
              FnTv::Log("UI 服务器列表：校验结果返回时本屏非栈顶，忽略弹窗/导航 %s",
                        host.c_str());
              return;
            }
            if (!result.transportOk || result.code != 0)
            {
              FnTv::Log("UI 服务器列表：连接校验失败 %s（transport=%d code=%d）", host.c_str(),
                        result.transportOk ? 1 : 0, result.code);
              OpenConnectFail(index);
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

  void AddServerManually()
  {
    if (m_connecting)
    {
      FnTv::Log("UI 服务器列表：连接校验在途，忽略「添加服务器」点击");
      Host().ShowToast(L"正在连接服务器，请稍候…");
      return;
    }
    Host().Nav().Push("server-add", ScreenParams{});
  }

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

  // ---------------- ConnectFailDialog / RemoveServerDialog（#134） ----------------
  // 单模态作用域内切换两种弹窗（官方 ConnectFailDialog 点「移除服务器」后自身 dismiss、
  // 再弹 RemoveServerDialog，同一层级盖住本页）；页面卡片仍注册但方向键/确认键到不了。
  enum class DialogKind
  {
    None,
    ConnectFail,
    RemoveServer,
  };

  void ResetDialogState()
  {
    m_dialogKind = DialogKind::None;
    m_removeReturnToConnectFail = false;
    m_dialogIndex = 0;
    m_dialogHintLines.clear();
    m_dialogRemoveHint.clear();
    m_dialogCardRect = Rect{};
    m_dialogTitleRect = Rect{};
    m_dialogHintRect = Rect{};
    m_dialogPrimaryRect = Rect{};
    m_dialogSecondaryRect = Rect{};
  }

  // 校验失败：弹连接失败弹窗，默认焦点「确定」；手动添加的历史卡（fromLocal）才多一个
  // 「移除服务器」（官方 `!q && isFromLocal()`；发现卡不显示）。调用时机在异步回调里，
  // 焦点可能已被用户移走，所以模态打开后显式把焦点定到主按钮。
  void OpenConnectFail(size_t index)
  {
    if (index >= m_servers.size())
      return;
    if (m_dialogKind != DialogKind::None)
    {
      Host().Focus().SetFocusById(m_dialogKind == DialogKind::ConnectFail ? "srv-dlg-ok"
                                                                          : "srv-remove-confirm");
      return;
    }
    m_dialogKind = DialogKind::ConnectFail;
    m_dialogIndex = index;
    m_dialogHintLines.clear();
    m_dialogRemoveHint.clear();
    Host().Focus().PushModal("server-connect-fail");
    Host().Focus().SetFocusById("srv-dlg-ok");
    FnTv::Log("UI 服务器列表：弹出连接失败弹窗 %s（fromLocal=%d）",
              m_servers[index].host.c_str(), m_servers[index].fromLocal ? 1 : 0);
  }

  // 连接失败弹窗里的「移除服务器」→ 同一模态层内切到共用确认框，取消回连接失败。
  void OpenRemoveFromConnectFail()
  {
    if (m_dialogKind != DialogKind::ConnectFail || m_dialogIndex >= m_servers.size())
      return;
    m_removeReturnToConnectFail = true;
    m_dialogKind = DialogKind::RemoveServer;
    m_dialogHintLines.clear();
    Host().Focus().SetFocusById("srv-remove-confirm");
    FnTv::Log("UI 服务器列表：从连接失败弹窗进入移除确认 %s",
              m_servers[m_dialogIndex].host.c_str());
  }

  // 确认框取消 / B：按来源分流——连接失败进来回连接失败（焦点回「移除服务器」）；
  // 列表直接进来只关确认框 PopModal 回列表，绝不凭空弹「连接失败」（issue #137 P2）。
  void CancelRemoveServer()
  {
    if (m_dialogKind != DialogKind::RemoveServer || m_dialogIndex >= m_servers.size())
      return;
    if (m_removeReturnToConnectFail)
    {
      m_dialogKind = DialogKind::ConnectFail;
      m_dialogRemoveHint.clear();
      Host().Focus().SetFocusById("srv-dlg-remove");
      return;
    }
    const std::string focusId = m_servers[m_dialogIndex].focusId;
    ResetDialogState();
    if (Host().Focus().HasModal())
      Host().Focus().PopModal();
    Host().Focus().SetFocusById(focusId);
    FnTv::Log("UI 服务器列表：取消独立移除确认，回到列表");
  }

  // 关闭连接失败弹窗：焦点回点开的卡片（仍在列表里时），不写簿记、不改会话。
  void CloseDialog()
  {
    if (m_dialogKind == DialogKind::None)
      return;
    const std::string focusId =
        m_dialogIndex < m_servers.size() ? m_servers[m_dialogIndex].focusId : std::string();
    ResetDialogState();
    if (Host().Focus().HasModal())
      Host().Focus().PopModal();
    if (!focusId.empty())
      Host().Focus().SetFocusById(focusId);
    FnTv::Log("UI 服务器列表：关闭连接失败弹窗");
  }

  // 确认移除：只删本地服务器簿记（不动当前会话/账号），并从本屏列表摘掉卡片；
  // 焦点落到原位补上的那张卡（删的是最后一张就落到新的最后一张；空了落添加卡）。
  void ConfirmRemoveServer()
  {
    if (m_dialogKind != DialogKind::RemoveServer || m_dialogIndex >= m_servers.size())
      return;
    const std::string host = m_servers[m_dialogIndex].host;
    const size_t removed = m_dialogIndex;
    Host().Context().servers.Remove(host);
    m_servers.erase(m_servers.begin() + static_cast<std::ptrdiff_t>(removed));
    ResetDialogState();
    if (Host().Focus().HasModal())
      Host().Focus().PopModal();
    std::string focusId = "srv-add";
    if (removed < m_servers.size())
      focusId = m_servers[removed].focusId;
    else if (!m_servers.empty())
      focusId = m_servers.back().focusId;
    Host().Focus().SetFocusById(focusId);
    FnTv::Log("UI 服务器列表：移除服务器 %s（剩余 %zu 台）", host.c_str(), m_servers.size());
  }

  // 弹窗几何在 Layout 里按官方 dp 算一次并存成员：Render 与 AddModal 共用同一份矩形，
  // 焦点/放大不会错位。文案没有 maxLines 的一律自行折行（tm 量宽按字符折）。
  void LayoutDialog(TextMetrics& tm)
  {
    m_dialogCardRect = Rect{};
    m_dialogTitleRect = Rect{};
    m_dialogHintRect = Rect{};
    m_dialogPrimaryRect = Rect{};
    m_dialogSecondaryRect = Rect{};
    if (m_dialogKind == DialogKind::None || m_dialogIndex >= m_servers.size())
      return;
    ServerItem const& item = m_servers[m_dialogIndex];
    const float cardX = (kDesignWidth - kDialogW) * 0.5f;
    const float innerX = cardX + kDialogPad;
    const float innerW = kDialogW - 2.0f * kDialogPad;
    const TextStyle titleStyle = Text(24.0f, style::textDesc);
    const TextStyle hintStyle = Text(28.0f, style::textTitle, style::weightBold);

    if (m_dialogKind == DialogKind::ConnectFail)
    {
      const std::wstring raw = ConnectFailHint(item);
      m_dialogHintLines = WrapHintLines(tm, raw, hintStyle, innerW);
      if (m_dialogHintLines.empty())
        m_dialogHintLines.push_back(raw);
      const float titleH =
          std::max(tm.MeasureText(L"连接失败", titleStyle).h,
                   titleStyle.size * titleStyle.lineSpacing);
      float lineH = 0.0f;
      for (auto const& line : m_dialogHintLines)
        lineH = std::max(lineH, tm.MeasureText(line, hintStyle).h);
      if (lineH <= 0.0f)
        lineH = hintStyle.size * hintStyle.lineSpacing;
      const float hintH = lineH * static_cast<float>(m_dialogHintLines.size());
      const bool canRemove = item.fromLocal;
      float cardH = kDialogPad + titleH + kDialogTitleHintGap + hintH + kDialogHintActionGap +
                    kDialogBtnH + kDialogPad;
      if (canRemove)
        cardH += kDialogBtnGap + kDialogBtnH;
      const float cardY = (kDesignHeight - cardH) * 0.5f;
      m_dialogCardRect = Rect{cardX, cardY, kDialogW, cardH};
      m_dialogTitleRect = Rect{innerX, cardY + kDialogPad, innerW, titleH};
      m_dialogHintRect =
          Rect{innerX, m_dialogTitleRect.Bottom() + kDialogTitleHintGap, innerW, hintH};
      m_dialogPrimaryRect =
          Rect{innerX, m_dialogHintRect.Bottom() + kDialogHintActionGap, innerW, kDialogBtnH};
      if (canRemove)
        m_dialogSecondaryRect =
            Rect{innerX, m_dialogPrimaryRect.Bottom() + kDialogBtnGap, innerW, kDialogBtnH};
      // 官方 TvTextView 默认 stv_zoom_index=1（ZOOM_FACTOR_SMALL ≈ 1.10）；按钮常态无底，
      // 聚焦白底 + 黑字（stv_bg_color_focus=text_title / stv_text_color_focus=text_title_fix）。
      Host().Focus().AddModal("srv-dlg-ok", m_dialogPrimaryRect, true, [this]() { CloseDialog(); },
                              {}, -1.0f, {}, false, style::focusZoomSmall);
      if (canRemove)
        Host().Focus().AddModal("srv-dlg-remove", m_dialogSecondaryRect, true,
                                [this]() { OpenRemoveFromConnectFail(); }, {}, -1.0f, {}, false,
                                style::focusZoomSmall);
      return;
    }

    // 移除确认（官方 dialog_remove_server.xml）：标题 24sp；提示距内容顶 96、单行省略；
    // 两枚按钮显式 stv_zoom_index=ZOOM_FACTOR_XXSMALL（≈1.04），默认焦点「确定移除」。
    const float titleH =
        std::max(tm.MeasureText(L"移除服务器", titleStyle).h,
                 titleStyle.size * titleStyle.lineSpacing);
    std::wstring hintShown;
    tm.Ellipsize(RemoveConfirmHint(item), hintStyle, innerW, hintShown);
    if (hintShown.empty())
      hintShown = RemoveConfirmHint(item);
    float hintH = tm.MeasureText(hintShown, hintStyle).h;
    if (hintH <= 0.0f)
      hintH = hintStyle.size * hintStyle.lineSpacing;
    const float hintTop = kDialogPad + kRemoveHintTop;
    const float cardH = hintTop + hintH + kDialogHintActionGap + kDialogBtnH + kDialogBtnGap +
                        kDialogBtnH + kDialogPad;
    const float cardY = (kDesignHeight - cardH) * 0.5f;
    m_dialogCardRect = Rect{cardX, cardY, kDialogW, cardH};
    m_dialogTitleRect = Rect{innerX, cardY + kDialogPad, innerW, titleH};
    m_dialogHintRect = Rect{innerX, cardY + hintTop, innerW, hintH};
    m_dialogPrimaryRect =
        Rect{innerX, m_dialogHintRect.Bottom() + kDialogHintActionGap, innerW, kDialogBtnH};
    m_dialogSecondaryRect =
        Rect{innerX, m_dialogPrimaryRect.Bottom() + kDialogBtnGap, innerW, kDialogBtnH};
    m_dialogRemoveHint = std::move(hintShown);
    Host().Focus().AddModal("srv-remove-confirm", m_dialogPrimaryRect, true,
                            [this]() { ConfirmRemoveServer(); }, {}, -1.0f, {}, false,
                            style::focusZoomXXSmall);
    Host().Focus().AddModal("srv-remove-cancel", m_dialogSecondaryRect, true,
                            [this]() { CancelRemoveServer(); }, {}, -1.0f, {}, false,
                            style::focusZoomXXSmall);
  }

  void DrawDialogButton(IDrawContext& dc, Rect const& rect, std::string_view id,
                        std::wstring_view label)
  {
    const bool focused = Host().Focus().IsFocused(id);
    FocusZoomScope zoom(dc, Host().Focus(), id, rect);
    if (focused)
      dc.FillRoundedRect(rect, kDialogBtnRadius, style::bgTabFocus);
    TextStyle text = Text(26.0f, focused ? style::textTitleFix : color::textProse, 400.0f,
                          HAlign::Center, VAlign::Middle);
    dc.DrawText(label, rect, text);
  }

  void RenderDialog(IDrawContext& dc)
  {
    if (m_dialogKind == DialogKind::None || m_dialogIndex >= m_servers.size() ||
        m_dialogCardRect.IsEmpty())
      return;
    dc.FillRect(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight}, style::dialogScrim);
    dc.FillRoundedRect(m_dialogCardRect, kDialogRadius, style::popBg);
    dc.StrokeRoundedRect(m_dialogCardRect, kDialogRadius, 2.0f, style::borderBorder1);
    const TextStyle caption = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
    if (m_dialogKind == DialogKind::ConnectFail)
    {
      dc.DrawText(L"连接失败", m_dialogTitleRect, caption);
      const TextStyle hint = Text(28.0f, style::textTitle, style::weightBold, HAlign::Center,
                                  VAlign::Middle);
      if (!m_dialogHintLines.empty())
      {
        const float lineH =
            m_dialogHintRect.h / static_cast<float>(m_dialogHintLines.size());
        float y = m_dialogHintRect.y;
        for (auto const& line : m_dialogHintLines)
        {
          dc.DrawText(line, Rect{m_dialogHintRect.x, y, m_dialogHintRect.w, lineH}, hint);
          y += lineH;
        }
      }
      DrawDialogButton(dc, m_dialogPrimaryRect, "srv-dlg-ok", L"确定");
      if (!m_dialogSecondaryRect.IsEmpty())
        DrawDialogButton(dc, m_dialogSecondaryRect, "srv-dlg-remove", L"移除服务器");
      return;
    }
    dc.DrawText(L"移除服务器", m_dialogTitleRect, caption);
    const TextStyle hint =
        Text(28.0f, style::textTitle, style::weightBold, HAlign::Center, VAlign::Middle);
    dc.DrawText(m_dialogRemoveHint, m_dialogHintRect, hint);
    DrawDialogButton(dc, m_dialogPrimaryRect, "srv-remove-confirm", L"确定移除");
    DrawDialogButton(dc, m_dialogSecondaryRect, "srv-remove-cancel", L"取消");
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
  DialogKind m_dialogKind = DialogKind::None;
  bool m_removeReturnToConnectFail = false;
  size_t m_dialogIndex = 0;
  std::vector<std::wstring> m_dialogHintLines;
  std::wstring m_dialogRemoveHint;
  // 弹窗矩形由 LayoutDialog 按内容实测写入，RenderDialog 与 AddModal 共用。
  Rect m_dialogCardRect{};
  Rect m_dialogTitleRect{};
  Rect m_dialogHintRect{};
  Rect m_dialogPrimaryRect{};
  Rect m_dialogSecondaryRect{};
};

UI_REGISTER_SCREEN("server-list", ServerListScreen, false);

} // namespace
} // namespace ui::screens
