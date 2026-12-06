// SPDX-License-Identifier: AGPL-3.0-or-later
// 设置（C# SettingsPage）：左 550 侧栏（播放偏好 / 外观）+ 右内容区。
// 播放偏好里的字幕项未实现，明确标注「未实现」，不放选项列表；外观三枚开关写 LocalSettings 键
// （与 C# CardBadges 的 pref_card_score / pref_card_watched / pref_card_resolution 同名）。
#include "ui/framework/Focus.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"

#include "Log.h"

#include <string>

namespace ui::screens
{
namespace
{

class SettingsScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "settings"; }
  char const* DebugName() const override { return "设置"; }
  std::string_view InitialFocusId() const override { return "set-tab-play"; }

  void OnEnter(ScreenContext& ctx, ScreenParams const&) override
  {
    m_tab = Tab::Play;
    ReadPrefs(ctx);
    FnTv::Log("UI 设置：进入（score=%d watched=%d resolution=%d）", m_score ? 1 : 0,
              m_watchedMark ? 1 : 0, m_resolution ? 1 : 0);
  }
  void OnLeave(ScreenContext&) override {}

  void Layout(ScreenContext&, TextMetrics&, Size) override
  {
    m_tabPlayRect = Rect{60.0f, 158.0f, 440.0f, 80.0f};
    m_tabAppearanceRect = Rect{60.0f, 258.0f, 440.0f, 80.0f};
    // 官方 `SettingActivity` 的 tab 是聚焦即切换（`setOnFocusChangeListener` 里
    // setTabSelected + 切 Fragment），不是按 A 才切。
    Host().Focus().Add(
        "set-tab-play", m_tabPlayRect, true, [this]() { m_tab = Tab::Play; },
        [this](bool on) {
          if (on) m_tab = Tab::Play;
        },
        -1.0f);
    Host().Focus().Add(
        "set-tab-appearance", m_tabAppearanceRect, true, [this]() { m_tab = Tab::Appearance; },
        [this](bool on) {
          if (on) m_tab = Tab::Appearance;
        },
        -1.0f);

    m_rows.clear();
    m_langRects.clear();
    if (m_tab == Tab::Play)
    {
      // 官方 `item_setting_language_option.xml`：100 高、marginTop 20、paddingH 36、标题 28sp。
      for (size_t i = 0; i < std::size(kLanguages); ++i)
      {
        const Rect rect{610.0f, 212.0f + static_cast<float>(i) * 120.0f, 1230.0f, 100.0f};
        m_langRects.push_back(rect);
        const std::string value = kLanguages[i].value;
        Host().Focus().Add("set-lang-" + std::to_string(i), rect, true,
                           [this, value]() {
                             m_subtitleLanguage = value;
                             Host().Context().services.Storage().SetString(
                                 "pref_subtitle_language", value);
                             FnTv::Log("UI 设置：pref_subtitle_language -> %s", value.c_str());
                           },
                           {}, -1.0f);
      }
    }
    if (m_tab == Tab::Appearance)
    {
      // 官方 `fragment_setting_appearance.xml`：标题「卡片样式」，左侧 260×390 预览卡，
      // 右侧（marginStart 40）三条 100 高开关行，行间 24。
      const float x = 910.0f;
      const float w = 930.0f;
      float y = 144.0f;
      const struct
      {
        wchar_t const* label;
        bool* value;
        char const* key;
        char const* id;
      } defs[3] = {{L"评分", &m_score, "pref_card_score", "set-row-score"},
                   {L"“已观看”标记", &m_watchedMark, "pref_card_watched", "set-row-watched"},
                   {L"分辨率", &m_resolution, "pref_card_resolution", "set-row-resolution"}};
      for (auto const& def : defs)
      {
        const Rect rect{x, y, w, 100.0f};
        m_rows.push_back(Row{rect, def.label, def.value, def.key, def.id});
        const std::string id = def.id;
        bool* value = def.value;
        Host().Focus().Add(id, rect, true, [this, value, def]() { Toggle(*value, def.key); }, {},
                           -1.0f);
        y += 100.0f + 24.0f;
      }
    }
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    // 官方 `activity_setting.xml`：侧栏 `bg_sidebar`（#15171A），右侧 `fragment_setting_*` 是
    // `bg_content_0`（#101114）；两种底色不同，不能整页铺同一种。
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent0);
    dc.FillRect(Rect{0, 0, 550, kDesignHeight}, style::bgContent1);

    TextStyle title = Text(48.0f, color::textProse);
    dc.DrawText(L"设置", Rect{60.0f, 80.0f, 400.0f, 60.0f}, title);
    DrawTab(dc, m_tabPlayRect, L"播放偏好", kIconPlayCircle, "set-tab-play", m_tab == Tab::Play);
    DrawTab(dc, m_tabAppearanceRect, L"外观", kIconPalette, "set-tab-appearance",
            m_tab == Tab::Appearance);

    if (m_tab == Tab::Play) DrawPlay(dc);
    else DrawAppearance(dc);
  }

  std::string DebugState() const override
  {
    return "tab=" + std::string(m_tab == Tab::Play ? "play" : "appearance") +
           " score=" + (m_score ? "1" : "0") + " watched=" + (m_watchedMark ? "1" : "0") +
           " resolution=" + (m_resolution ? "1" : "0");
  }

private:
  enum class Tab
  {
    Play,
    Appearance,
  };
  struct Row
  {
    Rect rect;
    wchar_t const* label = L"";
    bool* value = nullptr;
    char const* key = "";
    char const* id = "";
  };

  void ReadPrefs(ScreenContext& ctx)
  {
    auto read = [&ctx](char const* key, bool fallback) {
      std::string value;
      if (!ctx.services.Storage().GetString(key, value)) return fallback;
      return value != "0";
    };
    m_score = read("pref_card_score", true);
    m_watchedMark = read("pref_card_watched", true);
    m_resolution = read("pref_card_resolution", true);
    m_subtitleLanguage.clear();
    ctx.services.Storage().GetString("pref_subtitle_language", m_subtitleLanguage);
  }

  void Toggle(bool& value, char const* key)
  {
    value = !value;
    Host().Context().services.Storage().SetString(key, value ? "1" : "0");
    FnTv::Log("UI 设置：%s -> %d", key, value ? 1 : 0);
  }

  void DrawTab(IDrawContext& dc, Rect const& rect, std::wstring_view label, wchar_t const* icon,
               std::string const& id, bool selected)
  {
    const bool focused = Host().Focus().IsFocused(id);
    if (focused)
      dc.FillRoundedRect(rect, 12.0f, style::bgTabFocus);
    else if (selected)
      dc.FillRoundedRect(rect, 12.0f, style::fillFill2);
    IconStyle iconStyle;
    iconStyle.size = 40.0f;
    iconStyle.color = focused ? style::textTitleFix : (selected ? style::textTitle : style::textDesc);
    dc.DrawIcon(icon, Rect{rect.x + 12.0f, rect.y + 20.0f, 40.0f, 40.0f}, iconStyle);
    TextStyle text = Text(28.0f,
                          focused ? style::textTitleFix
                                  : (selected ? style::textTitle : style::textDesc),
                          400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(label, Rect{rect.x + 72.0f, rect.y, rect.w - 84.0f, rect.h}, text);
  }

  void DrawPlay(IDrawContext& dc)
  {
    TextStyle title = Text(32.0f, style::textTitle);
    dc.DrawText(L"首选字幕语言", Rect{610.0f, 80.0f, 1000.0f, 44.0f}, title);
    TextStyle desc = Text(24.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Top,
                          Overflow::Wrap);
    dc.DrawText(L"优先下载及使用首选语言的字幕，播放时可切换至其他语言。",
                Rect{610.0f, 132.0f, 1000.0f, 60.0f}, desc);
    // 语言选项（官方 `bg_setting_tab_selector`：聚焦白底圆角 16、常态 #992F3035 圆角 16），
    // 选中项右侧打勾 `icon_check` 40sp。
    for (size_t i = 0; i < m_langRects.size() && i < std::size(kLanguages); ++i)
    {
      const Rect& row = m_langRects[i];
      const std::string id = "set-lang-" + std::to_string(i);
      const bool focused = Host().Focus().IsFocused(id);
      const bool selected = m_subtitleLanguage == kLanguages[i].value;
      dc.FillRoundedRect(row, 16.0f,
                         focused ? style::bgTabFocus : Color::FromBytes(0x2F, 0x30, 0x35, 0x99));
      const Color ink = focused ? style::textTitleFix : style::textTitle;
      TextStyle label = Text(28.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(kLanguages[i].label, Rect{row.x + 56.0f, row.y, row.w - 160.0f, row.h}, label);
      if (selected)
      {
        IconStyle check;
        check.size = 40.0f;
        check.color = ink;
        dc.DrawIcon(kIconCheck, Rect{row.Right() - 36.0f - 40.0f, row.y + 30.0f, 40.0f, 40.0f},
                    check);
      }
    }
    // 官方这一项是服务端用户配置（`POST /v/api/v1/user/info {lan}`，见 JS.java:44-58 /
    // DS.java / VB.java），跨端同步，并用于服务端「按语言下发字幕」；本工程还没有那套
    // 服务端选轨链路，所以先只存本地、并明确告知不会生效（评审 P2-2）。
    TextStyle note = Text(24.0f, style::textTips, 400.0f, HAlign::Left, VAlign::Top,
                          Overflow::Wrap);
    dc.DrawText(L"该偏好仅保存在本机；本版本尚未接入「按语言自动选字幕」，"
                L"起播时仍以服务端记忆的轨为准。",
                Rect{610.0f, 706.0f, 1200.0f, 80.0f}, note);
  }

  void DrawAppearance(IDrawContext& dc)
  {
    TextStyle title = Text(32.0f, style::textTitle);
    dc.DrawText(L"卡片样式", Rect{610.0f, 80.0f, 1000.0f, 44.0f}, title);
    DrawCardPreview(dc, Rect{610.0f, 144.0f, 260.0f, 390.0f});

    for (auto const& row : m_rows)
    {
      const bool focused = Host().Focus().IsFocused(row.id);
      dc.FillRoundedRect(row.rect, 16.0f,
                         focused ? style::bgTabFocus : Color::FromBytes(0x2F, 0x30, 0x35, 0x99));
      TextStyle text = Text(28.0f, focused ? style::textTitleFix : color::textProse, 400.0f,
                            HAlign::Left, VAlign::Middle);
      dc.DrawText(row.label, Rect{row.rect.x + 36.0f, row.rect.y, row.rect.w - 220.0f, row.rect.h},
                  text);
      // 开关：官方 SwitchCompat switchMinWidth=66 → 66×36 轨道 + 36 圆点。
      const Rect track{row.rect.Right() - 36.0f - 66.0f, row.rect.y + 32.0f, 66.0f, 36.0f};
      const bool on = row.value && *row.value;
      dc.FillRoundedRect(track, 18.0f,
                         on ? Color::FromBytes(0x33, 0x74, 0xDB)
                            : style::borderBorder1);
      const float thumbX = on ? track.Right() - 36.0f : track.x;
      dc.FillRect(Rect{thumbX + 2.0f, track.y + 2.0f, 32.0f, 32.0f}, style::textTitle);
    }
  }

  // 官方 `JS.V()`：四档字幕语言，值是 `""`/`zh-CN`/`en`/`ja-JP`，第一档显示「任意语言」。
  struct LangOption
  {
    char const* value;
    wchar_t const* label;
  };
  static inline constexpr LangOption kLanguages[] = {{"", L"任意语言"},
                                                     {"zh-CN", L"简体中文"},
                                                     {"en", L"English"},
                                                     {"ja-JP", L"日本語"}};

  // 官方预览卡（`fragment_setting_appearance.xml` 左侧那 260×390 的示例卡）：
  // 占位图 + 评分角标 8.8 + 底部 4K/1080 角标 + 已看眼睛。
  void DrawCardPreview(IDrawContext& dc, Rect const& rect)
  {
    dc.FillRoundedRect(rect, style::radiusCard, style::bgContent2);
    dc.StrokeRoundedRect(rect, style::radiusCard, 1.0f, style::borderBorder0);
    if (m_score)
    {
      const Rect badge{rect.x + 12.0f, rect.y + 12.0f, 64.0f, 40.0f};
      dc.FillRoundedRect(badge, size::radiusChip, color::scoreBg);
      TextStyle score = Text(22.0f, color::scoreGold, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"8.8", badge, score);
    }
    if (m_watchedMark)
    {
      IconStyle eye;
      eye.size = 36.0f;
      eye.color = style::textDesc;
      dc.DrawIcon(kIconEyeCheck, Rect{rect.x + 16.0f, rect.Bottom() - 60.0f, 36.0f, 36.0f}, eye);
    }
    if (m_resolution)
    {
      TextStyle tag = Text(22.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Middle);
      float right = rect.Right() - 16.0f;
      for (wchar_t const* label : {L"1080", L"4K"})
      {
        const Rect chip{right - 56.0f, rect.Bottom() - 49.0f, 56.0f, 44.0f};
        dc.FillRoundedRect(chip, size::radiusChip, color::badgeBg);
        dc.DrawText(label, chip, tag);
        right = chip.x - 12.0f;
      }
    }
  }

  Tab m_tab = Tab::Play;
  bool m_score = true;
  bool m_watchedMark = true;
  bool m_resolution = true;
  std::string m_subtitleLanguage;
  std::vector<Rect> m_langRects;
  Rect m_tabPlayRect{};
  Rect m_tabAppearanceRect{};
  std::vector<Row> m_rows;
};

UI_REGISTER_SCREEN("settings", SettingsScreen, false);

} // namespace
} // namespace ui::screens
