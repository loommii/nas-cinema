// SPDX-License-Identifier: AGPL-3.0-or-later
// 服务层契约。
//
// 目的：让「服务层」「绘制后端」「UI 框架」三路各自独立编译 ——
//   · 服务层只实现这里的接口（HTTP/JSON/存储/图片/QR/发现）；
//   · 框架只依赖这些抽象 + IInputSource + IDrawContext；
//   · 谁都不 include 别人的实现头。
// 线程约定：所有 *Async 的回调都在工作线程触发；调用方（UI）必须把结果投回 UI 线程
// （framework 的消息队列），不得在回调里直接摸 UI 状态。
#pragma once

#include "ui/contracts/IAssetLoader.h"
#include "ui/contracts/IPosterLoader.h"
#include "ui/contracts/UiTypes.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ui
{

// ---------------- HTTP ----------------
struct HttpRequest
{
  std::string method = "GET";
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  int timeoutMs = 15000;
};

struct HttpResponse
{
  bool transportOk = false;  // false = 网络/HTTP 层失败（非业务错误）
  int status = 0;
  std::string body;
  std::string error;         // transportOk=false 时的原因（日志用）
};

class IHttpClient
{
public:
  virtual ~IHttpClient() = default;

  // 返回请求 id（>0）；Cancel 可撤销。回调在工作线程。
  //
  // 【线程模型契约】每次 SendAsync 在一条独立的传输线程上执行，回调也在那条线程上；
  // 传输层不持有共享回调线程，也不占固定大小的线程池。在回调里链式再发请求的实现
  // （首页 mediadb→play/list、扫码 config→generate、语言表 iso6392→iso6391 都是）依赖这一点：
  // 将来若换成固定线程池或单回调线程，这类链式调用会互相等待直至死锁。
  using Callback = std::function<void(HttpResponse&&)>;
  virtual uint64_t SendAsync(HttpRequest const& req, Callback cb) = 0;
  virtual void Cancel(uint64_t id) = 0;
};

// ---------------- JSON ----------------
// 只读 DOM：服务层解析、UI 层只读。避免把 nlohmann 之类拉进接口。
class IJsonValue
{
public:
  virtual ~IJsonValue() = default;

  virtual bool IsNull() const = 0;
  virtual bool IsArray() const = 0;
  virtual bool IsObject() const = 0;
  virtual bool IsBool() const = 0;

  virtual size_t Size() const = 0;               // array/object 元素数
  virtual IJsonValue const& At(size_t i) const = 0;
  virtual IJsonValue const* Find(std::string_view key) const = 0; // 不存在返回 nullptr

  virtual std::string const& AsString() const = 0;
  virtual double AsNumber() const = 0;
  virtual bool AsBool() const = 0;
};

class IJsonReader
{
public:
  virtual ~IJsonReader() = default;
  // 失败返回 nullptr（调用方按「协议错误」处理，不要当网络错误）
  virtual std::shared_ptr<IJsonValue> Parse(std::string_view text) = 0;
};

// ---------------- 存储 ----------------
class IStorage
{
public:
  virtual ~IStorage() = default;

  // 键值（对齐 C# 版 LocalSettings 的用途：session/账号/服务器/搜索历史/最近设置）
  virtual bool GetString(std::string_view key, std::string& out) const = 0;
  virtual void SetString(std::string_view key, std::string const& value) = 0;
  virtual void Remove(std::string_view key) = 0;

  // LocalState 文件（dev-loglevel.txt 之类仍由 App 负责，这里只给业务用）
  virtual bool ReadFile(std::string_view name, std::string& out) const = 0;
  virtual bool WriteFile(std::string_view name, std::string const& data) = 0;
  // 二进制写（外挂字幕下载：SRT/ASS 可能是 GBK 等非 UTF-8，且要保留原始字节）。
  // 默认实现退回 WriteFile（自测桩不实现也能编过）；UWP 实现按字节落盘。
  virtual bool WriteFileBinary(std::string_view name, std::vector<uint8_t> const& data)
  {
    return WriteFile(name, std::string(data.begin(), data.end()));
  }
  // LocalState 目录的绝对路径（末尾不带分隔符）。外挂字幕落盘后要把绝对路径交给
  // 播放层（`IPlaybackBridge::LoadSubtitleFile` 只认绝对路径，不认 URI）。
  // 默认返回空：自测桩不实现也能编过，调用方必须容忍空串（此时放弃加载并提示）。
  virtual std::string LocalFolderPath() const { return std::string(); }
};

// ---------------- 图片 ----------------
class IImageDecoder
{
public:
  virtual ~IImageDecoder() = default;

  // 解码为 BGRA 字节 + 尺寸（WebP 走 libavcodec 的 ff_webp_decoder）；
  // 纹理由 backend 的 IBitmapFactory 上传，services 不碰 GPU。
  // encoding 用 shared_ptr<const string> 持有：异步解码期间源字节必须存活（避免悬垂）。
  // 在工作线程执行；maxWidth/maxHeight 为 0 表示原尺寸。
  using Callback = std::function<void(ImageBuffer const&)>;
  virtual void DecodeAsync(std::shared_ptr<const std::string> encoded,
                           int maxWidth,
                           int maxHeight,
                           Callback cb) = 0;
};

// ---------------- QR ----------------
class IQrEncoder
{
public:
  virtual ~IQrEncoder() = default;
  // 同步产出模块矩阵（不含 quiet zone）；绘制层按 modules[] 画方块
  virtual QrMatrix Encode(std::string_view text) = 0;
};

// ---------------- 局域网服务器发现 ----------------
struct DiscoveredServer
{
  std::string name;
  std::string host;   // 不含 scheme
  uint16_t port = 0;
};

class IServerDiscovery
{
public:
  virtual ~IServerDiscovery() = default;
  // mDNS `_trim_media._tcp.local`（issue #133）：官方 APK 用 NsdManager.discoverServices，
  // 但 UWP 的 DnssdServiceWatcher 官方标注不支持，这里自建 UDP 报文，工作线程回调。
  using Callback = std::function<void(std::vector<DiscoveredServer>)>;
  virtual void DiscoverAsync(int timeoutMs, Callback cb) = 0;
  // 追加（additive）：页面离开时立即停掉正在进行的扫描（关 socket，取消后不再回调）。
  // 每轮扫描使用独立取消状态，取消后再次 DiscoverAsync 不会复活旧扫描；默认空实现，旧实现/mock 不需要改。
  virtual void Cancel() {}
};

// ---------------- 聚合入口 ----------------
// 由 services 成员实现（原语层）；屏幕层不要直接用这些原语，用 IVodApi / ISession 等门面（见 IVodApi.h）。
class IUiServices
{
public:
  virtual ~IUiServices() = default;

  virtual IHttpClient& Http() = 0;
  virtual IJsonReader& Json() = 0;
  virtual IStorage& Storage() = 0;
  virtual IImageDecoder& Images() = 0;
  virtual IQrEncoder& Qr() = 0;
  virtual IServerDiscovery& Discovery() = 0;
  // 纹理工厂由 backend 实现并注入（services 不实现它）：services 只产出 ImageBuffer/QrMatrix
  virtual IBitmapFactory& Bitmaps() = 0;
  // t84 追加：海报门面（URL → 取字节/解码/上传/缓存）。默认空实现只为兼容旧 mock；
  // 生产实现（services）必须覆盖，否则屏幕层拿不到任何海报。
  virtual IPosterLoader& Posters()
  {
    static NullPosterLoader kNull;
    return kNull;
  }

  // t93 追加：包内静态资源门面（logo/qr_hint/qr_logo/server_icon、字体等）。
  // 屏只认资源名（`Assets/fn/logo.png`），不许自己拼安装路径（见 IAssetLoader.h）。
  // 默认空实现：Read 恒 false、LoadBitmap 恒 nullptr —— 屏幕必须容忍并画占位。
  virtual IAssetLoader& Assets()
  {
    static NullAssetLoader kNull;
    return kNull;
  }

  // 应用版本（四段式，如 "1.1.1.0"）。来源是包清单 Identity/@Version，不是编译期常量 ——
  // 版本号只有一个来源（见 `.claude/rules/conventions.md`「版本约定」）。默认空串：屏幕自己决定怎么显示缺失。
  virtual std::string AppVersion() { return {}; }
};

// 工厂声明（各自实现文件提供；框架只 include 本头，不 include 实现）
std::unique_ptr<IUiServices> CreateUiServices(IBitmapFactory& bitmaps);

} // namespace ui
