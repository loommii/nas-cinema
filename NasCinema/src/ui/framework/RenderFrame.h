// SPDX-License-Identifier: AGPL-3.0-or-later
// 帧绘制上下文：把 IDrawContext 包一层，做文本度量缓存（契约要求缓存责任在 framework）。
//
// 中间这一层：IDrawContext::MeasureText 每次都进 DWrite 排版，一屏几十段文本、每帧都要测量
// （换行/省略号也一样），不缓存就是每帧上千次后端调用。这里按
// (text, size, weight, width, overflow) 缓存，每帧开头清空（帧内复用即可，
// 跨帧缓存会让主题/字体变化后的结果失真）。
#pragma once

#include "ui/contracts/IDrawContext.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>

namespace ui
{

// 布局期需要的文本度量。Screen::Layout 只拿到它，拿不到绘制原语（避免「布局时顺手画」）。
class TextMetrics
{
public:
  virtual ~TextMetrics() = default;
  virtual Size MeasureText(std::wstring_view text, TextStyle const& style) = 0;
  virtual void Ellipsize(std::wstring_view text, TextStyle const& style, float width,
                         std::wstring& out) = 0;
};

class RenderFrame final : public TextMetrics
{
public:
  explicit RenderFrame(IDrawContext& dc) : m_dc(dc) {}

  IDrawContext& Draw() { return m_dc; }

  Size MeasureText(std::wstring_view text, TextStyle const& style) override;
  void Ellipsize(std::wstring_view text, TextStyle const& style, float width,
                 std::wstring& out) override;

  // 每帧 Render 开头调用：清空缓存与统计。
  void ResetCache();

  size_t MeasureCalls() const { return m_measureCalls; }
  size_t MeasureCacheHits() const { return m_measureHits; }
  size_t EllipsizeCalls() const { return m_ellipsizeCalls; }

private:
  struct MeasureKey
  {
    std::wstring text;
    float size = 0.0f;
    float weight = 0.0f;
    bool operator==(MeasureKey const& o) const
    {
      return size == o.size && weight == o.weight && text == o.text;
    }
  };
  struct MeasureHash
  {
    size_t operator()(MeasureKey const& k) const
    {
      size_t h = std::hash<std::wstring>{}(k.text);
      h ^= std::hash<uint32_t>{}(Bit(k.size)) + 0x9E3779B9u + (h << 6) + (h >> 2);
      h ^= std::hash<uint32_t>{}(Bit(k.weight)) + 0x9E3779B9u + (h << 6) + (h >> 2);
      return h;
    }
    static uint32_t Bit(float f)
    {
      uint32_t u = 0;
      static_assert(sizeof(u) == sizeof(f), "float 与 uint32_t 必须同宽");
      std::memcpy(&u, &f, sizeof(u));
      return u;
    }
  };

  struct EllipsizeKey
  {
    std::wstring text;
    float size = 0.0f;
    float weight = 0.0f;
    float width = 0.0f;
    int overflow = 0;
    bool operator==(EllipsizeKey const& o) const
    {
      return size == o.size && weight == o.weight && width == o.width &&
             overflow == o.overflow && text == o.text;
    }
  };
  struct EllipsizeHash
  {
    size_t operator()(EllipsizeKey const& k) const
    {
      size_t h = std::hash<std::wstring>{}(k.text);
      h ^= MeasureHash::Bit(k.size) + 0x9E3779B9u + (h << 6) + (h >> 2);
      h ^= MeasureHash::Bit(k.weight) + 0x9E3779B9u + (h << 6) + (h >> 2);
      h ^= MeasureHash::Bit(k.width) + 0x9E3779B9u + (h << 6) + (h >> 2);
      h ^= std::hash<int>{}(k.overflow) + 0x9E3779B9u + (h << 6) + (h >> 2);
      return h;
    }
  };

  IDrawContext& m_dc;
  std::unordered_map<MeasureKey, Size, MeasureHash> m_measureCache;
  std::unordered_map<EllipsizeKey, std::wstring, EllipsizeHash> m_ellipsizeCache;
  size_t m_measureCalls = 0;
  size_t m_measureHits = 0;
  size_t m_ellipsizeCalls = 0;
};

} // namespace ui
