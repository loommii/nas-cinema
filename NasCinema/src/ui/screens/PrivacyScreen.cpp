// SPDX-License-Identifier: AGPL-3.0-or-later
// 隐私政策（issue #81）：应用内原生阅读页，不嵌网页、不跳外部浏览器。
//
// 版式照官方 `activity_agreement.xml` 的阅读页结构（官方实际用 WebView 打开飞牛官网协议；
// 本项目自己的隐私政策与官网 `website/pages/zh/privacy.md` 同源，打成包内文本
// `Assets/fn/privacy_zh.txt`，由 tools/gen-privacy-asset.js 生成）：
//   底色 bg_content_0 → 居中标题 56sp(y=52) → 生效日期 24sp(y=144) → 分隔线(y=198)
//   → 正文视口 x=200 y=218 1520×770（28sp / 行高 1.66，小标题 32/29sp 加粗）
//   → 右侧 6px 滚动指示条 → 底部 88px 渐变遮罩 + 右下角手柄提示条「方向键 滚动 · B 返回」。
//
// 滚动：ScrollModel（1/3 视口一步的动画）。本屏没有可聚焦项，方向键由本屏 OnInput 直接消费
// （DPad/摇杆/键盘方向键都要认，见 IsUpKey/IsDownKey）；A 不激活任何控件，B 走框架层级返回
// （Pop 回关于页或登录页）。
//
// 文本换行在 Layout 里一次量好（逐字贪心 + 避头尾），Render 不再排版；正文资源缺失时屏内给出
// 可见提示而不是空白或崩溃。
#include "ui/framework/Focus.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollModel.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AssetView.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"

#include "Log.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <string>
#include <vector>

namespace ui::screens
{
namespace
{

// 版式（设计画布 1920×1080，见 issue #81 设计稿 v2）。
constexpr float kTitleTop = 52.0f;
constexpr float kTitleH = 80.0f;
constexpr float kDateTop = 144.0f;
constexpr float kDateH = 34.0f;
constexpr float kRuleTop = 198.0f;
constexpr float kRuleSide = 200.0f;
constexpr float kBodyX = 200.0f;
constexpr float kBodyTop = 218.0f;
constexpr float kBodyW = 1520.0f;
constexpr float kBodyBottom = 988.0f;      // 视口底（= 218 + 770）
constexpr float kBodyH = kBodyBottom - kBodyTop;
constexpr float kFadeTop = 900.0f;         // 底部 88px 渐变遮罩
constexpr float kTrackW = 6.0f;
constexpr float kTrackRight = 56.0f;
constexpr float kThumbMinH = 40.0f;

constexpr float kBodyFont = 28.0f;
constexpr float kBodyLine = 1.66f;
constexpr float kH2Font = 32.0f;
constexpr float kH3Font = 29.0f;
constexpr float kH2BottomGap = 12.0f;      // 小节标题下方
constexpr float kH3BottomGap = 10.0f;
constexpr float kParaGap = 14.0f;          // 段落/列表之后
constexpr float kListGap = 10.0f;          // 列表项之间
constexpr float kH2TopGap = 32.0f;         // 小节标题上方（与正文节奏一致，不再叠加前块 bottom）
constexpr float kH3TopGap = 24.0f;
constexpr float kListIndent = 34.0f;       // 列表项左缩进
constexpr float kBulletPad = 16.0f;        // 圆点到文字的距离
constexpr float kPadBottom = 80.0f;        // 正文底部留白（滚动到底可见）

// 手柄提示条（对齐账号管理页：右缘 1824、底边 1000；40 徽标 / 26sp 常规字重）。
constexpr float kHintBadge = 40.0f;
constexpr float kHintBadgeGap = 12.0f;
constexpr float kHintItemGap = 40.0f;
constexpr float kHintRowH = 48.0f;
constexpr float kHintRight = 1824.0f;
constexpr float kHintBottom = 1000.0f;

// 方向键判定：手柄 DPad、左摇杆、键盘方向键都算（ScrollOnDirection 只认键盘 Up/Down，
// 本屏没有别的可滚动容器，不依赖 FocusManager 消费方向键，所以三种都要认）。
bool IsUpKey(Key key)
{
  return key == Key::Up || key == Key::DPadUp || key == Key::LeftThumbUp;
}
bool IsDownKey(Key key)
{
  return key == Key::Down || key == Key::DPadDown || key == Key::LeftThumbDown;
}

// 正文块：解析后的最小 Markdown 子集（生成器输出见 tools/gen-privacy-asset.js）。
enum class BlockKind
{
  Paragraph,
  Bullet,
  H2,
  H3,
};

struct Block
{
  BlockKind kind = BlockKind::Paragraph;
  std::wstring text;
  // 排版结果（内容坐标，未减滚动偏移）：每一行的文字与内容坐标 y。
  std::vector<std::wstring> lines;
  float y = 0.0f;
  float height = 0.0f;
};

// 把正文按行切开：`## ` 二级标题、`### ` 三级标题、`- ` 列表项，其余非空行即段落。
// `# 标题` 与 `生效日期：…` 由屏分别作为标题/日期显示，不进正文块。
std::vector<Block> ParsePrivacy(std::string const& utf8, std::wstring& title,
                                std::wstring& date)
{
  std::vector<Block> blocks;
  const std::wstring text = Wide(utf8);
  size_t start = 0;
  while (start <= text.size())
  {
    size_t end = text.find(L'\n', start);
    if (end == std::wstring::npos) end = text.size();
    std::wstring line = text.substr(start, end - start);
    while (!line.empty() && line.back() == L'\r') line.pop_back();
    const size_t first = line.find_first_not_of(L" \t");
    if (first != std::wstring::npos && first > 0) line = line.substr(first);
    if (first == std::wstring::npos) line.clear();
    if (!line.empty())
    {
      auto starts = [&line](wchar_t const* prefix) {
        const size_t n = std::wcslen(prefix);
        return line.size() >= n && line.compare(0, n, prefix) == 0;
      };
      if (starts(L"### "))
        blocks.push_back(Block{BlockKind::H3, line.substr(4)});
      else if (starts(L"## "))
        blocks.push_back(Block{BlockKind::H2, line.substr(3)});
      else if (starts(L"# "))
      {
        if (title.empty()) title = line.substr(2);
      }
      else if (starts(L"- "))
        blocks.push_back(Block{BlockKind::Bullet, line.substr(2)});
      else if (line.rfind(L"生效日期：", 0) == 0)
      {
        if (date.empty()) date = line;
      }
      else
        blocks.push_back(Block{BlockKind::Paragraph, std::move(line)});
    }
    if (end == text.size()) break;
    start = end + 1;
  }
  return blocks;
}

// 贪心换行：中文按字断行，连续的 ASCII 字母/数字/符号（fnOS、SHA-256、https://）当作一个
// 不可拆的整词，避免把「fnOS」切成「fnO / S」；行首不留标点、行尾不留左括号/左引号。
void WrapBlock(TextMetrics& tm, Block& block, TextStyle const& style, float maxWidth,
               float lineHeight)
{
  if (block.kind == BlockKind::H2 || block.kind == BlockKind::H3)
  {
    block.lines.push_back(block.text);
    block.height = lineHeight;
    return;
  }
  block.lines.clear();

  // 切成「不可拆单元」：ASCII 可视字符连续段为一个单元，其余每个字符一个单元（空格并入前一个）。
  struct Unit
  {
    std::wstring text;
    bool space = false;
  };
  std::vector<Unit> units;
  const std::wstring& text = block.text;
  for (size_t i = 0; i < text.size();)
  {
    const wchar_t ch = text[i];
    if (ch == L' ')
    {
      if (!units.empty()) units.back().space = true;
      ++i;
      continue;
    }
    if (ch >= 0x21 && ch <= 0x7E)
    {
      std::wstring word;
      while (i < text.size() && text[i] >= 0x21 && text[i] <= 0x7E) word.push_back(text[i++]);
      units.push_back(Unit{std::move(word), false});
      continue;
    }
    units.push_back(Unit{std::wstring(1, ch), false});
    ++i;
  }

  static wchar_t const* kNoLineStart = L"，。、；：！？）》」』】”’…";
  static wchar_t const* kNoLineEnd = L"（《「『【“‘";
  std::wstring line;
  auto flush = [&]() {
    while (!line.empty() && line.back() == L' ') line.pop_back();
    if (!line.empty()) block.lines.push_back(line);
    line.clear();
  };
  for (Unit const& unit : units)
  {
    std::wstring candidate = line;
    candidate += unit.text;
    bool fits = line.empty() || tm.MeasureText(candidate, style).w <= maxWidth;
    if (!fits && unit.text.size() == 1 && std::wcschr(kNoLineStart, unit.text[0]) != nullptr)
      fits = true;  // 避头：标点硬留在本行行尾
    if (!fits && !line.empty() && std::wcschr(kNoLineEnd, line.back()) != nullptr)
    {
      // 避尾：行尾是左括号/左引号 → 带到下一行（连同它前面的内容一起判断太复杂，只带这一个字符）。
      wchar_t carry = line.back();
      line.pop_back();
      flush();
      line.push_back(carry);
      candidate = line + unit.text;
      fits = tm.MeasureText(candidate, style).w <= maxWidth;
    }
    if (fits)
    {
      line = std::move(candidate);
    }
    else
    {
      flush();
      line = unit.text;
    }
    if (unit.space && !line.empty()) line.push_back(L' ');
  }
  flush();
  block.height = lineHeight * static_cast<float>(block.lines.size());
}

TextStyle BodyStyle()
{
  TextStyle style = Text(kBodyFont, color::textProse, 400.0f, HAlign::Left, VAlign::Top,
                         Overflow::Clip);
  style.lineSpacing = kBodyLine;
  return style;
}

TextStyle HeadStyle(float size)
{
  return Text(size, style::textTitle, style::weightBold, HAlign::Left, VAlign::Top,
              Overflow::Clip);
}

// 行高：DWrite 单行 metrics 不含 lineSpacing，两行相减才是真实行距（同 detail::LineHeight）。
float LineHeightFor(TextMetrics& tm, TextStyle const& style)
{
  TextStyle probe = style;
  probe.overflow = Overflow::Clip;
  const float two = tm.MeasureText(L"国\n国", probe).h;
  return two > 0.0f ? two * 0.5f : style.size * style.lineSpacing;
}

class PrivacyScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "privacy"; }
  char const* DebugName() const override { return "隐私政策"; }
  // 本屏没有可聚焦控件：方向键滚动由 OnInput 直接消费，B 走框架层级返回。
  std::string_view InitialFocusId() const override { return {}; }

  void OnEnter(ScreenContext& ctx, ScreenParams const&) override
  {
    m_loaded = false;
    m_missing = false;
    m_measured = false;
    m_title.clear();
    m_date.clear();
    m_blocks.clear();
    m_scroll = ScrollModel{};
    m_contentHeight = 0.0f;

    std::string raw;
    if (!ctx.services.Assets().Read(kAssetPrivacyPolicy, raw) || raw.empty())
    {
      m_missing = true;
      FnTv::Log("UI 隐私政策：包内正文缺失（%s）", kAssetPrivacyPolicy);
      return;
    }
    m_blocks = ParsePrivacy(raw, m_title, m_date);
    m_loaded = true;
    FnTv::Log("UI 隐私政策：载入 %zu 块", m_blocks.size());
  }

  void OnLeave(ScreenContext&) override
  {
    m_blocks.clear();
    m_loaded = false;
  }

  void Frame(ScreenContext&, double dtSeconds) override { m_scroll.Update(dtSeconds); }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    // 本屏没有可聚焦控件（方向键由 OnInput 直接做滚动）；注册一个 disabled 占位条目，
    // 避免 host 每帧报「本屏没有可注册任何可聚焦元素」——它不可被选中也不会被 A 激活。
    Host().Focus().Add("privacy-busy", Rect{}, false, []() {}, {}, -1.0f);
    // 排版只在首帧做一次（逐字 MeasureText 有成本）；结果按内容坐标保存，Render 只做
    // DrawText + 滚动偏移。
    if (m_measured || !m_loaded) return;
    m_measured = true;
    const TextStyle body = BodyStyle();
    const TextStyle h2 = HeadStyle(kH2Font);
    const TextStyle h3 = HeadStyle(kH3Font);
    const float bodyLine = LineHeightFor(tm, body);
    const float h2Line = LineHeightFor(tm, h2);
    const float h3Line = LineHeightFor(tm, h3);

    float y = 0.0f;
    bool havePrev = false;
    BlockKind prevKind = BlockKind::Paragraph;
    for (Block& block : m_blocks)
    {
      if (havePrev)
      {
        if (block.kind == BlockKind::H2) y += kH2TopGap;
        else if (block.kind == BlockKind::H3) y += kH3TopGap;
        else if (block.kind == BlockKind::Bullet && prevKind == BlockKind::Bullet)
          y += kListGap;
        else if (prevKind == BlockKind::Paragraph || prevKind == BlockKind::Bullet)
          y += kParaGap;
        else y += prevKind == BlockKind::H2 ? kH2BottomGap : kH3BottomGap;
      }
      switch (block.kind)
      {
      case BlockKind::H2: WrapBlock(tm, block, h2, kBodyW, h2Line); break;
      case BlockKind::H3: WrapBlock(tm, block, h3, kBodyW, h3Line); break;
      case BlockKind::Bullet:
        WrapBlock(tm, block, body, kBodyW - kListIndent - kBulletPad, bodyLine);
        break;
      case BlockKind::Paragraph:
      default: WrapBlock(tm, block, body, kBodyW, bodyLine); break;
      }
      block.y = y;
      y += block.height;
      havePrev = true;
      prevKind = block.kind;
    }
    m_contentHeight = y + kPadBottom;
    m_scroll.axis = ScrollModel::Axis::Vertical;
    m_scroll.SetExtents(kBodyH, std::max(kBodyH, m_contentHeight));
  }

  void Render(ScreenContext& ctx, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent0);

    TextStyle title = Text(56.0f, style::textTitle, style::weightBold, HAlign::Center,
                           VAlign::Middle);
    dc.DrawText(m_title.empty() ? L"隐私政策" : m_title,
                Rect{0.0f, kTitleTop, kDesignWidth, kTitleH}, title);
    if (!m_date.empty())
    {
      TextStyle date = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(m_date, Rect{0.0f, kDateTop, kDesignWidth, kDateH}, date);
    }
    dc.FillRect(Rect{kRuleSide, kRuleTop, kDesignWidth - kRuleSide * 2.0f, 1.0f},
                style::borderBorder0);

    if (m_missing)
    {
      TextStyle err = Text(28.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle,
                           Overflow::Wrap);
      dc.DrawText(L"隐私政策正文暂不可用，请检查应用安装是否完整。",
                  Rect{kBodyX, kBodyTop, kBodyW, 120.0f}, err);
      return;
    }

    // 正文视口：只滚这个矩形（标题区固定）。
    dc.PushClip(Rect{kBodyX, kBodyTop, kBodyW, kBodyH});
    dc.PushTransform(0.0f, -m_scroll.offset, 1.0f, Point{0.0f, 0.0f});
    const TextStyle body = BodyStyle();
    const TextStyle h2 = HeadStyle(kH2Font);
    const TextStyle h3 = HeadStyle(kH3Font);
    const float bodyLineH = kBodyFont * kBodyLine;
    for (Block const& block : m_blocks)
    {
      const float top = kBodyTop + block.y;
      const float screenTop = top - m_scroll.offset;
      if (screenTop + block.height < kBodyTop - 8.0f || screenTop > kBodyBottom + 8.0f) continue;
      if (block.kind == BlockKind::H2 || block.kind == BlockKind::H3)
      {
        dc.DrawText(block.text, Rect{kBodyX, top, kBodyW, block.height},
                    block.kind == BlockKind::H2 ? h2 : h3);
        continue;
      }
      float lineX = kBodyX;
      if (block.kind == BlockKind::Bullet)
      {
        // 圆点：6px 圆，与首行字形垂直居中；文字缩进 34 + 16。
        dc.FillRoundedRect(Rect{kBodyX + 10.0f, top + bodyLineH * 0.5f - 3.0f, 6.0f, 6.0f},
                           3.0f, style::textDesc);
        lineX = kBodyX + kListIndent + kBulletPad;
      }
      float lineY = top;
      for (std::wstring const& line : block.lines)
      {
        dc.DrawText(line, Rect{lineX, lineY, kBodyW, bodyLineH}, body);
        lineY += bodyLineH;
      }
    }
    dc.PopTransform();
    dc.PopClip();

    // 底部渐变遮罩（正文滑到底部时淡出到背景色）。
    dc.FillGradientRect(Rect{kBodyX, kFadeTop, kBodyW, kBodyBottom - kFadeTop},
                        style::bgContent0.WithAlpha(0.0f), style::bgContent0,
                        Gradient::Vertical);

    // 右侧滚动指示条：轨道淡色，滑块按「视口 / 内容」比例，位置按滚动进度。
    const float maxOffset = m_scroll.MaxOffset();
    if (maxOffset > 0.5f)
    {
      const float trackX = kDesignWidth - kTrackRight - kTrackW;
      dc.FillRoundedRect(Rect{trackX, kBodyTop, kTrackW, kBodyH}, kTrackW * 0.5f,
                         style::borderBorder0);
      const float ratio = std::clamp(kBodyH / m_contentHeight, 0.0f, 1.0f);
      const float thumbH = std::max(kThumbMinH, kBodyH * ratio);
      const float progress = std::clamp(m_scroll.offset / maxOffset, 0.0f, 1.0f);
      dc.FillRoundedRect(Rect{trackX, kBodyTop + (kBodyH - thumbH) * progress, kTrackW, thumbH},
                         kTrackW * 0.5f, style::textDesc);
    }

    DrawHintBar(dc, ctx);
  }

  // 方向键滚动：本屏没有可聚焦项，DPad/摇杆/键盘方向键都直接滚动 1/3 视口（同 ScrollView
  // arrowScroll 的量级）；按住不放时宿主补 Repeat，这里一并接。内容不足一屏时方向键也吃掉，
  // 不去动焦点（本屏本来也没有焦点项）。B/Escape 不消费，走框架 Pop。
  bool OnInput(ScreenContext&, InputEvent const& ev) override
  {
    if (ev.kind != InputKind::KeyDown && ev.kind != InputKind::Repeat) return false;
    if (!IsUpKey(ev.key) && !IsDownKey(ev.key)) return false;
    if (m_scroll.MaxOffset() <= 0.5f) return true;
    const float step = kBodyH / 3.0f;
    m_scroll.ScrollBy(IsDownKey(ev.key) ? step : -step);
    return true;
  }

  std::string DebugState() const override
  {
    return std::string("loaded=") + (m_loaded ? "1" : "0") +
           " missing=" + (m_missing ? "1" : "0") + " blocks=" + std::to_string(m_blocks.size()) +
           " scroll=" + std::to_string(static_cast<int>(std::round(m_scroll.offset))) +
           " target=" + std::to_string(static_cast<int>(std::round(m_scroll.target))) +
           " max=" + std::to_string(static_cast<int>(std::round(m_scroll.MaxOffset()))) +
           " content=" + std::to_string(static_cast<int>(std::round(m_contentHeight)));
  }

private:
  void DrawHintBar(IDrawContext& dc, ScreenContext& ctx)
  {
    struct Item
    {
      std::string asset;         // 空 = 方向键图标字形兜底
      wchar_t const* glyph;      // B 字母 / 方向箭头码位
      Color fill;                // 字母徽标缺失时的圆底
      std::wstring_view label;
      float labelW = 0.0f;
    };
    TextStyle labelStyle = Text(26.0f, style::textDesc, style::weightRegular, HAlign::Left,
                                VAlign::Middle, Overflow::Clip);
    Item items[] = {
        {kAssetGamepadArrows, L"\uE868", Color::FromBytes(0, 0, 0, 0), L"滚动", 0.0f},
        {kAssetGamepadB, L"B", Color::FromBytes(0xE8, 0x11, 0x23), L"返回", 0.0f},
    };
    float totalW = 0.0f;
    for (Item& item : items)
    {
      item.labelW = dc.MeasureText(item.label, labelStyle).w;
      totalW += kHintBadge + kHintBadgeGap + item.labelW;
    }
    totalW += kHintItemGap * (static_cast<float>(sizeof(items) / sizeof(items[0])) - 1.0f);
    const float rowY = kHintBottom - kHintRowH;
    const float badgeY = rowY + (kHintRowH - kHintBadge) * 0.5f;
    float x = kHintRight - totalW;
    for (Item const& item : items)
    {
      const Rect badge{x, badgeY, kHintBadge, kHintBadge};
      const Rect text{x + kHintBadge + kHintBadgeGap, rowY, item.labelW, kHintRowH};
      auto bitmap = Asset(ctx, item.asset);
      if (bitmap)
      {
        dc.DrawBitmap(bitmap, badge, Rect{}, 1.0f);
      }
      else if (item.asset == kAssetGamepadArrows)
      {
        // 方向徽标缺失：深色圆底 + icon.ttf 方向箭头（U+E868）。
        dc.FillRoundedRect(badge, 20.0f, style::popBg);
        IconStyle arrow;
        arrow.size = 24.0f;
        arrow.color = style::textTitle;
        dc.DrawIcon(item.glyph, badge, arrow);
      }
      else
      {
        // 字母徽标缺失：彩色圆 + 白色字母，保证提示条仍可读。
        dc.FillRoundedRect(badge, 20.0f, item.fill);
        TextStyle glyph = Text(26.0f, style::textTitle, style::weightBold, HAlign::Center,
                               VAlign::Middle);
        dc.DrawText(item.glyph, badge, glyph);
      }
      dc.DrawText(item.label, text, labelStyle);
      x = text.Right() + kHintItemGap;
    }
  }

  std::wstring m_title;
  std::wstring m_date;
  std::vector<Block> m_blocks;
  ScrollModel m_scroll;
  float m_contentHeight = 0.0f;
  bool m_loaded = false;
  bool m_missing = false;
  bool m_measured = false;
};

UI_REGISTER_SCREEN("privacy", PrivacyScreen, false);

} // namespace
} // namespace ui::screens
