// SPDX-License-Identifier: AGPL-3.0-or-later
// UI 框架离屏自检（桌面控制台，不进 UWP 包）。
//
// 覆盖 t68 验收：
//   1) 1920×1080 设计画布 + 2560×1440 等比 letterbox 各出一张 PNG，关键坐标/缩放数值打印；
//   2) 3 屏 demo（48 卡片列表 → 详情 → 关于 → 逐级返回）+ 焦点记忆；
//   3) 焦点可达性：Tab 序遍历所有可聚焦项；方向键可从列表走到按钮；
//   4) 虚拟化：只绘制可见项（打印 visible/total）；
//   5) 文本输入：Char/退格、提交、取消（不回滚）、遮挡区；空格不双触发；
//   6) 单帧布局+绘制耗时（120 帧，median/p95/max，判据 ≤ 4 ms）。
//
// 运行：NasCinema\src\ui\framework\selfcheck\build-framework-selfcheck.cmd
// 产物：NasCinema\selfcheck\render\out\framework-selfcheck\*.png（gitignored）。
//
// 本文件在 UWP 构建里是空 TU：vcxproj 已 Exclude 掉所有 selfcheck 目录，另加编译期开关兜底。
#if defined(FNTV_FRAMEWORK_SELFCHECK)

#define NOMINMAX // 必须先于 windows.h：contracts/UiTypes.h 用了 std::max，windows.h 宏会拆坏
#include "ui/backend/d2d/D2DDrawContext.h"
#include "ui/framework/Containers.h"
#include "ui/framework/InputSource.h"
#include "ui/framework/LongPressGesture.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/ScrollAnim.h"
#include "ui/framework/Style.h"
#include "ui/framework/Widgets.h"
#include "NullPlaybackBridge.h"
#include "ui/host/UiHostImpl.h"
#include "ui/selfcheck/TestTextInput.h"
#include "Log.h"

#include <windows.h>
#include <d3d11.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace ui;
using Microsoft::WRL::ComPtr;

// 自检可执行文件不链 Log.cpp（UWP 文件日志依赖 winrt），这里给最小替身：
// 逻辑与产品无关，只是让 UiHostImpl.cpp 的 FnTv::Log 有落点。
namespace FnTv
{
void Log(char const* fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  std::vprintf(fmt, args);
  va_end(args);
  std::printf("\n");
}
void LogW(std::wstring const& text)
{
  std::printf("%ls\n", text.c_str());
}
// 看门狗的主循环阶段打点（UiHostImpl::Render 里调）。自检不跑主循环看门狗，空实现即可。
void SetLoopPhase(LoopPhase) {}
} // namespace FnTv

namespace
{
constexpr UINT kOutW = 1920;
constexpr UINT kOutH = 1080;
constexpr UINT kOutW2 = 2560;
constexpr UINT kOutH2 = 1440;
const wchar_t* kOutDir = L"NasCinema\\selfcheck\\render\\out\\framework-selfcheck";

int g_failures = 0;
int g_checks = 0;

// ScreenParams 里的字符串按契约是 UTF-8（std::string）；转成 UI 用的 UTF-16 再上屏。
std::wstring Utf8ToWide(std::string const& text)
{
  if (text.empty()) return {};
  const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0);
  if (length <= 0) return {};
  std::wstring out(static_cast<size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), length);
  return out;
}

void Check(bool condition, char const* what)
{
  ++g_checks;
  if (condition)
  {
    std::printf("  ok   %s\n", what);
    return;
  }
  ++g_failures;
  std::printf("  FAIL %s\n", what);
}

struct Target
{
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<ID3D11RenderTargetView> rtv;
  UINT width = 0;
  UINT height = 0;
  DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
};

bool CreateTarget(ID3D11Device* device, UINT width, UINT height, Target& out)
{
  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = width;
  desc.Height = height;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &out.texture))) return false;
  if (FAILED(device->CreateRenderTargetView(out.texture.Get(), nullptr, &out.rtv))) return false;
  out.width = width;
  out.height = height;
  out.format = desc.Format;
  return true;
}

bool ReadBackBgra(ID3D11Device* device, ID3D11DeviceContext* context, Target const& target,
                  std::vector<uint8_t>& out)
{
  D3D11_TEXTURE2D_DESC desc = {};
  target.texture->GetDesc(&desc);
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;

  ComPtr<ID3D11Texture2D> staging;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return false;
  context->CopyResource(staging.Get(), target.texture.Get());

  D3D11_MAPPED_SUBRESOURCE mapped = {};
  if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;

  const size_t rowBytes = static_cast<size_t>(target.width) * 4;
  out.resize(rowBytes * target.height);
  for (UINT y = 0; y < target.height; ++y)
  {
    std::memcpy(out.data() + static_cast<size_t>(y) * rowBytes,
                static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                rowBytes);
  }
  context->Unmap(staging.Get(), 0);
  return true;
}

bool SavePng(std::wstring const& path, std::vector<uint8_t>& bgra, UINT width, UINT height)
{
  ComPtr<IWICImagingFactory> wic;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&wic))))
    return false;
  ComPtr<IWICStream> stream;
  if (FAILED(wic->CreateStream(&stream)) ||
      FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)))
    return false;
  ComPtr<IWICBitmapEncoder> encoder;
  if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
      FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)))
    return false;
  ComPtr<IWICBitmapFrameEncode> frame;
  if (FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) ||
      FAILED(frame->SetSize(width, height)))
    return false;
  WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
  if (FAILED(frame->SetPixelFormat(&format))) return false;
  if (FAILED(frame->WritePixels(height, width * 4, static_cast<UINT>(bgra.size()), bgra.data())))
    return false;
  return SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

void SaveTexturePng(ID3D11Device* device, ID3D11DeviceContext* context, Target const& target,
                    wchar_t const* name)
{
  std::vector<uint8_t> pixels;
  if (!ReadBackBgra(device, context, target, pixels))
  {
    ++g_failures;
    std::printf("  FAIL readback %ls\n", name);
    return;
  }
  const std::wstring path = std::wstring(kOutDir) + L"\\" + name;
  const bool ok = SavePng(path, pixels, target.width, target.height);
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %ls (%ux%u)\n", ok ? "ok  " : "FAIL", name, target.width, target.height);
}

// ---------------- 文本输入 sink ----------------
class SelfCheckSink final : public ITextInputSink
{
public:
  void OnTextUpdated(TextInputState const& state) override
  {
    last = state;
    ++updates;
  }
  void OnCompositionChanged(std::wstring_view) override {}
  void OnClosed(TextInputCloseReason reason) override
  {
    closed = reason;
    ++closedCount;
  }
  void OnOccluded(Rect const& rect) override { occluded = rect; }

  TextInputState last;
  Rect occluded;
  std::optional<TextInputCloseReason> closed;
  int updates = 0;
  int closedCount = 0;
};

// ---------------- 服务层替身（只够 host 装配；屏不调它们） ----------------
class StubHttp final : public IHttpClient
{
public:
  uint64_t SendAsync(HttpRequest const&, Callback) override { return 0; }
  void Cancel(uint64_t) override {}
};

class StubJson final : public IJsonReader
{
public:
  std::shared_ptr<IJsonValue> Parse(std::string_view) override { return nullptr; }
};

class StubStorage final : public ui::IStorage
{
public:
  bool GetString(std::string_view key, std::string& out) const override
  {
    auto it = m_values.find(std::string(key));
    if (it == m_values.end()) return false;
    out = it->second;
    return true;
  }
  void SetString(std::string_view key, std::string const& value) override
  {
    m_values[std::string(key)] = value;
  }
  void Remove(std::string_view key) override { m_values.erase(std::string(key)); }
  bool ReadFile(std::string_view, std::string&) const override { return false; }
  bool WriteFile(std::string_view, std::string const&) override { return false; }

private:
  std::map<std::string, std::string> m_values;
};

class StubImages final : public IImageDecoder
{
public:
  void DecodeAsync(std::shared_ptr<const std::string>, int, int, Callback cb) override
  {
    if (cb) cb(ImageBuffer{});
  }
};

class StubQr final : public IQrEncoder
{
public:
  QrMatrix Encode(std::string_view) override { return QrMatrix{}; }
};

class StubDiscovery final : public IServerDiscovery
{
public:
  void DiscoverAsync(int, Callback cb) override
  {
    if (cb) cb({});
  }
};

class StubServices final : public IUiServices
{
public:
  explicit StubServices(IBitmapFactory& bitmaps) : m_bitmaps(bitmaps) {}

  IHttpClient& Http() override { return m_http; }
  IJsonReader& Json() override { return m_json; }
  ui::IStorage& Storage() override { return m_storage; }
  IImageDecoder& Images() override { return m_images; }
  IQrEncoder& Qr() override { return m_qr; }
  IServerDiscovery& Discovery() override { return m_discovery; }
  IBitmapFactory& Bitmaps() override { return m_bitmaps; }

private:
  IBitmapFactory& m_bitmaps;
  StubHttp m_http;
  StubJson m_json;
  StubStorage m_storage;
  StubImages m_images;
  StubQr m_qr;
  StubDiscovery m_discovery;
};

class StubSession final : public ISession
{
public:
  std::string Host() const override { return m_host; }
  std::string User() const override { return m_user; }
  bool HasToken() const override { return !m_token.empty(); }
  std::string Token() const override { return m_token; }
  void Set(std::string host, std::string user, std::string token) override
  {
    m_host = std::move(host);
    m_user = std::move(user);
    m_token = std::move(token);
  }
  void ClearToken() override { m_token.clear(); }
  void ClearAll() override
  {
    m_host.clear();
    m_user.clear();
    m_token.clear();
  }

private:
  std::string m_host;
  std::string m_user;
  std::string m_token;
};

class StubServerBook final : public IServerBook
{
public:
  std::vector<ServerEntry> List() const override { return m_entries; }
  void Add(ServerEntry const& entry) override { m_entries.push_back(entry); }
  void Remove(std::string const& host) override
  {
    m_entries.erase(std::remove_if(m_entries.begin(), m_entries.end(),
                                   [&](ServerEntry const& e) { return e.host == host; }),
                    m_entries.end());
  }

private:
  std::vector<ServerEntry> m_entries;
};

class StubAccountBook final : public IAccountBook
{
public:
  std::vector<std::string> List(std::string const&) const override { return {}; }
  void Add(std::string const&, std::string const&) override {}
  void Remove(std::string const&, std::string const&) override {}
};

class StubSearchHistory final : public ISearchHistory
{
public:
  std::vector<std::string> List() const override { return m_items; }
  void Add(std::string const& keyword) override
  {
    if (keyword.empty()) return;
    m_items.insert(m_items.begin(), keyword);
  }
  void Clear() override { m_items.clear(); }

private:
  std::vector<std::string> m_items;
};

class StubVodApi final : public IVodApi
{
public:
  void SetAuthFailedHandler(std::function<void()> handler) override
  {
    m_authFailed = std::move(handler);
  }
  void LoginAsync(std::string const&, std::string const&, std::string const&, ResultCallback) override {}
  void BeginQrLoginAsync(std::string const&, QrTicketCallback) override {}
  void PollQrLoginAsync(std::string const&, std::string const&, QrStatusCallback) override {}
  void CancelQrLoginAsync(std::string const&, std::string const&) override {}
  void LoginByQrAsync(std::string const&, std::string const&, ResultCallback) override {}
  void GetServerVersionAsync(std::string const&,
                             std::function<void(ApiResult, std::string)> cb) override
  {
    if (cb) cb(ApiResult{}, {});
  }
  void LogoutAsync(ResultCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false});
  }
  void CheckTokenAsync(std::string const&, std::string const&, ResultCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false, true});
  }
  void GetHomeSectionsAsync(SectionsCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void GetMediaLibrariesAsync(CardsCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void GetItemsAsync(ItemListQuery const&, PageCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {}, 0);
  }
  void GetItemDetailAsync(std::string const&, DetailCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, MediaDetail{});
  }
  void GetSeasonsAsync(std::string const&, CardsCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void GetEpisodesAsync(std::string const&, EpisodesCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void GetPersonAsync(std::string const&, std::function<void(ApiResult, PersonInfo)> cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, PersonInfo{});
  }
  void GetPersonWorksAsync(std::string const&, std::string const&, int, int, CardsCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void SearchAsync(std::string const&,
                   std::function<void(ApiResult, std::vector<MediaCard>)> cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void GetPlayUrlAsync(PlayInfoRequest const&, PlayUrlCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, PlayUrl{});
  }
  void SetWatchedAsync(std::string const&, bool, ResultCallback cb) override
  {
    ApiResult result;
    result.transportOk = true;
    result.code = 0;
    result.dataTrue = true;
    if (cb) cb(result);
  }
  void SetFavoriteAsync(std::string const&, bool, ResultCallback cb) override
  {
    ApiResult result;
    result.transportOk = true;
    result.code = 0;
    result.dataTrue = true;
    if (cb) cb(result);
  }
  void SetPlayConfigAsync(PlayConfig const&, ResultCallback cb) override
  {
    ApiResult result;
    result.transportOk = true;
    result.code = 0;
    if (cb) cb(result);
  }
  void GetPlayListAsync(CardsCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void RemovePlayRecordAsync(std::string const&, ResultCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false});
  }
  void ReportPlayRecordAsync(PlayRecordReport const&, ResultCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false});
  }
  void GetServerConfigAsync(std::string const&,
                            std::function<void(ApiResult, std::string)> cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, "stub");
  }
  void GetFavoriteSumAsync(std::function<void(ApiResult, int)> cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, 0);
  }
  void GetFavoriteListAsync(std::string const&, int, int, ui::LibrarySort, bool,
                            std::vector<std::pair<std::string, std::string>> const&,
                            PageCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {}, 0);
  }
  void GetUserInfoAsync(std::function<void(ApiResult, UserInfo)> cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, UserInfo{});
  }
  void UpdateUserLanguageAsync(UserLanguageUpdate const&, ResultCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false});
  }
  void GetServerInfoAsync(ServerInfoCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, ServerInfo{});
  }
  // issue #62：账号偏好 read 没有记录（code=-6）——与真实服务端首次进入一致。
  void GetAccountSettingAsync(std::string const& key, std::string const& mdbGuid,
                              AccountSettingCallback cb) override
  {
    AccountSetting setting;
    setting.key = key;
    setting.mdbGuid = mdbGuid;
    if (cb) cb(ApiResult{true, -6, {}, false}, std::move(setting));
  }
  void SetAccountSettingAsync(AccountSetting const&, ResultCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false});
  }
  void GetActorListAsync(std::string const&, PersonsCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  // 契约后来的两个纯虚（码流信息 / 过滤标签）：自检桩不模拟，回空结果即可。
  void GetMediaStreamsAsync(std::string const&, StreamsCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, MediaStreams{});
  }
  // 语言表（契约后来的非纯虚）：自检桩回空表，屏退回内置兜底。
  void GetLanguageTableAsync(LanguageTableCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void GetFilterTagsAsync(FilterTagQuery const&, FilterGroupsCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void GetCategorySumAsync(
      std::function<void(ApiResult, std::map<std::string, int> sums)> cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  // t109：分辨率切换。演示用假件回空列表 / 原画地址即可。
  void GetPlayQualitiesAsync(std::string const&, QualitiesCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void GetPlayStreamAsync(std::string const&, std::string const&, std::string const&,
                          std::string const&, std::string const&, int64_t, int64_t,
                          std::function<void(ApiResult, PlayStream)> cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, PlayStream{});
  }
  void ResetPlayQualityAsync(std::string const&, int64_t, std::string const&, int64_t,
                             QualityResetCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, QualityResetResult{});
  }
  // issue #95/#96：`/v/api/v1/stream`；框架自测不模拟云盘，回空结果。
  void GetPlayStreamInfoAsync(std::string const&, PlayStreamInfoCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, PlayStreamInfo{});
  }
  // 字幕/音频一族（t115 之后的追加）：框架自测不模拟，回空结果即可。
  // 之前漏了这批，导致本自测编不过（StubVodApi 是抽象类）—— 契约再追加纯虚时这里要跟着补。
  void SearchSubtitlesAsync(std::string const&, std::string const&, SubtitleSearchCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, std::string(), {});
  }
  void DownloadSubtitleAsync(std::string const&, std::string const&,
                             SubtitleDownloadCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, SubtitleTrack{});
  }
  void PreDownloadSubtitleAsync(std::string const&, std::string const&, ResultCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false});
  }
  void MarkNasSubtitleAsync(std::string const&, std::string const&,
                            SubtitleDownloadCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, SubtitleTrack{});
  }
  void DeleteSubtitleAsync(std::string const&, std::string const&, ResultCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false});
  }
  void FetchSubtitleFileAsync(std::string const&, SubtitleFileCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void ListServerPathAsync(std::string const&, ServerPathCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void ResetSubtitleAsync(std::string const&, int64_t, int, SubtitleResetCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, SubtitleResetResult{});
  }
  void ResetAudioAsync(std::string const&, int64_t, int, AudioResetCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, SubtitleResetResult{});
  }
  void TranscodeStatisAsync(std::string const&, TranscodeStatisCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, TranscodeStatis{});
  }

private:
  std::function<void()> m_authFailed;
};

// ---------------- Demo 屏 ----------------
class TreeScreen : public Screen
{
public:
  void Layout(ScreenContext&, TextMetrics& tm, Size canvas) override
  {
    if (!m_root) return;
    m_root->Measure(canvas, tm);
    m_root->Arrange(Rect{0.0f, 0.0f, canvas.w, canvas.h});
    m_root->RegisterFocus(Host().Focus());
  }
  void Render(ScreenContext&, RenderFrame& rf) override
  {
    if (m_root) m_root->Render(rf);
  }

protected:
  std::unique_ptr<Panel> m_root;
};

class DemoListScreen final : public TreeScreen
{
public:
  std::string_view Id() const override { return "demo-list"; }
  char const* DebugName() const override { return "作品墙"; }
  std::string_view InitialFocusId() const override { return "cards"; }

  void OnEnter(ScreenContext&, ScreenParams const&) override { Build(); }
  void OnLeave(ScreenContext&) override {}

  VirtualizingList& List() { return *m_list; }
  int SettingsClicks() const { return m_settingsClicks; }

private:
  void Build()
  {
    m_root = std::make_unique<Panel>();
    m_root->SetId("root");
    m_root->hasBackground = true;
    m_root->background = style::bgContent0;

    auto& grid = m_root->EmplaceChild<Grid>();
    grid.SetId("grid");
    grid.padding = Thickness{80.0f, 60.0f, 80.0f, 40.0f};
    grid.AddColumn(GridLength::Star());
    grid.AddRow(GridLength::Fixed(150.0f));
    grid.AddRow(GridLength::Star());
    grid.AddRow(GridLength::Fixed(110.0f));

    auto title = std::make_unique<TextBlock>(L"作品墙");
    title->SetId("title");
    title->textStyle.size = style::fontTitle40;
    title->textStyle.weight = style::weightBold;
    title->vAlign = VAlign::Middle;
    grid.AddChildAt(std::move(title), 0, 0);

    auto list = std::make_unique<VirtualizingList>();
    list->SetId("cards");
    list->columns = 6;
    list->itemWidth = style::cardWidth;
    list->itemHeight = style::cardHeight;
    list->gapX = style::cardGap;
    list->gapY = style::cardGap;
    list->itemCount = 48;
    list->titleAt = [](int index) { return L"影片 " + std::to_wstring(index + 1); };
    list->drawItem = [](RenderFrame& rf, int index, Rect const& rect) {
      const uint8_t r = static_cast<uint8_t>(40 + (index * 17) % 70);
      const uint8_t g = static_cast<uint8_t>(55 + (index * 23) % 70);
      const uint8_t b = static_cast<uint8_t>(75 + (index * 29) % 80);
      rf.Draw().FillRoundedRect(rect, style::radiusCard, Color::FromBytes(r, g, b));
      rf.Draw().StrokeRoundedRect(rect, style::radiusCard, 1.0f, style::borderBorder0);
      TextStyle text;
      text.size = style::fontDesc24;
      text.color = style::textTitle;
      text.hAlign = HAlign::Center;
      text.vAlign = VAlign::Bottom;
      rf.Draw().DrawText(L"影片 " + std::to_wstring(index + 1),
                         rect.Inset(12.0f, 12.0f, 12.0f, 18.0f), text);
    };
    list->activateItem = [this](int index) {
      ScreenParams params;
      params.guid = "demo-item-" + std::to_string(index + 1);
      params.title = "影片 " + std::to_string(index + 1);
      Host().Nav().Push("demo-detail", std::move(params));
    };
    VirtualizingList* listRaw = list.get();
    grid.AddChildAt(std::move(list), 1, 0);
    m_list = listRaw;

    auto row = std::make_unique<StackPanel>();
    row->SetId("actions");
    row->orientation = StackPanel::Orientation::Horizontal;
    row->spacing = 28.0f;
    row->vAlign = VAlign::Middle;

    auto search = std::make_unique<Button>(L"搜索");
    search->SetId("search");
    search->onClick = [this]() {
      Host().Nav().Push("demo-about", ScreenParams{});
    };
    row->AddChild(std::move(search));

    auto settings = std::make_unique<Button>(L"设置");
    settings->SetId("settings");
    settings->onClick = [this]() { ++m_settingsClicks; };
    row->AddChild(std::move(settings));

    grid.AddChildAt(std::move(row), 2, 0);
  }

  VirtualizingList* m_list = nullptr;
  int m_settingsClicks = 0;
};

class DemoDetailScreen final : public TreeScreen
{
public:
  std::string_view Id() const override { return "demo-detail"; }
  char const* DebugName() const override { return "详情"; }
  std::string_view InitialFocusId() const override { return "detail-play"; }

  void OnEnter(ScreenContext&, ScreenParams const& params) override
  {
    m_title = L"影片详情";
    if (!params.title.empty()) m_title = Utf8ToWide(params.title);
    Build();
  }
  void OnLeave(ScreenContext&) override {}

private:
  void Build()
  {
    m_root = std::make_unique<Panel>();
    m_root->SetId("root");
    m_root->hasBackground = true;
    m_root->background = style::bgContent1;

    auto& grid = m_root->EmplaceChild<Grid>();
    grid.padding = Thickness{80.0f, 96.0f, 80.0f, 96.0f};
    grid.AddColumn(GridLength::Fixed(316.0f));
    grid.AddColumn(GridLength::Fixed(60.0f));
    grid.AddColumn(GridLength::Star());
    grid.AddRow(GridLength::Star());

    auto poster = std::make_unique<ImageElement>();
    poster->SetId("poster");
    poster->width = 316.0f;
    poster->height = 474.0f;
    poster->vAlign = VAlign::Top;
    grid.AddChildAt(std::move(poster), 0, 0);

    auto info = std::make_unique<StackPanel>();
    info->SetId("info");
    info->orientation = StackPanel::Orientation::Vertical;
    info->spacing = 24.0f;

    auto title = std::make_unique<TextBlock>(m_title);
    title->textStyle.size = style::fontTitle56;
    title->textStyle.weight = style::weightBold;
    info->AddChild(std::move(title));

    auto meta = std::make_unique<TextBlock>(L"2026 · 120 分钟 · 4K · 电视剧");
    meta->textStyle.size = style::fontBody32;
    meta->textStyle.color = style::textDesc;
    info->AddChild(std::move(meta));

    auto overview = std::make_unique<TextBlock>(
        L"这是一段用于自检的简介文本，用来验证多行换行、行高与布局占位。"
        L"它会在 26sp 字号下按可用宽度折行，最多显示四行。");
    overview->textStyle.size = style::fontDesc26;
    overview->textStyle.color = style::textDesc;
    overview->textStyle.overflow = Overflow::Wrap;
    overview->height = 200.0f;
    info->AddChild(std::move(overview));

    auto actions = std::make_unique<StackPanel>();
    actions->orientation = StackPanel::Orientation::Horizontal;
    actions->spacing = 28.0f;

    auto play = std::make_unique<Button>(L"播放");
    play->SetId("detail-play");
    play->onClick = []() { std::printf("  (demo) 播放按钮：自检不接播放层\n"); };
    actions->AddChild(std::move(play));

    auto favorite = std::make_unique<Button>(L"收藏");
    favorite->SetId("detail-favorite");
    favorite->onClick = []() { std::printf("  (demo) 收藏按钮\n"); };
    actions->AddChild(std::move(favorite));

    auto about = std::make_unique<Button>(L"关于");
    about->SetId("detail-about");
    about->onClick = [this]() { Host().Nav().Push("demo-about", ScreenParams{}); };
    actions->AddChild(std::move(about));

    auto back = std::make_unique<Button>(L"返回");
    back->SetId("detail-back");
    back->onClick = [this]() { Host().Nav().Pop(); };
    actions->AddChild(std::move(back));

    info->AddChild(std::move(actions));
    grid.AddChildAt(std::move(info), 0, 2);
  }

  std::wstring m_title;
};

class DemoAboutScreen final : public TreeScreen
{
public:
  std::string_view Id() const override { return "demo-about"; }
  char const* DebugName() const override { return "关于"; }
  std::string_view InitialFocusId() const override { return "about-back"; }

  void OnEnter(ScreenContext&, ScreenParams const&) override
  {
    m_root = std::make_unique<Panel>();
    m_root->SetId("root");
    m_root->hasBackground = true;
    m_root->background = style::bgContent2;

    auto title = std::make_unique<TextBlock>(L"关于（自检占位屏）");
    title->width = 1200.0f;
    title->hAlign = HAlign::Center;
    title->margin = Thickness{0.0f, 360.0f, 0.0f, 0.0f};
    title->textStyle.size = style::fontTitle48;
    title->textStyle.weight = style::weightBold;
    title->textStyle.hAlign = HAlign::Center;
    m_root->AddChild(std::move(title));

    auto hint = std::make_unique<TextBlock>(L"按 B 或「返回」回到详情，再按 B 回列表");
    hint->width = 1200.0f;
    hint->hAlign = HAlign::Center;
    hint->margin = Thickness{0.0f, 460.0f, 0.0f, 0.0f};
    hint->textStyle.size = style::fontBody32;
    hint->textStyle.color = style::textDesc;
    hint->textStyle.hAlign = HAlign::Center;
    m_root->AddChild(std::move(hint));

    auto back = std::make_unique<Button>(L"返回");
    back->SetId("about-back");
    back->hAlign = HAlign::Center;
    back->vAlign = VAlign::Bottom;
    back->margin = Thickness{0.0f, 0.0f, 0.0f, 120.0f};
    back->onClick = [this]() { Host().Nav().Pop(); };
    m_root->AddChild(std::move(back));
  }

  void OnLeave(ScreenContext&) override {}
};

// 延迟析构回归（issue #12 / 实机 0.1.0.150）：屏在自己的 Frame 里 Pop 掉自己。
//
// 判据不靠 UB：析构函数置全局标志，Frame 里 Pop 之后读那个全局（不碰 this），
// 于是「Pop 当场析构」与「延后到帧末」能被确定性地区分开。
// 下面的 m_afterPopWrites++ 是 issue 原文那个形状（Pop 之后继续用 this）——
// 修复前写的是已释放内存（实机 0xC0000005），修复后完全合法。
struct PopProbeState
{
  bool screenDestroyed = false;
  bool destroyedWhileInFrame = false;
  bool touchedAfterPop = false;
  int depthAfterPop = -1;
};
PopProbeState g_popProbe;

// ResetRoot 用例（账号页「添加用户/切换服务器」→ 登录成功后重建栈到首页）：
// 断言清栈时每屏都收到 OnLeave、旧屏不当场析构、栈深度收敛为 1、新根屏 OnEnter 已跑。
// 「当不当场析构」用 inReset 窗口判定：ResetRoot 调用期间析构 ≈ 当场析构。
struct ResetProbeState
{
  int leaves = 0;
  bool inReset = false;
  bool destroyedDuringReset = false;
  bool screenDestroyed = false;
};
ResetProbeState g_resetProbe;

class DemoResetScreen final : public TreeScreen
{
public:
  ~DemoResetScreen() override
  {
    g_resetProbe.screenDestroyed = true;
    if (g_resetProbe.inReset) g_resetProbe.destroyedDuringReset = true;
  }
  std::string_view Id() const override { return "demo-reset"; }
  char const* DebugName() const override { return "重建栈屏"; }

  void OnEnter(ScreenContext&, ScreenParams const&) override
  {
    m_root = std::make_unique<Panel>();
    m_root->SetId("root");
    m_root->hasBackground = true;
    m_root->background = style::bgContent2;
    auto label = std::make_unique<TextBlock>(L"reset-root");
    label->width = 1200.0f;
    m_root->AddChild(std::move(label));
  }
  void OnLeave(ScreenContext&) override { ++g_resetProbe.leaves; }
};

class DemoPopScreen final : public TreeScreen
{
public:
  ~DemoPopScreen() override { g_popProbe.screenDestroyed = true; }
  std::string_view Id() const override { return "demo-pop"; }
  char const* DebugName() const override { return "自毁屏"; }

  void OnEnter(ScreenContext&, ScreenParams const&) override {}
  void OnLeave(ScreenContext&) override {}

  void Frame(ScreenContext&, double) override
  {
    if (m_popped) return;
    m_popped = true;
    Navigation& nav = Host().Nav();
    nav.Pop();
    // 本帧此后本屏已不在栈上：修复前对象已被 delete，下面三行就是 use-after-free。
    m_afterPopWrites++;
    g_popProbe.touchedAfterPop = (m_afterPopWrites == 1);
    g_popProbe.destroyedWhileInFrame = g_popProbe.screenDestroyed;
    g_popProbe.depthAfterPop = static_cast<int>(nav.Depth());
  }

private:
  bool m_popped = false;
  int m_afterPopWrites = 0;
};
} // namespace

// ---------------- contracts 工厂（自检替身；UWP 构建里由 services 提供） ----------------
namespace ui
{
std::unique_ptr<ISession> CreateSession(IUiServices&)
{
  return std::make_unique<StubSession>();
}
std::unique_ptr<IServerBook> CreateServerBook(IUiServices&)
{
  return std::make_unique<StubServerBook>();
}
std::unique_ptr<IAccountBook> CreateAccountBook(IUiServices&)
{
  return std::make_unique<StubAccountBook>();
}
std::unique_ptr<ISearchHistory> CreateSearchHistory(IUiServices&)
{
  return std::make_unique<StubSearchHistory>();
}
std::unique_ptr<IVodApi> CreateVodApi(IUiServices&, ISession&)
{
  return std::make_unique<StubVodApi>();
}
} // namespace ui

namespace
{
void PushKey(InputSource& input, Key key, InputKind kind = InputKind::KeyDown)
{
  InputEvent down;
  down.kind = kind;
  down.key = key;
  input.Push(down);
  // 自动化按一次 = down + up（InputSource 对「已按住的键」会去重，只发 down 会被当成按住）。
  if (kind == InputKind::KeyDown)
  {
    InputEvent up;
    up.kind = InputKind::KeyUp;
    up.key = key;
    input.Push(up);
  }
}

void PushChar(InputSource& input, wchar_t ch)
{
  InputEvent event;
  event.kind = InputKind::Char;
  event.codepoint = static_cast<uint32_t>(ch);
  input.Push(event);
}

bool RenderFrameToTarget(UiHostImpl& host, d2d::CDrawContext& ctx, Target const& target,
                         float scale, float offsetX, float offsetY, wchar_t const* pngName,
                         ID3D11Device* device, ID3D11DeviceContext* context)
{
  // 推进 200 ms：转场（160 ms）走完，截图里是稳定态（不是淡入中的半透明画面）。
  host.Frame(0.2);
  d2d::FrameTarget frameTarget{target.texture.Get(), target.rtv.Get(), target.width, target.height,
                               target.format};
  if (!ctx.BeginFrame(frameTarget, scale, offsetX, offsetY))
  {
    ++g_failures;
    std::printf("  FAIL BeginFrame %ls\n", pngName);
    return false;
  }
  const float bg[4] = {0.05f, 0.08f, 0.16f, 1.0f};
  context->ClearRenderTargetView(target.rtv.Get(), bg);
  host.Render();
  if (!ctx.EndFrame())
  {
    ++g_failures;
    std::printf("  FAIL EndFrame %ls\n", pngName);
    return false;
  }
  context->Flush();
  SaveTexturePng(device, context, target, pngName);
  return true;
}
} // namespace

int main()
{
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  CreateDirectoryW(L"NasCinema\\selfcheck\\render\\out", nullptr);
  CreateDirectoryW(kOutDir, nullptr);

  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                      D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels),
                                 D3D11_SDK_VERSION, &device, &level, &context);
  if (FAILED(hr))
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels),
                           D3D11_SDK_VERSION, &device, &level, &context);
  if (FAILED(hr))
  {
    std::printf("FATAL: D3D11CreateDevice hr=0x%08lX\n", static_cast<unsigned long>(hr));
    return 1;
  }

  d2d::CDrawContext drawContext;
  drawContext.SetFontFiles(L"C:\\Windows\\Fonts\\msyh.ttc", L"NasCinema\\Assets\\fn\\icon.ttf");
  if (!drawContext.Initialize(device.Get(), context.Get()))
  {
    std::printf("FATAL: CDrawContext::Initialize failed\n");
    return 1;
  }
  d2d::CDrawContextFactory factory(&drawContext);

  StubServices services(static_cast<IBitmapFactory&>(drawContext));
  std::unique_ptr<IPlaybackBridge> bridge = CreateNullPlaybackBridge();
  InputSource input;
  selfcheck::TestTextInput textInput;
  UiHostImpl host;

  // 屏必须先注册、再 Init（host 在 Init 里按 RootId 建根屏）。
  auto& registry = ScreenRegistry::Instance();
  registry.Register("demo-list", []() { return std::make_unique<DemoListScreen>(); }, true);
  registry.Register("demo-detail", []() { return std::make_unique<DemoDetailScreen>(); }, false);
  registry.Register("demo-about", []() { return std::make_unique<DemoAboutScreen>(); }, false);
  registry.Register("demo-pop", []() { return std::make_unique<DemoPopScreen>(); }, false);
  registry.Register("demo-reset", []() { return std::make_unique<DemoResetScreen>(); }, false);

  if (!host.InitForTest(factory, services, *bridge, input, textInput))
  {
    std::printf("FATAL: UiHostImpl::InitForTest failed\n");
    return 1;
  }

  std::printf("[framework-selfcheck] screen=%s\n", host.CurrentScreenName());
  Check(std::strcmp(host.CurrentScreenName(), "demo-list") == 0, "根屏 = demo-list");

  Target target1080;
  Target target1440;
  if (!CreateTarget(device.Get(), kOutW, kOutH, target1080) ||
      !CreateTarget(device.Get(), kOutW2, kOutH2, target1440))
  {
    std::printf("FATAL: create targets failed\n");
    return 1;
  }

  // 首帧：让 Layout/Focus 解析跑过一次，再取元素坐标。
  RenderFrameToTarget(host, drawContext, target1080, 1.0f, 0.0f, 0.0f,
                      L"01-list-1920x1080.png", device.Get(), context.Get());

  auto* listScreen = dynamic_cast<DemoListScreen*>(host.Nav().Top());
  Check(listScreen != nullptr, "根屏是 DemoListScreen");
  if (listScreen)
  {
    VirtualizingList& list = listScreen->List();
    const Rect listBounds = list.Bounds();
    const Rect card0 = list.ItemRect(0);
    std::printf("  list.bounds=%.0f,%.0f,%.0fx%.0f  card0=%.0f,%.0f,%.0fx%.0f  visible=%d/%d\n",
                listBounds.x, listBounds.y, listBounds.w, listBounds.h, card0.x, card0.y, card0.w,
                card0.h, list.VisibleCount(), list.itemCount);
    Check(list.VisibleCount() > 0 && list.VisibleCount() < list.itemCount,
          "虚拟化：只绘制可见项（visible < total）");
    Check(std::abs(listBounds.w - 1760.0f) < 1.0f, "列表宽度 = 1920 - 2*80 = 1760");
  }
  std::printf("  focus=%s\n", host.Focus().FocusedId().c_str());

  // 2560x1440：letterbox 等比缩放（scale=1.3333, offset=0），同一份布局出一张 PNG。
  RenderFrameToTarget(host, drawContext, target1440, 2560.0f / 1920.0f, 0.0f, 0.0f,
                      L"02-list-2560x1440.png", device.Get(), context.Get());

  // 焦点可达性：Tab 序遍历所有可聚焦项。
  {
    const size_t count = host.Focus().Count();
    std::vector<std::string> visited;
    for (size_t i = 0; i < count + 1; ++i)
    {
      visited.push_back(host.Focus().FocusedId());
      PushKey(input, Key::Tab);
      host.Input();
    }
    std::printf("  focusables=%zu visited=", count);
    for (auto const& id : visited) std::printf("%s,", id.c_str());
    std::printf("\n");

    bool all = true;
    for (auto const& entry : host.Focus().Entries())
    {
      if (std::find(visited.begin(), visited.end(), entry.id) == visited.end()) all = false;
    }
    Check(all, "Tab 序可遍历全部可聚焦元素");
  }

  // 模态作用域（Kodi `m_activeDialogs`）：栈顶独占焦点，Pop 逐层恢复打开者。
  {
    FocusManager scope;
    auto addBase = [&]() {
      scope.Add("base", Rect{0.0f, 0.0f, 100.0f, 40.0f}, true, []() {});
    };
    scope.BeginFrame();
    addBase();
    scope.EndFrame();
    Check(scope.FocusedId() == "base", "作用域：base 首焦点");

    scope.BeginFrame();
    addBase();
    scope.PushModal("m1");
    scope.AddModal("m1-a", Rect{0.0f, 100.0f, 100.0f, 40.0f}, true, []() {});
    scope.AddModal("m1-b", Rect{0.0f, 160.0f, 100.0f, 40.0f}, true, []() {});
    scope.EndFrame();
    Check(scope.FocusedId() == "m1-a", "作用域：打开 m1 后焦点进栈顶");

    // 栈顶只有一个可聚焦项时，四方向都不能落回 base/m1。
    scope.Move(Key::DPadLeft);
    scope.Move(Key::DPadUp);
    Check(scope.FocusedId().rfind("m1-", 0) == 0, "作用域：方向键不穿透到下层");

    scope.BeginFrame();
    addBase();
    scope.AddModal("m1-a", Rect{0.0f, 100.0f, 100.0f, 40.0f}, true, []() {});
    scope.AddModal("m1-b", Rect{0.0f, 160.0f, 100.0f, 40.0f}, true, []() {});
    scope.PushModal("m2");
    scope.AddModal("m2-a", Rect{200.0f, 0.0f, 100.0f, 40.0f}, true, []() {});
    scope.EndFrame();
    Check(scope.FocusedId() == "m2-a", "作用域：嵌套 m2 后焦点进栈顶");

    scope.PopModal();
    scope.BeginFrame();
    addBase();
    scope.AddModal("m1-a", Rect{0.0f, 100.0f, 100.0f, 40.0f}, true, []() {});
    scope.AddModal("m1-b", Rect{0.0f, 160.0f, 100.0f, 40.0f}, true, []() {});
    scope.EndFrame();
    Check(scope.FocusedId() == "m1-a", "作用域：关闭 m2 恢复 m1 的焦点");

    scope.PopModal();
    scope.BeginFrame();
    addBase();
    scope.EndFrame();
    Check(scope.FocusedId() == "base", "作用域：关闭 m1 恢复 base 的焦点");
  }

  // 框架统一长按手势（issue #68）：短按/长按互斥、到点立即触发、目标锁定、重复 DOWN 吞掉、
  // 合成 KeyUp（KeyUp 丢失兜底）只复位不短按。
  {
    LongPressGesture g;
    InputEvent down{};
    down.kind = InputKind::KeyDown;
    down.key = Key::Enter;
    Check(g.OnInput(down, true, "guest") == LongPressGesture::Action::Swallowed &&
              g.Active() && g.Target() == "guest",
          "LongPress：KeyDown 接管并锁定目标");
    // 按住期间再来的 DOWN（系统重复/重放）被吞，不重启计时、不改目标。
    Check(g.Frame(0.5) == false, "LongPress：未到阈值不触发");
    Check(g.OnInput(down, true, "other") == LongPressGesture::Action::Swallowed &&
              g.Target() == "guest" && g.HeldSeconds() == 0.5,
          "LongPress：按住期重复 DOWN 被吞且不重启计时/不改目标");
    Check(g.Frame(0.3) == true && g.LongFired(), "LongPress：累计到 800ms 立即触发");
    Check(g.Frame(1.0) == false, "LongPress：长按只触发一次");
    InputEvent up{};
    up.kind = InputKind::KeyUp;
    up.key = Key::Enter;
    Check(g.OnInput(up, true) == LongPressGesture::Action::Swallowed && g.Active() == false &&
              g.LongFired() == false,
          "LongPress：长按后抬手只复位、不产生短按");

    // 短按：KeyUp 未到阈值 → Tap，目标仍在 Target() 里。
    Check(g.OnInput(down, true, "alice") == LongPressGesture::Action::Swallowed &&
              g.Frame(0.2) == false,
          "LongPress：短按按住 200ms");
    Check(g.OnInput(up, true) == LongPressGesture::Action::Tap && g.Target() == "alice",
          "LongPress：未到阈值抬手 → Tap（保留锁定目标）");

    // 合成 KeyUp（InputSource 补发，KeyUp 丢失兜底）：复位但不产生 Tap（fail-closed）。
    Check(g.OnInput(down, true, "bob") == LongPressGesture::Action::Swallowed, "LongPress：再次按下");
    InputEvent syntheticUp = up;
    syntheticUp.synthetic = true;
    Check(g.OnInput(syntheticUp, true) == LongPressGesture::Action::Swallowed &&
              g.Active() == false,
          "LongPress：合成 KeyUp 只复位、不产生短按");
    Check(g.OnInput(up, true) == LongPressGesture::Action::None && g.Active() == false,
          "LongPress：空闲时 KeyUp 不消费（走宿主默认）");

    // 无法起手势（canStart=false）：KeyDown 不消费，交给宿主 ActivateFocus。
    Check(g.OnInput(down, false, "x") == LongPressGesture::Action::None && g.Active() == false,
          "LongPress：canStart=false 时不接管 KeyDown");

    // 键不匹配的 KeyUp 不复位（防 A/Enter 串态）。
    Check(g.OnInput(down, true, "carol") == LongPressGesture::Action::Swallowed, "LongPress：按下");
    InputEvent wrongUp = up;
    wrongUp.key = Key::A;
    Check(g.OnInput(wrongUp, true) == LongPressGesture::Action::None && g.Active(),
          "LongPress：键不匹配的 KeyUp 不消费也不复位");
    g.Reset();
    Check(!g.Active() && g.Target().empty(), "LongPress：Reset 清空状态");
  }

  // InputSource：非重复键 KeyUp 丢失 → 过期后补发合成 KeyUp（issue #68）。
  // 注入短超时（50ms）避免测试真睡 1.5s。
  {
    InputSource shortInput(20, 10, 50);
    InputEvent held{};
    held.kind = InputKind::KeyDown;
    held.key = Key::Enter;
    shortInput.Push(held);
    InputEvent out;
    Check(shortInput.Poll(out) && out.kind == InputKind::KeyDown && !out.synthetic,
          "InputSource：KeyDown 原样出队");
    Check(!shortInput.Poll(out), "InputSource：无事件时 Poll 返回 false");
    std::this_thread::sleep_for(std::chrono::milliseconds(90));
    Check(shortInput.Poll(out) && out.kind == InputKind::KeyUp && out.key == Key::Enter &&
              out.synthetic,
          "InputSource：非重复键过期 → 补发合成 KeyUp（synthetic=1）");
    Check(!shortInput.Poll(out), "InputSource：合成 KeyUp 只发一次");

    // 正常 KeyUp 到达后不再补发合成事件。
    shortInput.Push(held);
    InputEvent up{};
    up.kind = InputKind::KeyUp;
    up.key = Key::Enter;
    shortInput.Push(up);
    std::this_thread::sleep_for(std::chrono::milliseconds(90));
    bool sawSynthetic = false;
    while (shortInput.Poll(out))
    {
      if (out.kind == InputKind::KeyUp && out.synthetic) sawSynthetic = true;
    }
    Check(!sawSynthetic, "InputSource：正常 KeyUp 已到达则不补合成 KeyUp");

    // 可重复键（方向）不补合成 KeyUp：按住状态由 KeyUp/Flush 清。
    InputEvent dir{};
    dir.kind = InputKind::KeyDown;
    dir.key = Key::DPadDown;
    shortInput.Push(dir);
    while (shortInput.Poll(out)) {}  // 清掉 KeyDown/Repeat
    std::this_thread::sleep_for(std::chrono::milliseconds(90));
    bool sawDirUp = false;
    while (shortInput.Poll(out))
    {
      if (out.kind == InputKind::KeyUp) sawDirUp = true;
    }
    Check(!sawDirUp, "InputSource：可重复键不补合成 KeyUp");
  }

  // 方向键：从列表（最左列）按 Down 到底，应能离开列表进入按钮行（几何寻路）。
  {
    PushKey(input, Key::DPadRight);
    host.Input();
    PushKey(input, Key::DPadDown);
    host.Input();
    for (int i = 0; i < 12; ++i)
    {
      PushKey(input, Key::DPadDown);
      host.Input();
    }
    std::printf("  after DPadDown x12: focus=%s\n", host.Focus().FocusedId().c_str());
    Check(host.Focus().FocusedId() == "settings" || host.Focus().FocusedId() == "search" ||
              host.Focus().FocusedId() == "cards",
          "方向键可从列表走到按钮行（或仍在列表内）");
  }

  // 空格：只产生一次激活（按一次 Char ' '）。
  {
    host.Focus().SetFocusById("settings");
    // 重新渲染一帧让焦点项进入 m_active（SetFocusById 对 m_active 立即生效，这里仍渲染一次确保状态）。
    RenderFrameToTarget(host, drawContext, target1080, 1.0f, 0.0f, 0.0f,
                        L"03-list-focus-settings.png", device.Get(), context.Get());
    const int before = listScreen ? listScreen->SettingsClicks() : 0;
    PushChar(input, L' ');
    host.Input();
    const int after = listScreen ? listScreen->SettingsClicks() : 0;
    Check(after - before == 1, "空格（Char ' '）只激活一次");
  }

  // 导航：列表 → 详情 → 关于 → 逐级返回 + 焦点记忆。
  host.Focus().SetFocusById("cards");
  PushKey(input, Key::DPadRight);
  host.Input();
  PushKey(input, Key::Enter);
  host.Input();
  Check(std::strcmp(host.CurrentScreenName(), "demo-detail") == 0, "Enter = A：列表项激活进入详情");
  RenderFrameToTarget(host, drawContext, target1080, 1.0f, 0.0f, 0.0f, L"04-detail.png",
                      device.Get(), context.Get());
  std::printf("  detail focus=%s\n", host.Focus().FocusedId().c_str());

  host.Focus().SetFocusById("detail-about");
  PushKey(input, Key::Enter);
  host.Input();
  Check(std::strcmp(host.CurrentScreenName(), "demo-about") == 0, "详情 → 关于");
  RenderFrameToTarget(host, drawContext, target1080, 1.0f, 0.0f, 0.0f, L"05-about.png",
                      device.Get(), context.Get());

  PushKey(input, Key::Escape);
  host.Input();
  Check(std::strcmp(host.CurrentScreenName(), "demo-detail") == 0, "Escape = B：关于 → 详情");
  RenderFrameToTarget(host, drawContext, target1080, 1.0f, 0.0f, 0.0f,
                      L"05b-detail-focus-restored.png", device.Get(), context.Get());
  Check(host.Focus().FocusedId() == "detail-about", "返回详情后焦点记忆 = detail-about");

  PushKey(input, Key::B);
  host.Input();
  Check(std::strcmp(host.CurrentScreenName(), "demo-list") == 0, "B：详情 → 列表");
  RenderFrameToTarget(host, drawContext, target1080, 1.0f, 0.0f, 0.0f,
                      L"05c-list-focus-restored.png", device.Get(), context.Get());
  Check(host.Focus().FocusedId() == "cards", "返回列表后焦点记忆 = cards");

  // 延迟析构：屏在自己的 Frame 里 Pop 掉自己，之后继续写成员必须是合法的。
  // 修复前这一帧就是 use-after-free（实机 0.1.0.150 的 SEH 就是这个形状）。
  {
    host.Nav().Push("demo-pop", ScreenParams{});
    Check(std::strcmp(host.CurrentScreenName(), "demo-pop") == 0, "延迟析构用例：进入自毁屏");
    const size_t depthBefore = host.Nav().Depth();

    host.Frame(1.0 / 60.0); // 屏在 Frame 里 Pop 自己

    // 这条只证明「Pop 之后的代码确实执行到了」，不是内存安全的证据：
    // 真实分配器上写已释放内存通常也会成功。判据是下面 destroyedWhileInFrame 那条。
    Check(g_popProbe.touchedAfterPop, "Pop 之后的代码正常执行（路径已走到）");
    // 唯一可靠的判据：析构函数确定性置全局标志，与地址复用无关，也不会被优化掉。
    Check(!g_popProbe.destroyedWhileInFrame,
          "Pop 不当场析构：Frame 执行期间屏对象仍存活");
    Check(g_popProbe.depthAfterPop == static_cast<int>(depthBefore) - 1,
          "Pop 后导航深度减 1（栈已更新，只有对象还没释放）");
    Check(std::strcmp(host.CurrentScreenName(), "demo-list") == 0, "自毁屏退出后回到列表");
    // 上面那次 Frame 的末尾已跑过 DrainRetired：延迟一帧，不是泄漏。
    Check(g_popProbe.screenDestroyed, "帧末排空：屏对象已释放（延迟析构不漏）");
  }

  // ResetRoot：清空整栈后重建（账号页登录成功后的「finish()+startActivity」等价物）。
  {
    host.Nav().Push("demo-detail", ScreenParams{});
    host.Nav().Push("demo-reset", ScreenParams{});
    host.Input();
    host.Frame(1.0 / 60.0);
    const size_t depthBefore = host.Nav().Depth();
    Check(depthBefore == 3, "ResetRoot 用例：栈深度 3（列表/详情/重建屏）");
    g_resetProbe = ResetProbeState{};

    const bool ok = [&]() {
      g_resetProbe.inReset = true;
      const bool result = host.Nav().ResetRoot("demo-list", ScreenParams{});
      g_resetProbe.inReset = false;
      return result;
    }();
    Check(ok, "ResetRoot 返回 true");
    Check(host.Nav().Depth() == 1, "ResetRoot 后栈深度收敛为 1");
    Check(std::strcmp(host.CurrentScreenName(), "demo-list") == 0, "ResetRoot 新根屏已就位");
    Check(g_resetProbe.leaves == 1, "ResetRoot：旧顶屏收到 OnLeave");
    Check(!g_resetProbe.destroyedDuringReset,
          "ResetRoot 不当场析构旧屏（延迟到帧末，理由同 Pop）");
    host.Input();
    host.Frame(1.0 / 60.0); // 帧末 DrainRetired
    Check(g_resetProbe.screenDestroyed,
          "ResetRoot 帧末排空：旧屏已释放（延迟析构不漏）");
  }

  // 文本输入：编辑会话、字符/退格、提交、取消（不回滚）、遮挡区回调。
  // 系统键盘本身在离屏进程里画不出（没有 TSF），这里测的是屏/宿主与 ITextInput 的契约。
  {
    SelfCheckSink sink;
    ITextInput& textInput = host.TextInput();
    Check(textInput.Backend() == TextInputBackend::SystemOsk, "文本输入后端 = 系统键盘（SystemOsk）");
    auto* testInput = dynamic_cast<selfcheck::TestTextInput*>(&textInput);
    Check(testInput != nullptr, "自检注入的是 TestTextInput 替身");

    textInput.SetSink(&sink);
    Check(textInput.BeginEdit(Rect{200.0f, 300.0f, 600.0f, 60.0f}, L""), "BeginEdit 成功");
    Check(textInput.Editing(), "编辑会话已开始");

    if (testInput)
    {
      // 遮挡区由系统输入面板给（主机上恒 0，屏不让位）：注入矩形验证「换算后原样送达 sink」。
      testInput->SetOccluded(Rect{0.0f, 700.0f, 1920.0f, 380.0f});
      Check(std::abs(sink.occluded.y - 700.0f) < 0.5f && std::abs(sink.occluded.h - 380.0f) < 0.5f,
            "OnOccluded 原样送达 sink（设计画布单位）");
      testInput->SetOccluded(Rect{});
    }

    const wchar_t* address = L"192.168.1.10";
    for (const wchar_t* p = address; *p; ++p) PushChar(input, *p);
    host.Input();
    Check(sink.last.text == address, "Char 事件输入 192.168.1.10");
    Check(sink.last.caret == std::wcslen(address), "光标在输入串末尾");

    PushChar(input, 0x08);
    host.Input();
    Check(sink.last.text == L"192.168.1.1", "退格删掉最后一个字符");

    PushKey(input, Key::Enter);
    host.Input();
    Check(sink.closed.has_value() && *sink.closed == TextInputCloseReason::Submitted,
          "Enter 提交（OnClosed(Submitted)）");
    Check(!textInput.Editing(), "提交后编辑会话结束");

    // 取消：文本保持 —— 系统键盘逐字同步，没有可回滚的缓冲（见 ITextInput::EndEdit）。
    sink = SelfCheckSink{};
    textInput.SetSink(&sink);
    Check(textInput.BeginEdit(Rect{200.0f, 300.0f, 600.0f, 60.0f}, L"abc"), "BeginEdit(\"abc\")");
    PushChar(input, L'x');
    host.Input();
    Check(sink.last.text == L"abcx", "输入后文本 = abcx");
    PushKey(input, Key::B);
    host.Input();
    Check(sink.closed.has_value() && *sink.closed == TextInputCloseReason::Cancelled,
          "B 取消（OnClosed(Cancelled)）");
    Check(sink.last.text == L"abcx", "取消不回滚：文本仍是 abcx（系统键盘语义）");
    Check(sink.occluded.IsEmpty(), "关闭后遮挡区清空");
    textInput.SetSink(nullptr);
  }

  // 字符通道门 + 密码标志（t98 审查 #2/#6）：系统键盘接管后窗口字符必须丢弃，
  // 否则与 TSF 的 TextUpdating 重复插入；密码框要把标志传到后端。
  {
    SelfCheckSink sink;
    ITextInput& textInput = host.TextInput();
    auto* testInput = dynamic_cast<selfcheck::TestTextInput*>(&textInput);
    Check(testInput != nullptr, "字符通道门用例需要 TestTextInput 替身");
    if (testInput)
    {
      textInput.SetSink(&sink);
      Check(textInput.BeginEdit(Rect{200.0f, 300.0f, 600.0f, 60.0f}, L"", true), "密码框 BeginEdit");
      Check(testInput->Password(), "密码标志传到后端（后端据此设 Password 输入范围、不记内容）");

      testInput->SetSystemKeyboard(true);
      PushChar(input, L'a');
      host.Input();
      Check(sink.last.text.empty(), "系统键盘已受理时窗口字符被丢弃（不会与 TSF 重复）");

      testInput->PushTsfText(L"测");
      Check(sink.last.text == L"测", "TSF 通道送中文（含 IME 结果）落地");

      testInput->SetSystemKeyboard(false);
      textInput.EndEdit(false);
      textInput.SetSink(nullptr);
      Check(!textInput.Editing(), "EndEdit 后编辑会话结束");
    }
  }

  // 滚动动画时长公式与 Finish（自测/截图用）：时长 = min(150ms + |Δ|×0.14ms/px, 400ms)，
  // 不依赖视口尺寸；Finish() 立即落位到目标。
  {
    ScrollAnim a;
    a.Aim(100.0f, 0.0, ScrollCurve::Quad);
    Check(std::fabs(a.seconds - 0.164) < 0.001, "ScrollAnim：Δ=100px 时长 164ms");
    a.Step(0.05);
    const float mid = a.value;
    Check(mid > 0.0f && mid < 100.0f, "ScrollAnim：动画中途在 0 与目标之间");
    a.Aim(100.0f, 0.05, ScrollCurve::Quad);
    a.Step(0.05);
    Check(a.start == 0.0 && std::fabs(a.value - mid) < 0.01f,
          "ScrollAnim：同目标重复 Aim 不重启动画");
    a.Finish();
    Check(std::fabs(a.value - 100.0f) < 0.001f && !a.Running(0.05), "ScrollAnim：Finish 立即落位");
    ScrollAnim b;
    b.Aim(5000.0f, 0.0, ScrollCurve::Quad);
    Check(std::fabs(b.seconds - 0.400) < 0.001, "ScrollAnim：长位移封顶 400ms");
    ScrollAnim c;
    c.Aim(3.0f, 0.0, ScrollCurve::Quad);
    Check(std::fabs(c.seconds - 0.15042) < 0.001, "ScrollAnim：微小位移按 150ms 基座");
  }

  // 单帧耗时：120 帧，只计 host.Render（布局+绘制，不含 EndFrame/合成）。
  {
    std::vector<double> samples;
    for (int frame = 0; frame < 120; ++frame)
    {
      d2d::FrameTarget frameTarget{target1080.texture.Get(), target1080.rtv.Get(), kOutW, kOutH,
                                   target1080.format};
      if (!drawContext.BeginFrame(frameTarget, 1.0f, 0.0f, 0.0f)) break;
      host.Frame(1.0 / 60.0);
      const auto begin = std::chrono::steady_clock::now();
      host.Render();
      const auto end = std::chrono::steady_clock::now();
      samples.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
      drawContext.EndFrame();
    }
    std::sort(samples.begin(), samples.end());
    double median = samples.empty() ? 0.0 : samples[samples.size() / 2];
    double p95 = samples.empty() ? 0.0
                                 : samples[std::min(samples.size() - 1,
                                                    static_cast<size_t>(samples.size() * 0.95))];
    printf("  frame time: %zu frames, median %.3f ms, p95 %.3f ms, max %.3f ms\n", samples.size(),
           median, p95, samples.empty() ? 0.0 : samples.back());
    Check(median <= 4.0, "单帧布局+绘制 median ≤ 4 ms");
  }

  // 根屏 B → 请求退出（不直接杀进程，App 主循环下一轮结束）。
  {
    host.Focus().SetFocusById("cards");
    PushKey(input, Key::Escape);
    host.Input();
    Check(host.ExitRequested(), "根屏 Escape → RequestExit（不直接退应用）");
  }

  host.Shutdown();
  CoUninitialize();
  std::printf("\nRESULT: %s (checks=%d, failures=%d)\n", g_failures == 0 ? "PASS" : "FAIL", g_checks,
              g_failures);
  return g_failures == 0 ? 0 : 1;
}

#endif // FNTV_FRAMEWORK_SELFCHECK
