// SPDX-License-Identifier: AGPL-3.0-or-later
// 屏接口：屏幕层只写「布局 + 数据绑定 + 交互」，服务都从 ScreenContext 拿（契约见 ui/contracts/UiHost.h）。
//
// 生命周期：Push 时创建实例并 OnEnter；Pop 时 OnLeave 后销毁。
// 一帧的调用顺序由 UiHost 保证：Layout（算矩形 + 向 Focus 注册）→ 焦点解析 → Render（画）
// → 焦点框（框架统一画）。这样聚焦态不会慢一帧。
//
// 立即模式与元素树两条路都支持：
//   · 立即模式（t79 屏的主路）：Layout 里算矩形并 Focus().Add(id, rect, activate...)；
//     Render 里直接 Draw。滚动用 ScrollModel + PushScroll。
//   · 元素树：Layout 里 root.Measure/Arrange + root.RegisterFocus(focus)；
//     Render 里 root.Render(rf)。
#pragma once

#include "ui/contracts/IInputSource.h"
#include "ui/contracts/UiHost.h" // ScreenContext
#include "ui/contracts/UiTypes.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ui
{

class Navigation;
class FocusManager;
class MessageQueue;
class Animator;
class RenderFrame;
class TextMetrics;

// 呈现状态：Desktop = 普通页面；Playback = 视频播放中（App 先画视频层，UI 只画 HUD）。
enum class PresentationMode
{
  Desktop = 0,
  Playback,
};

// 屏参数：只装 guid/标题/父目录/库名这类小值，不装大对象或裸指针（跨帧存活靠导航栈）。
struct ScreenParams
{
  std::string guid;
  std::string parentGuid;
  std::string title;
  std::string type;
  std::string library;
  std::string query;
  int index = 0;
  std::vector<std::pair<std::string, std::string>> extra;

  std::string Get(std::string_view key, std::string fallback = {}) const
  {
    for (auto const& kv : extra)
    {
      if (kv.first == key) return kv.second;
    }
    return fallback;
  }
};

// 屏拿框架能力的接口（导航/焦点/消息/退出）。与 ScreenContext（服务层）分开，避免把 UI 内部
// 对象塞进契约。屏通过 Screen::Host() 访问。
class ScreenHost
{
public:
  virtual ~ScreenHost() = default;
  virtual Navigation& Nav() = 0;
  virtual FocusManager& Focus() = 0;
  virtual MessageQueue& Messages() = 0;
  virtual Animator& Anim() = 0;
  virtual ScreenContext& Context() = 0;
  // 窗口级轻提示：跨屏存活、不占焦点。样式由 host 统一（见 ui/host/ToastHost.h）。
  virtual void ShowToast(std::wstring text) = 0;
  virtual PresentationMode Presentation() const = 0;
  virtual void RequestExit() = 0;
};

class Screen
{
public:
  virtual ~Screen() = default;

  // 稳定 id（与 ScreenRegistry 注册名一致）；用于日志与焦点记忆。
  virtual std::string_view Id() const = 0;
  virtual char const* DebugName() const { return "screen"; }

  virtual void OnEnter(ScreenContext& ctx, ScreenParams const& params) = 0;
  virtual void OnLeave(ScreenContext& ctx) = 0;

  // 上层屏被 Pop 后重新露出本屏时调用（本屏没有 OnLeave，所以数据可能已过期）。
  // 典型场景：播放页退出后回来，「继续观看」进度、已看角标要更新。
  // 默认空实现：不关心数据新鲜度的屏不用改。
  virtual void OnResume(ScreenContext& ctx) { (void)ctx; }

  // 帧状态推进（动画/计时；不要做 I/O）。
  virtual void Frame(ScreenContext& ctx, double dtSeconds)
  {
    (void)ctx;
    (void)dtSeconds;
  }

  // 布局：只算矩形 + 注册焦点；不绘制。canvas 恒为 1920×1080。
  virtual void Layout(ScreenContext& ctx, TextMetrics& tm, Size canvas)
  {
    (void)ctx;
    (void)tm;
    (void)canvas;
  }

  virtual void Render(ScreenContext& ctx, RenderFrame& rf) = 0;

  // 返回 true = 已消费。分发顺序（见 UiHostImpl::Dispatch）：文本输入最前；A/Enter、方向键、
  // B 都是屏的 OnInput 先拿到，未消费再走框架（A 激活焦点、方向键移焦点、B 层级返回）；
  // X/Y/Menu/View 等其余键只交给屏。屏要做 A/Enter 的短按/长按互斥，用 framework/LongPressGesture：
  // 在 KeyDown 就消费事件并锁定目标，在它返回 Tap 时自行补发激活（账号页、播放页字幕行即如此；
  // 否则 KeyDown 未消费会被框架当帧 ActivateFocus，长按永远走不到）。
  virtual bool OnInput(ScreenContext& ctx, InputEvent const& ev)
  {
    (void)ctx;
    (void)ev;
    return false;
  }

  // 初始焦点 id；空 = 第一个可聚焦项。屏也可在 Layout 里 Focus().SetFocusById 显式指定。
  virtual std::string_view InitialFocusId() const { return {}; }

  // B 键的屏级处理（弹层关闭等）；返回 true = 已消费，框架不再 Pop。
  virtual bool OnBack(ScreenContext& ctx)
  {
    (void)ctx;
    return false;
  }

  // 由 Navigation 在 OnEnter 前注入；屏只存指针，不得把它传出屏生命周期。
  void Attach(ScreenHost& host) { m_host = &host; }
  ScreenHost& Host() { return *m_host; }

protected:
  ScreenHost* m_host = nullptr;
};

} // namespace ui
