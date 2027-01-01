// SPDX-License-Identifier: AGPL-3.0-or-later
// 存储实现。见 Stores.h。

#include "ui/services/Stores.h"

#include "ui/services/ApiCore.h"

#include <algorithm>
#include <cctype>
#include <random>

namespace ui::services
{
namespace
{

std::string ToLowerAscii(std::string_view text)
{
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b)
{
  return ui::SameUser(a, b);
}

std::string Trim(std::string_view text)
{
  size_t begin = 0;
  size_t end = text.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])))
    ++begin;
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
    --end;
  return std::string(text.substr(begin, end - begin));
}

constexpr int kMaxAccounts = 8;
constexpr int kMaxServers = 8;
constexpr int kMaxSearchHistory = 10;

} // namespace

// ---------------- SessionStore ----------------

std::string SessionStore::Host() const
{
  std::string value;
  return m_storage.GetString(kKeyHost, value) ? value : std::string();
}

std::string SessionStore::User() const
{
  std::string value;
  return m_storage.GetString(kKeyUser, value) ? value : std::string();
}

std::string SessionStore::Token() const
{
  std::string value;
  return m_storage.GetString(kKeyToken, value) ? value : std::string();
}

bool SessionStore::HasSession() const { return !Host().empty() && !Token().empty(); }

void SessionStore::Save(std::string_view host, std::string_view user, std::string_view token)
{
  m_storage.SetString(kKeyHost, std::string(host));
  m_storage.SetString(kKeyUser, std::string(user));
  m_storage.SetString(kKeyToken, std::string(token));

#ifdef DEVHOOKS
  // 仅维护者联调包：把登录态同步一份给外部脚本（tools/fn-api.js 之类）。
  // 两个发行版都不写：明文 token 落盘过不了隐私/安全审查（AGENTS.md 规则 8d）。
  std::string mirror(host);
  mirror += "\r\n";
  mirror += user;
  mirror += "\r\n";
  mirror += token;
  mirror += "\r\n";
  m_storage.WriteFile("dev-session.txt", mirror);
#endif

  if (m_saved)
  {
    try
    {
      m_saved();
    }
    catch (...)
    {
    }
  }
}

void SessionStore::UpdateToken(std::string_view token)
{
  m_storage.SetString(kKeyToken, std::string(token));
}

void SessionStore::Clear()
{
  m_storage.Remove(kKeyToken); // 只清 token，host/user 保留（N2）
#ifdef DEVHOOKS
  // 不清掉的话「登出 → 重启」会把刚清掉的 token 从 dev-session.txt 复活（审查 R05）。
  // IStorage 没有删除接口，写空文件等价于「没有登录态」。
  m_storage.WriteFile("dev-session.txt", std::string());
#endif
}

// ---------------- AccountStore ----------------

std::vector<AccountStore::Entry> AccountStore::Load() const
{
  std::vector<Entry> entries;
  std::string raw;
  if (!m_storage.GetString(kKeyKnownAccounts, raw) || raw.empty())
    return entries;

  size_t start = 0;
  while (start <= raw.size())
  {
    const size_t newline = raw.find('\n', start);
    std::string line = Trim(std::string_view(raw).substr(
        start, newline == std::string::npos ? std::string::npos : newline - start));
    if (!line.empty())
    {
      // 按 '|' 全拆（C# Split('|') 不限制段数；token 不含 '|'）
      std::vector<std::string> parts;
      size_t pos = 0;
      while (pos <= line.size())
      {
        const size_t bar = line.find('|', pos);
        parts.push_back(line.substr(pos, bar == std::string::npos ? std::string::npos : bar - pos));
        if (bar == std::string::npos)
          break;
        pos = bar + 1;
      }
      if (parts.size() >= 3)
      {
        Entry entry;
        entry.host = Trim(parts[0]);
        entry.user = Trim(parts[1]);
        entry.token = Trim(parts[2]);
        entry.admin = parts.size() > 3 && Trim(parts[3]) == "1";
        entries.push_back(std::move(entry));
      }
    }
    if (newline == std::string::npos)
      break;
    start = newline + 1;
  }
  return entries;
}

void AccountStore::Add(std::string_view host, std::string_view user, std::string_view token,
                       bool admin)
{
  const std::string normalized = NormalizeHost(host);
  if (normalized.empty() || user.empty() || token.empty())
    return;

  auto entries = Load();
  entries.erase(std::remove_if(entries.begin(), entries.end(),
                               [&](Entry const& entry) {
                                 return EqualsIgnoreCase(entry.host, normalized) &&
                                        EqualsIgnoreCase(entry.user, user);
                               }),
                entries.end());
  Entry entry;
  entry.host = normalized;
  entry.user = std::string(user);
  entry.token = std::string(token);
  entry.admin = admin;
  entries.insert(entries.begin(), std::move(entry));
  if (entries.size() > static_cast<size_t>(kMaxAccounts))
    entries.resize(kMaxAccounts);
  Save(entries);
}

void AccountStore::Remove(std::string_view host, std::string_view user)
{
  auto entries = Load();
  const auto before = entries.size();
  entries.erase(std::remove_if(entries.begin(), entries.end(),
                               [&](Entry const& entry) {
                                 return EqualsIgnoreCase(entry.host, host) &&
                                        EqualsIgnoreCase(entry.user, user);
                               }),
                entries.end());
  if (entries.size() != before)
    Save(entries);
}

void AccountStore::ClearToken(std::string_view host, std::string_view user)
{
  const std::string wantedHost = NormalizeHost(host);
  auto entries = Load();
  bool changed = false;
  for (auto& entry : entries)
  {
    if (EqualsIgnoreCase(entry.host, wantedHost) && EqualsIgnoreCase(entry.user, user) &&
        !entry.token.empty())
    {
      entry.token.clear();
      changed = true;
    }
  }
  if (changed)
    Save(entries);
}

void AccountStore::Save(std::vector<Entry> const& entries) const
{
  std::string raw;
  for (size_t i = 0; i < entries.size(); ++i)
  {
    if (i > 0)
      raw += '\n';
    raw += entries[i].host;
    raw += '|';
    raw += entries[i].user;
    raw += '|';
    raw += entries[i].token;
    raw += '|';
    raw += entries[i].admin ? "1" : "0";
  }
  m_storage.SetString(kKeyKnownAccounts, raw);
}

// ---------------- ServerStore ----------------

std::vector<ServerStore::Entry> ServerStore::Load() const
{
  std::vector<Entry> entries;
  std::string raw;
  if (!m_storage.GetString(kKeyKnownServers, raw) || raw.empty())
    return entries;

  size_t start = 0;
  while (start <= raw.size())
  {
    const size_t newline = raw.find('\n', start);
    const std::string line = Trim(std::string_view(raw).substr(
        start, newline == std::string::npos ? std::string::npos : newline - start));
    if (!line.empty())
    {
      Entry entry;
      const size_t bar = line.find('|');
      entry.host = bar == std::string::npos ? line : line.substr(0, bar);
      if (bar == std::string::npos)
      {
        entry.name.clear();
      }
      else
      {
        // 行格式：host|name 或 host|name|0（0 = mDNS 发现后保存，非手动添加）。
        // 旧版本只写 host|name，读作手动添加（fromLocal 默认 true）。
        const std::string tail = line.substr(bar + 1);
        const size_t flag = tail.rfind('|');
        if (flag != std::string::npos && tail.substr(flag + 1) == "0")
        {
          entry.name = tail.substr(0, flag);
          entry.fromLocal = false;
        }
        else
        {
          entry.name = tail;
        }
      }
      entries.push_back(std::move(entry));
    }
    if (newline == std::string::npos)
      break;
    start = newline + 1;
  }
  return entries;
}

void ServerStore::Add(std::string_view host, std::string_view name, bool fromLocal)
{
  const std::string normalized = NormalizeHost(host);
  if (normalized.empty())
    return;

  auto entries = Load();
  entries.erase(std::remove_if(entries.begin(), entries.end(),
                               [&](Entry const& entry) {
                                 return EqualsIgnoreCase(entry.host, normalized);
                               }),
                entries.end());
  Entry entry;
  entry.host = normalized;
  entry.name = std::string(name);
  entry.fromLocal = fromLocal;
  entries.insert(entries.begin(), std::move(entry));
  if (entries.size() > static_cast<size_t>(kMaxServers))
    entries.resize(kMaxServers);
  Save(entries);
}

void ServerStore::Remove(std::string_view host)
{
  // 落盘条目是 Add 归一化后的完整地址（含 http:// 前缀）；调用方给的常是裸 host:port
  // （IServerBook::Remove 契约），两边都归一化后再比，否则永远删不掉。
  const std::string normalized = NormalizeHost(host);
  if (normalized.empty())
    return;
  auto entries = Load();
  const auto before = entries.size();
  entries.erase(std::remove_if(entries.begin(), entries.end(),
                               [&](Entry const& entry) {
                                 return EqualsIgnoreCase(NormalizeHost(entry.host), normalized);
                               }),
                entries.end());
  if (entries.size() != before)
    Save(entries);
}

void ServerStore::Save(std::vector<Entry> const& entries) const
{
  std::string raw;
  for (size_t i = 0; i < entries.size(); ++i)
  {
    if (i > 0)
      raw += '\n';
    raw += entries[i].host;
    raw += '|';
    raw += entries[i].name;
    // 手动添加保持旧格式（host|name）；非手动（mDNS 发现后保存）追加 |0。
    if (!entries[i].fromLocal)
      raw += "|0";
  }
  m_storage.SetString(kKeyKnownServers, raw);
}

// ---------------- SearchHistory ----------------

std::vector<std::string> SearchHistory::Items() const
{
  static constexpr char kSep[] = "@~^&TRIM&^~@";
  std::vector<std::string> items;
  std::string raw;
  if (!m_storage.GetString(kKeySearchHistory, raw) || raw.empty())
    return items;

  const size_t sepLen = sizeof(kSep) - 1;
  size_t start = 0;
  while (start <= raw.size())
  {
    const size_t sep = raw.find(kSep, start);
    const std::string item = Trim(std::string_view(raw).substr(
        start, sep == std::string::npos ? std::string::npos : sep - start));
    if (!item.empty() &&
        std::find(items.begin(), items.end(), item) == items.end())
      items.push_back(item);
    if (sep == std::string::npos)
      break;
    start = sep + sepLen;
  }
  return items;
}

void SearchHistory::Add(std::string_view query)
{
  const std::string trimmed = Trim(query);
  if (trimmed.empty())
    return;

  auto items = Items();
  items.erase(std::remove(items.begin(), items.end(), trimmed), items.end());
  items.insert(items.begin(), trimmed);
  if (items.size() > static_cast<size_t>(kMaxSearchHistory))
    items.resize(kMaxSearchHistory);
  Save(items);
}

void SearchHistory::Clear()
{
  m_storage.SetString(kKeySearchHistory, std::string());
}

void SearchHistory::Save(std::vector<std::string> const& items) const
{
  static constexpr char kSep[] = "@~^&TRIM&^~@";
  std::string raw;
  for (size_t i = 0; i < items.size(); ++i)
  {
    if (i > 0)
      raw += kSep;
    raw += items[i];
  }
  m_storage.SetString(kKeySearchHistory, raw);
}

// ---------------- 设备标识 ----------------

std::string NewUuidV4()
{
  std::random_device device;
  std::mt19937_64 engine(static_cast<uint64_t>(device()) ^
                         (static_cast<uint64_t>(device()) << 32));
  uint8_t bytes[16];
  for (auto& byte : bytes)
    byte = static_cast<uint8_t>(engine() & 0xFF);
  bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0F) | 0x40); // version 4
  bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3F) | 0x80); // RFC 4122 variant

  static constexpr char hex[] = "0123456789abcdef";
  std::string out;
  out.reserve(36);
  for (int i = 0; i < 16; ++i)
  {
    if (i == 4 || i == 6 || i == 8 || i == 10)
      out += '-';
    out += hex[bytes[i] >> 4];
    out += hex[bytes[i] & 0x0F];
  }
  return out;
}

std::string GetOrCreateDeviceId(ui::IStorage& storage)
{
  std::string existing;
  if (storage.GetString(kKeyDeviceUuid, existing) && !existing.empty())
    return existing;
  const std::string created = NewUuidV4();
  storage.SetString(kKeyDeviceUuid, created);
  return created;
}

} // namespace ui::services
