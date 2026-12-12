// SPDX-License-Identifier: AGPL-3.0-or-later
// IAssetLoader 的 UWP 生产装配：Package.InstalledLocation 读文件 + WIC 解 PNG + FnTv::Log 告警。
// 见 ui/contracts/IAssetLoader.h 与 services/AssetLoader.h。

#include "Log.h"
#include "ui/services/AssetLoader.h"
#include "ui/services/PngDecode.h"

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>

#include <windows.h>

#include <cstdio>
#include <exception>
#include <string>
#include <utility>

namespace ui::services
{
namespace
{

std::wstring PackageRoot()
{
  try
  {
    return winrt::Windows::ApplicationModel::Package::Current().InstalledLocation().Path().c_str();
  }
  catch (...)
  {
    return std::wstring();
  }
}

bool ReadPackageFile(std::string const& name, std::string& bytes, std::string& detail)
{
  const std::wstring root = PackageRoot();
  if (root.empty())
  {
    detail = "Package.InstalledLocation 不可用";
    return false;
  }

  std::wstring relative;
  try
  {
    relative = winrt::to_hstring(name).c_str();
  }
  catch (...)
  {
    detail = "资源名转宽字符失败";
    return false;
  }
  for (auto& c : relative)
  {
    if (c == L'/')
      c = L'\\';
  }

  const std::wstring fullPath = root + L"\\" + relative;
  CREATEFILE2_EXTENDED_PARAMETERS extended = {};
  extended.dwSize = sizeof(extended);
  HANDLE handle = CreateFile2(fullPath.c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING,
                              &extended);
  if (handle == INVALID_HANDLE_VALUE)
  {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "hr=0x%08X", static_cast<unsigned>(GetLastError()));
    detail = buffer;
    return false;
  }

  LARGE_INTEGER size = {};
  if (!GetFileSizeEx(handle, &size) || size.QuadPart < 0 || size.QuadPart > 16 * 1024 * 1024)
  {
    CloseHandle(handle);
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "hr=0x%08X", static_cast<unsigned>(GetLastError()));
    detail = std::string("bad size ") + buffer;
    return false;
  }

  bytes.resize(static_cast<size_t>(size.QuadPart));
  size_t offset = 0;
  while (offset < bytes.size())
  {
    DWORD read = 0;
    const DWORD want = static_cast<DWORD>(
        bytes.size() - offset > 0x100000 ? 0x100000 : bytes.size() - offset);
    if (!ReadFile(handle, bytes.data() + offset, want, &read, nullptr) || read == 0)
    {
      CloseHandle(handle);
      char buffer[64];
      std::snprintf(buffer, sizeof(buffer), "hr=0x%08X", static_cast<unsigned>(GetLastError()));
      detail = std::string("read failed ") + buffer;
      bytes.clear();
      return false;
    }
    offset += read;
  }
  CloseHandle(handle);
  return true;
}

void WarnAsset(std::string const& line)
{
  FnTv::Log("%s", line.c_str());
}

} // namespace
} // namespace ui::services

namespace ui
{

std::unique_ptr<IAssetLoader> CreateAssetLoader(IBitmapFactory& bitmaps)
{
  return std::make_unique<services::AssetLoaderImpl>(bitmaps, services::ReadPackageFile,
                                                     services::DecodePngToImage,
                                                     services::WarnAsset);
}

} // namespace ui
