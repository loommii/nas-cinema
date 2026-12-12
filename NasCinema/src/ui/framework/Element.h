// SPDX-License-Identifier: AGPL-3.0-or-later
// 元素树基类：measure / arrange 两趟布局 + 绘制 + 焦点注册。
//
// 两趟语义（与 WPF 同构，便于把官方 dp 数值直接写成尺寸）：
//   Measure(available)：只算「期望尺寸」（DesiredSize，含 margin），父容器传进来的 available
//     是父内容区（已扣掉父的 padding）；本元素再扣自己的 margin。
//   Arrange(cell)：父容器给一个「格子」，本元素按对齐/边距/显式宽高算出最终矩形 Bounds，
//     再把内容区交给 ArrangeOverride（容器在这里摆子元素）。
// 容器必须实现 MeasureOverride/ArrangeOverride；叶子实现 MeasureOverride 即可。
//
// 这套树是给需要「复杂嵌套 + 复用」的屏用的；屏也可以走立即模式，直接在 Screen::Render 里画
// （t79 的屏就走立即模式），两条路共用同一个 FocusManager。
#pragma once

#include "ui/contracts/IInputSource.h"
#include "ui/contracts/UiTypes.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ui
{

class RenderFrame;
class TextMetrics;
class FocusManager;
class Control;

// 负值 = 自动尺寸（不写死宽高）。
inline constexpr float kAutoSize = -1.0f;

class Element
{
public:
  explicit Element(std::string id = {});
  virtual ~Element();

  Element(Element const&) = delete;
  Element& operator=(Element const&) = delete;

  // ---- 标识与树 ----
  std::string const& Id() const { return m_id; }
  void SetId(std::string id) { m_id = std::move(id); }
  Element* Parent() const { return m_parent; }
  Element& AddChild(std::unique_ptr<Element> child);
  template <typename T, typename... Args>
  T& EmplaceChild(Args&&... args)
  {
    auto child = std::make_unique<T>(std::forward<Args>(args)...);
    T& ref = *child;
    AddChild(std::move(child));
    return ref;
  }
  std::unique_ptr<Element> DetachChild(Element& child);
  std::vector<std::unique_ptr<Element>> const& Children() const { return m_children; }
  Element* FindById(std::string_view id);
  virtual Control* AsControl() { return nullptr; }

  // ---- 布局 ----
  Size Measure(Size available, TextMetrics& tm);
  void Arrange(Rect cell);
  Size DesiredSize() const { return m_desired; }
  Rect Bounds() const { return m_bounds; }
  bool IsVisible() const;

  // ---- 焦点：由 Frame 布局后统一调用；Control 覆盖为「注册自己 + 子元素」 ----
  virtual void RegisterFocus(FocusManager& focus);

  // ---- 绘制：可见性/裁剪/背景在此统一处理，子类只画自己 ----
  void Render(RenderFrame& rf);

  // ---- 布局属性（公开字段，屏代码写起来短；默认值即「自动 + 拉伸」） ----
  float width = kAutoSize;
  float height = kAutoSize;
  float minWidth = 0.0f;
  float minHeight = 0.0f;
  float maxWidth = 1.0e6f;
  float maxHeight = 1.0e6f;
  Thickness margin{};
  Thickness padding{};
  HAlign hAlign = HAlign::Stretch;
  VAlign vAlign = VAlign::Stretch;
  bool visible = true;
  bool clipToBounds = false;

  // 背景画在内容之下（容器最常用；带圆角的卡片直接用）。
  bool hasBackground = false;
  Color background = Color::FromBytes(0, 0, 0, 0);
  float backgroundRadius = 0.0f;

protected:
  virtual Size MeasureOverride(Size available, TextMetrics& tm) = 0;
  virtual void ArrangeOverride(Rect bounds) { (void)bounds; }
  virtual void RenderSelf(RenderFrame& rf) { (void)rf; }
  virtual void RenderChildren(RenderFrame& rf);

  // 扣掉 padding 后的内容区（容器摆子元素用）。
  Rect InnerRect() const;

private:
  std::string m_id;
  Element* m_parent = nullptr;
  std::vector<std::unique_ptr<Element>> m_children;
  Size m_desired{};
  Rect m_bounds{};
};

// 可聚焦元素。焦点视觉统一由 FocusManager 在屏绘制完之后用 DrawFocusRing 画，
// 控件自己只负责「聚焦时的内容态」（例如胶囊按钮反白）。
class Control : public Element
{
public:
  using Element::Element;

  Control* AsControl() override { return this; }

  bool IsFocused() const { return m_focused; }
  bool focusable = true;
  bool enabled = true;

  virtual void OnActivate() {}
  virtual void OnFocusChanged(bool focused) { (void)focused; }
  // -1 = 控件自绘焦点态（默认；见 Focus.h 的三种表达）；要外框才返回 ≥0 的圆角。
  virtual float FocusRingRadius() const { return -1.0f; }
  // 焦点框矩形：默认整个控件；虚拟化列表/卡片可返回「当前焦点项」的矩形。
  virtual Rect FocusRingRect() const { return Bounds(); }
  // 控件内部的二维导航（虚拟化列表用）：返回 true = 已消费，FocusManager 不再做几何寻路。
  virtual bool OnDirection(Key key) { (void)key; return false; }

  void RegisterFocus(FocusManager& focus) override;

private:
  friend class FocusManager;
  bool m_focused = false;
};

} // namespace ui
