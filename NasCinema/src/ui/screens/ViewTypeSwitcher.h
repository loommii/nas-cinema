// SPDX-License-Identifier: AGPL-3.0-or-later
// `ViewTypeSwitcher`（官方 `com.trim.tv.widgets.ViewTypeSwitcher` + `view_type_switcher.xml`）：
// 选集栏最右的「卡片 ↔ 编号」两图标切换。季详情页 / 全部剧集页 / 播放页选集抽屉共用一份
// 几何与三态绘制，避免三处各画一遍。
//
// 官方结构：`LinearLayout` 两枚 `IconView`（`ic_card` = icon_tv_2 U+E93D / `ic_button` =
// icon_grid U+EB08，32sp、padding 8 → 48×48，间距 2），容器 padding 4、背景 `bg_update_view_type`
// （圆角 10、1dp `#26FFFFFF` 描边、底 `#14FFFFFF`）。图标三态见 `bg_view_type_selector` /
// `icon_color_update_type_selector`：
//   聚焦 → `btn_focus` 白底圆角 8 + `text_title_fix` 深色图标；
//   选中（当前模式） → `fill_fill_3` 底 + `text_title` 白图标；
//   默认 → 透明 + `text_desc` 图标。
// 点击规则（`ViewTypeSwitcher.java`）：点当前模式不回调；点另一枚才切并回调。
// 方向键：两枚图标互相切换（`SeasonDetailRootView.dispatchKeyEvent` 的 `s`/`r`）。
#pragma once

#include "ui/contracts/IDrawContext.h"
#include "ui/framework/Focus.h"
#include "ui/framework/Style.h"
#include "ui/screens/ScreenStyle.h"

#include <functional>
#include <string>
#include <string_view>

namespace ui::screens
{

namespace viewtype
{

// 官方 `icon_tv_2` / `icon_grid`（strings.xml 1339 / 892；字体核查见 UiSceneSelfCheck 的码位表）。
inline constexpr wchar_t const* kIconCard = L"\uE93D";
inline constexpr wchar_t const* kIconButton = L"\uEB08";

inline constexpr float kContainerPad = 4.0f;
inline constexpr float kIconBox = 48.0f;       // 32sp 图标 + 上下左右 padding 8
inline constexpr float kIconGap = 2.0f;
inline constexpr float kContainerW = kContainerPad * 2.0f + kIconBox * 2.0f + kIconGap;  // 106
inline constexpr float kContainerH = kContainerPad * 2.0f + kIconBox;                    // 56

struct Layout
{
  Rect card;
  Rect button;
};

// 由容器左上角与当前卡片状态算两枚图标的矩形（两枚可聚焦，矩形就是焦点命中区）。
inline Layout ComputeLayout(Point const& origin)
{
  Layout out;
  out.card = Rect{origin.x + kContainerPad, origin.y + kContainerPad, kIconBox, kIconBox};
  out.button = Rect{out.card.Right() + kIconGap, origin.y + kContainerPad, kIconBox, kIconBox};
  return out;
}

// 容器背景 `bg_update_view_type`：圆角 10、1dp border_border_1 描边、fill_fill_2 底。
inline void DrawContainer(IDrawContext& dc, Point const& origin)
{
  const Rect box{origin.x, origin.y, kContainerW, kContainerH};
  dc.FillRoundedRect(box, 10.0f, style::fillFill2);
  dc.StrokeRoundedRect(box, 10.0f, 1.0f, style::borderBorder1);
}

// 单枚图标三态。
inline void DrawIcon(IDrawContext& dc, Rect const& rect, wchar_t const* glyph, bool focused,
                     bool selected)
{
  if (focused)
    dc.FillRoundedRect(rect, 8.0f, style::bgTabFocus);
  else if (selected)
    dc.FillRoundedRect(rect, 8.0f, style::fillFill3);
  IconStyle icon;
  icon.size = 32.0f;
  icon.color = focused ? style::textTitleFix : (selected ? style::textTitle : style::textDesc);
  dc.DrawIcon(glyph, rect, icon);
}

inline void Draw(IDrawContext& dc, Layout const& layout, bool cardMode, bool cardFocused,
                 bool buttonFocused)
{
  DrawIcon(dc, layout.card, kIconCard, cardFocused, cardMode);
  DrawIcon(dc, layout.button, kIconButton, buttonFocused, !cardMode);
}

// 焦点 id 约定（屏共用）：<prefix>card / <prefix>button，例如 `detail-vt-card`。
inline std::string CardId(std::string_view prefix) { return std::string(prefix) + "card"; }
inline std::string ButtonId(std::string_view prefix) { return std::string(prefix) + "button"; }

// 注册两枚图标到焦点表：激活调 onSelect(cardMode)，并且方向键在左/右时在两枚之间互切。
// 注意：官方只有按 A 才切模式（`icCard/icButton.setOnClickListener`），左/右是焦点移动
// （`SeasonDetailRootView` 的 `s`/`r`）；这里只负责移动焦点，不改变模式。
// row 非空时把两枚图标并入调用方指定的横向行（季页区间胶囊 + 切换器同一行，官方
// `nextFocusRight=view_type_switcher`）。
inline void RegisterFocus(FocusManager& focus, Layout const& layout, std::string_view prefix,
                          std::function<void(bool)> onSelect, std::string row = {})
{
  // 以 `card` 字段起始的切换前缀名：调用方传 `"detail-vt-"`，得到 `detail-vt-card/button`。
  focus.Add(CardId(prefix), layout.card, true, [onSelect]() { onSelect(true); }, {}, -1.0f, row);
  focus.Add(ButtonId(prefix), layout.button, true, [onSelect]() { onSelect(false); }, {}, -1.0f,
            row);
}

} // namespace viewtype

} // namespace ui::screens
