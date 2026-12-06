// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ui/framework/Focus.h"

#include "Log.h"
#include "ui/framework/Animator.h"
#include "ui/framework/Element.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/Style.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace ui
{
namespace
{
// 官方 APK 没有自定义焦点搜索（全树搜不到 `focusSearch` / `KEYCODE_DPAD` 处理），
// 方向键完全由 Android 的 `FocusFinder` 决定（`View.focusSearch` → `findNextFocus`）。
// 这里按 AOSP 的同一套规则移植，判据只有三层：
//   1) 候选必须整体在方向上（`isCandidate`）；
//   2) 与源矩形在垂直轴上「同束」的候选优先（`beamBeats`）；
//   3) 同束时比 `13×主距² + 次距²`（主距=边缘到边缘，次距=中心线到中心线）。
//
// 自研的「方向点积 + 垂直权重 2.0 + 无重叠罚 600」已换掉：它会让整宽的输入框
// 按 DOWN 跳过同排的窄输入框、直接落到下方最宽的按钮上，与官方（先落窄的）不一致。
enum class Dir
{
  Left,
  Right,
  Up,
  Down
};

// AOSP `FocusFinder.isCandidate`：dest 是否至少有一部分在 src 的目标方向上。
bool IsCandidate(Rect const& src, Rect const& dest, Dir dir)
{
  switch (dir)
  {
  case Dir::Left:
    return (src.Right() > dest.Right() || src.x >= dest.Right()) && src.x > dest.x;
  case Dir::Right:
    return (src.x < dest.x || src.Right() <= dest.x) && src.Right() < dest.Right();
  case Dir::Up:
    return (src.Bottom() > dest.Bottom() || src.y >= dest.Bottom()) && src.y > dest.y;
  case Dir::Down:
    return (src.y < dest.y || src.Bottom() <= dest.y) && src.Bottom() < dest.Bottom();
  }
  return false;
}

// AOSP `beamsOverlap`：两个矩形在「垂直于移动方向」的轴上是否重叠。
bool BeamsOverlap(Rect const& src, Rect const& dest, Dir dir)
{
  if (dir == Dir::Left || dir == Dir::Right)
    return dest.Bottom() > src.y && dest.y < src.Bottom();
  return dest.Right() > src.x && dest.x < src.Right();
}

// AOSP `isToDirectionOf`：dest 是否完全在 src 的目标方向上（边界接触算在上）。
bool IsToDirectionOf(Rect const& src, Rect const& dest, Dir dir)
{
  switch (dir)
  {
  case Dir::Left:
    return src.x >= dest.Right();
  case Dir::Right:
    return src.Right() <= dest.x;
  case Dir::Up:
    return src.y >= dest.Bottom();
  case Dir::Down:
    return src.Bottom() <= dest.y;
  }
  return false;
}

// AOSP `majorAxisDistance`：源矩形朝目标方向的那条边 → 候选矩形近边，负数按 0 算。
float MajorAxisDistance(Rect const& src, Rect const& dest, Dir dir)
{
  float raw = 0.0f;
  switch (dir)
  {
  case Dir::Left: raw = src.x - dest.Right(); break;
  case Dir::Right: raw = dest.x - src.Right(); break;
  case Dir::Up: raw = src.y - dest.Bottom(); break;
  case Dir::Down: raw = dest.y - src.Bottom(); break;
  }
  return std::max(0.0f, raw);
}

// AOSP `majorAxisDistanceToFarEdge`：源边 → 候选远边，至少 1（用来和上面区分）。
float MajorAxisDistanceToFarEdge(Rect const& src, Rect const& dest, Dir dir)
{
  float raw = 0.0f;
  switch (dir)
  {
  case Dir::Left: raw = src.x - dest.x; break;
  case Dir::Right: raw = dest.Right() - src.Right(); break;
  case Dir::Up: raw = src.y - dest.y; break;
  case Dir::Down: raw = dest.Bottom() - src.Bottom(); break;
  }
  return std::max(1.0f, raw);
}

// AOSP `minorAxisDistance`：垂直于移动方向的中心线间距。
float MinorAxisDistance(Rect const& src, Rect const& dest, Dir dir)
{
  if (dir == Dir::Left || dir == Dir::Right)
    return std::abs((src.y + src.h * 0.5f) - (dest.y + dest.h * 0.5f));
  return std::abs((src.x + src.w * 0.5f) - (dest.x + dest.w * 0.5f));
}

// AOSP `getWeightedDistanceFor`：13 是官方注释里点名「调过、别乱改」的系数。
float WeightedDistance(Rect const& src, Rect const& dest, Dir dir)
{
  const float major = MajorAxisDistance(src, dest, dir);
  const float minor = MinorAxisDistance(src, dest, dir);
  return 13.0f * major * major + minor * minor;
}

// AOSP `beamBeats`：r1 独占源矩形的束时优先（纵向还要求 r1 比 r2 的远边更近）。
bool BeamBeats(Dir dir, Rect const& src, Rect const& r1, Rect const& r2)
{
  const bool r1InBeam = BeamsOverlap(src, r1, dir);
  const bool r2InBeam = BeamsOverlap(src, r2, dir);
  if (r2InBeam || !r1InBeam) return false;
  // r1 在束内、r2 不在：r2 若根本不在方向上，r1 直接赢。
  if (!IsToDirectionOf(src, r2, dir)) return true;
  // 横向：独占束就赢。
  if (dir == Dir::Left || dir == Dir::Right) return true;
  // 纵向：r1 还得比 r2 的远边更近，否则「正下方很远」会压过「斜下方很近」。
  return MajorAxisDistance(src, r1, dir) < MajorAxisDistanceToFarEdge(src, r2, dir);
}

// AOSP `isBetterCandidate`：r1 是否比当前最优 r2 更该拿走焦点。
bool IsBetterCandidate(Dir dir, Rect const& src, Rect const& r1, Rect const& r2)
{
  if (!IsCandidate(src, r1, dir)) return false;
  if (!IsCandidate(src, r2, dir)) return true;
  if (BeamBeats(dir, src, r1, r2)) return true;
  if (BeamBeats(dir, src, r2, r1)) return false;
  return WeightedDistance(src, r1, dir) < WeightedDistance(src, r2, dir);
}

// 行的矩形 = 行内所有条目矩形的并集（网格的一整行 / 列表的一整行）。
Rect UnionRect(Rect const& a, Rect const& b)
{
  const float x = std::min(a.x, b.x);
  const float y = std::min(a.y, b.y);
  const float r = std::max(a.Right(), b.Right());
  const float bottom = std::max(a.Bottom(), b.Bottom());
  return Rect{x, y, r - x, bottom - y};
}

// 搜索起点：AOSP 用一个「不可能」的矩形做当前最优（源矩形整体挪到反方向一侧），
// 于是第一个真正的候选必然胜过它。
Rect ImpossibleSource(Rect const& source, Dir dir)
{
  Rect rect = source;
  switch (dir)
  {
  case Dir::Left: rect.x += source.w + 1.0f; break;
  case Dir::Right: rect.x -= source.w + 1.0f; break;
  case Dir::Up: rect.y += source.h + 1.0f; break;
  case Dir::Down: rect.y -= source.h + 1.0f; break;
  }
  return rect;
}
} // namespace

void FocusManager::BeginFrame()
{
  m_frame.clear();
}

void FocusManager::Add(std::string id, Rect rect, bool enabled, std::function<void()> activate,
                       std::function<void(bool)> onFocusChanged, float ringRadius,
                       std::string row, bool rowWrap, float zoom, ZoomTiming zoomTiming,
                       std::function<bool(Key)> onDirection)
{
  AddEntry(std::move(id), rect, enabled, std::move(activate), std::move(onFocusChanged), ringRadius,
           std::move(row), rowWrap, zoom, zoomTiming, 0, std::move(onDirection));
}

void FocusManager::AddModal(std::string id, Rect rect, bool enabled,
                            std::function<void()> activate,
                            std::function<void(bool)> onFocusChanged, float ringRadius,
                            std::string row, bool rowWrap, float zoom, ZoomTiming zoomTiming,
                            std::function<bool(Key)> onDirection)
{
  // 没有 PushModal 就 AddModal 是屏的调用错误：按页面条目注册，避免焦点整层消失。
  // 正常路径不会走到这里；保留一行日志便于定位。
  if (m_modalScopes.empty()) FnTv::Log("WARN UI：AddModal 没有活动模态作用域，按页面条目注册");
  AddEntry(std::move(id), rect, enabled, std::move(activate), std::move(onFocusChanged), ringRadius,
           std::move(row), rowWrap, zoom, zoomTiming, ActiveLayer(), std::move(onDirection));
}

void FocusManager::AddEntry(std::string id, Rect rect, bool enabled,
                            std::function<void()> activate,
                            std::function<void(bool)> onFocusChanged, float ringRadius,
                            std::string row, bool rowWrap, float zoom, ZoomTiming zoomTiming,
                            uint64_t layer, std::function<bool(Key)> onDirection)
{
  FocusEntry entry;
  entry.id = id.empty() ? std::string("@unnamed") : std::move(id);
  entry.rect = rect;
  entry.enabled = enabled;
  entry.activate = std::move(activate);
  entry.onFocusChanged = std::move(onFocusChanged);
  entry.onDirection = std::move(onDirection);
  entry.ringRadius = ringRadius;
  entry.layer = layer;
  entry.row = std::move(row);
  entry.rowWrap = rowWrap;
  entry.zoom = zoom > 0.0f ? zoom : 1.0f;
  entry.zoomTiming = zoomTiming;
  m_frame.push_back(std::move(entry));
}

void FocusManager::PushModal(std::string_view id)
{
  ModalScope scope;
  scope.serial = m_nextScopeSerial++;
  scope.id = std::string(id);
  // 打开者焦点：优先当前焦点；若当前焦点还没解析（刚 SetFocusById），退回 pending。
  scope.restoreFocusId = m_focusId.empty() ? m_pendingFocusId : m_focusId;
  m_modalScopes.push_back(std::move(scope));
  // 模态层接管之前，页面 pending 不能再抢焦点；关闭时由 restoreFocusId 恢复。
  m_pendingFocusId.clear();
  FnTv::Log("UI 焦点：打开模态作用域 %s（第 %d 层）", m_modalScopes.back().id.c_str(),
            static_cast<int>(m_modalScopes.size()));
}

void FocusManager::PopModal()
{
  if (m_modalScopes.empty()) return;
  ModalScope scope = std::move(m_modalScopes.back());
  m_modalScopes.pop_back();
  // 只记 pending、不立即 apply：打开者可能正在异步重载（排序后排序胶囊会暂时消失），
  // 等它重新注册再恢复；期间 EndFrame 的兜底聚焦不会再触发 onFocusChanged。
  m_pendingFocusId = std::move(scope.restoreFocusId);
  FnTv::Log("UI 焦点：关闭模态作用域 %s（剩 %d 层）", scope.id.c_str(),
            static_cast<int>(m_modalScopes.size()));
}

void FocusManager::AddChild(std::string id, Rect rect, std::string parentId,
                            std::function<void()> activate, float ringRadius, float zoom)
{
  Add(std::move(id), rect, true, std::move(activate), {}, ringRadius, {}, false, zoom);
  if (!m_frame.empty()) m_frame.back().parent = std::move(parentId);
}

void FocusManager::AddControl(Control& control)
{
  FocusEntry entry;
  entry.id = control.Id();
  if (entry.id.empty())
  {
    // 没写 id 的控件用对象地址生成稳定 id：同一控件跨帧不变；但无法跨屏恢复焦点。
    entry.id = "@control:" + std::to_string(reinterpret_cast<uintptr_t>(&control));
  }
  entry.rect = control.FocusRingRect();
  entry.enabled = control.enabled;
  entry.control = &control;
  entry.ringRadius = control.FocusRingRadius();
  entry.activate = [&control]() { control.OnActivate(); };
  entry.onFocusChanged = [&control](bool focused) { control.OnFocusChanged(focused); };
  m_frame.push_back(std::move(entry));
}

FocusEntry* FocusManager::Find(std::vector<FocusEntry>& list, std::string_view id)
{
  for (auto& entry : list)
  {
    if (std::string_view(entry.id) == id) return &entry;
  }
  return nullptr;
}

FocusEntry const* FocusManager::Find(std::vector<FocusEntry> const& list, std::string_view id) const
{
  for (auto const& entry : list)
  {
    if (std::string_view(entry.id) == id) return &entry;
  }
  return nullptr;
}

FocusEntry* FocusManager::FindInActiveLayer(std::vector<FocusEntry>& list, std::string_view id)
{
  for (auto& entry : list)
  {
    if (entry.layer == ActiveLayer() && std::string_view(entry.id) == id) return &entry;
  }
  return nullptr;
}

FocusEntry const* FocusManager::FindInActiveLayer(std::vector<FocusEntry> const& list,
                                                  std::string_view id) const
{
  for (auto const& entry : list)
  {
    if (entry.layer == ActiveLayer() && std::string_view(entry.id) == id) return &entry;
  }
  return nullptr;
}

void FocusManager::SetFocusedControl(Control* control, bool focused)
{
  if (!control) return;
  control->m_focused = focused;
}

void FocusManager::Apply(std::vector<FocusEntry>& list, FocusEntry* entry, bool notify)
{
  (void)list;
  if (!entry) return;
  if (m_focusId == entry->id) return;

  // 先通知旧焦点：旧项还在 m_active 里。
  FocusEntry const* old = Find(m_active, m_focusId);
  if (old)
  {
    if (old->onFocusChanged) old->onFocusChanged(false);
    SetFocusedControl(old->control, false);
  }
  // 官方在同一处回调里起动画：旧项缩回 1.0，新项放大到自己的档位（150 ms）。
  // 卡片 ↔ 卡片内按钮之间移动时父项不算「失焦」（Android 里子项拿到焦点，父项仍是 focused），
  // 所以不缩回父项；回父项时 StartZoom 的目标没变，会自己跳过。
  const std::string oldId = m_focusId;
  if (!oldId.empty() && oldId != entry->id)
  {
    const bool enteringChild = !entry->parent.empty() && entry->parent == oldId;
    if (!enteringChild) StartZoom(oldId, 1.0f);
  }
  m_focusId = entry->id;
  StartZoom(m_focusId, entry->zoom);
  // 行记忆（Leanback 行为）：记住这一行最后一次的焦点，从别的行回来时优先回到它。
  if (!entry->row.empty()) m_rowMemory[entry->row] = entry->id;
  // 按键级验收用：焦点真正切换的唯一入口就在这里，日志里一眼能看出「这一下按到哪了」。
  FnTv::Log("UI 焦点 -> %s", m_focusId.c_str());
  if (notify && entry->onFocusChanged) entry->onFocusChanged(true);
  SetFocusedControl(entry->control, true);
}

void FocusManager::EndFrame()
{
  if (m_active.empty() && m_frame.empty())
  {
    m_focusId.clear();
    m_rows.clear();
    return;
  }

  const uint64_t activeLayer = ActiveLayer();
  std::string targetId;
  bool fallback = false;

  // pending 只在「目标属于当前作用域」时生效；下层/上层的目标保留到作用域切换后再解析。
  if (!m_pendingFocusId.empty())
  {
    FocusEntry* pending = Find(m_frame, m_pendingFocusId);
    if (pending && pending->layer == activeLayer)
    {
      targetId = m_pendingFocusId;
      m_pendingFocusId.clear();
    }
  }
  if (targetId.empty() && !m_focusId.empty())
  {
    FocusEntry* current = Find(m_frame, m_focusId);
    if (current && current->layer == activeLayer) targetId = m_focusId;
  }
  if (targetId.empty())
  {
    fallback = true;
    for (auto& entry : m_frame)
    {
      if (entry.layer == activeLayer && entry.enabled && !entry.rect.IsEmpty())
      {
        targetId = entry.id;
        break;
      }
    }
    if (targetId.empty())
    {
      for (auto& entry : m_frame)
      {
        if (entry.layer == activeLayer && entry.enabled)
        {
          targetId = entry.id;
          break;
        }
      }
    }
  }

  // 目标不可用（被禁用/隐藏/还没注册）时退回当前作用域的第一个可用项；
  // pending 保留等未来帧。这里的兜底是框架行为，不是用户选择：不能触发 onFocusChanged
  // （收藏页 tab 条是「焦点即选中」，兜底聚焦到 tab0 会被误当成用户切到「全部」）。
  FocusEntry* target = targetId.empty() ? nullptr : Find(m_frame, targetId);
  if (target && target->enabled)
  {
    // 移动 m_frame 之前先切换焦点（旧焦点在 m_active 里，通知顺序正确）。
    Apply(m_frame, target, !fallback);
  }
  else
  {
    FocusEntry const* old = Find(m_active, m_focusId);
    if (old)
    {
      if (old->onFocusChanged) old->onFocusChanged(false);
      SetFocusedControl(old->control, false);
    }
    m_focusId.clear();
  }

  m_active = std::move(m_frame);
  m_frame.clear();
  BuildRows();
}

bool FocusManager::SetFocusById(std::string_view id)
{
  if (id.empty()) return false;
  m_pendingFocusId = std::string(id);

  // 若本帧已注册（屏幕在 Layout 里调用），立即解析；否则等下一帧 EndFrame。
  FocusEntry* entry = Find(m_frame, id);
  if (!entry) entry = Find(m_active, id);
  if (!entry || !entry->enabled) return false;

  // 模态层打开时只能立即聚焦栈顶层；页面目标只记 pending，等 PopModal 后再落地。
  if (entry->layer != ActiveLayer()) return false;

  Apply(m_active, entry, true);
  m_pendingFocusId.clear();
  return true;
}

bool FocusManager::IsFocused(std::string_view id) const
{
  if (m_focusId.empty()) return false;
  FocusEntry const* focused = Find(m_active, m_focusId);
  // 焦点在模态层时，页面条目一律不算 focused（模态层尚未解析的那一帧也一样）。
  if (!focused || !InActiveLayer(*focused)) return false;
  if (std::string_view(m_focusId) == id) return true;
  // Android 语义：子项拿到焦点时父项仍是 focused（这样卡片的边框/缩放不会掉）。
  return !focused->parent.empty() && focused->parent == id;
}

Rect FocusManager::FocusedRect() const
{
  FocusEntry const* entry = Find(m_active, m_focusId);
  return entry && InActiveLayer(*entry) ? entry->rect : Rect{};
}

Control* FocusManager::FocusedControl() const
{
  FocusEntry const* entry = Find(m_active, m_focusId);
  return entry && InActiveLayer(*entry) ? entry->control : nullptr;
}

bool FocusManager::ComputeDirection(Key key, float& dx, float& dy) const
{
  dx = 0.0f;
  dy = 0.0f;
  switch (key)
  {
  case Key::DPadUp:
  case Key::LeftThumbUp:
  case Key::Up:
    dy = -1.0f;
    return true;
  case Key::DPadDown:
  case Key::LeftThumbDown:
  case Key::Down:
    dy = 1.0f;
    return true;
  case Key::DPadLeft:
  case Key::LeftThumbLeft:
  case Key::Left:
    dx = -1.0f;
    return true;
  case Key::DPadRight:
  case Key::LeftThumbRight:
  case Key::Right:
    dx = 1.0f;
    return true;
  default:
    return false;
  }
}

void FocusManager::BuildRows()
{
  m_rows.clear();
  for (size_t i = 0; i < m_active.size(); ++i)
  {
    FocusEntry const& entry = m_active[i];
    if (!InActiveLayer(entry)) continue;
    if (!entry.enabled || entry.rect.IsEmpty()) continue;
    // 子项不进行：它只是父项内部的一层，不该参与行间/行内的几何竞争。
    if (!entry.parent.empty()) continue;
    const std::string key = entry.row.empty() ? ("@" + entry.id) : entry.row;
    RowInfo* row = nullptr;
    for (auto& candidate : m_rows)
    {
      if (candidate.id == key)
      {
        row = &candidate;
        break;
      }
    }
    if (!row)
    {
      m_rows.push_back(RowInfo{key, entry.rect, entry.rowWrap, {}});
      row = &m_rows.back();
    }
    else
    {
      row->bounds = UnionRect(row->bounds, entry.rect);
      row->wrap = row->wrap || entry.rowWrap;
    }
    row->members.push_back(i);
  }
}

FocusManager::RowInfo* FocusManager::RowOf(FocusEntry const& entry)
{
  const std::string key = entry.row.empty() ? ("@" + entry.id) : entry.row;
  for (auto& row : m_rows)
  {
    if (row.id == key) return &row;
  }
  return nullptr;
}

// 行内按方向找下一个（行末/行首都找不到就返回空）。
FocusEntry* FocusManager::BestInRow(RowInfo const& row, FocusEntry const& source, int dir)
{
  const Dir direction = static_cast<Dir>(dir);
  Rect bestRect = ImpossibleSource(source.rect, direction);
  FocusEntry* best = nullptr;
  for (size_t index : row.members)
  {
    FocusEntry& candidate = m_active[index];
    if (&candidate == &source || candidate.rect.IsEmpty()) continue;
    if (!IsBetterCandidate(direction, source.rect, candidate.rect, bestRect)) continue;
    bestRect = candidate.rect;
    best = &candidate;
  }
  return best;
}

// 在「行」这一级选目标行：用行矩形按同一套 FocusFinder 规则比较。
FocusManager::RowInfo* FocusManager::BestRowInDirection(RowInfo const& source, int dir)
{
  const Dir direction = static_cast<Dir>(dir);
  // 行是竖向堆叠的一维结构：竖向移动只该比「垂直方向有多近」，不该把行矩形整个丢进
  // FocusFinder 的加权距离。超宽行会出反效果 —— 首页「继续播放」一行 22 张卡、行矩形宽 9xxx，
  // 行中心偏到 4800，加权距离（13×major² + minor²）反而输给下面那行，实测首按 DOWN 会跳过
  // 第一行、直接落到「媒体库」。这里改成：先按行顶/行底的垂直距离取最近，同距再看横向中心。
  RowInfo* best = nullptr;
  float bestMajor = 0.0f;
  float bestMinor = 0.0f;
  for (auto& row : m_rows)
  {
    if (&row == &source || row.bounds.IsEmpty()) continue;
    if (!IsToDirectionOf(source.bounds, row.bounds, direction)) continue;
    const float major = MajorAxisDistance(source.bounds, row.bounds, direction);
    const float minor = MinorAxisDistance(source.bounds, row.bounds, direction);
    const bool better = !best || major < bestMajor - 0.5f ||
                        (std::abs(major - bestMajor) <= 0.5f && minor < bestMinor);
    if (!better) continue;
    best = &row;
    bestMajor = major;
    bestMinor = minor;
  }
  if (best) return best;
  // 竖向有重叠的行（例如整块网格）：退回 AOSP 的几何比较，保持旧行为。
  Rect bestRect = ImpossibleSource(source.bounds, direction);
  for (auto& row : m_rows)
  {
    if (&row == &source || row.bounds.IsEmpty()) continue;
    if (!IsBetterCandidate(direction, source.bounds, row.bounds, bestRect)) continue;
    bestRect = row.bounds;
    best = &row;
  }
  return best;
}

// 环绕用：紧邻的下/上一行（按行矩形的竖直位置，不按注册顺序）。
FocusManager::RowInfo* FocusManager::AdjacentRow(RowInfo const& source, int delta)
{
  RowInfo* best = nullptr;
  for (auto& row : m_rows)
  {
    if (&row == &source || row.bounds.IsEmpty()) continue;
    if (delta > 0)
    {
      if (row.bounds.y < source.bounds.Bottom()) continue;
      if (!best || row.bounds.y < best->bounds.y) best = &row;
    }
    else
    {
      if (row.bounds.Bottom() > source.bounds.y) continue;
      if (!best || row.bounds.Bottom() > best->bounds.Bottom()) best = &row;
    }
  }
  return best;
}

FocusEntry* FocusManager::EdgeOfRow(RowInfo const& row, bool first)
{
  FocusEntry* best = nullptr;
  for (size_t index : row.members)
  {
    FocusEntry& candidate = m_active[index];
    if (!candidate.enabled || candidate.rect.IsEmpty()) continue;
    if (!best || (first ? candidate.rect.x < best->rect.x : candidate.rect.x > best->rect.x))
      best = &candidate;
  }
  return best;
}

bool FocusManager::Move(Key key)
{
  float dx = 0.0f, dy = 0.0f;
  if (!ComputeDirection(key, dx, dy)) return false;

  // 没有焦点时先落到当前作用域的第一个可用项（首焦点兜底，杜绝「按 A 无反应」）。
  if (m_focusId.empty() || !FindInActiveLayer(m_active, m_focusId))
  {
    for (auto& entry : m_active)
    {
      if (InActiveLayer(entry) && entry.enabled && !entry.rect.IsEmpty())
      {
        Apply(m_active, &entry, true);
        return true;
      }
    }
    return false;
  }

  FocusEntry* current = FindInActiveLayer(m_active, m_focusId);
  // 屏级边缘行为优先（例如筛选最后一行 DOWN：先收起面板，再进网格）。
  if (current->onDirection && current->onDirection(key)) return true;
  // 控件内部导航优先（虚拟化列表的项间移动/滚动）——它消费了就保持同一焦点 id。
  if (current->control && current->control->OnDirection(key)) return true;

  const Dir dir = (dx < 0.0f)  ? Dir::Left
                  : (dx > 0.0f) ? Dir::Right
                  : (dy < 0.0f) ? Dir::Up
                                : Dir::Down;

  // 子项（卡片内动作按钮）：只在父项聚焦时存在。
  //  - 其它方向：先回父项（不回父项就只能困在按钮上）；
  //  - DOWN：交给下面的正常搜索（离开子项，去下一行）。
  if (!current->parent.empty())
  {
    if (dir != Dir::Down)
    {
      if (FocusEntry* parent = FindInActiveLayer(m_active, current->parent))
      {
        Apply(m_active, parent, true);
        return true;
      }
    }
  }
  else if (dir == Dir::Down)
  {
    // 父项有自己的子项（卡片内按钮）时，DOWN 先进子项 —— 子项在父矩形内部，
    // 几何搜索找不到（它不在父项「下面」），必须显式进。
    for (auto& entry : m_active)
    {
      if (InActiveLayer(entry) && entry.enabled && !entry.rect.IsEmpty() &&
          entry.parent == current->id)
      {
        Apply(m_active, &entry, true);
        return true;
      }
    }
  }

  const int dirIndex = static_cast<int>(dir);
  RowInfo* currentRow = RowOf(*current);

  // ---- 横向：只在本行内走；行末看这一行是否声明了环绕（官方网格会绕到相邻行）----
  if (dir == Dir::Left || dir == Dir::Right)
  {
    if (current->row.empty())
    {
      // 没分行的控件保持纯 FocusFinder（布局类页面：按钮、侧栏、表单）。
      Rect bestRect = ImpossibleSource(current->rect, dir);
      FocusEntry* best = nullptr;
      for (auto& entry : m_active)
      {
        if (&entry == current || !InActiveLayer(entry) || !entry.enabled || entry.rect.IsEmpty())
          continue;
        if (!entry.parent.empty()) continue; // 子项只在父项内部可达，不参与同级竞争
        if (!IsBetterCandidate(dir, current->rect, entry.rect, bestRect)) continue;
        bestRect = entry.rect;
        best = &entry;
      }
      if (!best) return false;
      Apply(m_active, best, true);
      return true;
    }

    if (currentRow)
    {
      if (FocusEntry* best = BestInRow(*currentRow, *current, dirIndex))
      {
        Apply(m_active, best, true);
        return true;
      }
      if (currentRow->wrap)
      {
        // 官方网格（Leanback Grid）：行尾再按 RIGHT = 下一行的第一项，行首 LEFT = 上一行最后一项。
        if (RowInfo* neighbour = AdjacentRow(*currentRow, dir == Dir::Right ? 1 : -1))
        {
          if (FocusEntry* edge = EdgeOfRow(*neighbour, dir == Dir::Right))
          {
            Apply(m_active, edge, true);
            return true;
          }
        }
      }
    }
    return false;
  }

  // ---- 纵向：先选目标行，再在行内取列 ----
  if (!currentRow) return false;
  RowInfo* target = BestRowInDirection(*currentRow, dirIndex);
  if (!target) return false;

  if (target->wrap)
  {
    // 网格行（官方 Leanback 单个网格）：纵向是「序号 ± 列数」，也就是同一列序号，
    // 不看行记忆；末行不满时那一列不存在，再退回几何。
    const int column = IndexInRow(*currentRow, *current);
    if (column >= 0)
    {
      if (FocusEntry* same = MemberAt(*target, column))
      {
        Apply(m_active, same, true);
        return true;
      }
    }
  }
  else if (!target->id.empty() && target->id[0] != '@')
  {
    // 行记忆优先：从下面回到某一行时，回到离开时的那一项（Leanback 的行容器行为）。
    auto remembered = m_rowMemory.find(target->id);
    if (remembered != m_rowMemory.end())
    {
      FocusEntry* entry = FindInActiveLayer(m_active, remembered->second);
      if (entry && entry->enabled && !entry->rect.IsEmpty() && entry->row == target->id)
      {
        Apply(m_active, entry, true);
        return true;
      }
    }
  }

  if (FocusEntry* best = BestInRow(*target, *current, dirIndex))
  {
    Apply(m_active, best, true);
    return true;
  }
  // 几何上落不进去（目标行的列和源矩形错开）时退到该行最靠前的可用项。
  if (FocusEntry* edge = EdgeOfRow(*target, true))
  {
    Apply(m_active, edge, true);
    return true;
  }
  return false;
}

int FocusManager::IndexInRow(RowInfo const& row, FocusEntry const& entry)
{
  for (size_t i = 0; i < row.members.size(); ++i)
  {
    if (&m_active[row.members[i]] == &entry) return static_cast<int>(i);
  }
  return -1;
}

FocusEntry* FocusManager::MemberAt(RowInfo const& row, int index)
{
  if (index < 0 || index >= static_cast<int>(row.members.size())) return nullptr;
  FocusEntry& entry = m_active[row.members[static_cast<size_t>(index)]];
  if (!entry.enabled || entry.rect.IsEmpty()) return nullptr;
  return &entry;
}

bool FocusManager::MoveTab(bool forward)
{
  // Tab 序只在当前作用域内循环：模态层打开时不能把焦点 Tab 到页面控件。
  std::vector<size_t> indices;
  for (size_t i = 0; i < m_active.size(); ++i)
  {
    FocusEntry const& entry = m_active[i];
    if (InActiveLayer(entry) && entry.enabled && !entry.rect.IsEmpty()) indices.push_back(i);
  }
  if (indices.empty()) return false;

  size_t current = indices.size();
  for (size_t i = 0; i < indices.size(); ++i)
  {
    if (std::string_view(m_active[indices[i]].id) == std::string_view(m_focusId))
    {
      current = i;
      break;
    }
  }
  if (current == indices.size())
  {
    Apply(m_active, &m_active[indices.front()], true);
    return true;
  }

  if (forward)
  {
    if (current + 1 >= indices.size()) return false;
    Apply(m_active, &m_active[indices[current + 1]], true);
    return true;
  }
  if (current == 0) return false;
  Apply(m_active, &m_active[indices[current - 1]], true);
  return true;
}

bool FocusManager::Activate()
{
  FocusEntry* entry = FindInActiveLayer(m_active, m_focusId);
  if (!entry || !entry->enabled) return false;
  // 回调里可能导航（`Nav().Pop()` / 原地切集里的 `Focus().Clear()`），那会清空 m_active，
  // 把正在执行的这个 std::function 一起析构。先拷出来，让它的生命周期脱离容器。
  auto activate = entry->activate;
  if (activate) activate();
  return true;
}

void FocusManager::DrawRing(RenderFrame& rf)
{
  FocusEntry const* entry = FindInActiveLayer(m_active, m_focusId);
  if (!entry || entry->rect.IsEmpty()) return;
  // ringRadius < 0 = 该控件自己画聚焦态（官方海报卡是「图片放大 + 白边」，不是外框），
  // 统一焦点框会把整张卡（图 + 标题）圈起来，和官方不一致。
  if (entry->ringRadius < 0.0f) return;
  // 聚焦放大同样作用于焦点框：官方放大的是整个 View（内容 + 背景描边），
  // 若只放内容、框留在原位，两者会错开。
  const float zoom = ZoomOf(m_focusId);
  if (zoom > 1.0005f)
    rf.Draw().PushTransform(0.0f, 0.0f, zoom,
                            Point{entry->rect.x + entry->rect.w * 0.5f,
                                  entry->rect.y + entry->rect.h * 0.5f});
  rf.Draw().DrawFocusRing(entry->rect, entry->ringRadius, style::focusRingWidth, style::focusRing);
  if (zoom > 1.0005f) rf.Draw().PopTransform();
}

void FocusManager::Clear()
{
  FocusEntry const* old = Find(m_active, m_focusId);
  if (old)
  {
    if (old->onFocusChanged) old->onFocusChanged(false);
    SetFocusedControl(old->control, false);
  }
  m_frame.clear();
  m_active.clear();
  m_rows.clear();
  m_rowMemory.clear();
  m_zoom.clear();
  m_focusId.clear();
  m_pendingFocusId.clear();
  m_modalScopes.clear();
  m_nextScopeSerial = 1;
}

namespace
{
// Leanback `BrowseItemFocusHighlight` 的时长（`C1951ob0.b = 150`）；
// 首页卡片（`O4.a`）是 120 ms + DecelerateInterpolator，两者都按条目记在 ZoomAnim 上。
constexpr float kFocusZoomSeconds = 0.150f;
constexpr float kListCardZoomSeconds = 0.120f;
}

void FocusManager::StartZoom(std::string const& id, float target)
{
  if (id.empty()) return;
  target = target > 0.0f ? target : 1.0f;
  auto it = m_zoom.find(id);
  const float current = it == m_zoom.end() ? 1.0f : ZoomValue(it->second);
  if (it != m_zoom.end() && std::abs(it->second.to - target) < 0.0005f) return;
  if (it == m_zoom.end() && std::abs(current - target) < 0.0005f) return;
  ZoomAnim anim;
  anim.from = current;
  anim.to = target;
  anim.t = 0.0f;
  // 时长/曲线跟条目走：同一次导航里首页卡（120 ms 减速）和顶栏（150 ms 加减速）并存。
  if (FocusEntry* entry = Find(m_active, id))
  {
    if (entry->zoomTiming == ZoomTiming::ListCard)
    {
      anim.seconds = kListCardZoomSeconds;
      anim.decelerate = true;
    }
  }
  m_zoom[id] = anim;
}

float FocusManager::ZoomValue(ZoomAnim const& anim)
{
  const float t = std::clamp(anim.t, 0.0f, 1.0f);
  const float eased = anim.decelerate ? Animator::EaseOutQuad(t) : Animator::EaseInOutSine(t);
  return anim.from + (anim.to - anim.from) * eased;
}

void FocusManager::Frame(double dtSeconds)
{
  for (auto it = m_zoom.begin(); it != m_zoom.end();)
  {
    const float step = static_cast<float>(dtSeconds) / it->second.seconds;
    it->second.t = std::min(1.0f, it->second.t + step);
    // 缩回 1.0 的条目到位后删掉，免得表无限增长（放大态要留着，ZoomOf 靠它取当前档位）。
    if (it->second.t >= 1.0f && std::abs(it->second.to - 1.0f) < 0.0005f)
      it = m_zoom.erase(it);
    else
      ++it;
  }
}

float FocusManager::ZoomOf(std::string_view id) const
{
  auto it = m_zoom.find(std::string(id));
  return it == m_zoom.end() ? 1.0f : ZoomValue(it->second);
}

void FocusManager::FinishAnimations()
{
  for (auto it = m_zoom.begin(); it != m_zoom.end();)
  {
    it->second.t = 1.0f;
    if (std::abs(it->second.to - 1.0f) < 0.0005f)
      it = m_zoom.erase(it);
    else
      ++it;
  }
}

} // namespace ui
