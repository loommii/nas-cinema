// SPDX-License-Identifier: AGPL-3.0-or-later
// IAssetLoader 的可测试实现（路径校验 + 缓存），见 ui/contracts/IAssetLoader.h。
//
// 读取与解码由调用方注入：
//   · UWP 生产路径：Package.InstalledLocation 读文件 + Windows.Graphics.Imaging（WIC）解 PNG；
//   · 桌面自测：从仓库 Assets 目录读 + 同一套 PNG 解码。
// 这样路径穿越防护、缓存、失败告警都能在 cl 自测里覆盖，不依赖 UWP 运行时。
#pragma once

#include "ui/contracts/IAssetLoader.h"
#include "ui/contracts/UiTypes.h"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace ui::services
{

class AssetLoaderImpl final : public ui::IAssetLoader
{
public:
  // 读文件：成功写 bytes；失败返回 false 并写 detail（含 hr/errno，供 WARN 一行）。
  using ReaderFn =
      std::function<bool(std::string const& name, std::string& bytes, std::string& detail)>;
  // 解 PNG：成功写 BGRA ImageBuffer；失败返回 false 并写 detail。
  using DecoderFn =
      std::function<bool(std::string const& bytes, ui::ImageBuffer& out, std::string& detail)>;
  // 失败告警（生产接 FnTv::Log；自测收集起来断言）。
  using WarnFn = std::function<void(std::string const&)>;

  AssetLoaderImpl(ui::IBitmapFactory& bitmaps, ReaderFn reader, DecoderFn decoder, WarnFn warn);

  bool Read(std::string_view name, std::string& out) override;
  std::shared_ptr<ui::IBitmap> LoadBitmap(std::string_view name) override;

  // 资源名校验（也暴露给自测）：空、绝对路径、盘符、含 '..' 段、反斜杠统一成 '/' 后
  // 出现空段等都拒绝。返回 false 即拒绝；NormalizeName 在 false 时返回空串。
  static bool IsSafeName(std::string_view name);
  static std::string NormalizeName(std::string_view name);

private:
  bool ReadChecked(std::string const& name, std::string& bytes, std::string& detail);
  void Warn(std::string const& line) const;

  ui::IBitmapFactory& m_bitmaps;
  ReaderFn m_reader;
  DecoderFn m_decoder;
  WarnFn m_warn;

  std::mutex m_mutex;
  // name → 位图（失败也缓存 nullptr，避免同一坏资源反复读盘/刷日志）。
  // 包内静态资源数量固定且很少（<20），因此不做容量淘汰。
  std::unordered_map<std::string, std::shared_ptr<ui::IBitmap>> m_bitmapCache;
};

} // namespace ui::services
