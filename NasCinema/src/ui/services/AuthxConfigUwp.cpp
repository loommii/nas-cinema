// SPDX-License-Identifier: AGPL-3.0-or-later
// Authx 口令加载（UWP）：包内 Assets/authx.json 是发行版唯一的来源。
// 维护者构建（DEVHOOKS）另有两级回退：编译期常量 → LocalState\dev-authx.json。
// 口令一律不入库（AGENTS.md 规则 8c/8d）。

#include "ui/services/UwpFactories.h"

#include "ui/services/Authx.h"
#include "ui/services/Json.h"
#include "ui/services/LocalStateStorage.h"
#include "ui/services/ModelMapper.h"

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>

#include <cctype>
#include <exception>
#include <string>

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

bool ParseCredentials(std::string const& text, AuthxCredentials& credentials, std::string& error)
{
  auto root = ParseJson(text);
  if (!root || !root->IsObject())
  {
    error = "authx.json 不是合法 JSON";
    return false;
  }
  credentials.apiKey = Trim(json::Str(root.get(), "apiKey"));
  credentials.apiSecret = Trim(json::Str(root.get(), "apiSecret"));
  if (!credentials.Valid())
  {
    error = "authx.json 缺少 apiKey 或 apiSecret";
    return false;
  }
  return true;
}

} // namespace

AuthxCredentials LoadAuthxCredentialsFromPackage(std::string* error)
{
  AuthxCredentials credentials;
  std::string text;
  std::string why;

#ifdef DEVHOOKS
#if defined(FNTV_DEV_APIKEY) && defined(FNTV_DEV_APISECRET)
  credentials.apiKey = Trim(winrt::to_string(winrt::hstring(FNTV_DEV_APIKEY)));
  credentials.apiSecret = Trim(winrt::to_string(winrt::hstring(FNTV_DEV_APISECRET)));
  if (credentials.Valid())
    return credentials;
  why = "DEVHOOKS 编译期口令为空";
#endif
#endif

  // 1) 包内 Assets/authx.json（与 C# 版同级资产；ms-appx 读取）
  try
  {
    auto file = winrt::Windows::Storage::StorageFile::GetFileFromApplicationUriAsync(
                    winrt::Windows::Foundation::Uri(L"ms-appx:///Assets/authx.json"))
                    .get();
    text = winrt::to_string(
        winrt::Windows::Storage::FileIO::ReadTextAsync(file).get());
    std::string parseError;
    if (ParseCredentials(text, credentials, parseError))
      return credentials;
    why = parseError;
  }
  catch (...)
  {
    why = "包内 Assets/authx.json 读取失败";
  }

#ifdef DEVHOOKS
  // 维护者联调：LocalState\dev-authx.json。发行版不读这个文件 —— 它是一条免配凭据的入口，
  // 不该存在于分发构建里（与 App.cpp 的 dev 入口同一守卫）。
  LocalStateStorage storage;
  if (storage.ReadFile("dev-authx.json", text))
  {
    std::string parseError;
    if (ParseCredentials(text, credentials, parseError))
      return credentials;
    why = parseError;
  }
#endif

  if (error)
    *error = why.empty() ? "缺少 Assets/authx.json" : why;
  return AuthxCredentials{};
}

} // namespace ui::services
