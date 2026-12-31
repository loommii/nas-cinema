// SPDX-License-Identifier: AGPL-3.0-or-later
// LocalState 下的会话/账号/服务器/搜索历史存储。键名与分隔符属于既有契约，已装设备沿用
// 同一套键，不要改：fn_host / fn_user / fn_token / known_accounts / known_servers /
// searchHistoryKey / device_uuid。
#pragma once

#include "ui/contracts/IUiServices.h"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ui::services
{

// C# SessionStore 的键名（LocalSettings）。
inline constexpr char kKeyHost[] = "fn_host";
inline constexpr char kKeyUser[] = "fn_user";
inline constexpr char kKeyToken[] = "fn_token";
inline constexpr char kKeyKnownAccounts[] = "known_accounts";
inline constexpr char kKeyKnownServers[] = "known_servers";
inline constexpr char kKeySearchHistory[] = "searchHistoryKey";
inline constexpr char kKeyDeviceUuid[] = "device_uuid";

class SessionStore
{
public:
  explicit SessionStore(ui::IStorage& storage) : m_storage(storage) {}

  std::string Host() const;
  std::string User() const;
  std::string Token() const;
  bool HasSession() const;

  // 新会话建立后触发（= 新的登录周期开始）。App/服务层据此复位「token 失效已处理」标记
  // （C# App.OnSessionSaved，审查 R09）。Clear() 刻意不触发。
  void SetSavedHandler(std::function<void()> handler) { m_saved = std::move(handler); }

  void Save(std::string_view host, std::string_view user, std::string_view token);
  void UpdateToken(std::string_view token);

  // 只删 token、保留 host/user（回归问题 N2）：登录页靠 host 显示并连接原服务器。
  void Clear();

  ui::IStorage& Storage() const { return m_storage; }

private:
  ui::IStorage& m_storage;
  std::function<void()> m_saved;
};

class AccountStore
{
public:
  struct Entry
  {
    std::string host;
    std::string user;
    std::string token;
    bool admin = false;

    bool Valid() const
    {
      return !host.empty() && !user.empty() && !token.empty();
    }
  };

  explicit AccountStore(ui::IStorage& storage) : m_storage(storage) {}

  std::vector<Entry> Load() const;
  // host 会先 NormalizeHost；host/user/token 任一为空则忽略；同 host+user（忽略大小写）
  // 先删后插到最前；最多 8 条。
  void Add(std::string_view host, std::string_view user, std::string_view token, bool admin);
  void Remove(std::string_view host, std::string_view user);
  // issue #61：保留账号卡，只把该 host+user 的 token 置空（切账号校验失效后用）。
  // 与 Remove 的区别：账号仍出现在 List（点它走重新登录），但 TokenFor 返回空。
  void ClearToken(std::string_view host, std::string_view user);

private:
  void Save(std::vector<Entry> const& entries) const;
  ui::IStorage& m_storage;
};

class ServerStore
{
public:
  struct Entry
  {
    std::string host;
    std::string name;
    // 手动添加（true）还是 mDNS 发现后保存（false）。旧存储行没有该字段，按 true 读。
    bool fromLocal = true;

    std::string Display() const { return name.empty() ? host : name; }
  };

  explicit ServerStore(ui::IStorage& storage) : m_storage(storage) {}

  std::vector<Entry> Load() const;
  // host 会先 NormalizeHost；同 host（忽略大小写）先删后插到最前；最多 8 条。
  void Add(std::string_view host, std::string_view name, bool fromLocal = true);
  // 契约 IServerBook::Remove 需要；C# 版没有删除入口，这里只删本地列表（不影响登录态）。
  void Remove(std::string_view host);

private:
  void Save(std::vector<Entry> const& entries) const;
  ui::IStorage& m_storage;
};

class SearchHistory
{
public:
  explicit SearchHistory(ui::IStorage& storage) : m_storage(storage) {}

  std::vector<std::string> Items() const;
  void Add(std::string_view query); // trim、去重、插最前、最多 10 条
  void Clear();

private:
  void Save(std::vector<std::string> const& items) const;
  ui::IStorage& m_storage;
};

// 持久化设备标识（C# FnApiClient.DeviceId）；没有则生成 UUIDv4 并写回。
// 服务端 `/v/api/v1/stream` 的 ip 字段里放的就是它。
std::string GetOrCreateDeviceId(ui::IStorage& storage);

// 生成小写 UUIDv4（8-4-4-4-12）。
std::string NewUuidV4();

} // namespace ui::services
