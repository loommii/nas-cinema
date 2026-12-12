// SPDX-License-Identifier: AGPL-3.0-or-later
// 包内静态资源门面（读 PNG/字体等随包分发的资源）。
//
// 起因（t79 的两个缺口之一）：`logo.png` / `qr_hint.png` / `qr_logo.png` / `server_icon.png`
// 是包内资源，但契约里没有读取门面，屏幕只能用同尺寸文字/几何占位，逐像素比对必然过不了。
//
// 路径约定：
//   · 屏只认资源名：相对包根、用正斜杠，形如 `Assets/fn/logo.png`；
//   · 屏不拼安装路径（`InstalledLocation().Path() + "\\Assets\\..."` 是 App 层的事，屏看不到）；
//   · 实现侧统一走 `ms-appx:///Assets/fn/logo.png`（等价于 `Package.Current().InstalledLocation()` + 相对路径），
//     这样 PC 注册运行与主机部署运行解析到同一份包内文件。
//
// 线程与阻塞：同步接口，只用于包内小资源（图标/logo/插画，几十 KB）。
// 实现必须缓存（同一资源不重复解码/上传）；首次调用允许 ≤2 ms 的一次性成本，
// 但不得在这里做网络或大图解码（那是 IPosterLoader / IImageDecoder 的职责）。
#pragma once

#include "ui/contracts/UiTypes.h"

#include <memory>
#include <string>
#include <string_view>

namespace ui
{

class IBitmapFactory;

class IAssetLoader
{
public:
  virtual ~IAssetLoader() = default;

  // 读原始字节（字体、JSON 之类）。成功返回 true 并写满 out；失败返回 false 且不抛异常。
  virtual bool Read(std::string_view name, std::string& out) = 0;

  // 读图并上传纹理（PNG 等，内部解码 → IBitmapFactory::CreateFromBgra）。
  // 失败返回 nullptr（屏画占位）；不得抛异常。实现必须缓存同一 name 的结果。
  virtual std::shared_ptr<IBitmap> LoadBitmap(std::string_view name) = 0;
};

// 兼容用的空实现：给「还没接线」的 IUiServices 实现者当默认值。
// Read 恒 false、LoadBitmap 恒 nullptr —— 屏必须容忍并画占位（不崩、不空白报错）。
class NullAssetLoader final : public IAssetLoader
{
public:
  bool Read(std::string_view, std::string&) override { return false; }
  std::shared_ptr<IBitmap> LoadBitmap(std::string_view) override { return nullptr; }
};

// 由 services 成员实现（t94）；注入 IBitmapFactory 以便上传纹理
std::unique_ptr<IAssetLoader> CreateAssetLoader(IBitmapFactory& bitmaps);

} // namespace ui
