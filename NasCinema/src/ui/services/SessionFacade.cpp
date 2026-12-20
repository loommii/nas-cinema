// SPDX-License-Identifier: AGPL-3.0-or-later
// 会话/簿记门面实现。见 SessionFacade.h。

#include "ui/services/SessionFacade.h"

#include "ui/services/ApiCore.h"
#include "ui/services/Stores.h"

#include <algorithm>
#include <cctype>

namespace ui::services
{
namespace
{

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

} // namespace

std::string StripScheme(std::string_view host)
{
  return NormalizeHostText(host);
}

std::string ToBaseUrl(std::string_view host)
{
  std::string text = Trim(host);
  if (text.empty())
    return text;
  std::string head = text.size() < 8 ? text : text.substr(0, 8);
  for (char& c : head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (head.rfind("http://", 0) != 0 && head.rfind("https://", 0) != 0)
    text = "http://" + text;
  while (text.size() > 8 && text.back() == '/')
    text.pop_back();
  return text;
}

void SplitHostPort(std::string_view hostWithoutScheme, std::string& host, uint16_t& port)
{
  host.clear();
  port = 0;
  std::string text = StripScheme(hostWithoutScheme);
  if (text.empty())
    return;
  // IPv6 字面量 [::1]:port
  if (text.front() == '[')
  {
    const size_t close = text.find(']');
    if (close != std::string::npos)
    {
      host = text.substr(1, close - 1);
      if (close + 1 < text.size() && text[close + 1] == ':')
        port = static_cast<uint16_t>(std::atoi(text.c_str() + close + 2));
      return;
    }
  }
  const size_t colon = text.rfind(':');
  if (colon == std::string::npos)
  {
    host = text;
    return;
  }
  host = text.substr(0, colon);
  port = static_cast<uint16_t>(std::atoi(text.c_str() + colon + 1));
}

std::string JoinHostPort(std::string_view host, uint16_t port)
{
  std::string out = StripScheme(host);
  if (port != 0)
  {
    out += ':';
    out += std::to_string(port);
  }
  return out;
}

namespace
{

class SessionImpl final : public ui::ISession
{
public:
  explicit SessionImpl(ui::IStorage& storage) : m_store(storage) {}

  std::string Host() const override { return StripScheme(m_store.Host()); }
  std::string User() const override { return m_store.User(); }
  bool HasToken() const override { return !m_store.Token().empty(); }
  std::string Token() const override { return m_store.Token(); }

  void Set(std::string host, std::string user, std::string token) override
  {
    m_store.Save(ToBaseUrl(host), user, token);
  }

  void ClearToken() override { m_store.Clear(); }

  void ClearAll() override
  {
    m_store.Clear();
    m_store.Storage().Remove(kKeyHost);
    m_store.Storage().Remove(kKeyUser);
  }

private:
  SessionStore m_store;
};

class ServerBookImpl final : public ui::IServerBook
{
public:
  explicit ServerBookImpl(ui::IStorage& storage) : m_store(storage) {}

  std::vector<ui::ServerEntry> List() const override
  {
    std::vector<ui::ServerEntry> out;
    for (auto const& entry : m_store.Load())
    {
      ui::ServerEntry server;
      SplitHostPort(entry.host, server.host, server.port);
      server.name = entry.name;
      out.push_back(std::move(server));
    }
    return out;
  }

  void Add(ui::ServerEntry const& entry) override
  {
    m_store.Add(JoinHostPort(entry.host, entry.port), entry.name);
  }

  void Remove(std::string const& host) override
  {
    std::string bare;
    uint16_t port = 0;
    SplitHostPort(host, bare, port);
    m_store.Remove(JoinHostPort(bare, port));
  }

private:
  ServerStore m_store;
};

class AccountBookImpl final : public ui::IAccountBook
{
public:
  explicit AccountBookImpl(ui::IStorage& storage) : m_store(storage), m_session(storage) {}

  std::vector<std::string> List(std::string const& host) const override
  {
    std::vector<std::string> users;
    const std::string wanted = StripScheme(host);
    for (auto const& entry : m_store.Load())
    {
      if (ui::SameHost(entry.host, wanted))
        users.push_back(entry.user);
    }
    return users;
  }

  void Add(std::string const& host, std::string const& user) override
  {
    // 契约只给 host+user；C# AccountStore 还要 token。只有「当前会话正是这个账号」时
    // 才拿得到 token，其它情况忽略（不写一条永远无法探测的坏记录）。
    // 账号名按 SameUser（忽略大小写）比较，与 AccountStore 去重口径一致（issue #68）。
    if (!ui::SameHost(m_session.Host(), host) || !ui::SameUser(m_session.User(), user) ||
        m_session.Token().empty())
      return;
    m_store.Add(ToBaseUrl(host), user, m_session.Token(), false);
  }

  // t84：显式带 token 的重载（切账号时把该账号 token 一并写入本地簿记）。
  void Add(std::string const& host, std::string const& user,
           std::string const& token) override
  {
    if (host.empty() || user.empty() || token.empty())
      return;
    m_store.Add(ToBaseUrl(host), user, token, false);
  }

  void Remove(std::string const& host, std::string const& user) override
  {
    m_store.Remove(ToBaseUrl(host), user);
  }

  std::string TokenFor(std::string const& host, std::string const& user) const override
  {
    const std::string wanted = StripScheme(host);
    for (auto const& entry : m_store.Load())
    {
      if (ui::SameHost(entry.host, wanted) && ui::SameUser(entry.user, user))
        return entry.token;
    }
    return {};
  }

  // AccountStore 按「最近登录插最前」维护顺序，第一条带 token 的就是官方 get(0) 选中的账号。
  Credential FirstCredential(std::string const& host) const override
  {
    const std::string wanted = StripScheme(host);
    for (auto const& entry : m_store.Load())
    {
      if (ui::SameHost(entry.host, wanted) && !entry.token.empty())
        return Credential{entry.user, entry.token};
    }
    return {};
  }

  void ClearToken(std::string const& host, std::string const& user) override
  {
    m_store.ClearToken(ToBaseUrl(host), user);
  }

private:
  AccountStore m_store;
  SessionStore m_session;
};

class SearchHistoryImpl final : public ui::ISearchHistory
{
public:
  explicit SearchHistoryImpl(ui::IStorage& storage) : m_store(storage) {}

  std::vector<std::string> List() const override { return m_store.Items(); }
  void Add(std::string const& keyword) override { m_store.Add(keyword); }
  void Clear() override { m_store.Clear(); }

private:
  SearchHistory m_store;
};

} // namespace
} // namespace ui::services

namespace ui
{

std::unique_ptr<ISession> CreateSession(IUiServices& services)
{
  return std::make_unique<services::SessionImpl>(services.Storage());
}

std::unique_ptr<IServerBook> CreateServerBook(IUiServices& services)
{
  return std::make_unique<services::ServerBookImpl>(services.Storage());
}

std::unique_ptr<IAccountBook> CreateAccountBook(IUiServices& services)
{
  return std::make_unique<services::AccountBookImpl>(services.Storage());
}

std::unique_ptr<ISearchHistory> CreateSearchHistory(IUiServices& services)
{
  return std::make_unique<services::SearchHistoryImpl>(services.Storage());
}

} // namespace ui
