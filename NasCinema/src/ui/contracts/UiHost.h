// SPDX-License-Identifier: AGPL-3.0-or-later
// 宿主契约：App.cpp 只调这一层（Init / Input / Frame / Render / Shutdown）。
// 分层、线程与生命周期约定见下文与 UiTypes.h。
//
// 与现有渲染循环的关系：App::Run() 的主循环形状不变（FrameMove → Render → Present），
// 只是在 Render 前后插入 UI：
//     uiHost->Input();                 // 消费本帧输入（含手柄重复、摇杆）
//     uiHost->Frame(dtSeconds);        // 状态机/动画推进（不做 I/O）
//     uiHost->Render();                // 内部经 IDrawContextFactory 画到当前后缓冲
// 播放层的调用（OpenFile 等阻塞操作）由 UI 层投递给工作线程，这些函数里不阻塞。
#pragma once

#include "ui/contracts/IDrawContext.h"
#include "ui/contracts/IInputSource.h"
#include "ui/contracts/IPlaybackBridge.h"
#include "ui/contracts/IPosterLoader.h"
#include "ui/contracts/ITextInput.h"
#include "ui/contracts/IUiServices.h"
#include "ui/contracts/IVodApi.h"
#include "ui/contracts/IWatchedState.h"

#include <memory>

namespace DX
{
class DeviceResources; // 前向声明：只传引用，不 include（避免 UI 契约依赖渲染实现头）
}

namespace ui
{

class IDrawContextFactory;

// 屏的上下文（屏幕层拿到一切服务的唯一途径）。
//
// 谁构造 / 谁持有：
//   host 在 `IUiHost::Init` 里创建并持有（与 IUiServices/IPlaybackBridge 等一起，生命周期 = 整个 App 会话）；
//   `draw` 由 host 每帧从 IDrawContextFactory 取（只在 Render 期间有效）。
// 生命周期与传递：
//   屏幕实例只在 `OnEnter(ctx)` 到 `OnLeave()` 之间存活；host 在 Push/Pop 时把同一个 ScreenContext 传给新屏；
//   屏不得把任何 `&` 存到成员里跨帧/跨屏使用，需要时在每次 OnEnter/Render 用参数重取。
// 线程：ScreenContext 的成员函数调用都发生在 UI 线程；异步回调本身在工作线程，屏必须自行回投。
struct ScreenContext
{
  IVodApi& vod;              // 领域 API（唯一可调服务端的地方）
  IWatchedState& watched;    // 本次会话的已看覆盖层（导航栈里旧列表的即时同步）
  ISession& session;         // host/user/token（ClearToken 只删 token）
  IServerBook& servers;      // 连过的服务器（最多 8 条）
  IAccountBook& accounts;    // 连过的账号
  ISearchHistory& search;    // 搜索历史
  IPlaybackBridge& playback; // 播放桥（含 Capability / Display）
  ITextInput& textInput;     // 文本输入（系统虚拟键盘；由上层注入，见 Init）
  // 服务门面入口：Images() / Bitmaps() / Posters() / Qr() / Discovery()（t91 收口）。
  // services 再加门面只需改 IUiServices，不用再动 ScreenContext 与 host 装配。
  IUiServices& services;
  IDrawContext& draw;        // 仅 Render 阶段有效
};

class IUiHost
{
public:
  virtual ~IUiHost() = default;

  // 一次性初始化：注入渲染后端、服务、输入、播放桥；App 持有 DeviceResources。
  // textInput 由上层注入并持有：UWP 宿主传 SystemTextInput（要 CoreWindow/TSF），
  // 离屏自检传测试替身（控制台进程拉不起系统键盘）。
  virtual bool Init(DX::DeviceResources& resources,
                    IDrawContextFactory& drawContexts,
                    IUiServices& services,
                    IPlaybackBridge& playback,
                    IInputSource& input,
                    ITextInput& textInput) = 0;

  // 每帧：把 IInputSource 里积累的事件喂给 UI（App 已把 CoreWindow 事件 Push 进去）
  virtual void Input() = 0;

  // 每帧：状态机/动画推进（dt 秒）。不得做 I/O、不得等锁
  virtual void Frame(double dtSeconds) = 0;

  // 每帧：画到当前后缓冲（内部 Acquire/Release IDrawContext，不 Present）
  virtual void Render() = 0;

  // 退出前：解绑、停工作线程、释放纹理（幂等）
  virtual void Shutdown() = 0;

  // 诊断：当前屏名（写日志/自测断言用）
  virtual char const* CurrentScreenName() const = 0;
};

// 框架成员实现；App 只调这个工厂
std::unique_ptr<IUiHost> CreateUiHost();

} // namespace ui
