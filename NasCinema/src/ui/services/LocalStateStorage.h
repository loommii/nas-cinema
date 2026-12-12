// SPDX-License-Identifier: AGPL-3.0-or-later
// UWP `IStorage` 实现：LocalSettings（键值）+ LocalFolder（文件）。
//
// 键名/用途与 C# 版一致（SessionStore 等写 fn_host/fn_user/fn_token 等）。
// 线程：ApplicationData 的 API 是 agile 的；工作线程调用前需已初始化 COM 套间
// （HTTP 工作线程会调 winrt::init_apartment）。
#pragma once

#include "ui/contracts/IUiServices.h"

namespace ui::services
{

class LocalStateStorage final : public ui::IStorage
{
public:
  LocalStateStorage();
  ~LocalStateStorage() override = default;

  bool GetString(std::string_view key, std::string& out) const override;
  void SetString(std::string_view key, std::string const& value) override;
  void Remove(std::string_view key) override;
  bool ReadFile(std::string_view name, std::string& out) const override;
  bool WriteFile(std::string_view name, std::string const& data) override;
  bool WriteFileBinary(std::string_view name, std::vector<uint8_t> const& data) override;
  std::string LocalFolderPath() const override;

private:
  // 每次调用时取 Current()，避免把 ApplicationData 对象跨套间持有（它本身是 agile 的，
  // 但 UWP 生命周期里 Current() 是稳定入口）。
};

} // namespace ui::services
