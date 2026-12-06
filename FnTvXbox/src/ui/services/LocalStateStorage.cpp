// SPDX-License-Identifier: AGPL-3.0-or-later
// UWP IStorage 实现。见 LocalStateStorage.h。

#include "ui/services/LocalStateStorage.h"
#include "ui/services/UwpFactories.h"

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>

#include <exception>

namespace ui::services
{
namespace
{

winrt::Windows::Foundation::Collections::IPropertySet Settings()
{
  return winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values();
}

winrt::hstring H(std::string_view text)
{
  return winrt::to_hstring(text);
}

} // namespace

LocalStateStorage::LocalStateStorage() = default;

bool LocalStateStorage::GetString(std::string_view key, std::string& out) const
{
  try
  {
    auto values = Settings();
    auto raw = values.TryLookup(H(key));
    if (!raw)
      return false;
    auto value = raw.try_as<winrt::Windows::Foundation::IPropertyValue>();
    if (!value || value.Type() != winrt::Windows::Foundation::PropertyType::String)
      return false;
    out = winrt::to_string(value.GetString());
    return true;
  }
  catch (...)
  {
    return false;
  }
}

void LocalStateStorage::SetString(std::string_view key, std::string const& value)
{
  try
  {
    Settings().Insert(H(key), winrt::box_value(H(value)));
  }
  catch (...)
  {
  }
}

void LocalStateStorage::Remove(std::string_view key)
{
  try
  {
    Settings().Remove(H(key));
  }
  catch (...)
  {
  }
}

bool LocalStateStorage::ReadFile(std::string_view name, std::string& out) const
{
  try
  {
    auto item = winrt::Windows::Storage::ApplicationData::Current().LocalFolder().TryGetItemAsync(
        H(name)).get();
    auto file = item.try_as<winrt::Windows::Storage::StorageFile>();
    if (!file)
      return false;
    out = winrt::to_string(winrt::Windows::Storage::FileIO::ReadTextAsync(file).get());
    return true;
  }
  catch (...)
  {
    return false;
  }
}

bool LocalStateStorage::WriteFile(std::string_view name, std::string const& data)
{
  try
  {
    auto file = winrt::Windows::Storage::ApplicationData::Current().LocalFolder().CreateFileAsync(
        H(name), winrt::Windows::Storage::CreationCollisionOption::ReplaceExisting).get();
    winrt::Windows::Storage::FileIO::WriteTextAsync(file, H(data)).get();
    return true;
  }
  catch (...)
  {
    return false;
  }
}

bool LocalStateStorage::WriteFileBinary(std::string_view name, std::vector<uint8_t> const& data)
{
  try
  {
    auto file = winrt::Windows::Storage::ApplicationData::Current().LocalFolder().CreateFileAsync(
        H(name), winrt::Windows::Storage::CreationCollisionOption::ReplaceExisting).get();
    // WriteBytesAsync 吃 array_view<uint8_t>：直接引用调用方的缓冲，不拷贝。
    winrt::Windows::Storage::FileIO::WriteBytesAsync(
        file, winrt::array_view<uint8_t const>(data.data(),
                                               data.data() + data.size())).get();
    return true;
  }
  catch (...)
  {
    return false;
  }
}

std::string LocalStateStorage::LocalFolderPath() const
{
  try
  {
    return winrt::to_string(
        winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path());
  }
  catch (...)
  {
    return std::string();
  }
}

} // namespace ui::services

namespace ui::services
{

std::unique_ptr<ui::IStorage> CreateLocalStateStorage()
{
  return std::make_unique<LocalStateStorage>();
}

} // namespace ui::services