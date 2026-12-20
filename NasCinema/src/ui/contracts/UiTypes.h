// SPDX-License-Identifier: AGPL-3.0-or-later
// Phase 2（C++ UI）基础类型。
//
// 坐标系约定：设计画布 1920×1080，单位 dip（1080p 下 1 dip = 1 px，与 C# 版 XAML 的
// 「Viewbox 包整页 + 固定 1920×1080 画布」一致）。宿主负责把画布等比缩放并居中
// （letterbox）到真实交换链尺寸；UI 层永远只按 1920×1080 布局，不读真实分辨率。
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ui
{

inline constexpr float kDesignWidth = 1920.0f;
inline constexpr float kDesignHeight = 1080.0f;

// 账号名比较：与持久层 AccountStore（EqualsIgnoreCase）同一口径——ASCII 忽略大小写。
// 官方侧比的是 user guid；本应用以 username 为键，当前数据流里会话/簿记/服务端回写的
// 名字同源，但历史脏数据或手工改 LocalState 可能出现仅大小写不同的条目（issue #68）。
// 屏层、会话门面与存储层都用这一个函数，避免「屏判为非当前、簿记却按同一账号处理」。
inline bool SameUser(std::string_view a, std::string_view b)
{
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
  {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  }
  return true;
}

struct Point
{
  float x = 0.0f;
  float y = 0.0f;
};

struct Size
{
  float w = 0.0f;
  float h = 0.0f;

  bool IsEmpty() const { return w <= 0.0f || h <= 0.0f; }
};

struct Rect
{
  float x = 0.0f;
  float y = 0.0f;
  float w = 0.0f;
  float h = 0.0f;

  float Right() const { return x + w; }
  float Bottom() const { return y + h; }
  Point Center() const { return Point{x + w * 0.5f, y + h * 0.5f}; }
  bool IsEmpty() const { return w <= 0.0f || h <= 0.0f; }

  bool Contains(Point p) const
  {
    return p.x >= x && p.x < Right() && p.y >= y && p.y < Bottom();
  }

  Rect Inset(float l, float t, float r, float b) const
  {
    return Rect{x + l, y + t, std::max(0.0f, w - l - r), std::max(0.0f, h - t - b)};
  }

  Rect Intersect(Rect const& o) const
  {
    const float x0 = std::max(x, o.x);
    const float y0 = std::max(y, o.y);
    const float x1 = std::min(Right(), o.Right());
    const float y1 = std::min(Bottom(), o.Bottom());
    if (x1 <= x0 || y1 <= y0)
      return Rect{};
    return Rect{x0, y0, x1 - x0, y1 - y0};
  }
};

struct Thickness
{
  float left = 0.0f;
  float top = 0.0f;
  float right = 0.0f;
  float bottom = 0.0f;
};

// 预乘 alpha 以外的直通 RGBA（后端自己决定是否预乘）；分量 0..1
struct Color
{
  float r = 0.0f;
  float g = 0.0f;
  float b = 0.0f;
  float a = 1.0f;

  static constexpr Color FromBytes(uint8_t r8, uint8_t g8, uint8_t b8, uint8_t a8 = 255)
  {
    return Color{static_cast<float>(r8) / 255.0f, static_cast<float>(g8) / 255.0f,
                 static_cast<float>(b8) / 255.0f, static_cast<float>(a8) / 255.0f};
  }

  Color WithAlpha(float alpha) const { return Color{r, g, b, alpha}; }
};

enum class HAlign
{
  Left,
  Center,
  Right,
  Stretch
};

enum class VAlign
{
  Top,
  Middle,
  Bottom,
  Stretch
};

// 文本溢出策略：省略号（默认，照 C# 版 TextBlock.TextTrimming）或整体裁剪
enum class Overflow
{
  Ellipsis,
  Clip,
  Wrap,
};

// 位图句柄：由 backend 实现（D3D 纹理）、由 IBitmapFactory 上传产生。
// UI 层只读尺寸、只传给 IDrawContext 绘制，不拥有生命周期（用 shared_ptr 管理）。
class IBitmap
{
public:
  virtual ~IBitmap() = default;
  virtual int Width() const = 0;
  virtual int Height() const = 0;
};

// 解码结果（CPU 侧像素）：通道顺序 B,G,R,A、行序自上而下、stride 单位是字节
// （stride >= width*4，可能含行尾对齐填充）。services 只产出它，不碰 GPU。
struct ImageBuffer
{
  std::shared_ptr<const std::string> bgra;  // 像素字节（shared 持有，跨线程安全）
  int width = 0;
  int height = 0;
  int stride = 0;
};

// QR 模块矩阵（同步产出，无 GPU 依赖）：
//   modules[y * size + x]：1 = 深色模块、0 = 浅色；不含 quiet zone（留边由绘制层决定）。
struct QrMatrix
{
  int size = 0;
  std::vector<uint8_t> modules;
};

// 纹理工厂：由 backend 实现（D3D 上传）；services 不实现、不依赖。
// UI 层需要把 ImageBuffer/QrMatrix 变成可绘制位图时经 IUiServices::Bitmaps() 拿到它。
class IBitmapFactory
{
public:
  virtual ~IBitmapFactory() = default;
  virtual std::shared_ptr<IBitmap> CreateFromBgra(ImageBuffer const& image) = 0;
  // 纯色 1×1 位图（圆角遮罩等特殊用途）
  virtual std::shared_ptr<IBitmap> CreateSolid(Color const& color) = 0;
};

} // namespace ui
