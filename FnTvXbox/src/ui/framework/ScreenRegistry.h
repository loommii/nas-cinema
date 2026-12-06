// SPDX-License-Identifier: AGPL-3.0-or-later
// 屏注册表：屏在自己的 .cpp 里用 UI_REGISTER_SCREEN 静态注册；host 只按 id 创建，不 include 屏头。
//
// 自注册的由来：host（t68）先于屏（t73/t74）落地，且屏幕层不能再改 host/vcxproj。
// 自注册让新增屏只加一个 .cpp（vcxproj 是通配符），不用改任何装配代码。
// 静态初始化期只写一个函数局部 static 表，不碰 winrt/日志，顺序安全。
#pragma once

#include "ui/framework/Screen.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ui
{

using ScreenFactory = std::function<std::unique_ptr<Screen>()>;

class ScreenRegistry
{
public:
  static ScreenRegistry& Instance();

  void Register(std::string id, ScreenFactory factory, bool isRoot = false);

  std::unique_ptr<Screen> Create(std::string_view id) const;
  bool Has(std::string_view id) const;
  std::string RootId() const;
  std::vector<std::string> Ids() const;
  size_t Count() const { return m_entries.size(); }

private:
  struct Entry
  {
    std::string id;
    ScreenFactory factory;
    bool isRoot = false;
  };

  std::vector<Entry> m_entries;
};

// 静态注册对象：构造即注册（在 main 之前的静态初始化阶段）。
class ScreenRegistrar
{
public:
  ScreenRegistrar(char const* id, ScreenFactory factory, bool isRoot)
  {
    ScreenRegistry::Instance().Register(id, std::move(factory), isRoot);
  }
};

} // namespace ui

#define UI_REGISTER_SCREEN_IMPL(id, type, isRoot, line)                                       \
  static ::ui::ScreenRegistrar g_ui_screen_reg_##line(                                        \
      id,                                                                                     \
      []() -> std::unique_ptr<::ui::Screen> { return std::make_unique<type>(); },             \
      isRoot)

#define UI_REGISTER_SCREEN_EXPAND(id, type, isRoot, line) UI_REGISTER_SCREEN_IMPL(id, type, isRoot, line)

// 用法（屏的 .cpp 顶部）：UI_REGISTER_SCREEN("login", LoginScreen, true);
#define UI_REGISTER_SCREEN(id, type, isRoot) UI_REGISTER_SCREEN_EXPAND(id, type, isRoot, __LINE__)
