// SPDX-License-Identifier: AGPL-3.0-or-later
// 添加影视服务器（C# ServerAddPage）：地址/端口/协议 + 连接校验。
// 手输是登录的次选路径（首选 mDNS 列表）；文本输入走系统虚拟键盘（ITextInput 的 SystemOsk 后端）。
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
#include "ui/screens/TextEditBox.h"

#include "Log.h"

#include <algorithm>
#include <cctype>
#include <string>

namespace ui::screens
{
namespace
{

// 官方 TvEditView 的框内无底色。
inline constexpr Color kNoFill = Color::FromBytes(0, 0, 0, 0);

class ServerAddScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "server-add"; }
  char const* DebugName() const override { return "添加服务器"; }
  std::string_view InitialFocusId() const override { return "add-host"; }

  void OnEnter(ScreenContext& ctx, ScreenParams const&) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_host.Configure(&ctx.textInput, L"192.168.", [this]() { m_status.clear(); },
                     [this](TextInputCloseReason reason) { OnFieldClosed(0, reason); });
    m_port.Configure(&ctx.textInput, L"5667", [this]() { m_status.clear(); },
                     [this](TextInputCloseReason reason) { OnFieldClosed(1, reason); });
    m_editing = -1;
    m_status.clear();
    ApplyProtocolToPort();
    FnTv::Log("UI 添加服务器：进入（默认 https/5667）");
  }

  void OnLeave(ScreenContext& ctx) override
  {
    (void)ctx;
    if (m_editing == 0) m_host.EndEdit(false);
    if (m_editing == 1) m_port.EndEdit(false);
    m_editing = -1;
    if (m_token) m_token->alive = false;
    ++m_epoch;
  }

  void Frame(ScreenContext&, double dtSeconds) override
  {
    m_blink += dtSeconds;
    // 键盘遮挡：只保证「当前编辑的输入框 + 连接按钮」完整可见；地址框在上半屏时 shift=0。
    Rect occluded{};
    if (m_editing == 0) occluded = m_host.Occluded();
    else if (m_editing == 1) occluded = m_port.Occluded();
    m_shift = 0.0f;
    float occludedTop = m_forcedOccludedTop;
    if (!occluded.IsEmpty()) occludedTop = occluded.y;
    if (occludedTop >= 0.0f)
      m_shift = std::max(0.0f, kFormTop + kFormHeight + 24.0f - occludedTop);
    if (!m_status.empty()) m_statusSeconds += dtSeconds;
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    (void)tm;
    const float formX = (kDesignWidth - kFormWidth) * 0.5f;
    const float top = kFormTop - m_shift;
    m_formTop = top;
    // 间距按官方 activity_add_device.xml 的 ConstraintLayout 链实测。
    m_hostRect = Rect{formX, top + 45.0f, kFormWidth, 88.0f};
    m_portRect = Rect{formX, top + 221.0f, (kFormWidth - 50.0f) * 0.5f, 88.0f};
    m_protocolRect = Rect{formX + (kFormWidth - 50.0f) * 0.5f + 50.0f, top + 221.0f,
                          (kFormWidth - 50.0f) * 0.5f, 88.0f};
    m_connectRect = Rect{formX, top + 348.0f, kFormWidth, 88.0f};

    // 官方 AddDeviceActivity 的 `C1865nb0(4)`：这页所有可聚焦项放大 106%。
    Host().Focus().Add("add-host", m_hostRect, true, [this]() { BeginField(0); }, {}, 16.0f, {},
                       false, style::focusZoomXSmall);
    Host().Focus().Add("add-port", m_portRect, true, [this]() { BeginField(1); }, {}, 16.0f, {},
                       false, style::focusZoomXSmall);
    // 协议框自己画聚焦态（官方是同一矩形换成 4dp 白边，不是外扩焦点环）。
    Host().Focus().Add("add-protocol", m_protocolRect, true, [this]() { ToggleProtocol(); }, {},
                       -1.0f, {}, false, style::focusZoomXSmall);
    Host().Focus().Add("add-connect", m_connectRect, true, [this]() { Connect(); }, {}, 12.0f, {},
                       false, style::focusZoomXSmall);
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

    TextStyle title = Text(48.0f, color::textProse, style::weightBold, HAlign::Center,
                          VAlign::Top);
    // 标题跟着表单一起上移：软键盘弹出时表单会整体上移，标题不动就会压在 IP 输入框上。
    dc.DrawText(L"添加影视服务器", Rect{0.0f, m_formTop - 109.0f, kDesignWidth, 60.0f}, title);

    const float formX = (kDesignWidth - kFormWidth) * 0.5f;
    const float top = kFormTop - m_shift;

    TextStyle label = Text(style::fontDesc28, style::textDesc);
    dc.DrawText(L"IP / FN ID / 域名", Rect{formX, top, kFormWidth, 34.0f}, label);
    // 官方 TvEditView 的背景只有描边（`bg_edit_view_selector`，2dp/4dp 白），不填底色。
    {
      FocusZoomScope zoom(dc, Host().Focus(), "add-host", m_hostRect);
      m_host.Render(dc, m_hostRect, Host().Focus().IsFocused("add-host"), CaretVisible(), 32.0f,
                    16.0f, L"192.168.1.10", kNoFill);
    }

    dc.DrawText(L"端口", Rect{formX, top + 176.0f, 200.0f, 34.0f}, label);
    dc.DrawText(L"协议", Rect{formX + (kFormWidth - 50.0f) * 0.5f + 50.0f, top + 176.0f, 200.0f,
                              34.0f},
                label);

    {
      FocusZoomScope zoom(dc, Host().Focus(), "add-port", m_portRect);
      m_port.Render(dc, m_portRect, Host().Focus().IsFocused("add-port"), CaretVisible(), 32.0f,
                    16.0f, m_https ? L"5667" : L"5666", kNoFill);
    }

    // 官方 `cl_protocol`（`bg_border_16`）：只描边不填底，聚焦 4dp 白边、失焦 2dp #14FFFFFF；
    // 里面是写死的 "https" 说明文字 + SwitchCompat（switchWidth = max(52dp, 拇指×2) = 64dp，
    // 轨道 64×32 圆角 16、白色 32 圆钮）。协议值只看开关位置，切换时文字不变，与官方一致。
    const bool protocolFocused = Host().Focus().IsFocused("add-protocol");
    {
      FocusZoomScope zoom(dc, Host().Focus(), "add-protocol", m_protocolRect);
        dc.StrokeRoundedRect(m_protocolRect, 16.0f, protocolFocused ? 4.0f : 2.0f,
                             protocolFocused ? style::borderBorder4 : style::borderBorder0);
      TextStyle protocolText = Text(32.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(L"https", Rect{m_protocolRect.x + 24.0f, m_protocolRect.y,
                                 m_protocolRect.w - 48.0f, m_protocolRect.h},
                  protocolText);
      const Rect track{m_protocolRect.Right() - 24.0f - kSwitchWidth,
                       m_protocolRect.y + (m_protocolRect.h - kSwitchHeight) * 0.5f, kSwitchWidth,
                       kSwitchHeight};
      dc.FillRoundedRect(track, kSwitchHeight * 0.5f, m_https ? style::textBrand : style::fillFill3);
      const Rect thumb{m_https ? track.Right() - kSwitchHeight : track.x, track.y, kSwitchHeight,
                       kSwitchHeight};
      dc.FillRoundedRect(thumb, kSwitchHeight * 0.5f, style::textTitle);
    }

    const bool connectFocused = Host().Focus().IsFocused("add-connect");
    {
      FocusZoomScope zoom(dc, Host().Focus(), "add-connect", m_connectRect);
      dc.FillRoundedRect(m_connectRect, 12.0f,
                         connectFocused ? style::bgTabFocus : style::btnDefaultDim);
      TextStyle connect = Text(32.0f, connectFocused ? style::textTitleFix : style::textDesc,
                               style::weightBold, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"连接", m_connectRect, connect);
    }

    if (!m_status.empty())
    {
      TextStyle status = Text(style::fontDesc26, style::textDesc, 400.0f, HAlign::Left,
                              VAlign::Top, Overflow::Wrap);
      dc.DrawText(m_status, Rect{formX, m_connectRect.Bottom() + 16.0f, kFormWidth, 80.0f},
                  status);
    }
  }

  std::wstring InputText() const override
  {
    // 结束编辑后仍返回地址框内容（验收要「提交后保留文本」；端口框只在编辑时优先）。
    return m_editing == 1 ? m_port.Text() : m_host.Text();
  }

  bool Editing() const override { return m_editing >= 0; }

  std::string DebugState() const override
  {
    return "host=" + Narrow(m_host.Text()) + " port=" + Narrow(m_port.Text()) +
           " https=" + (m_https ? "1" : "0") + " editing=" + std::to_string(m_editing) +
           " shift=" + std::to_string(static_cast<int>(m_shift));
  }

  // 自测用：直接注入遮挡区顶边，验证「输入框让位」的坐标计算（键盘真实路径也走同一计算）。
  void DebugInjectOccluded(float topY) override { m_forcedOccludedTop = topY; }

private:
  float m_formTop = 260.0f;
  static constexpr float kFormWidth = 540.0f;
  static constexpr float kFormTop = 260.0f;
  static constexpr float kFormHeight = 436.0f; // 表单从 label 顶到 connect 底（官方实测）
  // SwitchCompat 的实测尺寸：开关宽取 max(switchMinWidth 52dp, 拇指 32dp×2) = 64dp。
  static constexpr float kSwitchWidth = 64.0f;
  static constexpr float kSwitchHeight = 32.0f;

  bool CaretVisible() const { return m_blink < 0.5; }

  void BeginField(int index)
  {
    if (m_editing == index) return;
    if (m_editing == 0) m_host.EndEdit(false);
    if (m_editing == 1) m_port.EndEdit(false);
    m_editing = -1;
    TextEditBox& box = (index == 0) ? m_host : m_port;
    const Rect rect = (index == 0) ? m_hostRect : m_portRect;
    if (box.BeginEdit(rect))
    {
      m_editing = index;
      m_blink = 0.0;
      FnTv::Log("UI 添加服务器：开始编辑 %s", index == 0 ? "地址" : "端口");
    }
  }

  void OnFieldClosed(int index, TextInputCloseReason reason)
  {
    if (m_editing != index) return;
    m_editing = -1;
    FnTv::Log("UI 添加服务器：结束编辑 %s reason=%d", index == 0 ? "地址" : "端口",
              static_cast<int>(reason));
    if (reason == TextInputCloseReason::Submitted)
    {
      const std::string next = (index == 0) ? "add-port" : "add-connect";
      Host().Focus().SetFocusById(next);
    }
  }

  void ToggleProtocol()
  {
    m_https = !m_https;
    ApplyProtocolToPort();
    FnTv::Log("UI 添加服务器：协议 -> %s", m_https ? "https" : "http");
  }

  // 官方只在端口还是 5666/5667 时改写文本框内容，其余情况只换 hint（不动用户手输的端口）。
  void ApplyProtocolToPort()
  {
    const std::wstring want = m_https ? L"5667" : L"5666";
    const std::wstring current = m_port.Text();
    if (current == L"5666" || current == L"5667")
    {
      m_port.SetText(want);
    }
  }

  static bool IsValidHostChar(wchar_t c)
  {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') ||
           c == L'.' || c == L'-' || c == L':' || c == L'_';
  }

  void Connect()
  {
    if (m_busy) return;
    std::string raw = Narrow(m_host.Text());
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) raw.erase(raw.begin());
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) raw.pop_back();

    if (raw.empty())
    {
      SetStatus(L"请输入 IP / FN ID / 域名");
      Host().Focus().SetFocusById("add-host");
      return;
    }
    for (char c : raw)
    {
      if (static_cast<unsigned char>(c) >= 0x80 ||
          !(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == ':' ||
            c == '_'))
      {
        SetStatus(L"服务器地址只能填 IP / FN ID / 域名（不要带中文标点或空格）");
        Host().Focus().SetFocusById("add-host");
        return;
      }
    }

    std::string scheme = m_https ? "https://" : "http://";
    if (raw.rfind("http://", 0) == 0) { scheme.clear(); raw = raw.substr(7); }
    else if (raw.rfind("https://", 0) == 0) { scheme.clear(); raw = raw.substr(8); }

    bool hasPort = false;
    const size_t colon = raw.rfind(':');
    if (colon != std::string::npos && colon + 1 < raw.size())
    {
      bool digits = true;
      for (size_t i = colon + 1; i < raw.size(); ++i)
        if (!std::isdigit(static_cast<unsigned char>(raw[i]))) digits = false;
      hasPort = digits;
    }

    std::string port = Narrow(m_port.Text());
    if (port.empty()) port = m_https ? "5667" : "5666";
    int portNumber = 0;
    try { portNumber = std::stoi(port); } catch (...) { portNumber = -1; }
    if (portNumber < 0 || portNumber > 65535)
    {
      SetStatus(L"请输入 0 到 65535 范围内的端口");
      Host().Focus().SetFocusById("add-port");
      return;
    }

    const std::string host = (scheme.empty() ? std::string() : scheme) + raw +
                             (hasPort ? std::string() : ":" + port);
    m_busy = true;
    m_status.clear();
    m_connectSeq++;

    auto token = m_token;
    const unsigned epoch = m_epoch;
    const unsigned seq = m_connectSeq;
    MessageQueue* queue = &Host().Messages();
    FnTv::Log("UI 添加服务器：校验 %s", host.c_str());
    // 回调在工作线程；UI 闭包先看存活/序号，再碰成员。
    Host().Context().vod.GetServerConfigAsync(
        host, [this, queue, token, epoch, seq, host, portNumber](ApiResult result,
                                                                 std::string serverName) {
          queue->Post(0, [this, token, epoch, seq, host, portNumber,
                          result, serverName = std::move(serverName)]() mutable {
            if (!token->alive || epoch != m_epoch || seq != m_connectSeq) return;
            m_busy = false;
            if (!result.transportOk)
            {
              SetStatus(L"连不上这台服务器");
              FnTv::Log("UI 添加服务器：连接失败（transport）");
              return;
            }
            if (result.code != 0)
            {
              SetStatus(L"服务器返回错误（code=" + std::to_wstring(result.code) + L"）");
              FnTv::Log("UI 添加服务器：连接失败 code=%d", result.code);
              return;
            }
            if (serverName.empty()) serverName = host;
            Host().Context().servers.Add(ServerEntry{serverName, host, static_cast<uint16_t>(portNumber), {}});
            SetPendingServer(host, serverName);
            FnTv::Log("UI 添加服务器：成功 %s（%s）", host.c_str(), serverName.c_str());
            Host().Nav().Pop();
          });
        });
  }

  void SetStatus(std::wstring text)
  {
    m_status = std::move(text);
    m_statusSeconds = 0.0;
  }

  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  unsigned m_connectSeq = 0;
  TextEditBox m_host;
  TextEditBox m_port;
  int m_editing = -1;
  bool m_https = true;
  bool m_busy = false;
  double m_blink = 0.0;
  float m_shift = 0.0f;
  float m_forcedOccludedTop = -1.0f;
  Rect m_hostRect{};
  Rect m_portRect{};
  Rect m_protocolRect{};
  Rect m_connectRect{};
  std::wstring m_status;
  double m_statusSeconds = 0.0;
};

UI_REGISTER_SCREEN("server-add", ServerAddScreen, false);

} // namespace
} // namespace ui::screens
