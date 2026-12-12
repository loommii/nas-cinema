// SPDX-License-Identifier: AGPL-3.0-or-later
// 焦点系统：2D 方向导航（DPad/左摇杆）+ 焦点记忆 + 统一焦点框。
//
// 两种注册方式（同一次布局内可混用）：
//   · 元素树：Control::RegisterFocus 自动把控件登记进来（矩形取 Arrange 后的 Bounds）；
//   · 立即模式屏：屏在 Layout 里调 Add(id, rect, activate)，矩形由屏自己算（滚动/变换也由屏算好）。
// 一帧内的顺序由 host 保证：Layout（注册）→ Resolve/EndFrame（解析焦点）→ Render（此时
// IsFocused() 已是本帧结果，聚焦态不会慢一帧）→ DrawRing（最后画，盖在内容上）。
//
// 模态作用域照 Kodi 的对话框窗口（`CGUIWindowManager::m_activeDialogs`）：
//   · 页面是 base 作用域；`PushModal()` 压入一个模态作用域，`AddModal()` 注册的条目属于栈顶；
//   · 只有栈顶参与导航/确认/兜底/焦点框，页面条目仍注册、仍绘制，但方向键到不了；
//   · `PopModal()` 弹出栈顶，并把打开它时的焦点记为 pending，等目标重新注册后恢复；
//   · 作用域可嵌套（例如设置面板上再弹确认框），关闭时逐层恢复。
//
// 方向导航照官方的两层做法（Android `FocusFinder` + Leanback 的行容器）：
//   · 同一个 `row` 里的条目是一条横向行：LEFT/RIGHT 只在本行内按 `FocusFinder` 走；
//     行末没有候选时，声明了 `rowWrap` 的行（网格）环绕到相邻行的首/尾项，其它行到头即停。
//   · 没指定 `row` 的条目自成一行（等价于纯 `FocusFinder`），布局类页面不用改代码。
//   · UP/DOWN 先在「行」这一级按 `FocusFinder` 选目标行，再在行内优先取该行上次的焦点
//     （Leanback 的行记忆：从下面回到某一行时回到你离开时的那一项，而不是几何对齐的那项）。
#pragma once

#include "ui/contracts/IInputSource.h"
#include "ui/contracts/UiTypes.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ui
{

class Control;
class RenderFrame;

// 聚焦放大的两条官方曲线（都吃 dt，FocusManager 自己推时间）：
//   Leanback —— 150 ms、AccelerateDecelerateInterpolator（`BrowseItemFocusHighlight`，多数页面）；
//   ListCard —— 120 ms、DecelerateInterpolator（首页卡片 `O4.a(view, 1.1f)`）。
enum class ZoomTiming
{
  Leanback = 0,
  ListCard,
};

struct FocusEntry
{
  std::string id;
  Rect rect{};
  bool enabled = true;
  std::function<void()> activate;
  std::function<void(bool)> onFocusChanged;
  // 控件自带的按键钩子（在几何寻路之前调用）：返回 true = 已消费。
  // 用于「筛选最后一行 DOWN 先收起面板，再进网格」这类屏级边缘行为。
  std::function<bool(Key)> onDirection;
  Control* control = nullptr;
  float ringRadius = 0.0f;
  // 焦点作用域：0 = 页面；>0 = PushModal 分配的模态层序号。
  // 只有栈顶作用域参与导航/确认/兜底；模态层里的条目不会和页面条目竞争。
  uint64_t layer = 0;
  // 所属横向行（空 = 自成一行）；同一行的条目在 LEFT/RIGHT 时互相竞争。
  std::string row;
  // 行末 LEFT/RIGHT 是否环绕到相邻行（官方网格：RIGHT 到行尾 → 下一行第一项）。
  bool rowWrap = false;
  // 聚焦放大倍率（1 = 不放大）。官方 Leanback 按控件档位放大（`lb_focus_zoom_factor_*`）：
  // 默认 110%、编辑框与更多页 106%、设置页 102%……。
  // 只缩放绘制，布局矩形与方向导航都不变。
  float zoom = 1.0f;
  // 放大动画的时长与曲线（官方首页与 Leanback 页不同，见 ZoomTiming）。
  ZoomTiming zoomTiming = ZoomTiming::Leanback;
  // 父项 id（空 = 顶层）。卡片内动作按钮这类「只在父项聚焦时才有意义」的子项：
  // 只能从父项按 DOWN 进入、其它方向先回父项；不参与行的几何竞争。
  std::string parent;
};

class FocusManager
{
public:
  // 帧开始：清空本帧注册项；上一帧的 m_active 保留给输入期使用。
  void BeginFrame();
  // 立即模式注册（id 必须稳定：焦点记忆/返回恢复都按 id；空 id 用对象地址生成临时 id）。
  // ringRadius < 0 = 控件自绘焦点态（默认）：边框式/填充式控件由屏自己画焦点感。
  // 只有「自身没有任何焦点视觉」的控件才传 ≥0 的值，让 FocusManager 在 rect 外画一圈白框。
  void Add(std::string id, Rect rect, bool enabled, std::function<void()> activate,
           std::function<void(bool)> onFocusChanged = {}, float ringRadius = -1.0f,
           std::string row = {}, bool rowWrap = false, float zoom = 1.0f,
           ZoomTiming zoomTiming = ZoomTiming::Leanback,
           std::function<bool(Key)> onDirection = {});
  // 注册到栈顶模态作用域；没有模态作用域时按页面条目处理（屏的调用错误，日志会提示）。
  void AddModal(std::string id, Rect rect, bool enabled, std::function<void()> activate,
                std::function<void(bool)> onFocusChanged = {}, float ringRadius = -1.0f,
                std::string row = {}, bool rowWrap = false, float zoom = 1.0f,
                ZoomTiming zoomTiming = ZoomTiming::Leanback,
                std::function<bool(Key)> onDirection = {});
  // Kodi 式模态作用域：Push 时记住当前焦点作为「打开者」，Pop 时恢复。
  // 只有栈顶作用域可被方向键/确认键访问；下层的条目仍保留在列表中但不参与竞争。
  void PushModal(std::string_view id);
  void PopModal();
  bool HasModal() const { return !m_modalScopes.empty(); }
  // 子项：只在父项聚焦时可用（卡片内「退出登录」这类按钮）。
  // 父项聚焦时按 DOWN 进入子项；子项上按 UP/LEFT/RIGHT 先回父项；子项不参与行的几何搜索。
  // 父项存在子项时 `IsFocused(父项)` 仍为 true（对齐 Android：子项有焦点时父项也是 focused）。
  void AddChild(std::string id, Rect rect, std::string parentId, std::function<void()> activate,
                float ringRadius = -1.0f, float zoom = 1.0f);
  void AddControl(Control& control);
  // 帧内所有注册完成后调用：解析焦点（优先 pending id → 保持原焦点 → 第一个可用项）。
  void EndFrame();

  // 焦点记忆：目标控件本帧还没注册时记为 pending，等下一帧注册后生效。
  bool SetFocusById(std::string_view id);

  // 聚焦放大的动画（150 ms、AccelerateDecelerate，照官方 `BrowseItemFocusHighlight`）。
  // FocusManager 不持有时钟：由 host 每帧推进；自测截图前先 FinishAnimations()。
  void Frame(double dtSeconds);
  // 当前放大倍率（动画中间值）；没声明 zoom 的控件恒为 1。
  float ZoomOf(std::string_view id) const;
  // 跳过动画直接到位（自测截图 / 离屏渲染用）。
  void FinishAnimations();

  std::string const& FocusedId() const { return m_focusId; }
  bool HasFocus() const { return !m_focusId.empty(); }
  bool IsFocused(std::string_view id) const;
  Rect FocusedRect() const;
  Control* FocusedControl() const;

  // 方向导航/确认。没有焦点时自动聚焦第一个可用项（避免「首启按 A 无反应」）。
  bool Move(Key key);
  // Tab 序：按控件声明顺序前进/后退（无环绕；到边界返回 false）。
  bool MoveTab(bool forward);
  bool Activate();

  // 在屏内容之后画焦点框（统一走 IDrawContext::DrawFocusRing）。
  void DrawRing(RenderFrame& rf);

  void Clear();
  size_t Count() const { return m_active.size(); }
  std::vector<FocusEntry> const& Entries() const { return m_active; }

private:
  // 一个模态作用域。serial 用作 FocusEntry.layer，弹出后不复用，避免旧 m_active 条目误命中。
  struct ModalScope
  {
    uint64_t serial = 0;
    std::string id;
    std::string restoreFocusId;
  };

  void AddEntry(std::string id, Rect rect, bool enabled, std::function<void()> activate,
                std::function<void(bool)> onFocusChanged, float ringRadius, std::string row,
                bool rowWrap, float zoom, ZoomTiming zoomTiming, uint64_t layer,
                std::function<bool(Key)> onDirection);
  uint64_t ActiveLayer() const
  {
    return m_modalScopes.empty() ? 0 : m_modalScopes.back().serial;
  }
  bool InActiveLayer(FocusEntry const& entry) const { return entry.layer == ActiveLayer(); }
  FocusEntry* FindInActiveLayer(std::vector<FocusEntry>& list, std::string_view id);
  FocusEntry const* FindInActiveLayer(std::vector<FocusEntry> const& list,
                                      std::string_view id) const;
  // 一行横向条目（`row` 相同的条目 + 行矩形/环绕标记）。
  struct RowInfo
  {
    std::string id;
    Rect bounds{};
    bool wrap = false;
    std::vector<size_t> members; // m_active 下标
  };

  FocusEntry* Find(std::vector<FocusEntry>& list, std::string_view id);
  FocusEntry const* Find(std::vector<FocusEntry> const& list, std::string_view id) const;
  void Apply(std::vector<FocusEntry>& list, FocusEntry* entry, bool notify);
  void SetFocusedControl(Control* control, bool focused);
  bool ComputeDirection(Key key, float& dx, float& dy) const;
  // 本帧焦点项按 `row` 归并成行（空 row 的条目自成一行）。
  void BuildRows();
  RowInfo* RowOf(FocusEntry const& entry);
  FocusEntry* BestInRow(RowInfo const& row, FocusEntry const& source, int dir);
  RowInfo* BestRowInDirection(RowInfo const& source, int dir);
  RowInfo* AdjacentRow(RowInfo const& source, int delta);
  FocusEntry* EdgeOfRow(RowInfo const& row, bool first);
  int IndexInRow(RowInfo const& row, FocusEntry const& entry);
  FocusEntry* MemberAt(RowInfo const& row, int index);

  std::vector<FocusEntry> m_frame;
  std::vector<FocusEntry> m_active;
  std::string m_focusId;
  std::string m_pendingFocusId;
  std::vector<ModalScope> m_modalScopes;
  uint64_t m_nextScopeSerial = 1;
  std::vector<RowInfo> m_rows;
  // 行 id → 上次在这一行里的焦点 id（Leanback 的行记忆）。
  std::unordered_map<std::string, std::string> m_rowMemory;

  // 每个 id 的放大动画（进入/离开焦点各一条）；到位且目标为 1 的条目会被删掉。
  struct ZoomAnim
  {
    float from = 1.0f;
    float to = 1.0f;
    float t = 1.0f; // 0..1，1 = 到位
    float seconds = 0.150f;
    bool decelerate = false; // false = AccelerateDecelerate（Leanback）、true = Decelerate（首页卡）
  };
  void StartZoom(std::string const& id, float target);
  static float ZoomValue(ZoomAnim const& anim);
  std::unordered_map<std::string, ZoomAnim> m_zoom;
};

} // namespace ui
