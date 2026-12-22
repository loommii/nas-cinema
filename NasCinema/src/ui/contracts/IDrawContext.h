// SPDX-License-Identifier: AGPL-3.0-or-later
// 绘制契约。
//
// 后端一帧的生命周期：
//   host 调 App 的渲染循环 → host->Render(ctx)（ctx 已 BeginFrame、已设好 letterbox 变换）
//   → 各屏用 ctx 的 1920×1080 dip 坐标画 → 返回后由 backend EndFrame/合成到交换链。
// IDrawContext 的方法都假定当前帧处于设计画布坐标系，调用方不用再乘缩放。
#pragma once

#include "ui/contracts/UiTypes.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ui
{

struct TextStyle
{
  float size = 28.0f;              // dip（1080p = px）
  float weight = 400.0f;           // 400 常规 / 600 半粗 / 700 粗（与设计令牌一致）
  Color color = Color::FromBytes(255, 255, 255);
  HAlign hAlign = HAlign::Left;
  VAlign vAlign = VAlign::Top;
  Overflow overflow = Overflow::Ellipsis;
  float lineSpacing = 1.2f;        // 行高倍数（Wrap 时生效）
  // 行高绝对值（像素，0 = 按 lineSpacing 倍数走）：DWrite 的 PROPORTIONAL 行距是
  // 「字体自然行高 × lineSpacing」，会随字体（Microsoft YaHei 36sp 自然行高 47.5px、
  // Segoe UI 45.7px）漂移；官方 TextView 的行高是「字号 × 倍数」的绝对值（如 36sp 行高 52、
  // 28sp 行盒 40.6）。>0 时按 DWRITE_LINE_SPACING_METHOD_UNIFORM 精确排每行。
  float lineHeight = 0.0f;
};

// 图标字体（Assets/fn/icon.ttf）：按码位取一个字形，字号即图标边长
struct IconStyle
{
  float size = 32.0f;
  Color color = Color::FromBytes(255, 255, 255);
};

enum class Gradient
{
  Vertical,    // 上 → 下
  Horizontal,  // 左 → 右
};

class IDrawContext
{
public:
  virtual ~IDrawContext() = default;

  // ---- 裁剪 / 变换 / 透明度栈 ----
  virtual void PushClip(Rect const& r) = 0;
  // 圆角裁剪：海报/卡片（圆角令牌见 Style.h）。radius ≤ 0 等价于 PushClip
  virtual void PushClipRounded(Rect const& r, float radius) = 0;
  virtual void PopClip() = 0;
  // 在当前坐标系上再叠加「平移 + 等比缩放」；用于作品墙滚动、卡片缩放
  virtual void PushTransform(float translateX, float translateY, float scale, Point const& origin) = 0;
  virtual void PopTransform() = 0;
  // 在当前坐标系上绕 origin 旋转 radians（正 = 顺时针，设计画布坐标）。只给「旋转加载环」这类
  // 位图/矢量自转用；PushTransform 保持纯平移+缩放，不把它扩成通用仿射变换。
  virtual void PushRotate(float radians, Point const& origin) { (void)radians; (void)origin; }
  virtual void PopRotate() {}
  // 整层透明度（转场淡入用）：作用域内所有图元的 alpha 再乘 opacity（0..1），可嵌套相乘
  virtual void PushOpacity(float opacity) = 0;
  virtual void PopOpacity() = 0;

  // ---- 图元 ----
  virtual void FillRect(Rect const& r, Color const& c) = 0;
  virtual void FillRoundedRect(Rect const& r, float radius, Color const& c) = 0;
  virtual void StrokeRect(Rect const& r, float width, Color const& c) = 0;
  virtual void StrokeRoundedRect(Rect const& r, float radius, float width, Color const& c) = 0;
  virtual void FillGradientRect(Rect const& r, Color const& from, Color const& to, Gradient dir) = 0;
  // 三段线性渐变（0 / 0.5 / 1 三个色标）：对应官方 drawable 的 startColor/centerColor/endColor
  // （bg_details、bg_details_trans_deep）。默认实现退化为两端渐变，旧桩不用改。
  virtual void FillGradientRect3(Rect const& r, Color const& start, Color const& center,
                                 Color const& end, Gradient dir)
  {
    (void)center;
    FillGradientRect(r, start, end, dir);
  }
  virtual void DrawLine(Point const& a, Point const& b, float width, Color const& c) = 0;
  // 焦点框/选中高亮统一走这个，保证改一处即全站一致
  virtual void DrawFocusRing(Rect const& r, float radius, float width, Color const& c) = 0;

  // ---- 文本 ----
  // 在 box 内按 hAlign/vAlign 绘制；overflow=Ellipsis 时自动截断加「…」
  virtual void DrawText(std::wstring_view text, Rect const& box, TextStyle const& style) = 0;
  virtual void DrawIcon(std::wstring_view glyph, Rect const& box, IconStyle const& style) = 0;

  // 文本度量与截断的缓存责任在调用方（framework）：
  //   · MeasureText 必须是纯函数（同输入同输出、无副作用），实现可内部缓存，但不得依赖调用顺序；
  //   · 框架按 (text, style, maxWidth) 缓存结果，同一帧内对同一组合不得重复测量；
  //   · Ellipsize 写入调用方给的 out 缓冲（复用容量，避免每帧上千次分配），不清空无关内容。
  virtual Size MeasureText(std::wstring_view text, TextStyle const& style) = 0;
  virtual void Ellipsize(std::wstring_view text, TextStyle const& style, float width, std::wstring& out) = 0;

  // ---- 位图 ----
  // dest 为目标矩形；src 为源像素矩形（空矩形 = 整图，铺满 dest，等比不裁切由调用方算好 dest）
  virtual void DrawBitmap(std::shared_ptr<IBitmap> const& bmp,
                          Rect const& dst,
                          Rect const& src,
                          float opacity = 1.0f) = 0;
  // 九宫格（用于对话框/卡片拉伸）：边距按源图像素
  virtual void DrawNineSlice(std::shared_ptr<IBitmap> const& bmp,
                             Rect const& dst,
                             Thickness const& srcSlices,
                             float opacity = 1.0f) = 0;

  // ---- 诊断 ----
  // 是否处于「真实分辨率原样绘制文本」模式（后端实现：文字按目标像素栅格化，而非位图放大）
  virtual bool IsTextRasterizedAtTarget() const = 0;
};

// 后端实现：由 backend 成员提供（D2D/D3D11），App.cpp 只经 IUiHost 间接触发
class IDrawContextFactory
{
public:
  virtual ~IDrawContextFactory() = default;
  // 每帧调用；返回的 ctx 只在本次 Render 期间有效
  virtual IDrawContext* Acquire() = 0;
  virtual void Release() = 0;
};

} // namespace ui
