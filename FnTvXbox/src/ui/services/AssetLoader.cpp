// SPDX-License-Identifier: AGPL-3.0-or-later
// IAssetLoader 实现（路径校验/缓存/失败告警）。见 AssetLoader.h。

#include "ui/services/AssetLoader.h"

#include <utility>

namespace ui::services
{
namespace
{

bool HasPixels(ui::ImageBuffer const& image)
{
  return image.width > 0 && image.height > 0 && image.bgra && !image.bgra->empty();
}

std::string Printable(std::string_view text)
{
  std::string out;
  out.reserve(text.size());
  for (unsigned char c : text)
  {
    if (c >= 0x20 && c != 0x7F)
      out += static_cast<char>(c);
    else
      out += '?';
  }
  return out;
}

} // namespace

AssetLoaderImpl::AssetLoaderImpl(ui::IBitmapFactory& bitmaps, ReaderFn reader, DecoderFn decoder,
                                 WarnFn warn)
    : m_bitmaps(bitmaps),
      m_reader(std::move(reader)),
      m_decoder(std::move(decoder)),
      m_warn(std::move(warn))
{
}

std::string AssetLoaderImpl::NormalizeName(std::string_view name)
{
  if (name.empty() || name.size() > 260)
    return std::string();

  std::string normalized;
  normalized.reserve(name.size());
  for (char c : name)
  {
    if (c == '\0')
      return std::string();
    normalized += (c == '\\') ? '/' : c;
  }
  if (normalized.empty() || normalized.front() == '/')
    return std::string();

  size_t start = 0;
  while (start <= normalized.size())
  {
    const size_t slash = normalized.find('/', start);
    const std::string segment = normalized.substr(
        start, slash == std::string::npos ? std::string::npos : slash - start);
    if (segment.empty() || segment == "." || segment == "..")
      return std::string();
    // 盘符 / 备用数据流（Windows 会解释冒号）；结尾空格/点会被 Win32 折叠成同名文件。
    if (segment.find(':') != std::string::npos)
      return std::string();
    if (segment.back() == ' ' || segment.back() == '.')
      return std::string();
    if (slash == std::string::npos)
      break;
    start = slash + 1;
  }
  return normalized;
}

bool AssetLoaderImpl::IsSafeName(std::string_view name)
{
  return !NormalizeName(name).empty();
}

void AssetLoaderImpl::Warn(std::string const& line) const
{
  if (!m_warn)
    return;
  try
  {
    m_warn(line);
  }
  catch (...)
  {
  }
}

bool AssetLoaderImpl::ReadChecked(std::string const& name, std::string& bytes,
                                  std::string& detail)
{
  if (!m_reader)
  {
    detail = "no reader";
    return false;
  }
  try
  {
    return m_reader(name, bytes, detail);
  }
  catch (std::exception const& error)
  {
    detail = std::string("reader threw: ") + error.what();
    return false;
  }
  catch (...)
  {
    detail = "reader threw";
    return false;
  }
}

bool AssetLoaderImpl::Read(std::string_view name, std::string& out)
{
  out.clear();
  const std::string normalized = NormalizeName(name);
  if (normalized.empty())
  {
    Warn("WARN asset: 拒绝非法路径 name=" + Printable(name));
    return false;
  }
  std::string bytes;
  std::string detail;
  if (!ReadChecked(normalized, bytes, detail))
  {
    Warn("WARN asset: 读取失败 name=" + normalized + " detail=" + detail);
    return false;
  }
  out = std::move(bytes);
  return true;
}

std::shared_ptr<ui::IBitmap> AssetLoaderImpl::LoadBitmap(std::string_view name)
{
  const std::string normalized = NormalizeName(name);
  if (normalized.empty())
  {
    Warn("WARN asset: 拒绝非法路径 name=" + Printable(name));
    return nullptr;
  }

  {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_bitmapCache.find(normalized);
    if (it != m_bitmapCache.end())
      return it->second; // 失败结果也缓存（nullptr），不重复读盘/刷日志
  }

  auto cacheResult = [this, &normalized](std::shared_ptr<ui::IBitmap> bitmap) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto inserted = m_bitmapCache.emplace(normalized, bitmap);
    return inserted.second ? bitmap : inserted.first->second;
  };

  std::string bytes;
  std::string detail;
  if (!ReadChecked(normalized, bytes, detail))
  {
    Warn("WARN asset: 读取失败 name=" + normalized + " detail=" + detail);
    return cacheResult(nullptr);
  }

  ui::ImageBuffer image;
  if (!m_decoder)
  {
    Warn("WARN asset: 解码失败 name=" + normalized + " detail=no decoder");
    return cacheResult(nullptr);
  }
  try
  {
    if (!m_decoder(bytes, image, detail) || !HasPixels(image))
    {
      Warn("WARN asset: 解码失败 name=" + normalized + " detail=" + detail);
      return cacheResult(nullptr);
    }
  }
  catch (std::exception const& error)
  {
    Warn("WARN asset: 解码失败 name=" + normalized + " detail=" + error.what());
    return cacheResult(nullptr);
  }
  catch (...)
  {
    Warn("WARN asset: 解码失败 name=" + normalized + " detail=unknown");
    return cacheResult(nullptr);
  }

  std::shared_ptr<ui::IBitmap> bitmap;
  try
  {
    bitmap = m_bitmaps.CreateFromBgra(image);
  }
  catch (...)
  {
    bitmap = nullptr;
  }
  if (!bitmap)
  {
    Warn("WARN asset: 上传纹理失败 name=" + normalized);
    return cacheResult(nullptr);
  }
  return cacheResult(std::move(bitmap));
}

} // namespace ui::services
