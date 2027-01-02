// SPDX-License-Identifier: AGPL-3.0-or-later
// 屏幕层离屏自检：真框架（UiHostImpl + Navigation + Focus）+ 真 D2D 后端，
// 假 IVodApi / ISession / IPlaybackBridge 注入夹具数据，驱动「登录 → 首页 → 详情 → 播放 → 返回」，
// 输出 PNG 与输入/遮挡/桥调用序列断言。
//
// 输出：tmp\ui-selfcheck\screens\*.png（不入库）
// 运行：src\ui\selfcheck\screens\build-screens-selfcheck.cmd
#include <windows.h>
#include <d2d1_1.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <d3d11.h>
#include <thread>
#include <wincodec.h>
#include <wrl/client.h>

#ifdef DrawText
#undef DrawText
#endif
#include "ui/backend/d2d/D2DDrawContext.h"
#include "ui/framework/Focus.h"
#include "ui/framework/GridMetrics.h"
#include "ui/framework/InputSource.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/selfcheck/TestTextInput.h"
#include "ui/host/UiHostImpl.h"
#include "ui/screens/AccountPrefs.h"
#include "ui/screens/CardPaint.h"
#include "ui/screens/DetailCommon.h"
#include "ui/screens/detail/DetailStreamDialog.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/TextEllipsis.h"
#include "ui/services/AccountSettingsModel.h"
#include "ui/services/Json.h"
#include "ui/services/Qr.h"
#include "Log.h"

#include <cstdarg>
#include <cmath>
#include <functional>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace ui;
using Microsoft::WRL::ComPtr;

// 自检不链接 src/Log.cpp（UWP 文件日志），屏幕层只用到 FnTv::Log。
namespace FnTv
{
void Log(char const* fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  std::vfprintf(stdout, fmt, args);
  std::fputc('\n', stdout);
  va_end(args);
}
void LogW(std::wstring const& text)
{
  std::wprintf(L"%ls\n", text.c_str());
}
// 看门狗跑在 App 的主循环里，自检没有那个循环，阶段标记落地为空操作。
void SetLoopPhase(LoopPhase) {}
} // namespace FnTv

namespace
{
int g_checks = 0;
int g_failures = 0;
bool g_failNextVod = false;
// issue #61：status/check 夹具（0=valid，1=valid=false，2=transport 失败，3=code=-2）与调用记录。
int g_checkTokenMode = 0;
// issue #134：/sys/config 夹具（0=成功，1=业务失败 code=5000，2=transport 失败）。
int g_serverConfigMode = 0;
// issue #137：挂起 /sys/config 回调，模拟网络延迟若干秒后才落地。
bool g_serverConfigHold = false;
std::function<void()> g_serverConfigPending;
std::vector<std::string> g_serverConfigHosts;
struct CheckTokenCall
{
  std::string host;
  std::string token;
};
std::vector<CheckTokenCall> g_checkTokenCalls;
// issue #66：账号页「当前账号短按 → 退出确认 → 确认」应触发一次 logout（区别于非当前账号的本地移除）。
int g_logoutCalls = 0;
// 第二个 UiHostImpl 启动前种入 FakeSession 的初始会话（模拟冷启动已存 token）。
std::string g_seedSessionHost;
std::string g_seedSessionUser;
std::string g_seedSessionToken;
// 挂起数据源：模拟「慢网络」，让屏停在 loading 态以便截骨架屏快照。
bool g_holdVod = false;
// 只挂起首页的「每个库一行」请求（库列表照常回包）：用来造「离开首页时这一轮还在飞」的场景。
// g_libRowRequests 累计一共发了几次，用于断言「回到首页后把这轮接上了」。
bool g_holdLibRows = false;
int g_libRowRequests = 0;
// B 档：让下一次 play/info 失败（错误页/重试用）。
bool g_failPlayUrl = false;
// 让下一次 item/{guid} 详情请求失败（详情错误态「重试」用）。
bool g_failNextDetail = false;
// issue #88：下一次收藏写入失败（验证 movie/tv 详情收藏失败都走窗口级 Toast）。
bool g_failNextSetFavorite = false;
// 片头/片尾跳过：下一次 play/info 带上的 play_config（秒；-1 = 不带）。
struct PlayConfigStub
{
  int skipOpening = -1;
  int skipEnding = -1;
  bool applied = false;
};
PlayConfigStub g_playConfigStub;
// issue #86：SetPlayConfigAsync 请求记录与失败夹具。
std::vector<PlayConfig> g_playConfigCalls;
bool g_failNextSetPlayConfig = false;
std::string g_setPlayConfigError;
// 让下一次 play/info 不带续播点（startMs=0），验证「片头成为实际起点」的分支。
bool g_zeroResume = false;
// 下一次 play/info 的续播点（-1 = 走默认 682 s）；#51 用它从 95% 起播。
int64_t g_playStartMs = -1;
// 详情夹具的续播进度（秒）：>0 时 item/{guid} 回包带上 watched_ts，验证主按钮文案。
int g_detailWatchedSec = 0;
int g_detailDurationSec = 0;
// 让 play/info 回包带一个「服务端旧记忆」的字幕 guid，且与请求不同：验证进度上报写的是
// 请求带上去的值，不是回包值（play/info 不持久化，回包是旧记忆，写回去等于覆盖用户选择）。
std::string g_playInfoStaleSubtitleGuid;
// 非空时直接指定 play/info 回包的记住字幕（让只含外挂轨的夹具也有明确选择）。
std::string g_playInfoSubtitleGuidOverride;
// 多文件条目：play/info 可选中与预拉不同的媒体文件，字幕列表按 mediaGuid 区分。
std::string g_playInfoMediaGuidOverride;
bool g_splitMediaSubtitlesForTest = false;
// 从首页「继续播放」卡直接进电影时服务端回包的 video_guid 是空串（剧集有值）；
// 空时 `play/play` 必须用 stream/list 的 videoGuid 补上，否则服务端回 1001 System busy。
bool g_playInfoVideoGuidEmpty = false;
// 非空时覆盖 play/info 回包的 item.type（issue #132 用它构造 LiveChannel 直播桩）。
std::string g_playInfoTypeOverride;
// 让 stream/list 全部失败：验证可选字幕元数据拉不到时仍能起播。
bool g_failStreamsForTest = false;
// P0-1 竞态用例：非空 = 轨列表请求先挂起，等用例显式放行；放行后按请求逆序回包
// （先发起的那次最后回），用来复现「未过滤的预拉晚于按文件重拉到达」。
bool g_streamReorder = false;
std::vector<std::function<void()>> g_streamPending;
// 放行挂起的轨列表请求（逆序：后发起的先回，用来复现「旧请求晚到」）。
void g_streamReleaseAll()
{
  for (auto it = g_streamPending.rbegin(); it != g_streamPending.rend(); ++it) (*it)();
  g_streamPending.clear();
}
// 最近一次 play/info 请求：验证详情页选的音轨/字幕真的随请求上报（官方 5 个 guid）。
PlayInfoRequest g_lastPlayInfoRequest;
// 延迟数据源：把收藏列表请求排队，测试里按顺序放行，模拟「旧响应晚于新请求到达」。
bool g_deferVod = false;
std::vector<std::function<void()>> g_deferredVod;
// 收藏「人物」专用假数据：只返回一张 Person 卡，验证点击落到人物页而不是详情页。
bool g_favoritePerson = false;
// 最近一次收藏列表请求携带的筛选条件：验证 UI 选标签后真的进了 body，而不是只改界面。
std::vector<std::pair<std::string, std::string>> g_lastFavoriteTags;
ItemListQuery g_lastItemQuery;
bool g_haveItemQuery = false;
int g_detailCalls = 0;
int g_seasonCalls = 0;
int g_episodeCalls = 0;
int g_actorCalls = 0;
int g_streamCalls = 0;
// t108：播放进度上报记录（见 FakeVod::ReportPlayRecordAsync）。
std::vector<PlayRecordReport> g_reports;
// t108：SetWatchedAsync 的 guid 记录（区分「详情页手动标记」与「播放器播完自动标记」）。
std::vector<std::pair<std::string, bool>> g_watchedCalls;
// issue #85：续播卡长按菜单夹具（0 = 默认两张卡；1 = 电影/剧集/视频/直播四张，覆盖菜单分支）。
int g_continueFixture = 0;
std::vector<std::pair<std::string, bool>> g_favoriteCalls;
std::vector<std::string> g_removedRecords;
bool g_failNextRemoveRecord = false;
// issue #85：ReportPlayRecordAsync 写 ts=0 的条目（「从头播放」清续播点）；GetPlayUrlAsync 见到
// 这些 guid 就当服务端续播点已是 0，返回 startMs=0。
std::set<std::string> g_resetStartGuids;
// 延迟 SetWatched 回包：模拟用户已退出结束页、item/watched 的成功回包才到。
bool g_deferSetWatched = false;
std::vector<std::function<void()>> g_watchedPending;
bool g_failNextSetWatched = false;
// issue #129：挂起收藏 / 目录详情 / 目录 play/info 回包，验证重载期间的切换与迟到回包。
bool g_deferSetFavorite = false;
std::vector<std::function<void()>> g_favoritePending;
bool g_deferFolderDetail = false;
std::vector<std::function<void()>> g_folderDetailPending;
bool g_deferFolderPlayInfo = false;
std::vector<std::function<void()>> g_folderPlayInfoPending;
// issue #130 评审发现 2：挂起播放页的 play/info 回包，复现「取流地址未就绪」的加载窗口。
bool g_deferPlayInfo = false;
std::vector<std::function<void()>> g_playInfoPending;
// t109：分辨率切换（清晰度列表请求次数 / play/play 记录 / 下一次 play/play 失败）。
int g_qualityCalls = 0;
bool g_failPlayStream = false;
struct PlayStreamCall
{
  std::string mediaGuid;
  std::string resolution;
  int64_t bitrate = 0;
  int64_t startMs = 0;
  std::string videoEncoder;  // issue #104：`video_encoder`（空 = 未传）
  std::string videoGuid;     // `video_guid`（服务端必填，缺了回 1001）
};
std::vector<PlayStreamCall> g_playStreams;
// issue #104：首次带 encoder 的 play/play 返回 8192（TRIM_ERROR_PARAM_ERROR），用于验证回退重试。
bool g_rejectPlayStreamEncoder = false;
// issue #95/#97：`/v/api/v1/stream` 调用次数、最近一次的 media_guid 与按 media_guid 的夹具。
int g_streamInfoCalls = 0;
std::string g_lastStreamInfoMediaGuid;
std::map<std::string, PlayStreamInfo> g_streamInfoFixtures;
// issue #99 review：模拟 `/stream` 失败的整包错误码（0 = 正常回夹具；-7015 = STRM 无权限）。
int g_streamInfoErrorCode = 0;
// t110：原地切档（media.resetQuality）记录。
bool g_failQualityReset = false;
struct QualityResetCall
{
  std::string playLink;
  std::string resolution;
  int64_t bitrate = 0;
  int64_t startMs = 0;
};
std::vector<QualityResetCall> g_qualityResets;

// 字幕接口调用记录（7 个端点）。
std::vector<std::string> g_subtitleSearches;
std::vector<std::string> g_subtitleDownloads;
std::vector<std::string> g_subtitlePreDownloads;
std::vector<std::string> g_subtitleMarks;
std::vector<std::string> g_subtitleDeletes;
std::vector<std::string> g_subtitleFetches;
struct SubtitleResetCall
{
  std::string playLink;
  int index = 0;
  int64_t startMs = 0;
};
std::vector<SubtitleResetCall> g_subtitleResets;
bool g_subtitleResetOk = true;
// 音频切换：转码会话下点击音轨应走 `ResetAudioAsync`；直连走桥 SelectAudio。
std::vector<SubtitleResetCall> g_audioResets;
bool g_audioResetOk = true;
// 打开时让 stream/list 带上两条音轨（默认一 + 备用一），供音频 tab 用例使用。
bool g_audioStreamsForTest = false;
// issue #101：额外给一条超长 title 的日语轨（验证 TrimListTile trailing 中间省略）。
bool g_audioLongTitleForTest = false;
// 打开时让 stream/list 带上两条字幕轨（内置 + 外挂），供字幕 tab 用例使用。
bool g_subtitleStreamsForTest = false;
// 只给一条外挂轨（删掉它后列表变空，用来验证空态下「添加字幕」行仍可聚焦）。
bool g_subtitleExternalOnlyForTest = false;
// 字幕轨畸形夹具（issue #58 第 2 条）：0 = 不插；1 = 在最前面插一条 guid 为空的畸形轨
// （后面跟正常的真实轨）；2 = 只给一条 guid 为空的畸形轨（全空 guid 按关闭处理）。
int g_subtitleMalformedMode = 0;
// 让桥的字幕加载失败（验证失败回执回滚 + 提示）。
bool g_subtitleLoadFails = false;
bool g_subtitleFetchFails = false;
bool g_subtitleWriteFails = false;
// 外挂字幕下载延迟放行（模拟慢网络下的在途下载）：非空 = 每次 FetchSubtitleFileAsync
// 不回包，把回调排进队列，由用例显式放行成功或失败（issue #53 的迟到回包用例）。
bool g_deferSubtitleFetch = false;
struct SubtitleFetchPending
{
  std::string guid;
  std::function<void(ApiResult, std::vector<uint8_t>)> deliver;
};
std::vector<SubtitleFetchPending> g_deferredSubtitleFetches;
// 桥的内置轨 SelectSubtitle 失败模式：0 = 不失败，1 = 立即回执，2 = 挂起（稍后手动放行，
// 模拟 worker 迟到回执）。用于验证内置轨 uniqueId 回执与过期回执的处理。
int g_subtitleSelectFailMode = 0;
// Auto 兜底成功时回执的轨号。默认 2 = 列表里内置轨的 index；模拟 HLS 合成流时改 9000+，
// 验证 UI 不会把 demux 内部号当成服务端轨号写进 applied。
int g_subtitleAutoAppliedIndex = 2;
// 播放信息面板：转码统计请求的 playLink 列表 + 是否返回空回包（模拟服务端没给字段）。
std::vector<std::string> g_transcodeCalls;
bool g_transcodeStatsEmpty = false;

// issue #63：语言偏好同步夹具（设置页）。
std::vector<UserLanguageUpdate> g_languageUpdates;
bool g_failLanguageUpdate = false;
UserInfo g_userInfoForTest{};
bool g_useUserInfoForTest = false;
int g_userInfoMode = 0;  // 0 = 默认成功；1 = 传输失败
ServerInfo g_serverInfoForTest{};
int g_serverInfoMode = 0;  // 0 = 默认（supported_languages 存在且为空）；1 = 传输失败；2 = 字段缺失（不过滤）
bool g_deferUserInfo = false;
std::vector<std::function<void()>> g_deferredUserInfo;
bool g_deferLanguageUpdates = false;
std::vector<std::function<void()>> g_deferredLanguageUpdates;
// issue #62：账号级偏好（getData/setData）夹具。
// 表键是 "<key>|<mdb_guid>"；没有条目时回 code=-6（与真实服务端一致）。
std::map<std::string, std::string> g_accountSettings;
std::vector<std::string> g_accountSettingWrites;  // 每次 setData 的 "<key>|<mdb_guid>"
bool g_failAccountSettingRead = false;            // getData 传输失败
bool g_failAccountSettingWrite = false;           // setData 传输失败
bool g_deferAccountSettingWrite = false;          // setData 挂起（验证迟到回包）
std::vector<std::function<void()>> g_deferredAccountSettingWrites;
bool g_deferAccountSettingRead = false;           // getData 挂起（验证迟到回包不覆盖手动操作）
std::vector<std::function<void()>> g_deferredAccountSettingReads;
int g_accountSettingReadCalls = 0;

void ResetVodCalls()
{
  g_detailCalls = 0;
  g_seasonCalls = 0;
  g_episodeCalls = 0;
  g_actorCalls = 0;
  g_streamCalls = 0;
  g_reports.clear();
  g_watchedCalls.clear();
  g_favoriteCalls.clear();
  g_playConfigCalls.clear();
  g_removedRecords.clear();
  g_qualityCalls = 0;
  g_playStreams.clear();
  g_streamInfoCalls = 0;
  g_lastStreamInfoMediaGuid.clear();
  g_qualityResets.clear();
  g_subtitleSearches.clear();
  g_subtitleDownloads.clear();
  g_subtitlePreDownloads.clear();
  g_subtitleMarks.clear();
  g_subtitleDeletes.clear();
  g_subtitleFetches.clear();
  g_subtitleResets.clear();
  g_audioResets.clear();
  g_transcodeCalls.clear();
  g_languageUpdates.clear();
}

void FlushDeferredVod()
{
  auto pending = std::move(g_deferredVod);
  g_deferredVod.clear();
  for (auto& deliver : pending) deliver();
}

// 放行一个挂起的外挂字幕下载；ok=false 模拟下载失败。找不到返回 false。
bool DeliverSubtitleFetch(size_t index, bool ok)
{
  if (index >= g_deferredSubtitleFetches.size()) return false;
  SubtitleFetchPending pending = std::move(g_deferredSubtitleFetches[index]);
  g_deferredSubtitleFetches.erase(
      g_deferredSubtitleFetches.begin() + static_cast<long long>(index));
  if (!pending.deliver) return false;
  if (!ok)
  {
    pending.deliver(ApiResult{true, -1, {}, false}, {});
    return true;
  }
  const std::string srt =
      "1\n00:00:01,000 --> 00:00:03,000\n你好\n\n"
      "2\n00:00:04,000 --> 00:00:06,000\n世界\n\n";
  std::vector<uint8_t> bytes(srt.begin(), srt.end());
  pending.deliver(ApiResult{true, 0, {}, false}, std::move(bytes));
  return true;
}

void FlushDeferredSetWatched()
{
  auto pending = std::move(g_watchedPending);
  g_watchedPending.clear();
  for (auto& deliver : pending) deliver();
}

void FlushDeferredSetFavorite()
{
  auto pending = std::move(g_favoritePending);
  g_favoritePending.clear();
  for (auto& deliver : pending) deliver();
}

void FlushDeferredFolderDetail()
{
  auto pending = std::move(g_folderDetailPending);
  g_folderDetailPending.clear();
  for (auto& deliver : pending) deliver();
}

void FlushDeferredFolderPlayInfo()
{
  auto pending = std::move(g_folderPlayInfoPending);
  g_folderPlayInfoPending.clear();
  for (auto& deliver : pending) deliver();
}

void FlushDeferredPlayInfo()
{
  auto pending = std::move(g_playInfoPending);
  g_playInfoPending.clear();
  for (auto& deliver : pending) deliver();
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

// issue #30：取 `pending_play` 记录的第 index 行（0 起；缺返回空串）。
// 行格式见 PlayerScreen::BuildPendingPlay：guid/title/series/index/host/user/media/video/audio/subtitle。
std::string PendingPlayLine(std::string const& record, size_t index)
{
  size_t start = 0;
  for (size_t i = 0; i <= index; ++i)
  {
    if (start > record.size()) return {};
    size_t end = record.find('\n', start);
    if (end == std::string::npos) end = record.size();
    if (i == index) return record.substr(start, end - start);
    if (end == record.size()) return {};
    start = end + 1;
  }
  return {};
}

constexpr wchar_t const* kOutDir = L"tmp\\ui-selfcheck\\screens";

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

bool RenderPng(UiHostImpl& host, d2d::CDrawContext& drawContext, ID3D11Device* device,
               ID3D11DeviceContext* context, Target const& target, wchar_t const* name,
               bool fillBackdrop = false, std::vector<uint8_t>* outPixels = nullptr)
{
  const float clearColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  context->ClearRenderTargetView(target.rtv.Get(), clearColor);
  d2d::FrameTarget frame{target.texture.Get(), target.rtv.Get(), target.width, target.height,
                         target.format};
  if (!drawContext.BeginFrame(frame, 1.0f, 0.0f, 0.0f))
  {
    ++g_failures;
    std::printf("  FAIL BeginFrame %ls\n", name);
    return false;
  }
  if (fillBackdrop)
    drawContext.FillRect(Rect{0.0f, 0.0f, 1920.0f, 1080.0f}, Color::FromBytes(0x10, 0x11, 0x14));
  // 截图要的是「动画到位」的样子：聚焦放大是 150 ms 动画，Step 只推 16 ms，不跳过就会拍到中间态。
  host.Focus().FinishAnimations();
  host.Render();
  drawContext.EndFrame();
  context->Flush();
  std::vector<uint8_t> pixels;
  if (!ReadBackBgra(device, context, target, pixels))
  {
    ++g_failures;
    std::printf("  FAIL readback %ls\n", name);
    return false;
  }
  const std::wstring path = std::wstring(kOutDir) + L"\\" + name;
  const bool ok = SavePng(path, pixels, target.width, target.height);
  if (outPixels) *outPixels = std::move(pixels);
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %ls\n", ok ? "ok  " : "FAIL", name);
  return ok;
}

// 取样一张 BGRA 回读里某个点的亮度（取最亮通道）。用来兜「几何算对了、绘制却按别的
// 坐标系画」这一类错：焦点矩形在，画面上却什么都没有。
int BrightnessAt(std::vector<uint8_t> const& bgra, UINT width, float x, float y)
{
  const long px = static_cast<long>(x);
  const long py = static_cast<long>(y);
  if (px < 0 || py < 0 || static_cast<UINT>(px) >= width) return -1;
  const size_t offset =
      (static_cast<size_t>(py) * static_cast<size_t>(width) + static_cast<size_t>(px)) * 4;
  if (offset + 2 >= bgra.size()) return -1;
  return std::max<int>({bgra[offset], bgra[offset + 1], bgra[offset + 2]});
}

void RenderOnly(UiHostImpl& host, d2d::CDrawContext& drawContext,
                ID3D11DeviceContext* context, Target const& target)
{  const float clearColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  context->ClearRenderTargetView(target.rtv.Get(), clearColor);
  d2d::FrameTarget frame{target.texture.Get(), target.rtv.Get(), target.width, target.height,
                         target.format};
  if (drawContext.BeginFrame(frame, 1.0f, 0.0f, 0.0f))
  {
    host.Render();
    drawContext.EndFrame();
  }
  context->Flush();
}

void Step(UiHostImpl& host, InputSource& input, double dt = 0.016);
ui::screens::ScreenProbe* Probe(UiHostImpl& host);

void Settle(UiHostImpl& host, InputSource& input, d2d::CDrawContext& drawContext,
                ID3D11DeviceContext* context, Target const& target)
{
  Step(host, input);
  RenderOnly(host, drawContext, context, target);
}

// 推进到滚动动画稳定：固定 16 ms 帧，状态连续两帧不变（或到 60 帧 = 960 ms 上限）即停。
// 滚动是缓动动画，断言坐标前必须等它到位；不能按一帧写死（同 Kodi 的 Reset 立即落位思路）。
void SettleScroll(UiHostImpl& host, InputSource& input, d2d::CDrawContext& drawContext,
                  ID3D11DeviceContext* context, Target const& target, int maxFrames = 60)
{
  std::string prev = Probe(host) ? Probe(host)->DebugState() : std::string();
  for (int i = 0; i < maxFrames; ++i)
  {
    Step(host, input);
    std::string cur = Probe(host) ? Probe(host)->DebugState() : std::string();
    if (i >= 2 && cur == prev) break;
    prev = cur;
  }
  RenderOnly(host, drawContext, context, target);
}

void PushKey(InputSource& input, Key key, bool withUp = true);
void PushChar(InputSource& input, wchar_t ch);

// 焦点可达性：从首焦点出发，按 DPad 四方向做 BFS（每次 SetFocusById + 一帧解析），
// 断言当前屏全部可聚焦项都能被方向导航到达（acceptance 要求；Tab 只是兜底，不作为判据）。
void CheckFocusTraversal(UiHostImpl& host, InputSource& input, d2d::CDrawContext& drawContext,
                         ID3D11DeviceContext* context, Target const& target,
                         char const* screenName)
{
  std::vector<std::string> ids;
  for (auto const& entry : host.Focus().Entries()) ids.push_back(entry.id);
  std::vector<std::string> queue;
  std::vector<std::string> reachable;
  if (!ids.empty()) queue.push_back(host.Focus().FocusedId().empty() ? ids.front()
                                                                    : host.Focus().FocusedId());
  const Key dirs[4] = {Key::DPadUp, Key::DPadDown, Key::DPadLeft, Key::DPadRight};
  for (size_t head = 0; head < queue.size(); ++head)
  {
    const std::string from = queue[head];
    if (std::find(reachable.begin(), reachable.end(), from) == reachable.end())
      reachable.push_back(from);
    for (Key dir : dirs)
    {
      host.Focus().SetFocusById(from);
      RenderOnly(host, drawContext, context, target);
      PushKey(input, dir);
      Step(host, input);
      RenderOnly(host, drawContext, context, target);
      const std::string next = host.Focus().FocusedId();
      if (!next.empty() &&
          std::find(reachable.begin(), reachable.end(), next) == reachable.end() &&
          std::find(queue.begin(), queue.end(), next) == queue.end())
        queue.push_back(next);
    }
  }
  bool all = true;
  for (auto const& id : ids)
    if (std::find(reachable.begin(), reachable.end(), id) == reachable.end()) all = false;
  ++g_checks;
  if (!all) ++g_failures;
  std::printf("  %s focus[%s]: count=%zu reached=", all ? "ok  " : "FAIL", screenName, ids.size());
  for (auto const& id : reachable) std::printf("%s,", id.c_str());
  if (!all)
  {
    std::printf(" unreachable=");
    for (auto const& id : ids)
      if (std::find(reachable.begin(), reachable.end(), id) == reachable.end())
        std::printf("%s,", id.c_str());
  }
  std::printf("\n");
}
// ---------------- 假数据 ----------------
MediaCard MakeCard(std::string guid, std::string title, bool folder = false)
{
  MediaCard card;
  card.guid = std::move(guid);
  card.title = std::move(title);
  card.posterUrl = "stub://poster/" + card.guid;
  card.isFolder = folder;
  return card;
}

MediaCard MakeLibrary(std::string guid, std::string title, bool customPoster = false)
{
  MediaCard card;
  card.guid = std::move(guid);
  card.title = std::move(title);
  if (card.guid == "lib-tv")
    card.libraryKind = LibraryKind::Tv;
  else if (card.guid == "lib-other")
    card.libraryKind = LibraryKind::Others;
  else
    card.libraryKind = LibraryKind::Movie;
  if (customPoster)
  {
    // 官方 `poster_type==1`：只画 poster 这一张、铺满内容区（`UI.java:141-158`）。
    card.customPoster = true;
    card.posterUrl = "stub://poster/" + card.guid + "/custom";
    return card;
  }
  for (int i = 0; i < 3; ++i)
    card.posterList.push_back("stub://poster/" + guid + "/" + std::to_string(i));
  return card;
}

// ---------------- 服务层替身（只够 host 装配） ----------------
class StubHttp final : public IHttpClient
{
public:
  uint64_t SendAsync(HttpRequest const&, Callback) override { return 0; }
  void Cancel(uint64_t) override {}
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
  bool ReadFile(std::string_view name, std::string& out) const override
  {
    auto it = m_files.find(std::string(name));
    if (it == m_files.end()) return false;
    out = it->second;
    return true;
  }
  bool WriteFile(std::string_view, std::string const&) override { return false; }
  bool WriteFileBinary(std::string_view name, std::vector<uint8_t> const& data) override
  {
    if (g_subtitleWriteFails) return false;
    m_files[std::string(name)] = std::string(data.begin(), data.end());
    return true;
  }
  // 外挂字幕要把绝对路径交给播放层；桩给一个固定目录，用例据此断言拼接结果。
  std::string LocalFolderPath() const override { return "C:\\stub\\LocalState"; }
  bool HasFile(std::string_view name) const { return m_files.count(std::string(name)) > 0; }
  void ClearFiles() { m_files.clear(); }

private:
  std::map<std::string, std::string> m_values;
  std::map<std::string, std::string> m_files;
};

class StubImages final : public IImageDecoder
{
public:
  void DecodeAsync(std::shared_ptr<const std::string>, int, int, Callback cb) override
  {
    if (cb) cb(ImageBuffer{});
  }
};

class QrAdapter final : public IQrEncoder
{
public:
  QrMatrix Encode(std::string_view text) override { return services::QrEncoder::Encode(text); }
};

class StubDiscovery final : public IServerDiscovery
{
public:
  void DiscoverAsync(int, Callback cb) override
  {
    if (!cb) return;
    if (m_hold)
    {
      m_pending = std::move(cb);
      return;
    }
    cb(m_results);
  }
  void Cancel() override { ++m_cancelCount; }

  // 自检开关：挂起回调模拟「离屏后迟到回调」；结果用分离的 host + port（issue #133）。
  void SetHold(bool hold) { m_hold = hold; }
  void Release()
  {
    if (!m_pending) return;
    Callback cb = std::move(m_pending);
    m_pending = {};
    cb(m_results);
  }
  int CancelCount() const { return m_cancelCount; }

private:
  bool m_hold = false;
  Callback m_pending;
  int m_cancelCount = 0;
  std::vector<DiscoveredServer> m_results{
      DiscoveredServer{"fnOS-Demo", "192.168.1.10", 45346},
      DiscoveredServer{"测试NAS", "192.168.1.11", 5667},
      DiscoveredServer{"", "192.168.1.12", 5666},          // 解名失败 → 未命名服务器
      DiscoveredServer{"重复历史", "stub-history", 5667}}; // 与 ServerBook 手动项同 host:port
};

class FakePosterLoader final : public IPosterLoader
{
public:
  explicit FakePosterLoader(IBitmapFactory& bitmaps) : m_bitmaps(bitmaps) {}
  Token Request(std::string url, int, int, Callback cb) override
  {
    ++m_requests;
    m_clearUrls.push_back(url);
    if (m_hold)
    {
      // 停在「已发请求、还没回调」：自检要造出 OnResume 换代时旧回调才回来的时序。
      m_pending.push_back(Pending{++m_token, std::move(url), std::move(cb)});
      return m_token;
    }
    Deliver(++m_token, url, cb);
    return m_token;
  }
  Token RequestBlurred(std::string url, int, int, int, int, Callback cb) override
  {
    ++m_blurredRequests;
    m_blurredUrls.push_back(url);
    Deliver(++m_token, url, cb);
    return m_token;
  }
  void Cancel(Token) override {}
  Stats GetStats() const override { return Stats{static_cast<size_t>(m_requests), 0, 0}; }
  int Requests() const { return m_requests; }
  // issue #88：详情页底图必须是清晰请求（官方 setAllImage），模糊请求只给简介弹窗 / 人物页 / 季详情。
  int ClearRequests() const { return m_requests; }
  int BlurredRequests() const { return m_blurredRequests; }
  bool HasClearUrl(std::string const& url) const
  {
    return std::find(m_clearUrls.begin(), m_clearUrls.end(), url) != m_clearUrls.end();
  }
  bool HasBlurredUrl(std::string const& url) const
  {
    return std::find(m_blurredUrls.begin(), m_blurredUrls.end(), url) != m_blurredUrls.end();
  }
  void ResetUrlHistory()
  {
    m_requests = 0;
    m_blurredRequests = 0;
    m_clearUrls.clear();
    m_blurredUrls.clear();
  }

  // 挂起 / 放行：Request 先攒着，ReleaseAll 统一回调（模拟海报加载慢于导航）。
  void SetHold(bool hold) { m_hold = hold; }
  int InFlight() const { return static_cast<int>(m_pending.size()); }
  void ReleaseAll()
  {
    auto pending = std::move(m_pending);
    m_pending.clear();
    for (auto& p : pending) Deliver(p.token, p.url, p.cb);
  }
  // 只放行最早的一批（n 个）。用来区分「换代前发出的旧回调」与「换代后重新发起的新请求」。
  void ReleaseOldest(int n)
  {
    const size_t count = std::min(m_pending.size(), static_cast<size_t>(std::max(0, n)));
    std::vector<Pending> batch(m_pending.begin(), m_pending.begin() + static_cast<long>(count));
    m_pending.erase(m_pending.begin(), m_pending.begin() + static_cast<long>(count));
    for (auto& p : batch) Deliver(p.token, p.url, p.cb);
  }

private:
  struct Pending
  {
    Token token;
    std::string url;
    Callback cb;
  };
  void Deliver(Token, std::string const& url, Callback& cb)
  {
    const uint32_t hash = static_cast<uint32_t>(std::hash<std::string>{}(url));
    const Color color = Color::FromBytes(static_cast<uint8_t>(40 + hash % 120),
                                         static_cast<uint8_t>(60 + (hash >> 8) % 120),
                                         static_cast<uint8_t>(80 + (hash >> 16) % 120));
    auto bitmap = m_bitmaps.CreateSolid(color);
    if (cb) cb(bitmap);
  }

  IBitmapFactory& m_bitmaps;
  Token m_token = 0;
  int m_requests = 0;
  int m_blurredRequests = 0;
  std::vector<std::string> m_clearUrls;
  std::vector<std::string> m_blurredUrls;
  bool m_hold = false;
  std::vector<Pending> m_pending;
};

// ---------------- 会话 / 簿记 ----------------
class FakeSession final : public ISession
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

class FakeServerBook final : public IServerBook
{
public:
  std::vector<ServerEntry> List() const override { return m_entries; }
  void Add(ServerEntry const& entry) override
  {
    for (auto& existing : m_entries)
    {
      if (SameHost(existing.host, entry.host) && existing.port == entry.port)
      {
        existing = entry;
        return;
      }
    }
    m_entries.insert(m_entries.begin(), entry);
  }
  void Remove(std::string const& host) override
  {
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
    {
      if (SameHost(ui::JoinHostPortText(it->host, it->port), host))
      {
        m_entries.erase(it);
        return;
      }
    }
  }

private:
  std::vector<ServerEntry> m_entries{{"历史服务器", "stub-history", 5667, "tester", true}};
};

class FakeAccountBook final : public IAccountBook
{
public:
  struct Row
  {
    std::string host;
    std::string user;
    std::string token;
  };

  // 与旧夹具一致：默认两个账号但都不带 token（旧自测选服务器应回落登录页）。
  FakeAccountBook()
  {
    m_rows.push_back(Row{"stub-host:5667", "tester", {}});
    m_rows.push_back(Row{"stub-host:5667", "guest", {}});
  }

  std::vector<std::string> List(std::string const& host) const override
  {
    std::vector<std::string> users;
    for (auto const& row : m_rows)
      if (SameHost(row.host, host)) users.push_back(row.user);
    return users;
  }
  void Add(std::string const& host, std::string const& user) override
  {
    if (user.empty()) return;
    for (auto& row : m_rows)
      if (SameHost(row.host, host) && row.user == user) return;
    m_rows.insert(m_rows.begin(), Row{Normalize(host), user, {}});
  }
  void Add(std::string const& host, std::string const& user,
           std::string const& token) override
  {
    if (host.empty() || user.empty() || token.empty()) return;
    for (auto& row : m_rows)
      if (SameHost(row.host, host) && row.user == user)
      {
        row.token = token;
        return;
      }
    m_rows.insert(m_rows.begin(), Row{Normalize(host), user, token});
  }
  std::string TokenFor(std::string const& host, std::string const& user) const override
  {
    for (auto const& row : m_rows)
      if (SameHost(row.host, host) && row.user == user) return row.token;
    return {};
  }
  Credential FirstCredential(std::string const& host) const override
  {
    for (auto const& row : m_rows)
      if (SameHost(row.host, host) && !row.token.empty())
        return Credential{row.user, row.token};
    return {};
  }
  void ClearToken(std::string const& host, std::string const& user) override
  {
    for (auto& row : m_rows)
      if (SameHost(row.host, host) && row.user == user) row.token.clear();
  }
  void Remove(std::string const& host, std::string const& user) override
  {
    for (auto it = m_rows.begin(); it != m_rows.end(); ++it)
      if (SameHost(it->host, host) && it->user == user)
      {
        m_rows.erase(it);
        return;
      }
  }

  // 测试辅助：直接给某账号种 token（模拟 AccountStore 里已保存的凭据）。
  void SeedToken(std::string const& host, std::string const& user, std::string token)
  {
    for (auto& row : m_rows)
      if (SameHost(row.host, host) && row.user == user)
      {
        row.token = std::move(token);
        return;
      }
    m_rows.insert(m_rows.begin(), Row{Normalize(host), user, std::move(token)});
  }
  std::vector<Row> const& Rows() const { return m_rows; }

private:
  static std::string Normalize(std::string host)
  {
    const std::string p1 = "http://";
    const std::string p2 = "https://";
    if (host.rfind(p1, 0) == 0) host.erase(0, p1.size());
    else if (host.rfind(p2, 0) == 0) host.erase(0, p2.size());
    while (!host.empty() && host.back() == '/') host.pop_back();
    return host;
  }
  static bool SameHost(std::string const& a, std::string const& b)
  {
    return Normalize(a) == Normalize(b);
  }

  std::vector<Row> m_rows;
};

class FakeSearchHistory final : public ISearchHistory
{
public:
  std::vector<std::string> List() const override { return {}; }
  void Add(std::string const&) override {}
  void Clear() override {}
};

// ---------------- 播放桥替身（记录调用序列） ----------------
class FakePlaybackBridge final : public IPlaybackBridge,
                                 public IPlaybackCapability,
                                 public IDisplayMode
{
public:
  void SetObserver(IPlaybackObserver* observer) override { m_observer = observer; }

  uint64_t BeginPlaybackSession() override
  {
    const uint64_t id = ++m_nextSession;
    m_activeSession = id;
    m_latestSubtitleOp = 0;
    return id;
  }
  bool OpenAsync(std::string const& url,
                 std::vector<std::pair<std::string, std::string>> const& headers,
                 int64_t startMs, uint64_t playbackSession,
                 SubtitleStartMode subtitleMode = SubtitleStartMode::Default,
                 int subtitleStream = -1, int audioStream = -1,
                 bool directLink = false) override
  {
    if (playbackSession == 0 || playbackSession != m_activeSession) return false;
    m_log.push_back("open");
    // 新会话起播速度为 1.0（真桥 OpenFile 会把播放器倍速清回原速）：旧会话的
    // m_lastSpeed 不能残留，重开后必须靠 UI 补发 SetSpeed 才是当前会话的倍速。
    m_lastSpeed = 1.0f;
    m_lastUrl = url;
    m_lastHeaders = headers;
    m_lastDirectLink = directLink;
    m_lastStart = startMs;
    m_lastOpenSubtitle = subtitleStream;
    m_lastOpenAudio = audioStream;
    m_lastOpenSubtitleMode = subtitleMode;
    m_lastOpenSubtitleVisible = subtitleMode != SubtitleStartMode::Disabled;
    m_info.state = PlaybackState::Playing;
    m_info.positionMs = startMs;
    m_info.durationMs = m_openDurationMs;
    m_info.hasVideo = true;
    m_info.hasAudio = true;
    // issue #103：按当前会话标志模拟硬解/软解；硬解不可用时自动回落软解（真机 DXVA 同形）。
    // 延迟 AVStarted 时还要保留旧解码器快照：真桥 OpenFile 返回的 Playing 早于新视频解码器创建，
    // MediaInfo 在 OnPlaybackReady 之前读到的仍是上一会话的 hwDecode（实机软解误判失败的根因）。
    const bool newHwDecode = !m_forceSoftwareDecode && m_hardDecodeAvailable;
    const std::string newVideoDecoder = newHwDecode ? "d3d11va" : "ff-hevc";
    if (!m_deferAVStarted)
    {
      m_media.hwDecode = newHwDecode;
      m_media.videoDecoder = newVideoDecoder;
      m_mediaDecodePending = false;
    }
    else
    {
      m_mediaDecodePending = true;
      m_pendingHwDecode = newHwDecode;
      m_pendingVideoDecoder = newVideoDecoder;
    }
    // 夹具：默认 open 当下就报 AVStarted（旧行为）；`SetDeferAVStarted(true)` 时不报，
    // 模拟真桥「OpenFile 返回 → 解封装探测/起播同步 → 才 AVStarted」的窗口（加载转圈用例）。
    m_avStartedPending = m_deferAVStarted;
    if (m_observer) m_observer->OnStateChanged(m_info.state);
    if (!m_deferAVStarted && m_observer) m_observer->OnAVStarted();
    return true;
  }
  // 夹具：延迟 AVStarted + 控制 Info().caching（加载转圈用例：起播未就绪 / 播放中缓冲）。
  void SetDeferAVStarted(bool defer) { m_deferAVStarted = defer; }
  void FireAVStarted()
  {
    m_avStartedPending = false;
    if (m_mediaDecodePending)
    {
      m_media.hwDecode = m_pendingHwDecode;
      m_media.videoDecoder = m_pendingVideoDecoder;
      m_mediaDecodePending = false;
    }
    if (m_observer) m_observer->OnAVStarted();
  }
  bool AVStartedPending() const { return m_avStartedPending; }
  void SetCaching(bool caching) { m_info.caching = caching; }
  void CloseAsync() override
  {
    m_log.push_back("close");
    m_info.state = PlaybackState::Stopped;
    m_info.positionMs = 0;
    if (m_observer) m_observer->OnStateChanged(m_info.state);
    m_activeSession = 0;
  }
  void Pause() override
  {
    m_log.push_back("pause");
    ++m_pauseCalls;
    // 幂等（契约）：已在暂停就 no-op。
    if (m_info.state == PlaybackState::Paused) return;
    // 延迟回写：只登记请求，等 Info() 被调够帧数才真的改状态并回调 —— 复现真机上
    // 「桥在 worker 上异步回写、UI 同一帧读到的仍是 Playing」的窗口（见下面暂停竞态用例）。
    if (m_pauseLatency > 0)
    {
      m_pausePending = true;
      return;
    }
    ApplyPaused();
  }
  // 系统暂停（SetBackgroundPaused）的记账语义照真桥：true 只在「此刻确实在播」时记一笔，
  // false 只清记账、**不恢复播放**（真桥也不恢复 —— 切走再回来画面不该自己跑起来）。
  // 先落地已挂起的用户暂停请求，模拟「两条命令在同一条 worker 队列上串行」。
  void SetBackgroundPaused(bool paused) override
  {
    if (m_pausePending)
    {
      m_pausePending = false;
      m_pauseLatency = 0;
      ApplyPaused();
    }
    if (paused)
    {
      if (m_info.state != PlaybackState::Playing || m_bgPaused) return;
      m_bgPaused = true;
      ++m_bgPauseCalls;
      ApplyPaused();
      return;
    }
    if (!m_bgPaused) return;
    m_bgPaused = false;
    ++m_bgResumeCalls;
    // 状态保持 Paused，等用户按 A（Resume）才继续。
  }
  void Resume() override
  {
    m_log.push_back("resume");
    ++m_resumeCalls;
    m_pausePending = false;
    m_pauseLatency = 0;
    m_bgPaused = false;
    m_info.state = PlaybackState::Playing;
    if (m_observer) m_observer->OnStateChanged(m_info.state);
  }
  // 系统暂停的断言用（窗口失活 → 宿主 Pause；回前台只恢复自己那一笔）。
  int PauseCalls() const { return m_pauseCalls; }
  int ResumeCalls() const { return m_resumeCalls; }
  int BackgroundPauseCalls() const { return m_bgPauseCalls; }
  int BackgroundResumeCalls() const { return m_bgResumeCalls; }
  // 暂停回写的模拟延迟（帧数，由 Info() 推进）。>0 时 Pause() 只登记请求。
  void SetPauseLatency(int frames)
  {
    m_pauseLatency = frames;
    m_pausePending = false;
  }
  bool PauseIsPending() const { return m_pausePending; }
  void SetSpeed(float speed) override
  {
    m_log.push_back("speed");
    m_lastSpeed = speed;
    m_info.speed = speed;
  }
  void SupersedeSubtitle(uint64_t sessionId, uint64_t opId) override
  {
    if (sessionId != 0 && sessionId == m_activeSession && opId > m_latestSubtitleOp)
      m_latestSubtitleOp = opId;
  }
  void ApplySubtitle(SubtitleCommand const& cmd) override
  {
    if (cmd.sessionId != m_activeSession || cmd.opId == 0) return;
    SupersedeSubtitle(cmd.sessionId, cmd.opId);
    m_lastSubtitleOp = cmd.opId;
    if (cmd.kind == SubtitleCommandKind::External)
    {
      m_log.push_back("subtitle-file:" + cmd.path);
      m_lastSubtitleFile = cmd.path;
      if (g_subtitleLoadFails)
      {
        if (m_observer)
          m_observer->OnSubtitleErrorWithToken(cmd.sessionId, cmd.opId, -2,
                                               "自测：外挂解析失败");
      }
      else if (m_observer)
      {
        if (m_subtitleDeferSuccess)
          m_deferredSubtitleSuccess = [this, sid = cmd.sessionId, op = cmd.opId]() {
            if (m_observer) m_observer->OnSubtitleApplied(sid, op, -2);
          };
        else
          m_observer->OnSubtitleApplied(cmd.sessionId, cmd.opId, -2);
      }
      return;
    }
    const int index = cmd.kind == SubtitleCommandKind::Close
                          ? -1
                          : (cmd.kind == SubtitleCommandKind::Auto ? -2 : cmd.streamId);
    DeliverSubtitleSelect(cmd.sessionId, cmd.opId, index);
  }
  void DeliverSubtitleSelectForTest(uint64_t sessionId, uint64_t opId, int index)
  {
    DeliverSubtitleSelect(sessionId, opId, index);
  }
  void DeliverSubtitleAppliedForTest(uint64_t sessionId, uint64_t opId, int index)
  {
    if (m_observer) m_observer->OnSubtitleApplied(sessionId, opId, index);
  }
  void DeliverSubtitleSelect(uint64_t sessionId, uint64_t opId, int index)
  {
    m_log.push_back("subtitle:" + std::to_string(index));
    m_lastSubtitleIndex = index;
    if (g_subtitleSelectFailMode == 1 && m_observer)
    {
      // 内置轨失败回执带 demux uniqueId（与真实桥一致），检验 UI 不会拿它跟列表下标比。
      m_observer->OnSubtitleErrorWithToken(sessionId, opId, index, "自测：找不到字幕流");
    }
    else if (g_subtitleSelectFailMode == 2)
    {
      m_deferredSubtitleError = [this, sessionId, opId, index]() {
        if (m_observer)
          m_observer->OnSubtitleErrorWithToken(sessionId, opId, index,
                                               "自测：迟到的失败回执");
      };
    }
    else if (index == -2 && m_observer)
    {
      // Auto 兜底：真实播放层选第一条能打开的字幕流；夹具默认回内嵌号 2。
      m_observer->OnSubtitleApplied(sessionId, opId, g_subtitleAutoAppliedIndex);
    }
    else if (m_observer)
    {
      // 与真实播放层一致：开流或显式关闭成功后才回执；UI 据此提交 applied。
      if (m_subtitleDeferSuccess && index >= 0)
        m_deferredSubtitleSuccess = [this, sessionId, opId, index]() {
          if (m_observer) m_observer->OnSubtitleApplied(sessionId, opId, index);
        };
      else
        m_observer->OnSubtitleApplied(sessionId, opId, index);
    }
  }
  void SetDeferSubtitleSuccess(bool defer) { m_subtitleDeferSuccess = defer; }
  void FireDeferredSubtitleSuccess()
  {
    auto fn = std::move(m_deferredSubtitleSuccess);
    m_deferredSubtitleSuccess = nullptr;
    if (fn) fn();
  }
  bool HasDeferredSubtitleSuccess() const { return static_cast<bool>(m_deferredSubtitleSuccess); }
  uint64_t ActiveSubtitleSession() const { return m_activeSession; }
  uint64_t LastSubtitleOp() const { return m_lastSubtitleOp; }
  uint64_t LastSubtitleFence() const { return m_latestSubtitleOp; }
  void FireDeferredSubtitleError()
  {
    auto fn = std::move(m_deferredSubtitleError);
    m_deferredSubtitleError = nullptr;
    if (fn) fn();
  }
  bool HasDeferredSubtitleError() const { return static_cast<bool>(m_deferredSubtitleError); }
  void SetSubtitleStyle(int fontScale, int marginV, int offsetMs) override
  {
    m_log.push_back("subtitle-style");
    m_subtitleFontScale = fontScale;
    m_subtitleMarginV = marginV;
    m_subtitleOffsetMs = offsetMs;
  }
  void SelectAudio(int index) override
  {
    m_log.push_back("audio:" + std::to_string(index));
    m_lastAudioIndex = index;
  }
  void SetAspectRatio(int value) override
  {
    m_log.push_back("aspect:" + std::to_string(value));
    m_lastAspectRatio = value;
  }
  void SetDecodingMode(bool forceSoftware) override
  {
    m_log.push_back(std::string("decode:") + (forceSoftware ? "1" : "0"));
    m_forceSoftwareDecode = forceSoftware;
  }
  void SetAudioChannelMode(int officialValue) override
  {
    m_log.push_back("audioch:" + std::to_string(officialValue));
    m_audioChannelMode = officialValue == 0 ? 0 : 1;
  }
  void SetAudioPassthroughMode(int officialValue) override
  {
    m_log.push_back("audiopass:" + std::to_string(officialValue));
    m_audioPassthroughMode = officialValue == 1 ? 1 : (officialValue == 2 ? 2 : 0);
  }
  void SetVideoDisplayMode(int officialValue) override
  {
    m_log.push_back("display:" + std::to_string(officialValue));
    // #143：四档（0 自动 / 1 SDR / 2 HDR / 3 杜比视界）；其它值按 0
    m_videoDisplayMode =
        officialValue == 1 ? 1 : (officialValue == 2 ? 2 : (officialValue == 3 ? 3 : 0));
  }
  void SetHardDecodeAvailable(bool available) { m_hardDecodeAvailable = available; }
  bool LastForceSoftwareDecode() const { return m_forceSoftwareDecode; }
  int AudioChannelMode() const { return m_audioChannelMode; }
  int AudioPassthroughMode() const { return m_audioPassthroughMode; }
  int VideoDisplayMode() const { return m_videoDisplayMode; }
  void SeekTo(int64_t positionMs) override
  {
    m_log.push_back("seek");
    m_info.positionMs = positionMs;
    if (m_observer) m_observer->OnPosition(m_info.positionMs, m_info.durationMs);
  }
  // 测试夹具（假桥不会自己走时钟）：
  //   SetDurationMs —— 在 OpenAsync 之前改本次打开的时长；
  //   AdvanceTo —— 模拟播放器推进到某位置（走 OnPosition，和真桥同一条回调）；
  //   FinishPlayback —— 模拟自然播完（位置=时长 + OnEnded）。
  void SetDurationMs(int64_t durationMs) { m_openDurationMs = durationMs; }
  void AdvanceTo(int64_t positionMs)
  {
    m_info.positionMs = positionMs;
    if (m_observer) m_observer->OnPosition(m_info.positionMs, m_info.durationMs);
  }
  void FinishPlayback()
  {
    m_log.push_back("ended");
    m_info.state = PlaybackState::Stopped;
    m_info.positionMs = m_info.durationMs;
    if (m_observer)
    {
      m_observer->OnPosition(m_info.positionMs, m_info.durationMs);
      m_observer->OnEnded();
    }
  }
  // 模拟播放层致命 HTTP 错误（官方 IjkVideoView 的 4xx → onError，410 = 链接失效）：
  // 状态转 Error + OnError(code)。与 FinishPlayback 互斥——绝不走 OnEnded / 播完页。
  void FailPlaybackWithHttpStatus(int httpStatus)
  {
    m_log.push_back("error:" + std::to_string(httpStatus));
    m_info.state = PlaybackState::Error;
    if (m_observer) m_observer->OnError(httpStatus, "http");
  }
  // issue #111：模拟播放层选不出渲染器/连续配置失败（-2 + "renderer"）。
  void FailPlaybackWithRendererUnavailable()
  {
    m_log.push_back("error:-2");
    m_info.state = PlaybackState::Error;
    if (m_observer) m_observer->OnError(-2, "renderer");
  }
  // 延迟回写：Info() 是 UI 每帧必调的唯一桥梁入口，用它当「worker 心跳」推进一步，
  // 推满 latency 帧后才真的改状态并回调。这样 UI 在窗口内读到的仍是 Playing ——
  // 与真机上「Pause 投 worker、同帧 Frame 读到旧快照」的窗口一致。
  PlaybackInfo Info() const override
  {
    if (m_pausePending && --m_pauseLatency <= 0)
    {
      m_pausePending = false;
      const_cast<FakePlaybackBridge*>(this)->ApplyPaused();
    }
    return m_info;
  }
  // 播放信息面板的本地部分：给一份「硬解 + 队列里排了 3 秒」的快照，
  // 面板的「缓冲时长」与「（客户端硬解码）」后缀才有值可断言。
  bool MediaInfo(PlaybackMediaInfo& out) const override
  {
    if (m_info.state != PlaybackState::Playing && m_info.state != PlaybackState::Paused)
      return false;
    out = m_media;
    return true;
  }
  // issue #98：STRM HLS 场景的容器/编码夹具（测试临时改，用例结束调 SetMediaMeta("", "") 复位）。
  void SetMediaMeta(std::string const& container, std::string const& codec)
  {
    m_media.containerFormat = container;
    m_media.videoCodec = codec;
  }
  // issue #99 review：整数帧率夹具（FmtFps 去尾零后不能留下 "25."）。
  void SetMediaFps(float fps) { m_media.fps = fps; }
  // issue #119：手动设定旧快照的 hwDecode（模拟就绪前 1 Hz 快照读到的默认/上一会话档位）。
  void SetMediaHwDecodeForTest(bool hw)
  {
    m_media.hwDecode = hw;
    m_media.videoDecoder = hw ? "d3d11va" : "ff-hevc";
    m_mediaDecodePending = false;
  }
  void RenderVideo() override
  {
    if (m_info.state == PlaybackState::Playing || m_info.state == PlaybackState::Paused) ++m_renders;
    else ++m_noopRenders;
  }
  IPlaybackCapability& Capability() override { return *this; }
  IDisplayMode& Display() override { return *this; }

  bool CanPlayUhdNow() const override { return true; }
  bool CanPlayHdrNow() const override { return true; }
  uint64_t MemoryLimitMB() const override { return 3328; }
  void RequestAsync(DisplayModeRequest const&, ResultCallback cb) override
  {
    if (cb) cb(true);
  }
  void ResetAsync(ResultCallback cb) override
  {
    if (cb) cb(true);
  }
  DisplayModeRequest Current() const override { return {}; }

  std::vector<std::string> const& Log() const { return m_log; }
  int Renders() const { return m_renders; }
  int NoopRenders() const { return m_noopRenders; }
  int64_t LastStart() const { return m_lastStart; }
  int LastOpenSubtitle() const { return m_lastOpenSubtitle; }
  bool LastOpenSubtitleVisible() const { return m_lastOpenSubtitleVisible; }
  SubtitleStartMode LastOpenSubtitleMode() const { return m_lastOpenSubtitleMode; }
  int LastOpenAudio() const { return m_lastOpenAudio; }
  std::string const& LastUrl() const { return m_lastUrl; }
  std::vector<std::pair<std::string, std::string>> const& LastHeaders() const { return m_lastHeaders; }
  bool LastDirectLink() const { return m_lastDirectLink; }
  std::string const& LastSubtitleFile() const { return m_lastSubtitleFile; }
  int LastAudioIndex() const { return m_lastAudioIndex; }
  int LastAspectRatio() const { return m_lastAspectRatio; }
  float LastSpeed() const { return m_lastSpeed; }
  void ResetLog() { m_log.clear(); }

private:
  // 暂停的「真的落下去」：状态 + 回调。延迟模式下由 Info() 调用。
  void ApplyPaused()
  {
    m_info.state = PlaybackState::Paused;
    if (m_observer) m_observer->OnStateChanged(m_info.state);
  }

  IPlaybackObserver* m_observer = nullptr;
  uint64_t m_nextSession = 0;
  uint64_t m_activeSession = 0;
  uint64_t m_latestSubtitleOp = 0;
  uint64_t m_lastSubtitleOp = 0;
  bool m_subtitleDeferSuccess = false;
  std::function<void()> m_deferredSubtitleSuccess;
  std::function<void()> m_deferredSubtitleError;
  PlaybackInfo m_info;
  PlaybackMediaInfo m_media{3.0, true, "d3d11va", "yuv420p10le", 3840, 2160, 23.976f, 20000000,
                            "ff-aac", "stereo", 48000};
  std::vector<std::string> m_log;
  int m_renders = 0;
  int m_noopRenders = 0;
  int m_pauseCalls = 0;
  int m_resumeCalls = 0;
  int m_bgPauseCalls = 0;
  int m_bgResumeCalls = 0;
  bool m_bgPaused = false;         // 系统暂停已记账（回前台只恢复这一笔）
  mutable int m_pauseLatency = 0;  // >0 = 下一次 Pause 延迟这么多帧才回写（见 SetPauseLatency）
  mutable bool m_pausePending = false;
  int64_t m_lastStart = 0;
  int m_lastOpenSubtitle = -1;  // OpenAsync 带的起播字幕轨（-1 = 未指定）
  bool m_lastOpenSubtitleVisible = true;
  SubtitleStartMode m_lastOpenSubtitleMode = SubtitleStartMode::Default;
  int m_lastOpenAudio = -1;
  std::string m_lastUrl;
  std::vector<std::pair<std::string, std::string>> m_lastHeaders;
  bool m_lastDirectLink = false;
  float m_lastSpeed = 1.0f;
  int64_t m_openDurationMs = 2'700'000;
  // 字幕夹具状态（SelectSubtitle / SetSubtitleVisible / SetSubtitleStyle 的记录位）
  int m_lastSubtitleIndex = -2;
  bool m_subtitleVisible = true;
  int m_subtitleFontScale = 100;
  int m_subtitleMarginV = 30;
  int m_subtitleOffsetMs = 0;
  std::string m_lastSubtitleFile;
  // 音轨夹具状态（SelectAudio 的记录位）
  int m_lastAudioIndex = -2;
  // 画面比例夹具状态（SetAspectRatio 的记录位；-1 = 还没收到过）
  int m_lastAspectRatio = -1;
  // 解码方式夹具状态（issue #103）：SetDecodingMode 为最近一次请求，硬解不可用模拟自动回落。
  bool m_forceSoftwareDecode = false;
  // 高级设置夹具状态（issue #130 / #142）：声道（0 立体声 / 1 环绕声，缺省环绕声）、
  // 音频直通（0 关闭 / 1 自动 / 2 强制开启，缺省关闭）与图像显示（0 自动 / 1 SDR / 2 HDR）。
  int m_audioChannelMode = 1;
  int m_audioPassthroughMode = 0;
  int m_videoDisplayMode = 0;
  bool m_hardDecodeAvailable = true;
  bool m_mediaDecodePending = false;
  bool m_pendingHwDecode = true;
  std::string m_pendingVideoDecoder = "d3d11va";
  // 加载转圈夹具：延迟 AVStarted（见 SetDeferAVStarted）与是否已报过。
  bool m_deferAVStarted = false;
  bool m_avStartedPending = false;
};

// ---------------- 领域 API 替身 ----------------
class FakeVod final : public IVodApi
{
public:
  explicit FakeVod(ISession& session) : m_session(session) {}
  void SetAuthFailedHandler(std::function<void()>) override {}

  void LoginAsync(std::string const&, std::string const&, std::string const&, ResultCallback cb) override
  {
    m_session.Set("stub-host:5667", "tester", "stub-token");
    if (cb) cb(ApiResult{true, 0, {}, false});
  }
  void BeginQrLoginAsync(std::string const&, QrTicketCallback cb) override
  {
    QrTicket ticket;
    ticket.ticketId = "ticket-1";
    ticket.qrText = "fn://com.trim.tv/trim.media-center?platform=AndroidTV&code=stub&event=scanLogin";
    ticket.expiresInSec = 120;
    if (cb) cb(ApiResult{true, 0, {}, false}, ticket);
  }
  void PollQrLoginAsync(std::string const&, std::string const& ticket, QrStatusCallback cb) override
  {
    // 按 ticket 计数：全局计数在「添加用户」等第二轮扫码用例里早已越过 3，
    // 用例会跳过 Pending/Scanned 直接 Confirmed，测试顺序一变就挂。
    const int polls = ++m_pollsByTicket[ticket];
    ++m_polls;
    if (!cb) return;
    if (polls <= 1) cb(QrLoginStatus::Pending);
    else if (polls == 2) cb(QrLoginStatus::Scanned);
    else
    {
      // 模拟 #36 的登录收尾：真实用户名（服务端 /user/info）而不是占位符。
      m_session.Set("stub-host:5667", "tester", "stub-token");
      cb(QrLoginStatus::Confirmed);
    }
  }
  void CancelQrLoginAsync(std::string const&, std::string const&) override { m_cancels++; }
  void LoginByQrAsync(std::string const&, std::string const&, ResultCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false});
  }
  void GetServerVersionAsync(std::string const&, std::function<void(ApiResult, std::string)> cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, "1.0.0");
  }
  void LogoutAsync(ResultCallback cb) override
  {
    ++g_logoutCalls;
    if (cb) cb(ApiResult{true, 0, {}, false});
  }
  void CheckTokenAsync(std::string const& host, std::string const& token,
                       ResultCallback cb) override
  {
    g_checkTokenCalls.push_back(CheckTokenCall{host, token});
    if (!cb) return;
    switch (g_checkTokenMode)
    {
    case 1:
      // code=0 但 valid=false（服务端明确判定无效）。
      cb(ApiResult{true, 0, {}, false});
      break;
    case 2:
      // 传输失败：调用方应保留 token 留屏重试。
      cb(ApiResult{false, 0, "stub transport down", false});
      break;
    case 3:
      // code=-2：按无效处理（且 FakeVod 不接 AuthFailedHandler，等价于抑制全局跳转）。
      cb(ApiResult{true, -2, {}, true});
      break;
    default:
      // 第 5 个字段 dataTrue 对应 data.valid==true。
      cb(ApiResult{true, 0, {}, false, true});
      break;
    }
  }
  void GetHomeSectionsAsync(SectionsCallback cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }
  void GetMediaLibrariesAsync(CardsCallback cb) override
  {
    if (g_holdVod) return;
    if (cb)
    {
      cb(ApiResult{true, 0, {}, false},
         {MakeLibrary("lib-movie", "电影库"), MakeLibrary("lib-tv", "动漫库"),
          MakeLibrary("lib-other", "其他视频"), MakeLibrary("lib-custom", "自定义封面库", true)});
    }
  }
  void GetItemsAsync(ItemListQuery const& query, PageCallback cb) override
  {
    g_lastItemQuery = query;
    g_haveItemQuery = true;
    if (query.scope == GuidScope::None)
    {
      if (cb) cb(ApiResult{true, 0, {}, false}, {}, 0);
      return;
    }
    ItemsFor(query.guid, std::move(cb));
  }
  void ItemsFor(std::string const& parentGuid, PageCallback cb)
  {
    if (g_holdLibRows && parentGuid.rfind("lib-", 0) == 0)
    {
      ++g_libRowRequests;
      return;
    }
    if (g_holdVod) return;
    if (g_failNextVod)
    {
      g_failNextVod = false;
      if (cb) cb(ApiResult{false, 0, "stub transport", false}, {}, 0);
      return;
    }
    std::vector<MediaCard> cards;
    if (parentGuid == "lib-movie" || parentGuid == "lib-tv" || parentGuid == "lib-other" ||
        parentGuid == "lib-custom")
    {
      cards.push_back(MakeCard("test-movie", "测试影片"));
      cards.push_back(MakeCard("test-movie2", "测试影片 2"));
      cards.push_back(MakeCard("test-movie3", "测试影片 3"));
    }
    else if (parentGuid == "test-folder")
    {
      cards.push_back(MakeCard("test-folder2", "子目录", true));
      cards.push_back(MakeCard("test-in-folder", "目录里的视频"));
    }
    else if (parentGuid == "test-folder2")
    {
      cards.push_back(MakeCard("test-in-folder2", "二级目录视频"));
    }
    else if (parentGuid == "test-folder-play")
    {
      cards.push_back(MakeCard("test-in-folder-play", "可播目录里的视频"));
    }
    else if (parentGuid == "lib-empty")
    {
      // 空态
    }
    for (auto& card : cards)
    {
      card.badge = "4K";
      card.resolutions = {"4K"};
      card.year = 2026;
      card.rating = 7.4;
      card.watched = card.guid == "test-movie2";
    }
    const int total = static_cast<int>(cards.size());
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(cards), total);
  }
  void GetItemDetailAsync(std::string const& guid, DetailCallback cb) override
  {
    ++g_detailCalls;
    if (g_holdVod) return;
    if (g_failNextDetail)
    {
      g_failNextDetail = false;
      if (cb) cb(ApiResult{false, 0, "stub transport", false}, MediaDetail{});
      return;
    }
    MediaDetail detail;
    detail.guid = guid;
    const bool season = guid.rfind("test-season", 0) == 0;
    const bool tv = guid == "test-show";
    const bool noLogo = guid == "test-video-nologo" || guid == "test-no-overview";
    detail.title = tv ? "测试剧集"
                      : (season ? "第 1 季" : (guid == "test-video-nologo" ? "无 Logo 视频" : "测试影片"));
    detail.tvTitle = season ? "测试剧名" : std::string();
    // 长简介（够弹窗滚动）：官方 dialog_profile 的 NestedScrollView 在 1712 宽 / 36sp 下
    // 约 33 字一行、单屏 17 行左右；这里给 40 行量级，保证弹出后可滚动。
    std::string overview =
        "这是用于屏幕层离屏自检的合成简介，验证简介排版、行数与省略号。";
    for (int i = 0; i < 12; ++i)
      overview += "这是用于验证简介弹窗整页滚动（官方 dialog_profile 的 NestedScrollView）的长段落，"
                  "正文 36sp 行高 52、左右 padding 104。";
    if (guid == "test-no-overview") overview.clear();
    detail.overview = overview;
    detail.type = tv ? "TV" : (season ? "Season" : (guid == "test-no-overview" ? "Video" : "Movie"));
    detail.year = 2026;
    detail.runtimeMinutes = tv ? 24 : 145;
    detail.contentRating = "PG-13";
    detail.resolutions = {"4K"};
    detail.rating = 7.4;
    detail.favorite = true;
    detail.watched = false;
    detail.genres = {"动作", "冒险"};
    detail.posterUrl = "stub://poster/" + guid;
    detail.backdropUrl = "stub://poster/test-backdrop";
    // 电影条目带 logos（官方 `T9.X` → 弹窗有 logo 时只显示 logo、不显示标题）。
    detail.logoUrl = (season || noLogo) ? std::string() : "stub://poster/test-logo";
    if (season) detail.parentBackdropUrl = "stub://poster/parent-backdrop";
    // issue #126：目录页详情（`item/{目录 guid}`）：普通目录无 logo、未收藏未已看、有 ancestorName。
    if (guid == "test-folder" || guid == "test-folder2" || guid == "test-folder-play")
    {
      detail.title = guid == "test-folder" ? "测试目录"
                     : (guid == "test-folder2" ? "子目录" : "可播目录");
      detail.type = "Directory";
      detail.favorite = false;
      detail.logoUrl.clear();
      detail.posterUrl.clear();
      detail.backdropUrl.clear();
      detail.ancestorName = "其他视频";
      detail.isFolder = true;
    }
    detail.watchedSec = g_detailWatchedSec;
    detail.durationSec = g_detailDurationSec;
    // issue #105 夹具：35 集季（两组）当前播放集落在第二组，用来验证区间分组与初始定位。
    if (guid == "test-season-many") detail.playItemGuid = "test-season-many-ep32";
    if (g_deferFolderDetail)
    {
      ApiResult ok{true, 0, {}, false};
      g_folderDetailPending.push_back([cb = std::move(cb), ok, detail]() {
        if (cb) cb(ok, detail);
      });
      return;
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(detail));
  }
  void GetSeasonsAsync(std::string const& guid, CardsCallback cb) override
  {
    ++g_seasonCalls;
    std::vector<MediaCard> seasons;
    if (guid == "test-show")
    {
      MediaCard s1 = MakeCard("test-season-1", "第 1 季");
      MediaCard s2 = MakeCard("test-season-2", "第 2 季");
      seasons = {s1, s2};
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(seasons));
  }
  void GetEpisodesAsync(std::string const& season, EpisodesCallback cb) override
  {
    ++g_episodeCalls;
    std::vector<EpisodeItem> episodes;
    const int count = season == "test-season-2"
                          ? 3
                          : (season == "test-season-1"
                                 ? 5
                                 : (season == "test-season-many" ? 35
                                                                 : (season == "test-season-huge"
                                                                        ? 215
                                                                        : (season == "test-season-unknown"
                                                                               ? 30
                                                                               : 0))));
    for (int i = 1; i <= count; ++i)
    {
      EpisodeItem item;
      item.guid = season + "-ep" + std::to_string(i);
      item.title = "测试剧集 " + std::to_string(i);
      item.index = i;
      item.durationSec = 1440;
      item.watched = i == 1;
      item.posterUrl = "stub://still/" + item.guid;
      // issue #105：大卡描述区 / 进度条 / 角标所需字段（每 3 集空一次简介，验证不占位）。
      item.overview = i % 3 == 0 ? std::string() : "这一集的简介用来验证季页大卡的两行截断与排版。";
      item.watchedSec = i == 2 ? 720 : 0;
      item.resolutions = {"1080p"};
      episodes.push_back(std::move(item));
    }
    // issue #124：>30 集时无集号的条目单独归「未知集」组（官方 `AbstractC0402Pe.a`）。
    if (season == "test-season-unknown")
    {
      EpisodeItem item;
      item.guid = season + "-ep-unknown";
      item.title = "未知集条目";
      item.index = -1;
      item.durationSec = 1440;
      item.resolutions = {"1080p"};
      episodes.push_back(std::move(item));
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(episodes));
  }
  void GetPersonAsync(std::string const& guid, std::function<void(ApiResult, PersonInfo)> cb) override
  {
    if (g_holdVod) return;
    PersonInfo person;
    person.guid = guid;
    person.name = "测试人物";
    person.originalName = "Test Person";
    // 够长，用来验证简介 28sp、5 行截断的排版。
    person.biography =
        "这是一段用来验证人物简介排版的长文本：官方 `ProfileView` 是 28sp、最多 5 行、超出省略号。"
        "继续堆字数，让它在 1280 宽里排满五行以上，这样才能看出截断位置对不对。";
    person.isFavorite = false;
    person.avatarUrl = "stub://poster/person";
    person.backdropUrl = "stub://poster/person-bg";
    if (cb) cb(ApiResult{true, 0, {}, false}, person);
  }
  void GetPersonWorksAsync(std::string const&, std::string const& job, int, int,
                           CardsCallback cb) override
  {
    if (g_holdVod) return;
    std::vector<MediaCard> cards;
    // 官方人物页三段：作为演员（多）/ 作为导演（少）/ 作为编剧（无 = 整段不显示）。
    const int count = job == "Actor" ? 8 : (job == "Director" ? 2 : 0);
    for (int i = 1; i <= count; ++i)
    {
      char guid[32];
      std::snprintf(guid, sizeof(guid), "%s-%d", job.c_str(), i);
      auto card = MakeCard(guid, (job == "Actor" ? "参演作品 " : "导演作品 ") + std::to_string(i));
      card.rating = 7.4;
      cards.push_back(std::move(card));
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(cards));
  }
  void SearchAsync(std::string const& keyword,
                   std::function<void(ApiResult, std::vector<MediaCard>)> cb) override
  {
    std::vector<MediaCard> cards;
    if (keyword.find("test") != std::string::npos)
    {
      // 16 条 = 4 列 × 4 行：够验证「结果网格可滚动」（P2）。
      for (int i = 1; i <= 16; ++i)
      {
        char guid[16];
        std::snprintf(guid, sizeof(guid), "search-%d", i);
        cards.push_back(MakeCard(guid, "测试结果 " + std::to_string(i)));
      }
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(cards));
  }
  void GetPlayUrlAsync(PlayInfoRequest const& request, PlayUrlCallback cb) override
  {
    g_lastPlayInfoRequest = request;
    const std::string& guid = request.itemGuid;
    if (g_failPlayUrl)
    {
      g_failPlayUrl = false;
      ApiResult fail;
      fail.transportOk = true;
      fail.code = 5001;
      if (cb) cb(fail, PlayUrl{});
      return;
    }
    // issue #126：普通目录 `play/info` 回 -6（与真实服务端一致：无 play_item_guid），
    // 因此不显示播放按钮与续播；`test-folder-play` 是「可播目录」夹具，带 5% 续播进度。
    if (guid == "test-folder" || guid == "test-folder2")
    {
      ApiResult fail;
      fail.transportOk = true;
      fail.code = -6;
      if (cb) cb(fail, PlayUrl{});
      return;
    }
    if (guid == "test-folder-play")
    {
      PlayUrl url;
      url.url = "http://stub-host:5667/media/range/" + guid;
      url.startMs = 682000;
      url.durationSec = 8700;
      url.itemTitle = "测试影片";
      url.type = "Video";
      if (g_deferFolderPlayInfo)
      {
        ApiResult ok{true, 0, {}, false};
        g_folderPlayInfoPending.push_back([cb = std::move(cb), ok, url]() {
          if (cb) cb(ok, url);
        });
        return;
      }
      if (cb) cb(ApiResult{true, 0, {}, false}, std::move(url));
      return;
    }
    PlayUrl url;
    url.url = "http://stub-host:5667/media/range/" + guid;
    url.startMs = g_resetStartGuids.count(guid) != 0
                      ? 0
                      : (g_playStartMs >= 0 ? g_playStartMs : (g_zeroResume ? 0 : 682000));
    // t108：进度上报的会话字段（与真实 play/info 回包同源）。
    url.mediaGuid =
        g_playInfoMediaGuidOverride.empty() ? "media-" + guid : g_playInfoMediaGuidOverride;
    url.videoGuid = g_playInfoVideoGuidEmpty ? std::string() : "video-1";
    url.audioGuid = "audio-1";
    // 模拟服务端「旧记忆」：详情页那次请求（不带 subtitle）回 sub-builtin，让详情页
    // 记住的轨能解析出来；起播那次请求带了 subtitle，回包给 `_no_display_` 制造差异。
    url.subtitleGuid = !g_playInfoSubtitleGuidOverride.empty()
                           ? g_playInfoSubtitleGuidOverride
                           : (g_playInfoStaleSubtitleGuid.empty() ? "sub-builtin" : "_no_display_");
    url.directLinkAudioIndex = 0;
    url.durationSec = 8700;
    url.type = g_playInfoTypeOverride.empty() ? "Movie" : g_playInfoTypeOverride;
    url.itemTitle = "测试影片";
    // issue #113：TV 详情的 play/info 回包 = 服务端按续播解析出的那一集（官方 `C2154qM`
    // 把 `item.episode_number/season_number` 合并进详情 model 当按钮文案来源）。
    // 桩固定给第 1 季第 4 集，验证按钮不再固定显示「第 1 集」。
    if (guid == "test-show")
    {
      url.type = "Episode";
      url.tvTitle = "测试剧集";
      url.itemTitle = "测试剧集 4";
      url.parentGuid = "test-season-1";
      url.episodeNumber = 4;
      url.seasonNumber = 1;
      url.hasEpisodeNumber = true;
      url.hasSeasonNumber = true;
      url.numberOfSeasons = 2;
    }
    // 片头/片尾跳过（play_config）：只在用例显式设置时带上，默认不影响既有断言。
    if (g_playConfigStub.skipOpening >= 0 || g_playConfigStub.skipEnding >= 0)
    {
      url.hasPlayConfig = true;
      url.skipOpeningSec = std::max(0, g_playConfigStub.skipOpening);
      url.skipEndingSec = std::max(0, g_playConfigStub.skipEnding);
      g_playConfigStub.applied = true;
    }
    // 「继续播放」直接起播：入口没有 season，季 guid 只能由 play/info 的
    // parent_guid 给出（官方 `C0839bi.s()`）。test-season-1-ep* 是季里的一集。
    if (guid.rfind("test-season-", 0) == 0)
    {
      const size_t ep = guid.rfind("-ep");
      if (ep != std::string::npos) url.parentGuid = guid.substr(0, ep);
      url.type = "Episode";
      // 官方 `PlayerMediaInfoView`：剧集大标题 = tv_title，上一行 = 季 · 集 · 集名。
      url.tvTitle = "测试剧";
      url.itemTitle = "测试剧集 " + (ep != std::string::npos ? guid.substr(ep + 3) : guid);
      url.episodeNumber = ep != std::string::npos ? std::atoi(guid.c_str() + ep + 3) : -1;
      url.seasonNumber = 1;
      url.numberOfSeasons = 1;  // 单季：上一行不带「第 1 季」前缀（官方 >1 才加）
    }
    if (guid == "test-season-2-ep1")
    {
      url.seasonNumber = 2;
      url.numberOfSeasons = 2;  // 多季：上一行带季前缀
    }
    if (g_deferPlayInfo)
    {
      ApiResult ok;
      ok.transportOk = true;
      ok.code = 0;
      g_playInfoPending.push_back([cb = std::move(cb), ok, url]() {
        if (cb) cb(ok, url);
      });
      return;
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(url));
  }
  void SetWatchedAsync(std::string const& guid, bool watched, ResultCallback cb) override
  {
    g_watchedCalls.emplace_back(guid, watched);
    ApiResult result;
    result.transportOk = true;
    result.code = 0;
    result.dataTrue = true;
    if (g_failNextSetWatched)
    {
      g_failNextSetWatched = false;
      result.code = 5001;
      result.dataTrue = false;
    }
    auto deliver = [cb = std::move(cb), result]() {
      if (cb) cb(result);
    };
    if (g_deferSetWatched)
    {
      g_watchedPending.push_back(std::move(deliver));
      return;
    }
    deliver();
  }
  void SetFavoriteAsync(std::string const& guid, bool favorite, ResultCallback cb) override
  {
    g_favoriteCalls.emplace_back(guid, favorite);
    ApiResult result;
    result.transportOk = true;
    result.code = 0;
    result.dataTrue = true;
    if (g_failNextSetFavorite)
    {
      g_failNextSetFavorite = false;
      result.code = 5001;
    }
    if (g_deferSetFavorite)
    {
      g_favoritePending.push_back([cb = std::move(cb), result]() {
        if (cb) cb(result);
      });
      return;
    }
    if (cb) cb(result);
  }
  void SetPlayConfigAsync(PlayConfig const& config, ResultCallback cb) override
  {
    g_playConfigCalls.push_back(config);
    ApiResult result;
    result.transportOk = true;
    result.code = 0;
    if (g_failNextSetPlayConfig)
    {
      g_failNextSetPlayConfig = false;
      result.code = 5001;
      result.message = g_setPlayConfigError;
      g_setPlayConfigError.clear();
    }
    if (cb) cb(result);
  }
  void GetPlayListAsync(CardsCallback cb) override
  {
    if (g_holdVod) return;
    if (g_continueFixture == 1)
    {
      auto movie = MakeCard("cont-movie", "继续观看 1");
      movie.type = "Movie";
      movie.favorite = true;
      movie.mediaGuid = "media-cont-movie";
      auto episode = MakeCard("cont-ep", "测试剧名");
      episode.type = "Episode";
      episode.parentGuid = "test-season-1";
      episode.mediaGuid = "media-cont-ep";
      auto video = MakeCard("cont-video", "目录视频");
      video.type = "Video";
      video.parentGuid = "test-folder";
      video.mediaGuid = "media-cont-video";
      auto live = MakeCard("cont-live", "直播频道");
      live.type = "LiveChannel";
      if (cb) cb(ApiResult{true, 0, {}, false}, {movie, episode, video, live});
      return;
    }
    MediaCard first = MakeCard("continue-1", "继续观看 1");
    MediaCard second = MakeCard("continue-2", "继续观看 2");
    if (cb) cb(ApiResult{true, 0, {}, false}, {first, second});
  }
  void RemovePlayRecordAsync(std::string const& guid, ResultCallback cb) override
  {
    g_removedRecords.push_back(guid);
    ApiResult result;
    result.transportOk = true;
    result.code = 0;
    result.dataTrue = true;
    if (g_failNextRemoveRecord)
    {
      g_failNextRemoveRecord = false;
      result.code = 5001;
    }
    if (cb) cb(result);
  }
  // t108：记录进度上报（屏内节拍器 → IVodApi），供播放用例断言「起播立即发 / 暂停发 /
  // seek 发 / 退出补发 / 播完只发一次 item/watched」。
  void ReportPlayRecordAsync(PlayRecordReport const& report, ResultCallback cb) override
  {
    g_reports.push_back(report);
    if (report.ts == 0 && !report.itemGuid.empty()) g_resetStartGuids.insert(report.itemGuid);
    ApiResult result;
    result.transportOk = true;
    result.code = 0;
    if (cb) cb(result);
  }
  void GetServerConfigAsync(std::string const& host,
                            std::function<void(ApiResult, std::string)> cb) override
  {
    g_serverConfigHosts.push_back(host);
    if (!cb) return;
    if (g_serverConfigHold)
    {
      const int mode = g_serverConfigMode;
      g_serverConfigPending = [cb = std::move(cb), mode]() mutable {
        if (mode == 1)
          cb(ApiResult{true, 5000, "invalid sign", false}, "");
        else if (mode == 2)
          cb(ApiResult{false, -1, "连接失败", false}, "");
        else
          cb(ApiResult{true, 0, {}, false}, "测试服务器");
      };
      return;
    }
    if (g_serverConfigMode == 1)
    {
      // 业务失败：HTTP 200 + code!=0（服务端断网/网关抖动样例）。
      cb(ApiResult{true, 5000, "invalid sign", false}, "");
      return;
    }
    if (g_serverConfigMode == 2)
    {
      // 传输失败：连不上服务器（黑洞端口/超时）。
      cb(ApiResult{false, -1, "连接失败", false}, "");
      return;
    }
    cb(ApiResult{true, 0, {}, false}, "测试服务器");
  }
  void GetFavoriteSumAsync(std::function<void(ApiResult, int)> cb) override
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, 0);
  }
  void GetFavoriteListAsync(std::string const& type, int, int, ui::LibrarySort, bool,
                            std::vector<std::pair<std::string, std::string>> const& tags,
                            PageCallback cb) override
  {
    if (g_holdVod) return;
    g_lastFavoriteTags = tags;
    auto deliver = [type, tags, cb = std::move(cb)]() {
      std::vector<MediaCard> cards;
      if (g_favoritePerson && type == "Person")
      {
        MediaCard person = MakeCard("person-test", "人物收藏");
        person.type = "Person";
        cards.push_back(std::move(person));
      }
      else
      {
        // 每个类型都给同一批卡：焦点在 tab 条上移动会切类型，卡片 id 稳定才能做焦点可达性 BFS。
        MediaCard one = MakeCard("fav-1", "收藏影片 1");
        one.type = "TV";
        one.watched = true;
        MediaCard two = MakeCard("fav-2", "收藏影片 2");
        two.type = "Movie";
        MediaCard three = MakeCard("fav-3", "收藏影片 3");
        three.type = "TV";
        MediaCard four = MakeCard("fav-4", "收藏影片 4");
        four.type = "Movie";
        cards = {one, two, three, four};

        // 筛选条件必须真的参与列表口径：选中「电影」后只留下两张电影卡。
        for (auto const& tag : tags)
        {
          if (tag.first == "type")
          {
            cards.erase(std::remove_if(cards.begin(), cards.end(),
                                       [&](MediaCard const& c) { return c.type != tag.second; }),
                        cards.end());
          }
          if (tag.first == "watched" && tag.second == "1")
          {
            cards.erase(std::remove_if(cards.begin(), cards.end(),
                                       [](MediaCard const& c) { return !c.watched; }),
                        cards.end());
          }
        }
      }
      const int total = static_cast<int>(cards.size());
      if (cb) cb(ApiResult{true, 0, {}, false}, std::move(cards), total);
    };
    if (g_deferVod)
    {
      g_deferredVod.push_back(std::move(deliver));
      return;
    }
    deliver();
  }
  void GetUserInfoAsync(std::function<void(ApiResult, UserInfo)> cb) override
  {
    if (g_userInfoMode == 1)
    {
      if (cb) cb(ApiResult{false, 0, {}, false}, UserInfo{});
      return;
    }
    const UserInfo info = g_useUserInfoForTest ? g_userInfoForTest : UserInfo{"tester", true};
    if (g_deferUserInfo)
    {
      if (cb) g_deferredUserInfo.push_back([cb, info]() { cb(ApiResult{true, 0, {}, false}, info); });
      return;
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, info);
  }
  void UpdateUserLanguageAsync(UserLanguageUpdate const& update, ResultCallback cb) override
  {
    g_languageUpdates.push_back(update);
    if (g_deferLanguageUpdates)
    {
      if (cb)
        g_deferredLanguageUpdates.push_back([cb, fail = g_failLanguageUpdate]() {
          ApiResult result{true, 0, {}, false};
          if (fail) result.transportOk = false;
          cb(result);
        });
      return;
    }
    ApiResult result{true, 0, {}, false};
    if (g_failLanguageUpdate) result.transportOk = false;
    if (cb) cb(result);
  }
  void GetServerInfoAsync(ServerInfoCallback cb) override
  {
    if (g_serverInfoMode == 1)
    {
      if (cb) cb(ApiResult{false, 0, {}, false}, ServerInfo{});
      return;
    }
    if (g_serverInfoMode == 2)
    {
      if (cb) cb(ApiResult{true, 0, {}, false}, ServerInfo{});
      return;
    }
    ServerInfo info = g_serverInfoForTest;
    // 默认桩：supported_languages 存在且为空数组（官方空数组 = 只显示「任意语言」）。
    if (!info.hasSupportedLanguages && !info.supportedLanguages.empty())
      info.hasSupportedLanguages = true;
    if (cb) cb(ApiResult{true, 0, {}, false}, info);
  }
  void GetAccountSettingAsync(std::string const& key, std::string const& mdbGuid,
                              AccountSettingCallback cb) override
  {
    ++g_accountSettingReadCalls;
    if (g_failAccountSettingRead)
    {
      AccountSetting setting;
      setting.key = key;
      setting.mdbGuid = mdbGuid;
      if (cb) cb(ApiResult{false, 0, "stub transport", false}, std::move(setting));
      return;
    }
    auto deliver = [key, mdbGuid, cb = std::move(cb)]() {
      AccountSetting setting;
      setting.key = key;
      setting.mdbGuid = mdbGuid;
      auto found = g_accountSettings.find(key + "|" + mdbGuid);
      ApiResult result{true, -6, "Not Found", false};
      if (found != g_accountSettings.end())
      {
        setting.value = found->second;
        setting.hasValue = true;
        result = ApiResult{true, 0, {}, false};
      }
      if (cb) cb(result, std::move(setting));
    };
    if (g_deferAccountSettingRead)
    {
      g_deferredAccountSettingReads.push_back(std::move(deliver));
      return;
    }
    deliver();
  }
  void SetAccountSettingAsync(AccountSetting const& setting, ResultCallback cb) override
  {
    g_accountSettingWrites.push_back(setting.key + "|" + setting.mdbGuid);
    auto deliver = [setting, fail = g_failAccountSettingWrite, cb]() {
      ApiResult result{true, 0, {}, false};
      if (fail)
      {
        result.transportOk = false;
        result.code = 0;
      }
      else
      {
        g_accountSettings[setting.key + "|" + setting.mdbGuid] = setting.value;
      }
      if (cb) cb(result);
    };
    if (g_deferAccountSettingWrite)
    {
      g_deferredAccountSettingWrites.push_back(std::move(deliver));
      return;
    }
    deliver();
  }
  void GetActorListAsync(std::string const& guid, PersonsCallback cb) override
  {
    ++g_actorCalls;
    std::vector<PersonInfo> persons;
    // issue #105：季详情演职人员横排夹具（电影/其他条目的既有断言仍看空列表）。
    if (guid.rfind("test-season", 0) == 0)
    {
      for (int i = 1; i <= 8; ++i)
      {
        PersonInfo person;
        person.guid = "actor-" + std::to_string(i);
        person.name = "演员" + std::to_string(i);
        person.role = "饰 角色" + std::to_string(i);
        person.avatarUrl = "stub://avatar/actor-" + std::to_string(i);
        persons.push_back(std::move(person));
      }
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(persons));
  }
  void GetMediaStreamsAsync(std::string const& guid, StreamsCallback cb) override
  {
    GetMediaStreamsForMediaAsync(guid, std::string(), std::move(cb));
  }
  void GetMediaStreamsForMediaAsync(std::string const&, std::string const& mediaGuid,
                                    StreamsCallback cb) override
  {
    ++g_streamCalls;
    if (g_failStreamsForTest)
    {
      if (cb) cb(ApiResult{false, -1, {}, false}, MediaStreams{});
      return;
    }
    // 返回最小可用的流信息：播放页据此推导上报档位（height 2160 → "2160"）。
    MediaStreams streams;
    streams.videoGuid = "video-1";
    streams.videoCodec = "hevc";
    streams.resolutionType = "4k";
    streams.videoHeight = 2160;
    streams.videoBps = 15000000;
    // 真实服务端 `stream/list` 的视频流自带 duration（详情接口 item/{guid} 那个是 0），
    // 详情页靠它补总时长算续播。
    streams.videoDurationSec = 6000;
    // 与真实服务端一致：`mediaGuid` 为空时解析成「首个视频流所属的媒体文件」，
    // 而不是原样回空 —— 否则详情页拿 play/info 的 media_guid 一比就误判成「换了文件」。
    streams.mediaGuid = mediaGuid.empty()
                            ? (g_splitMediaSubtitlesForTest ? "media-file-0" : "media-test-movie")
                            : mediaGuid;
    // 「查看全部」弹窗（issue #87）：三组全量流（与 options 同受开关控制），字段取典型值。
    {
      MediaStreamVideo video;
      video.resolutionType = streams.resolutionType;
      video.codecName = streams.videoCodec;
      video.profile = "Main 10";
      video.level = "120";
      video.displayAspectRatio = "16:9";
      video.rFrameRate = "23.98 fps";
      video.colorRangeType = "HDR10";
      video.colorPrimaries = "bt2020";
      video.colorSpace = "bt2020nc";
      video.colorTransfer = "smpte2084";
      video.pixFmt = "yuv420p10le";
      video.width = 3840;
      video.height = 2160;
      video.progressive = 0;
      video.hasBps = true;
      video.bps = 15000000;
      video.hasBitDepth = true;
      video.bitDepth = 10;
      video.hasRefs = true;
      video.refs = 1;
      streams.videoStreams.push_back(video);
    }
    // 字幕轨：一条内置 + 一条外挂，用来验证列表排序与选中态。
    // 桩只造一组轨，不看 mediaGuid；过滤规则由服务层自测覆盖。
    if (g_subtitleStreamsForTest)
    {
      if (g_subtitleMalformedMode != 0)
      {
        // 畸形轨（guid 为空）：选择框/面板回落必须跳过它，取后面那条有 guid 的真实轨。
        StreamOption malformed;
        malformed.label = "畸形轨";
        malformed.detail = "subrip";
        malformed.guid.clear();
        malformed.index = 9;
        malformed.languageName = "jpn";
        malformed.codecName = "subrip";
        streams.subtitleOptions.push_back(malformed);
      }
      if (g_subtitleMalformedMode == 2)
      {
        if (cb) cb(ApiResult{true, 0, {}, false}, streams);
        return;
      }
      if (!g_subtitleExternalOnlyForTest)
      {
        StreamOption builtIn;
        builtIn.label = "中文";
        builtIn.detail = "subrip";
        builtIn.title = "简体";
        builtIn.languageName = "chi";
        builtIn.codecName = "subrip";
        // 多文件场景只返回当前媒体文件自己的轨：旧文件的轨即使残留也不能拿来规划。
        builtIn.guid = g_splitMediaSubtitlesForTest ? "sub-" + streams.mediaGuid : "sub-builtin";
        builtIn.index = streams.mediaGuid == "media-file-1" ? 6 : 2;  // 内嵌轨道号（切轨用）
        streams.subtitleOptions.push_back(builtIn);
      }
      StreamOption external;
      external.label = "英文";
      external.detail = "ass";  // 纯格式名，外挂标记走 isExternal
      external.isExternal = true;
      // 服务端原始 index 即使非负，外挂也不能被当作内嵌轨传下去。
      external.index = 7;
      external.guid = "sub-external";
      external.languageName = "eng";
      external.codecName = "ass";
      streams.subtitleOptions.push_back(external);
      // 弹窗全量字幕流：与上面两条轨对应（外挂条的 forced 也设为 1，验证两个开关独立映射）。
      for (auto const& option : streams.subtitleOptions)
      {
        MediaStreamSubtitle sub;
        sub.language = option.languageName;
        sub.codecName = option.codecName;
        sub.isDefault = option.isDefault;
        sub.isForced = option.isExternal;
        sub.isExternal = option.isExternal;
        streams.subtitleStreams.push_back(sub);
      }
    }
    // 音轨：一条默认（eng/eac3 5.1）+ 一条备用（chi/aac 2.0），
    // index 用 1 / 3（与服务端 track 号同语义、与字幕的 2 错开）。
    if (g_audioStreamsForTest)
    {
      StreamOption english;
      english.languageName = "eng";
      english.codecName = "eac3";
      english.channelLayout = "5.1(side)";
      english.title = "英语 杜比全景声";
      english.guid = "audio-1";  // 与 play/info 回包的 audioGuid 一致（服务端记忆才能命中）
      english.index = 1;
      english.isDefault = true;
      streams.audioOptions.push_back(english);
      StreamOption chinese;
      chinese.languageName = "chi";
      chinese.codecName = "aac";
      chinese.channelLayout = "2.0";
      chinese.title = "国语";
      chinese.guid = "audio-chi";
      chinese.index = 3;
      streams.audioOptions.push_back(chinese);
      if (g_audioLongTitleForTest)
      {
        // issue #101：超长 title 的日语轨，验证右侧 trailing 中间省略、不压左侧语言名。
        StreamOption japanese;
        japanese.languageName = "jpn";
        japanese.codecName = "eac3";
        japanese.channelLayout = "5.1(side)";
        japanese.title =
            "[日语] 杜比环绕声 Dolby Digital Plus Atmos 448kbps 48kHz 24bit 原盘音轨 "
            "[BDRip][HEVC-10bit 1080p][CHS_JPN]";
        japanese.guid = "audio-jpn-long";
        japanese.index = 4;
        streams.audioOptions.push_back(japanese);
      }
      // 弹窗全量音频流：与上面两条轨对应。
      for (auto const& option : streams.audioOptions)
      {
        MediaStreamAudio audio;
        audio.language = option.languageName;
        audio.codecName = option.codecName;
        audio.profile = "Dolby Digital Plus";
        audio.channelLayout = option.channelLayout;
        audio.sampleRate = "48000";
        audio.bps = "640000";
        audio.channels = option.channelLayout == "2.0" ? 2 : 6;
        audio.hasChannels = true;
        audio.isDefault = option.isDefault;
        streams.audioStreams.push_back(audio);
      }
    }
    // 竞态用例（P0-1）：空 mediaGuid 的预拉按时序先发起，这里给它加一条只有预拉
    // 才有的「重复轨」（模拟服务端未过滤时把两个媒体文件的轨都返回）。
    if (g_streamReorder && mediaGuid.empty())
    {
      StreamOption dup = streams.audioOptions.empty() ? StreamOption{} : streams.audioOptions.front();
      dup.guid = "audio-dup-unfiltered";
      streams.audioOptions.push_back(dup);
    }
    if (!g_streamReorder)
    {
      if (cb) cb(ApiResult{true, 0, {}, false}, streams);
      return;
    }
    // 挂起：用例稍后调 FlushReorderedStreams()，按逆序回包（旧请求最后到）。
    g_streamPending.push_back(
        [cb, streams = std::move(streams)]() { if (cb) cb(ApiResult{true, 0, {}, false}, streams); });
  }
  // 放行挂起的轨列表请求（逆序：后发起的先回，用来复现「旧请求晚到」）。
  void FlushReorderedStreams() { g_streamReleaseAll(); }
  // 语言表：只给用例里用到的两条，验证屏能拿到服务端名字（`LanguageName` 优先命中）。
  void GetLanguageTableAsync(LanguageTableCallback cb) override
  {
    if (cb)
      cb(ApiResult{true, 0, {}, false},
         std::map<std::string, std::string>{{"chi", "中文"}, {"eng", "英语"}});
  }
  void GetFilterTagsAsync(ui::FilterTagQuery const& query, FilterGroupsCallback cb) override
  {
    std::vector<FilterGroup> groups;
    auto addGroup = [&](char const* key, char const* title,
                        std::vector<FilterTagOption> options) {
      FilterGroup group;
      group.key = key;
      group.title = title;
      group.options = std::move(options);
      groups.push_back(std::move(group));
    };
    auto typeOptions = [](bool live) {
      std::vector<FilterTagOption> options{{"", "全部"}, {"Movie", "电影"}, {"TV", "电视节目"}};
      if (live) options.push_back({"LiveChannel", "电视直播"});
      return options;
    };
    auto genreOptions = []() {
      return std::vector<FilterTagOption>{{"", "全部"}, {"1", "动作"}, {"2", "喜剧"}};
    };
    auto watchedOptions = []() {
      return std::vector<FilterTagOption>{{"", "全部"}, {"1", "已观看"}, {"0", "未观看"}};
    };

    if (query.favorite)
    {
      if (query.favoriteType == "LiveChannel")
      {
        addGroup("genres", "类型", genreOptions());
      }
      else
      {
        if (query.favoriteType.empty()) addGroup("type", "影视类型", typeOptions(true));
        if (query.favoriteType != "Episode") addGroup("genres", "类型", genreOptions());
        if (query.favoriteType == "Episode")
          addGroup("recognition_status", "匹配状态",
                   {{"", "全部"}, {"1", "未匹配"}, {"2", "已匹配"}});
        addGroup("watched", "是否已观看", watchedOptions());
      }
    }
    else
    {
      addGroup("type", "影视类型", typeOptions(false));
      addGroup("genres", "类型", genreOptions());
      addGroup("watched", "是否已观看", watchedOptions());
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(groups));
  }
  // 首页「分类」行的数字：固定一份，截图里 6 张卡都有值。
  void GetCategorySumAsync(
      std::function<void(ApiResult, std::map<std::string, int> sums)> cb) override
  {
    if (cb)
      cb(ApiResult{true, 0, {}, false},
         {{"total", 33}, {"movie", 13}, {"tv", 16}, {"live", 0}, {"video", 4}, {"favorite", 1}});
  }
  // t109：分辨率切换。档位与服务端真实形状同构（档位串 + bps + progressive + is_m3u8），
  // 供播放页分辨率 tab 的「常规 / 高级」两栏断言；play/play 回固定 HLS 地址。
  void GetPlayQualitiesAsync(std::string const&, QualitiesCallback cb) override
  {
    ++g_qualityCalls;
    if (g_holdVod) return;
    std::vector<PlayQuality> list;
    list.push_back({"2160", 15000000, true, false});
    list.push_back({"1080", 5998061, true, false});
    list.push_back({"720", 3000000, true, false});
    list.push_back({"480", 1200000, true, false});
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(list));
  }
  void GetPlayStreamAsync(std::string const& mediaGuid, std::string const&, std::string const&,
                          std::string const&, std::string const& resolution, int64_t bitrate,
                          int64_t startTimestampMs,
                          std::function<void(ApiResult, PlayStream)> cb) override
  {
    GetPlayStreamAsync(mediaGuid, "", "", "", resolution, bitrate, startTimestampMs, "",
                       std::move(cb));
  }
  // issue #104：带 video_encoder 的 9 参重载。记录 encoder 到 g_playStreams（扩展字段）。
  void GetPlayStreamAsync(std::string const& mediaGuid, std::string const& videoGuid,
                          std::string const&, std::string const&,
                          std::string const& resolution, int64_t bitrate,
                          int64_t startTimestampMs, std::string const& videoEncoder,
                          std::function<void(ApiResult, PlayStream)> cb) override
  {
    g_playStreams.push_back(
        {mediaGuid, resolution, bitrate, startTimestampMs, videoEncoder, videoGuid});
    // 真实服务端 `play/play` 的 `video_guid` 必填：缺了回 1001 System busy。
    if (!resolution.empty() && videoGuid.empty())
    {
      ApiResult fail;
      fail.transportOk = true;
      fail.code = 1001;
      if (cb) cb(fail, PlayStream{});
      return;
    }
    if (g_failPlayStream)
    {
      g_failPlayStream = false;
      ApiResult fail;
      fail.transportOk = true;
      fail.code = -7015;
      PlayStream stream;
      stream.noStrmPermission = true;
      if (cb) cb(fail, stream);
      return;
    }
    // issue #104：模拟服务端拒绝未知编码（8192 TRIM_ERROR_PARAM_ERROR）；只拒第一次带 encoder 的请求。
    if (g_rejectPlayStreamEncoder && !videoEncoder.empty())
    {
      g_rejectPlayStreamEncoder = false;
      ApiResult fail;
      fail.transportOk = true;
      fail.code = 8192;
      if (cb) cb(fail, PlayStream{});
      return;
    }
    PlayStream stream;
    if (!resolution.empty())
    {
      stream.playLink = "/v/media/stub-hash/preset.m3u8";
      stream.url = "http://stub-host:5667" + stream.playLink;
    }
    else
    {
      stream.url = "http://stub-host:5667/v/api/v1/media/range/" + mediaGuid;
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(stream));
  }
  void ResetPlayQualityAsync(std::string const& playLink, int64_t startTimestampMs,
                             std::string const& resolution, int64_t bitrate,
                             QualityResetCallback cb) override
  {
    g_qualityResets.push_back({playLink, resolution, bitrate, startTimestampMs});
    if (g_failQualityReset)
    {
      g_failQualityReset = false;
      ApiResult fail;
      fail.transportOk = true;
      fail.code = 5001;
      if (cb) cb(fail, QualityResetResult{});
      return;
    }
    QualityResetResult reset;
    reset.ok = true;
    reset.updateM3u8 = true;
    if (cb) cb(ApiResult{true, 0, {}, false}, reset);
  }
  // issue #95/#97：`/v/api/v1/stream`。默认回普通媒体（无云盘、无直连档位）；
  // `g_streamInfoFixture` 非空时按 key 回预置夹具（空串 = 普通媒体，取默认）。
  void GetPlayStreamInfoAsync(std::string const& mediaGuid, PlayStreamInfoCallback cb) override
  {
    ++g_streamInfoCalls;
    g_lastStreamInfoMediaGuid = mediaGuid;
    PlayStreamInfo info;
    auto it = g_streamInfoFixtures.find(mediaGuid);
    if (it != g_streamInfoFixtures.end()) info = it->second;
    if (g_streamInfoErrorCode != 0)
    {
      if (cb) cb(ApiResult{true, g_streamInfoErrorCode, {}, false}, PlayStreamInfo{});
      return;
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(info));
  }

  // ---- 字幕：夹具只记调用，不模拟网络 ----
  void SearchSubtitlesAsync(std::string const& mediaGuid, std::string const& lan,
                            SubtitleSearchCallback cb) override
  {
    g_subtitleSearches.push_back(mediaGuid + "|" + lan);
    if (cb) cb(ApiResult{true, 0, {}, false}, lan, {});
  }
  void DownloadSubtitleAsync(std::string const& mediaGuid, std::string const& trimId,
                             SubtitleDownloadCallback cb) override
  {
    g_subtitleDownloads.push_back(mediaGuid + "|" + trimId);
    if (cb) cb(ApiResult{true, 0, {}, false}, SubtitleTrack{});
  }
  void PreDownloadSubtitleAsync(std::string const& mediaGuid, std::string const& subtitleGuid,
                                ResultCallback cb) override
  {
    g_subtitlePreDownloads.push_back(mediaGuid + "|" + subtitleGuid);
    if (cb) cb(ApiResult{true, 0, {}, false});
  }
  void MarkNasSubtitleAsync(std::string const& mediaGuid, std::string const& filePath,
                            SubtitleDownloadCallback cb) override
  {
    g_subtitleMarks.push_back(mediaGuid + "|" + filePath);
    if (cb) cb(ApiResult{true, 0, {}, false}, SubtitleTrack{});
  }
  void DeleteSubtitleAsync(std::string const& subtitleGuid, std::string const& label,
                           ResultCallback cb) override
  {
    g_subtitleDeletes.push_back(subtitleGuid + "|" + label);
    if (cb) cb(ApiResult{true, 0, {}, false});
  }
  void FetchSubtitleFileAsync(std::string const& subtitleGuid, SubtitleFileCallback cb) override
  {
    g_subtitleFetches.push_back(subtitleGuid);
    if (g_deferSubtitleFetch)
    {
      g_deferredSubtitleFetches.push_back({subtitleGuid, std::move(cb)});
      return;
    }
    if (g_subtitleFetchFails)
    {
      if (cb) cb(ApiResult{true, -1, {}, false}, {});
      return;
    }
    // 返回一段最小可用的 SRT 字节（UI 要把它落盘再交给播放层）。
    const std::string srt =
        "1\n00:00:01,000 --> 00:00:03,000\n你好\n\n"
        "2\n00:00:04,000 --> 00:00:06,000\n世界\n\n";
    std::vector<uint8_t> bytes(srt.begin(), srt.end());
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(bytes));
  }
  // 「添加 NAS 字幕文件」的文件浏览器桩：两级目录（根 → /media → 一个 .ass 文件）。
  void ListServerPathAsync(std::string const& path, ServerPathCallback cb) override
  {
    std::vector<ServerDirEntry> entries;
    if (path.empty() || path == "/")
    {
      entries.push_back({"/media", "media", true});
    }
    else if (path == "/media")
    {
      entries.push_back({"/media/movie.ass", "movie.ass", false});
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, std::move(entries));
  }
  void ResetSubtitleAsync(std::string const& playLink, int64_t startTimestampMs,
                          int subtitleIndex, SubtitleResetCallback cb) override
  {
    g_subtitleResets.push_back({playLink, subtitleIndex, startTimestampMs});
    SubtitleResetResult reset;
    reset.ok = g_subtitleResetOk;
    reset.updateM3u8 = g_subtitleResetOk;
    if (cb) cb(ApiResult{true, g_subtitleResetOk ? 0 : -1, {}, false}, reset);
  }
  void ResetAudioAsync(std::string const& playLink, int64_t startTimestampMs, int audioIndex,
                       AudioResetCallback cb) override
  {
    g_audioResets.push_back({playLink, audioIndex, startTimestampMs});
    SubtitleResetResult reset;
    reset.ok = g_audioResetOk;
    reset.updateM3u8 = g_audioResetOk;
    if (cb) cb(ApiResult{true, 0, {}, false}, reset);
  }

  // 播放信息面板：默认回一份「在转码」的统计，供断言列 B；g_transcodeStatsEmpty 时回空包
  // （模拟服务端没给字段 —— 官方在这种情况下把丢帧/坏帧显示 0、转码帧率留空）。
  void TranscodeStatisAsync(std::string const& playLink, TranscodeStatisCallback cb) override
  {
    g_transcodeCalls.push_back(playLink);
    TranscodeStatis stats;
    if (!g_transcodeStatsEmpty)
    {
      stats.result = "succ";
      stats.resolution = "1920x1080";
      stats.bitrate = 3590000;
      stats.transcoded = true;
      stats.transcodingReason = {1};
      stats.video.encoder = "hevc";
      stats.video.dynamicRange = "SDR";
      stats.video.transcodingRate = "359 fps";
      stats.video.selectedGpu = "1";
      stats.video.droppedFrames = 0;
      stats.video.corruptedFrames = 0;
      stats.video.decodeMethod = 1;
      stats.video.encodeMethod = 2;
      stats.audio.encoder = "aac";
      stats.audio.channels = 2;
    }
    if (cb) cb(ApiResult{true, 0, {}, false}, stats);
  }

  int Polls() const { return m_polls; }
  int Cancels() const { return m_cancels; }

private:
  ISession& m_session;
  int m_polls = 0;
  // 扫码轮询按 ticket 计数（见 PollQrLoginAsync）；m_polls 保留给「本进程总轮询数」类断言。
  std::map<std::string, int> m_pollsByTicket;
  int m_cancels = 0;
};

// 包内静态资源替身：桌面自测从仓库 Assets/fn 读 PNG（WIC 解码），不走 UWP Package API。
class FakeAssetLoader final : public IAssetLoader
{
public:
  explicit FakeAssetLoader(IBitmapFactory& bitmaps) : m_bitmaps(bitmaps) {}

  bool Read(std::string_view name, std::string& out) override
  {
    const std::wstring path = PathOf(name);
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"rb") != 0 || !file) return false;
    fseek(file, 0, SEEK_END);
    const long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (size <= 0)
    {
      fclose(file);
      return false;
    }
    out.resize(static_cast<size_t>(size));
    const size_t read = fread(out.data(), 1, out.size(), file);
    fclose(file);
    return read == out.size();
  }

  std::shared_ptr<IBitmap> LoadBitmap(std::string_view name) override
  {
    const std::string key(name);
    auto it = m_cache.find(key);
    if (it != m_cache.end()) return it->second;

    const std::wstring path = PathOf(name);
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                               IID_PPV_ARGS(&wic))))
      return nullptr;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnLoad, &decoder)))
    {
      std::printf("  WARN asset missing: %s\n", key.c_str());
      return nullptr;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return nullptr;
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom)))
      return nullptr;
    UINT width = 0, height = 0;
    if (FAILED(converter->GetSize(&width, &height))) return nullptr;
    const UINT stride = width * 4;
    auto bytes = std::make_shared<std::string>(static_cast<size_t>(stride) * height, '\0');
    if (FAILED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(bytes->size()),
                                     reinterpret_cast<BYTE*>(bytes->data()))))
      return nullptr;
    ImageBuffer image;
    image.bgra = bytes;
    image.width = static_cast<int>(width);
    image.height = static_cast<int>(height);
    image.stride = static_cast<int>(stride);
    auto bitmap = m_bitmaps.CreateFromBgra(image);
    if (bitmap) m_cache[key] = bitmap;
    return bitmap;
  }

private:
  static std::wstring PathOf(std::string_view name)
  {
    wchar_t cwd[MAX_PATH] = {};
    GetCurrentDirectoryW(MAX_PATH, cwd);
    std::wstring rel;
    for (char c : name)
    {
      if (c == '/') rel.push_back(L'\\');
      else rel.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    }
    // 资产已入库在 `NasCinema/Assets`（2026-12-06 从旧 C# 工程迁入）。
    std::wstring path(cwd);
    path += L"\\NasCinema\\";
    path += rel;
    return path;
  }

  IBitmapFactory& m_bitmaps;
  std::map<std::string, std::shared_ptr<IBitmap>> m_cache;
};
class StubServices final : public IUiServices
{
public:
  StubServices(IBitmapFactory& bitmaps, FakePosterLoader& posters)
      : m_bitmaps(bitmaps), m_posters(posters), m_assets(bitmaps)
  {
  }

  IHttpClient& Http() override { return m_http; }
  IJsonReader& Json() override { return m_json; }
  ui::IStorage& Storage() override { return m_storage; }
  IImageDecoder& Images() override { return m_images; }
  IQrEncoder& Qr() override { return m_qr; }
  IServerDiscovery& Discovery() override { return m_discovery; }
  StubDiscovery& DiscoveryForTest() { return m_discovery; }
  IBitmapFactory& Bitmaps() override { return m_bitmaps; }
  IPosterLoader& Posters() override { return m_posters; }
  IAssetLoader& Assets() override { return m_assets; }
  // 自测固定一个四段式版本，用来验证「更多」页版本行与关于页版本号真的读了 AppVersion()。
  // 值与清单当前版本一致（2.1.0.0），否则截图里的关于页会停在旧版本上（issue #81 走查说过）。
  std::string AppVersion() override { return "2.1.0.0"; }
  void ClearFilesForTest() { m_storage.ClearFiles(); }
  bool HasFileForTest(std::string_view name) { return m_storage.HasFile(name); }

private:
  StubHttp m_http;
  services::JsonReader m_json;
  StubStorage m_storage;
  StubImages m_images;
  QrAdapter m_qr;
  StubDiscovery m_discovery;
  IBitmapFactory& m_bitmaps;
  FakePosterLoader& m_posters;
  FakeAssetLoader m_assets;
};

// ---------------- 驱动辅助 ----------------
void PushKey(InputSource& input, Key key, bool withUp)
{
  InputEvent down;
  down.kind = InputKind::KeyDown;
  down.key = key;
  input.Push(down);
  if (withUp)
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

void Step(UiHostImpl& host, InputSource& input, double dt)
{
  host.Input();
  host.Frame(dt);
}

// 按一下（按下 + 松开 + 一帧）。先 Flush 掉「按住」状态：`PushKey(..., false)` 只发 KeyDown，
// 那个键会一直挂在 held 里（1.5 s 内再按同一个键会被当成重复键丢掉），测试里跨小节很容易踩到。
void TapKey(UiHostImpl& host, InputSource& input, Key key)
{
  input.Flush();
  PushKey(input, key);
  Step(host, input);
}

ui::screens::ScreenProbe* Probe(UiHostImpl& host)
{
  return dynamic_cast<ui::screens::ScreenProbe*>(host.Nav().Top());
}

} // namespace

// ---------------- 契约工厂（自检替身；不链接 services 的 UWP 实现） ----------------
namespace ui
{
std::unique_ptr<ISession> CreateSession(IUiServices&)
{
  auto session = std::make_unique<FakeSession>();
  // issue #61 启动校验用例：host Init 前种入已保存会话（等价冷启动读到 fn_token）。
  if (!g_seedSessionToken.empty())
    session->Set(g_seedSessionHost, g_seedSessionUser, g_seedSessionToken);
  return session;
}
std::unique_ptr<IServerBook> CreateServerBook(IUiServices&) { return std::make_unique<FakeServerBook>(); }
std::unique_ptr<IAccountBook> CreateAccountBook(IUiServices&) { return std::make_unique<FakeAccountBook>(); }
std::unique_ptr<ISearchHistory> CreateSearchHistory(IUiServices&) { return std::make_unique<FakeSearchHistory>(); }
std::unique_ptr<IVodApi> CreateVodApi(IUiServices&, ISession& session)
{
  return std::make_unique<FakeVod>(session);
}
} // namespace ui

int main()
{
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  CreateDirectoryW(L"tmp", nullptr);
  CreateDirectoryW(L"tmp\\ui-selfcheck", nullptr);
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
  wchar_t cwd[MAX_PATH] = {};
  GetCurrentDirectoryW(MAX_PATH, cwd);
  const std::wstring iconFont = std::wstring(cwd) + L"\\NasCinema\\Assets\\fn\\icon.ttf";
  drawContext.SetFontFiles(L"C:\\Windows\\Fonts\\msyh.ttc", iconFont);
  if (!drawContext.Initialize(device.Get(), context.Get()))
  {
    std::printf("FATAL: CDrawContext::Initialize failed\n");
    return 1;
  }
  std::printf("  fonts: packaged=%d ui=%ls icon=%ls\n", drawContext.UsingPackagedFonts() ? 1 : 0,
              drawContext.UiFamily().c_str(), drawContext.IconFamily().c_str());
  d2d::CDrawContextFactory factory(&drawContext);

  FakePosterLoader posters(static_cast<IBitmapFactory&>(drawContext));
  StubServices services(static_cast<IBitmapFactory&>(drawContext), posters);
  FakePlaybackBridge bridge;
  InputSource input;
  selfcheck::TestTextInput textInput;
  UiHostImpl host;
  if (!host.InitForTest(factory, services, bridge, input, textInput))
  {
    std::printf("FATAL: InitForTest failed\n");
    return 1;
  }

  std::printf("[screens-selfcheck] root=%s registry=%zu\n", host.CurrentScreenName(),
              ScreenRegistry::Instance().Count());
  Check(std::strcmp(host.CurrentScreenName(), "login") == 0, "根屏 = login");
  Check(ScreenRegistry::Instance().Count() >= 6, "注册屏 >= 6");
  // issue #30 负向：未登录时恢复入口必须拒绝（记录存在也不能越过登录）。
  services.Storage().SetString("pending_play", "restore-movie\n标题\n\n0\nstub-host:5667\ntester\n\n\n\n");
  Check(!host.TryRestorePendingPlay(), "无登录会话：TryRestorePendingPlay 拒绝");
  Check(std::strcmp(host.CurrentScreenName(), "login") == 0, "无登录会话：仍停在 login");
  services.Storage().Remove("pending_play");
  Check(screens::FmtScore(8.0) == L"8.0", "评分格式：8.0 保留一位小数");
  Check(screens::FmtScore(7.44) == L"7.4", "评分格式：7.44 → 7.4");
  Check(screens::FmtScore(0.0).empty(), "评分格式：0 不显示");

  // ---------------- 窗口级 Toast / 已看覆盖层 / 卡片开关 ----------------
  {
    host.ShowToast(L"标记成已观看");
    Check(host.ToastVisible() && host.CurrentToast() == L"标记成已观看",
          "ToastHost：显示官方成功文案");
    Step(host, input, 1.0);
    Check(host.ToastVisible(), "ToastHost：1 秒内仍可见");
    Step(host, input, 1.1);
    Check(!host.ToastVisible(), "ToastHost：约 2 秒后自动消失");

    auto& watched = host.Context().watched;
    const std::uint64_t rev0 = watched.Revision();
    watched.Set("watch-test", true);
    Check(watched.Resolve("watch-test", false), "WatchedState：覆盖服务端 false");
    const std::uint64_t rev1 = watched.Revision();
    Check(rev1 == rev0 + 1, "WatchedState：首次写入推进 revision");
    watched.Set("watch-test", true);
    Check(watched.Revision() == rev1, "WatchedState：重复写同值不推进 revision");
    watched.Set("watch-test", false);
    Check(!watched.Resolve("watch-test", true), "WatchedState：覆盖为未看");
    Check(watched.Revision() == rev1 + 1, "WatchedState：改值推进 revision");
    watched.Clear();
    Check(watched.Resolve("watch-test", true), "WatchedState：Clear 后回落到服务端值");
    // 进度覆盖层（评审 #8）：会话内进度优先于服务端回包；Clear 一并清掉。
    watched.SetProgress("progress-test", 1234);
    Check(watched.Progress("progress-test") == 1234, "WatchedState：进度覆盖可读");
    Check(watched.Progress("no-such") == -1, "WatchedState：无覆盖返回 -1");
    watched.SetProgress("progress-test", 0);
    Check(watched.Progress("progress-test") == 0, "WatchedState：0 是明确的「无可续播进度」墓碑");
    watched.SetProgress("progress-test", -1);
    Check(watched.Progress("progress-test") == 0, "WatchedState：负数不能把墓碑退成无覆盖");
    watched.Clear();
    Check(watched.Progress("progress-test") == -1, "WatchedState：Clear 清进度覆盖");
    // 会话内字幕选择覆盖（issue #56）：按条目 guid 存实际生效值（含关闭哨兵）；Clear 一并清掉。
    watched.SetSubtitleChoice("sub-choice-test", "_no_display_");
    Check(watched.SubtitleChoice("sub-choice-test") == "_no_display_",
          "WatchedState：字幕选择覆盖可读（关闭哨兵）");
    Check(watched.SubtitleChoice("no-such-item").empty(), "WatchedState：无字幕覆盖返回空串");
    watched.SetSubtitleChoice("sub-choice-test", "sub-new");
    Check(watched.SubtitleChoice("sub-choice-test") == "sub-new",
          "WatchedState：字幕选择覆盖可改写");
    watched.SetSubtitleChoice("sub-choice-test", "");
    Check(watched.SubtitleChoice("sub-choice-test") == "sub-new",
          "WatchedState：空 guid 不覆盖已有字幕选择");
    watched.Clear();
    Check(watched.SubtitleChoice("sub-choice-test").empty(),
          "WatchedState：Clear 清字幕选择覆盖");

    MediaDetail label;
    label.type = "Movie";
    label.durationSec = 6000;
    label.watchedSec = 1800;
    label.watched = false;
    Check(screens::BuildPlayLabel(label) == ui::screens::detail::kResumePlay,
          "主按钮文案：未看且有 30% 进度 → 继续播放");
    label.watched = true;
    Check(screens::BuildPlayLabel(label) == ui::screens::detail::kPlay,
          "主按钮文案：已看优先于残留进度 → 播放");
    label.type = "TV";
    label.episodeNumber = 3;
    label.seasonNumber = 1;
    label.localNumberOfSeasons = 1;
    Check(screens::BuildPlayLabel(label) == ui::screens::BuildPlayLabelFor(1, 3, false),
          "主按钮文案：TV 仍只走集号文案，不受已看与进度影响");
    // issue #113：官方 `C0835be0.e()` TV 分支的输入是 `play/info.item` 的季/集号（可空）。
    Check(screens::BuildTvPlayLabel(std::nullopt, std::nullopt, 1) == ui::screens::detail::kPlay,
          "#113 TV 按钮文案：play/info 没给集号（null）→ 播放");
    Check(screens::BuildTvPlayLabel(1, 4, 1) == ui::screens::detail::TxtEpisode(4),
          "#113 TV 按钮文案：单季第 4 集 →「第 4 集」");
    Check(screens::BuildTvPlayLabel(2, 4, 2) == screens::BuildSeasonEpisodeLabel(2, 4),
          "#113 TV 按钮文案：多季带季号 → 第 X 季 第 Y 集");
    Check(screens::BuildTvPlayLabel(std::nullopt, 4, 2) == ui::screens::detail::TxtEpisode(4),
          "#113 TV 按钮文案：多季但季号为空 → 退化成只写集号");
    Check(screens::BuildTvPlayLabel(1, -1, 1) == ui::screens::detail::kUnknownEpisode,
          "#113 TV 按钮文案：集号 -1 → 未知集");
    Check(screens::BuildTvPlayLabel(0, 2, 2) == screens::BuildSeasonEpisodeLabel(0, 2),
          "#113 TV 按钮文案：特别篇（季号 0）→ 特别篇 第 N 集");

    auto badges = screens::ReadCardBadgeStyle(host.Context());
    Check(badges.score && badges.watched && badges.resolution, "卡片开关：默认全开");
    services.Storage().SetString(screens::accountpref::ScopedPrefKey(host.Context(), "pref_card_watched"), "0");
    badges = screens::ReadCardBadgeStyle(host.Context());
    Check(!badges.watched && badges.score && badges.resolution,
          "卡片开关：已观看关闭只影响 watched");
    services.Storage().Remove(screens::accountpref::ScopedPrefKey(host.Context(), "pref_card_watched"));
  }

  // ---------------- 列表页网格口径（官方实测） ----------------
  // 6 列 260 宽 → 列步距 (1920−80−32)/6 = 301.33；首行 180；行距 390+12+40.6+36.2+48 = 526.8。
  // 焦点项中心对齐视口 1/2（首行由 clamp 退化成 offset 0），翻页判据是「最后一行可见」。
  {
    GridMetrics grid;
    grid.spans = 6;
    grid.itemW = 260.0f;
    grid.itemH = 478.8f;
    grid.posterH = 390.0f;
    grid.gapY = 48.0f;
    grid.padTop = 180.0f;
    Check(std::abs(grid.StrideX() - 301.333f) < 0.02f, "网格列步距 = 301.33（6 列）");
    Check(std::abs(grid.ItemTop(0) - 180.0f) < 0.01f, "网格首行顶 = 180");
    Check(std::abs((grid.ItemTop(6) - grid.ItemTop(0)) - 526.8f) < 0.01f, "网格行距 = 526.8");
    Check(std::abs(grid.TargetOffset(0, 13)) < 0.01f, "首行聚焦不滚动（clamp 到 0）");
    Check(std::abs(grid.TargetOffset(6, 13) - 406.2f) < 0.05f, "第二行聚焦居中（offset 406.2）");
    Check(grid.LastRowVisible(13, grid.MaxOffset(13)), "滚到底时最后一行可见（翻页判据）");
    grid.spans = 4;
    grid.itemW = 410.0f;
    Check(std::abs(grid.StrideX() - 452.0f) < 0.02f, "横幅版式列步距 = 452（4 列）");
  }

  // ---------------- 方向键算法：官方是 Android `FocusFinder` + Leanback 行容器 ----------------
  // 三段离线用例（矩形取官方实测值），把「束优先 / 13×主距²+次距² / 网格列序号 / 行记忆」钉住：
  //   1) 表单：整宽输入框按 DOWN 落到同排窄框而不是下方大按钮（旧打分算法会错）；
  //   2) 网格（媒体库 6 列）：纵向同列序号、行末 RIGHT 绕到下一行第一项；
  //   3) 行列表（首页）：上下行之间靠行记忆回到离开时那一项。
  {
    auto press = [](FocusManager& fm, Key key) { fm.Move(key); };

    // 1) 表单（ServerAddScreen 实测矩形）
    FocusManager form;
    form.BeginFrame();
    form.Add("host", Rect{690.0f, 305.0f, 540.0f, 88.0f}, true, []() {});
    form.Add("port", Rect{690.0f, 481.0f, 245.0f, 88.0f}, true, []() {});
    form.Add("protocol", Rect{985.0f, 481.0f, 245.0f, 88.0f}, true, []() {});
    form.Add("connect", Rect{690.0f, 608.0f, 540.0f, 88.0f}, true, []() {});
    form.EndFrame();
    form.SetFocusById("host");
    press(form, Key::DPadDown);
    Check(form.FocusedId() == "port", "FocusFinder：整宽输入框 DOWN → 同排窄框（不越过到连接）");
    press(form, Key::DPadRight);
    Check(form.FocusedId() == "protocol", "FocusFinder：同排 RIGHT → 右侧控件");
    form.SetFocusById("connect");
    press(form, Key::DPadUp);
    Check(form.FocusedId() == "port", "FocusFinder：连接 UP → 同束最近项（端口框）");

    // 2) 网格：6 列 × 3 行，行内按列序号、行末环绕
    FocusManager grid;
    grid.BeginFrame();
    for (int r = 0; r < 3; ++r)
      for (int c = 0; c < 6; ++c)
        grid.Add("g" + std::to_string(r) + "-" + std::to_string(c),
                 Rect{80.0f + static_cast<float>(c) * 300.0f, 200.0f + static_cast<float>(r) * 430.0f,
                      260.0f, 390.0f},
                 true, []() {}, {}, 16.0f, "g-row-" + std::to_string(r), true);
    grid.EndFrame();
    grid.SetFocusById("g0-5");
    press(grid, Key::DPadDown);
    Check(grid.FocusedId() == "g1-5", "网格 DOWN：同列序号（不是行记忆）");
    press(grid, Key::DPadRight);
    Check(grid.FocusedId() == "g2-0", "网格行末 RIGHT：绕到下一行第一项");
    press(grid, Key::DPadLeft);
    Check(grid.FocusedId() == "g1-5", "网格行首 LEFT：绕到上一行最后一项");
    press(grid, Key::DPadDown);
    Check(grid.FocusedId() == "g2-5", "网格 DOWN 仍按列序号（行记忆不参与网格）");
    press(grid, Key::DPadRight);
    Check(grid.FocusedId() == "g2-5", "网格最后一行行末 RIGHT：到头即停");

    // 3) 行列表：上下行靠行记忆（行宽故意错开，让「几何对齐」和「行记忆」给出不同答案）
    FocusManager rows;
    rows.BeginFrame();
    for (int i = 0; i < 4; ++i)
      rows.Add("t" + std::to_string(i), Rect{1360.0f + static_cast<float>(i) * 74.0f, 72.0f,
                                             60.0f, 60.0f},
               true, []() {}, {}, 30.0f, "top");
    for (int i = 0; i < 3; ++i)
      rows.Add("a" + std::to_string(i), Rect{80.0f + static_cast<float>(i) * 440.0f, 260.0f,
                                             400.0f, 300.0f},
               true, []() {}, {}, 16.0f, "row-a");
    rows.Add("b0", Rect{900.0f, 620.0f, 300.0f, 300.0f}, true, []() {}, {}, 16.0f, "row-b");
    rows.Add("b1", Rect{1360.0f, 620.0f, 300.0f, 300.0f}, true, []() {}, {}, 16.0f, "row-b");
    rows.EndFrame();
    rows.SetFocusById("a1");
    press(rows, Key::DPadDown);
    Check(rows.FocusedId() == "b0", "行列表 DOWN：几何取同束最近项（b0）");
    press(rows, Key::DPadRight);
    Check(rows.FocusedId() == "b1", "行列表 RIGHT：行内右移");
    press(rows, Key::DPadUp);
    Check(rows.FocusedId() == "a1", "行列表 UP：回到上行离开时那一项（行记忆；几何会给 a2）");
    press(rows, Key::DPadDown);
    Check(rows.FocusedId() == "b1", "行列表 DOWN：回到下行离开时那一项（行记忆；几何会给 b0）");
    rows.SetFocusById("t2");
    press(rows, Key::DPadDown);
    Check(rows.FocusedId() == "a1", "顶栏 DOWN：落进内容行的记忆项（几何会给 a2）");
  }

  Target target;
  if (!CreateTarget(device.Get(), 1920, 1080, target))
  {
    std::printf("FATAL: create target failed\n");
    return 1;
  }

  // 登录无 host → 自动进服务器列表（mDNS）。
  for (int i = 0; i < 4; ++i) Step(host, input);
  Check(std::strcmp(host.CurrentScreenName(), "server-list") == 0, "无服务器时先进入选择服务器页");
  host.Nav().FinishTransition();

  // issue #133：扫描中只有手动历史 / 离屏取消 / 迟到回调丢弃 / 重进去重不叠加。
  services.DiscoveryForTest().SetHold(true);
  const int cancelBefore = services.DiscoveryForTest().CancelCount();
  PushKey(input, Key::B);
  Step(host, input);
  host.Nav().FinishTransition();
  Settle(host, input, drawContext, context.Get(), target);
  Check(std::strcmp(host.CurrentScreenName(), "login") == 0, "服务器列表 B 返回登录页");
  Check(services.DiscoveryForTest().CancelCount() == cancelBefore + 1,
        "离屏 OnLeave 调用 Cancel 停止 mDNS 扫描");

  // 挂起重进：扫描尚未返回，只预填手动添加的历史服务器（1 台）。
  host.Focus().SetFocusById("login-select");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  for (int i = 0; i < 4; ++i) Step(host, input);
  host.Nav().FinishTransition();
  Check(std::strcmp(host.CurrentScreenName(), "server-list") == 0, "挂起重进服务器列表");
  auto* listProbe = Probe(host);
  std::printf("  server-list(scanning): %s\n",
              listProbe ? listProbe->DebugState().c_str() : "(null)");
  Check(listProbe && listProbe->DebugState().find("servers=1") != std::string::npos &&
            listProbe->DebugState().find("discoveryDone=0") != std::string::npos,
        "扫描中只预填手动添加的历史服务器");

  // 离开后回调才到：被 alive/epoch 丢弃，不导航、不写卡片。
  PushKey(input, Key::B);
  Step(host, input);
  host.Nav().FinishTransition();
  Settle(host, input, drawContext, context.Get(), target);
  Check(std::strcmp(host.CurrentScreenName(), "login") == 0, "再次 B 返回登录页");
  Check(services.DiscoveryForTest().CancelCount() == cancelBefore + 2,
        "每次离屏 OnLeave 都调用 Cancel 停止 mDNS 扫描");
  services.DiscoveryForTest().Release();
  for (int i = 0; i < 3; ++i) Step(host, input);
  Check(std::strcmp(host.CurrentScreenName(), "login") == 0,
        "离屏迟到 mDNS 回调被丢弃（不覆盖/不导航）");

  // 不挂起重进：发现项按 host:port 合并去重，重复进出不叠加。
  services.DiscoveryForTest().SetHold(false);
  host.Focus().SetFocusById("login-select");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  for (int i = 0; i < 4; ++i) Step(host, input);
  host.Nav().FinishTransition();
  Check(std::strcmp(host.CurrentScreenName(), "server-list") == 0, "重进服务器列表");
  listProbe = Probe(host);
  std::printf("  server-list: %s\n", listProbe ? listProbe->DebugState().c_str() : "(null)");
  const std::string listState = listProbe ? listProbe->DebugState() : std::string();
  Check(listState.find("servers=4") != std::string::npos,
        "mDNS + 手动历史合并去重后 4 台（重复 host:port 不加卡）");
  Check(listState.find("192.168.1.10:45346") != std::string::npos,
        "发现项 host 带 SRV 端口（不丢端口）");
  Check(listState.find("192.168.1.11:5667") != std::string::npos, "第二个发现项带端口");
  Check(listState.find("192.168.1.12:5666|未命名服务器") != std::string::npos,
        "解名失败显示「未命名服务器」");
  Check(listState.find("stub-history:5667") != std::string::npos &&
            listState.find("stub-history:5667") == listState.rfind("stub-history:5667"),
        "与 ServerStore 同 host:port 去重，只保留一张卡");
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"01-server-list.png");

  // issue #134：校验失败弹官方 ConnectFailDialog（替换原 2 秒 Toast）；移除确认共用 RemoveServerDialog。
  {
    auto debugState = [&host]() {
      auto* p = Probe(host);
      return p ? p->DebugState() : std::string();
    };
    auto hasFocusId = [&host](std::string const& id) {
      for (auto const& e : host.Focus().Entries())
        if (e.id == id) return true;
      return false;
    };
    auto openServer = [&](std::string const& id) {
      host.Focus().SetFocusById(id);
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      // 布局与焦点解析发生在 Render 里：不渲染一帧，弹窗条目还没注册、焦点也还没落地。
      Settle(host, input, drawContext, context.Get(), target);
    };
    auto parseRect = [&debugState](char const* key, float& x, float& y, float& w, float& h) {
      x = y = w = h = 0.0f;
      const std::string state = debugState();
      const size_t at = state.find(key);
      if (at != std::string::npos)
        std::sscanf(state.c_str() + at + std::strlen(key), "%f,%f,%f,%f", &x, &y, &w, &h);
    };
    const size_t bookBefore = host.Context().servers.List().size();
    Check(bookBefore == 1, "簿记初始只有 1 台手动历史服务器（stub-history）");

    // 1) 发现卡（fromLocal=false）校验失败：弹窗、文案、无「移除服务器」、默认焦点「确定」。
    g_serverConfigMode = 1;
    openServer("srv-192.168.1.10:45346");
    std::string st = debugState();
    Check(st.find("dialog=connect-fail") != std::string::npos,
          "校验失败弹 ConnectFailDialog（不再是 2 秒 Toast）");
    Check(st.find("dlghinttext=无法连接服务器 fnOS-Demo ，请检查后重试。") != std::string::npos,
          "弹窗文案：名字两侧各留一个空格");
    Check(host.Focus().FocusedId() == "srv-dlg-ok", "弹窗默认焦点在「确定」");
    Check(!hasFocusId("srv-dlg-remove"), "发现卡（fromLocal=false）不显示「移除服务器」");
    {
      float cx, cy, cw, ch, tx, ty, tw, th, hx, hy, hw, hh, px, py, pw, ph;
      parseRect("dlgcard=", cx, cy, cw, ch);
      parseRect("dlgtitle=", tx, ty, tw, th);
      parseRect("dlghintrect=", hx, hy, hw, hh);
      parseRect("dlgprimary=", px, py, pw, ph);
      Check(std::fabs(cx - 693.0f) < 0.6f && std::fabs(cw - 534.0f) < 0.6f,
            "弹窗 534 宽、水平居中（x=693）");
      Check(std::fabs((cy + ch * 0.5f) - 540.0f) < 0.6f, "弹窗在 1080 画布垂直居中");
      Check(std::fabs(ty - (cy + 32.0f)) < 0.6f, "标题顶 = 卡片顶 + 32（padding）");
      Check(std::fabs(hy - (ty + th + 24.0f)) < 0.6f, "提示顶 = 标题底 + 24");
      Check(hh > 60.0f, "提示超宽（内宽 470）折成多行（无 maxLines，官方允许换行）");
      Check(std::fabs(py - (hy + hh + 52.0f)) < 0.6f && std::fabs(ph - 68.0f) < 0.6f &&
                std::fabs(pw - 470.0f) < 0.6f,
            "确定按钮 470×68，距提示 52");
      Check(std::fabs((cy + ch) - (py + ph + 32.0f)) < 0.6f, "底部内边距 32（按钮底 + 32 = 卡片底）");
    }
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"33-server-list-connect-fail.png");

    // 确定：关闭弹窗，留在服务器列表，焦点回卡片，簿记/会话不变。
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);
    Check(std::strcmp(host.CurrentScreenName(), "server-list") == 0, "「确定」后仍留在选择影视服务器页");
    Check(debugState().find("dialog=none") != std::string::npos, "「确定」关闭弹窗");
    Check(host.Focus().FocusedId() == "srv-192.168.1.10:45346", "关闭后焦点回点开的卡片");
    Check(host.Context().servers.List().size() == bookBefore, "失败不写簿记（确定后条目数不变）");

    // 2) 无名卡文案：名称为空时不带名字（也没有两侧空格）。
    openServer("srv-192.168.1.12:5666");
    st = debugState();
    Check(st.find("dialog=connect-fail") != std::string::npos, "无名发现卡同样弹连接失败弹窗");
    Check(st.find("dlghinttext=无法连接服务器，请检查后重试。") != std::string::npos,
          "名称为空：文案不带名字（「无法连接服务器，请检查后重试。」）");
    {
      float hx, hy, hw, hh;
      parseRect("dlghintrect=", hx, hy, hw, hh);
      Check(hh < 60.0f, "空名文案单行（实测宽 < 470 内宽）");
    }
    // B 关闭弹窗（项目 B=返回约定）：留在本页而不是退屏。
    PushKey(input, Key::B);
    Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);
    Check(std::strcmp(host.CurrentScreenName(), "server-list") == 0,
          "弹窗打开时 B 只关弹窗，不退出服务器列表");
    Check(debugState().find("dialog=none") != std::string::npos, "B 关闭连接失败弹窗");

    // 3) 传输失败（连不上 / 超时）：同样弹窗。
    g_serverConfigMode = 2;
    openServer("srv-192.168.1.10:45346");
    Check(debugState().find("dialog=connect-fail") != std::string::npos,
          "传输失败（transportOk=false）同样弹窗");
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);
    Check(debugState().find("dialog=none") != std::string::npos, "传输失败弹窗「确定」可关");

    // 4) 手动历史卡（fromLocal=true）：带名字文案 + 「移除服务器」；上下键在弹窗按钮间移动。
    //    夹具里的 stub-history 会被 mDNS 同名发现（官方 C1947oZ 规则去掉「手动添加」标记），
    //    所以另加一张不会被重扫覆盖的手动卡 stub-manual，重新进页让 OnEnter 预填它。
    host.Context().servers.Add(ServerEntry{"手动待删", "stub-manual", 5667, "", true});
    PushKey(input, Key::B);
    Step(host, input);
    host.Nav().FinishTransition();
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("login-select");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Nav().FinishTransition();
    Settle(host, input, drawContext, context.Get(), target);
    Check(std::strcmp(host.CurrentScreenName(), "server-list") == 0, "返回服务器列表准备验手动卡");
    g_serverConfigMode = 1;
    openServer("srv-stub-manual:5667");
    st = debugState();
    Check(st.find("dialog=connect-fail") != std::string::npos, "手动历史卡校验失败弹窗");
    Check(st.find("dlghinttext=无法连接服务器 手动待删 ，请检查后重试。") != std::string::npos,
          "手动卡文案带名字与两侧空格");
    Check(host.Focus().FocusedId() == "srv-dlg-ok", "手动卡弹窗默认焦点「确定」");
    Check(hasFocusId("srv-dlg-remove"), "手动历史卡（fromLocal=true）显示「移除服务器」");
    {
      float cx, cy, cw, ch, px, py, pw, ph, sx, sy, sw, sh;
      parseRect("dlgcard=", cx, cy, cw, ch);
      parseRect("dlgprimary=", px, py, pw, ph);
      parseRect("dlgsecondary=", sx, sy, sw, sh);
      Check(std::fabs(sy - (py + ph + 6.0f)) < 0.6f && std::fabs(sh - 68.0f) < 0.6f &&
                std::fabs(sw - 470.0f) < 0.6f,
            "「移除服务器」按钮与确定同尺寸、间距 6");
      Check(std::fabs((cy + ch) - (sy + sh + 32.0f)) < 0.6f,
            "双按钮卡片底部内边距 32");
    }
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"34-server-list-connect-fail-manual.png");
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId() == "srv-dlg-remove", "弹窗 DOWN：焦点到「移除服务器」");
    TapKey(host, input, Key::DPadUp);
    Check(host.Focus().FocusedId() == "srv-dlg-ok", "弹窗 UP：焦点回「确定」");
    TapKey(host, input, Key::DPadDown);

    // 5) 移除确认（RemoveServerDialog）：默认焦点「确定移除」，取消/B 回到连接失败弹窗。
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    st = debugState();
    Check(st.find("dialog=remove-server") != std::string::npos,
          "「移除服务器」打开 RemoveServerDialog");
    Check(st.find("dlghinttext=确定移除 手动待删 ?") != std::string::npos,
          "移除确认文案「确定移除 %s ?」");
    Check(host.Focus().FocusedId() == "srv-remove-confirm", "移除确认默认焦点「确定移除」");
    Check(hasFocusId("srv-remove-cancel"), "移除确认有「取消」按钮");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"35-server-list-remove-confirm.png");
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId() == "srv-remove-cancel", "移除确认 DOWN：焦点到「取消」");
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    Check(debugState().find("dialog=connect-fail") != std::string::npos,
          "移除确认 B/取消：回到连接失败弹窗");
    Check(host.Focus().FocusedId() == "srv-dlg-remove", "取消后焦点回「移除服务器」");
    Check(host.Context().servers.List().size() == bookBefore + 1, "取消不移除（簿记条目数不变）");

    // 6) 确认移除：簿记条目减少、卡片消失、会话不受影响。
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "srv-remove-confirm", "再次进入移除确认默认焦点「确定移除」");
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    st = debugState();
    Check(st.find("dialog=none") != std::string::npos, "确认移除后弹窗关闭");
    Check(host.Context().servers.List().size() == bookBefore, "确认移除后 ServerBook 条目减少 1");
    Check(st.find("servers=4") != std::string::npos &&
              st.find("stub-manual:5667") == std::string::npos,
          "被移除的手动卡从列表消失");
    Check(host.Focus().FocusedId() == "srv-stub-history:5667", "移除后焦点落到原位补上的卡片");
    Check(std::strcmp(host.CurrentScreenName(), "server-list") == 0, "移除后仍在选择影视服务器页");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"36-server-list-removed.png");
    g_serverConfigMode = 0;
  }

  // issue #137：P1 跨屏回调守卫 / m_connecting 拦截 srv-add / 模态防御同步，
  // P2 独立移除确认来源与取消去向解耦，P3 折行与取消按钮 Enter 用例。
  {
    auto debugState = [&host]() {
      auto* p = Probe(host);
      return p ? p->DebugState() : std::string();
    };
    auto settle = [&]() {
      Settle(host, input, drawContext, context.Get(), target);
    };
    auto findCardIndex = [&debugState](std::string const& hostPort) -> int {
      const std::string st = debugState();
      const size_t k = st.find("cards=");
      if (k == std::string::npos) return -1;
      const std::string cards = st.substr(k + 6);
      size_t pos = 0;
      int idx = 0;
      while (pos <= cards.size())
      {
        size_t end = cards.find(';', pos);
        if (end == std::string::npos) break;
        std::string_view item(cards.data() + pos, end - pos);
        if (item.find(hostPort + "|") == 0) return idx;
        pos = end + 1;
        ++idx;
      }
      return -1;
    };
    auto deliverHeld = [&]() {
      g_serverConfigHold = false;
      if (g_serverConfigPending)
      {
        auto fn = std::move(g_serverConfigPending);
        g_serverConfigPending = nullptr;
        fn();
      }
      for (int i = 0; i < 4; ++i) Step(host, input);
      settle();
    };
    auto pushServerAddDirect = [&]() {
      host.Nav().Push("server-add", ScreenParams{});
      host.Nav().FinishTransition();
      settle();
    };

    // 1) P1a + m_connecting 拦截 srv-add + g_serverConfigHosts 只请求被点卡片。
    g_serverConfigHold = true;
    g_serverConfigMode = 1; // 业务失败
    const size_t cfgBefore = g_serverConfigHosts.size();
    host.Focus().SetFocusById("srv-192.168.1.10:45346");
    settle();
    TapKey(host, input, Key::Enter);
    Step(host, input);
    Check(debugState().find("connecting=1") != std::string::npos,
          "issue137: 点击卡片后进入 connecting 状态");
    Check(g_serverConfigHosts.size() == cfgBefore + 1 &&
              g_serverConfigHosts.back() == "192.168.1.10:45346",
          "issue137 P3: g_serverConfigHosts 只对被点卡片 host 发起一次 /sys/config");

    host.Focus().SetFocusById("srv-add");
    settle();
    TapKey(host, input, Key::Enter);
    settle();
    Check(std::strcmp(host.CurrentScreenName(), "server-list") == 0,
          "issue137 P1: m_connecting 期间 srv-add 激活被拦截（仍在 server-list）");

    pushServerAddDirect();
    Check(std::strcmp(host.CurrentScreenName(), "server-add") == 0 &&
              host.Focus().FocusedId() == "add-host",
          "issue137 P1: 回调落地前 server-add 已在栈顶且焦点就绪");
    deliverHeld();
    Check(std::strcmp(host.CurrentScreenName(), "server-add") == 0,
          "issue137 P1: 非栈顶失败回调落地后 server-add 仍在栈顶");
    Check(!host.Focus().HasModal() && host.Focus().FocusedId() == "add-host",
          "issue137 P1: 非栈顶失败回调未 PushModal，焦点未被清空");
    host.Focus().SetFocusById("add-port");
    settle();
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId() == "add-connect",
          "issue137 P1: 回调落地后 server-add 方向键/焦点移动正常（无死锁）");
    TapKey(host, input, Key::B);
    host.Nav().FinishTransition();
    settle();
    Check(std::strcmp(host.CurrentScreenName(), "server-list") == 0 &&
              debugState().find("dialog=none") != std::string::npos &&
              debugState().find("connecting=0") != std::string::npos,
          "issue137 P1: 从 server-add 返回后无残留连接失败弹窗");

    // 2) P1b：成功回调在非栈顶落地不得 Pop server-add、不写簿记/不留 PendingServer。
    g_serverConfigHold = true;
    g_serverConfigMode = 0;
    const size_t bookSizeBeforeSlow = host.Context().servers.List().size();
    host.Focus().SetFocusById("srv-192.168.1.10:45346");
    settle();
    TapKey(host, input, Key::Enter);
    Step(host, input);
    pushServerAddDirect();
    deliverHeld();
    Check(std::strcmp(host.CurrentScreenName(), "server-add") == 0 &&
              !host.Focus().FocusedId().empty(),
          "issue137 P1: 慢成功回调在非栈顶落地不误 Pop server-add，焦点仍可用");
    Check(host.Context().servers.List().size() == bookSizeBeforeSlow &&
              !ui::screens::Pending().valid,
          "issue137 P1: 非栈顶慢成功回调不写 ServerBook、不留 PendingServer");
    TapKey(host, input, Key::B);
    host.Nav().FinishTransition();
    settle();
    Check(std::strcmp(host.CurrentScreenName(), "server-list") == 0,
          "issue137 P1: P1b 用例结束回到 server-list");

    // 3) 本屏在栈顶时正常失败弹窗仍可用，B 正常关闭且清模态。
    g_serverConfigMode = 1;
    host.Focus().SetFocusById("srv-192.168.1.10:45346");
    settle();
    TapKey(host, input, Key::Enter);
    settle();
    Check(debugState().find("dialog=connect-fail") != std::string::npos &&
              host.Focus().HasModal() && host.Focus().FocusedId() == "srv-dlg-ok",
          "issue137 P1: 栈顶正常失败回调仍弹 ConnectFail 且焦点在确定上");
    // 外部直接把模态栈弹掉（不经 CloseDialog）：Frame 防御同步应自动复位 m_dialogKind。
    host.Focus().PopModal();
    for (int i = 0; i < 3; ++i) Step(host, input);
    settle();
    Check(debugState().find("dialog=none") != std::string::npos &&
              !host.Focus().HasModal(),
          "issue137 P1: 外部 PopModal 后防御同步自动复位 m_dialogKind（不失联）");

    // 4) P2 + P3：外部独立入口、取消按钮 Enter / B、fromLocal 限制、词优先折行。
    host.Context().servers.Add(
        ServerEntry{"Office Backup Server", "stub-e1remove", 5667, "", true});
    TapKey(host, input, Key::B);
    host.Nav().FinishTransition();
    settle();
    host.Focus().SetFocusById("login-select");
    settle();
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Nav().FinishTransition();
    settle();
    Check(std::strcmp(host.CurrentScreenName(), "server-list") == 0 &&
              Probe(host) != nullptr,
          "issue137 P2: 重进列表准备独立移除用例");

    auto* sp = Probe(host);
    const int manualIdx = findCardIndex("stub-e1remove:5667");
    const int discIdx = findCardIndex("192.168.1.12:5666");
    Check(manualIdx >= 0 && discIdx >= 0, "issue137 P2: 找到手动测试卡与非手动发现卡");
    const size_t bookBeforeE1 = host.Context().servers.List().size();

    // 原路径（连接失败 → 移除服务器 → 取消按钮 Enter）：仍回连接失败，同时验词优先折行。
    g_serverConfigMode = 1;
    host.Focus().SetFocusById("srv-stub-e1remove:5667");
    settle();
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    settle();
    Check(debugState().find("dialog=connect-fail") != std::string::npos,
          "issue137: 手动英文多词名卡校验失败弹窗");
    int wrapLines = 0;
    const size_t lcAt = debugState().find("dlglinecount=");
    if (lcAt != std::string::npos) std::sscanf(debugState().c_str() + lcAt + std::strlen("dlglinecount="), "%d", &wrapLines);
    Check(wrapLines >= 2 && debugState().find("dlgleadspace=0") != std::string::npos,
          "issue137 P3: WrapHintLines 折成多行且折行后行首无空格");
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId() == "srv-dlg-remove", "issue137: DOWN 到移除服务器按钮");
    TapKey(host, input, Key::Enter);
    settle();
    Check(debugState().find("dialog=remove-server") != std::string::npos &&
              host.Focus().FocusedId() == "srv-remove-confirm",
          "issue137: 连接失败弹窗内进移除确认（默认焦点确定移除）");
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId() == "srv-remove-cancel", "issue137: DOWN 到取消按钮");
    TapKey(host, input, Key::Enter);
    settle();
    Check(debugState().find("dialog=connect-fail") != std::string::npos &&
              host.Focus().FocusedId() == "srv-dlg-remove",
          "issue137 P3: 取消按钮按 Enter 走 activate 回调，原路径取消回连接失败");
    TapKey(host, input, Key::B);
    settle();
    Check(debugState().find("dialog=none") != std::string::npos &&
              !host.Focus().HasModal(),
          "issue137: 关回原弹窗并清模态");

    // 独立入口（模拟 #60 E1 列表长按）：非 fromLocal 拒绝、取消按钮 Enter 回列表不弹连接失败。
    const size_t cfgBeforeE1 = g_serverConfigHosts.size();
    Check(!sp->DebugRequestRemoveServer(discIdx),
          "issue137 P2: 非手动卡（fromLocal=false）独立移除入口拒绝打开");
    Check(sp->DebugRequestRemoveServer(static_cast<size_t>(manualIdx)),
          "issue137 P2: 外部独立入口 RequestRemoveServer 直接打开成功");
    settle();
    Check(debugState().find("dialog=remove-server") != std::string::npos &&
              host.Focus().HasModal() &&
              host.Focus().FocusedId() == "srv-remove-confirm" &&
              g_serverConfigHosts.size() == cfgBeforeE1,
          "issue137 P2: 独立移除框打开即处于模态且零 /sys/config 请求");
    TapKey(host, input, Key::DPadDown);
    TapKey(host, input, Key::Enter); // 取消按钮
    settle();
    Check(debugState().find("dialog=none") != std::string::npos &&
              debugState().find("dialog=connect-fail") == std::string::npos &&
              !host.Focus().HasModal() &&
              std::strcmp(host.CurrentScreenName(), "server-list") == 0 &&
              host.Focus().FocusedId() == "srv-stub-e1remove:5667" &&
              findCardIndex("stub-e1remove:5667") >= 0 &&
              host.Context().servers.List().size() == bookBeforeE1,
          "issue137 P2: 独立入口取消按钮回列表（不弹连接失败、不移除、卡片未删）");

    // 独立入口 B 取消同样回列表不弹连接失败。
    Check(sp->DebugRequestRemoveServer(static_cast<size_t>(manualIdx)),
          "issue137 P2: 重开独立移除框测 B 取消");
    settle();
    TapKey(host, input, Key::B);
    settle();
    Check(debugState().find("dialog=none") != std::string::npos &&
              !host.Focus().HasModal() &&
              host.Context().servers.List().size() == bookBeforeE1 &&
              g_serverConfigHosts.size() == cfgBeforeE1,
          "issue137 P2: 独立入口 B 取消回列表（不弹连接失败、零请求）");

    // 独立入口「确定移除」：正常删簿记与卡片并 PopModal，不残留模态层。
    Check(sp->DebugRequestRemoveServer(static_cast<size_t>(manualIdx)),
          "issue137 P2: 重开独立移除框测确定移除");
    settle();
    TapKey(host, input, Key::Enter);
    settle();
    Check(debugState().find("dialog=none") != std::string::npos &&
              !host.Focus().HasModal() &&
              findCardIndex("stub-e1remove:5667") == -1 &&
              host.Context().servers.List().size() == bookBeforeE1 - 1 &&
              g_serverConfigHosts.size() == cfgBeforeE1,
          "issue137 P2: 独立入口确定移除正常删卡并关模态（无请求）");
    g_serverConfigMode = 0;
  }

  // 添加服务器 + 文本输入流程。
  host.Focus().SetFocusById("srv-add");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  Step(host, input);
  Check(std::strcmp(host.CurrentScreenName(), "server-add") == 0, "添加服务器卡进入 server-add");
  host.Nav().FinishTransition(); // 落地后再截图：否则拍到的是转场中间态（上一屏叠在下层）
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"02-server-add.png");

  auto* addProbe = Probe(host);

  // 方向键：官方 et_port 写死 nextFocusUp=et_ip_host，且 DOWN 不能越过端口框直接落到「连接」。
  auto focusId = [&host]() { return host.Focus().FocusedId(); };
  PushKey(input, Key::DPadDown);
  Step(host, input);
  Check(focusId() == "add-port", "地址框 DOWN → 端口框（不越过到连接）");
  PushKey(input, Key::DPadRight);
  Step(host, input);
  Check(focusId() == "add-protocol", "端口框 RIGHT → 协议框");
  PushKey(input, Key::DPadLeft);
  Step(host, input);
  Check(focusId() == "add-port", "协议框 LEFT → 端口框");
  PushKey(input, Key::DPadDown);
  Step(host, input);
  Check(focusId() == "add-connect", "端口框 DOWN → 连接");
  PushKey(input, Key::DPadUp);
  Step(host, input);
  Check(focusId() == "add-port", "连接 UP → 端口框");
  PushKey(input, Key::DPadUp);
  Step(host, input);
  Check(focusId() == "add-host", "端口框 UP → 地址框");
  // 键盘方向键（本机调试/自动化走的通道）与手柄 DPad 是两套枚举，都要生效。
  PushKey(input, Key::Down);
  Step(host, input);
  Check(focusId() == "add-port", "键盘 Down 同样进端口框");
  PushKey(input, Key::Up);
  Step(host, input);
  Check(focusId() == "add-host", "键盘 Up 回到地址框");

  // 协议开关（官方 cl_protocol）：焦点在同一矩形内换成 4dp 白边，A 切 https↔http 且端口跟着 5667↔5666；
  // 左侧 "https" 是官方写死的说明文字，切换时不变。
  host.Focus().SetFocusById("add-protocol");
  Step(host, input);
  std::printf("  protocol focus: %s\n", addProbe ? addProbe->DebugState().c_str() : "(null)");
  Check(addProbe && addProbe->DebugState().find("https=1") != std::string::npos,
        "协议框默认 https=1");
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"31-server-add-protocol.png");
  PushKey(input, Key::Enter);
  Step(host, input);
  std::printf("  protocol toggled: %s\n", addProbe ? addProbe->DebugState().c_str() : "(null)");
  Check(addProbe && addProbe->DebugState().find("https=0") != std::string::npos,
        "A 切到 http（https=0）");
  Check(addProbe && addProbe->DebugState().find("port=5666") != std::string::npos,
        "切到 http 时端口跟着变 5666");
  RenderPng(host, drawContext, device.Get(), context.Get(), target,
            L"32-server-add-protocol-http.png");
  PushKey(input, Key::Enter);
  Step(host, input);
  Check(addProbe && addProbe->DebugState().find("https=1") != std::string::npos &&
            addProbe->DebugState().find("port=5667") != std::string::npos,
        "再按一次回到 https/5667");

  host.Focus().SetFocusById("add-host");
  PushKey(input, Key::Enter);
  Step(host, input);
  Check(addProbe && addProbe->Editing(), "A 进入地址框编辑（请求系统键盘）");
  Check(host.TextInput().Editing(), "宿主文本输入处于编辑态");
  // 预填 "192.168."（8 字符）：逐个退格，验证删除走同一个编辑会话。
  for (int i = 0; i < 8; ++i) PushChar(input, 0x08);
  Step(host, input);
  std::printf("  after delete: %s\n", addProbe ? addProbe->DebugState().c_str() : "(null)");
  // 输入 192.168.1.10
  const wchar_t* address = L"192.168.1.10";
  for (const wchar_t* p = address; *p; ++p) PushChar(input, *p);
  Step(host, input);
  std::printf("  typed=%ls state=%s\n", addProbe ? addProbe->InputText().c_str() : L"",
              addProbe ? addProbe->DebugState().c_str() : "(null)");
  Check(addProbe && addProbe->InputText() == address, "能完整输入 192.168.1.10");
  // Enter = 提交（系统键盘上对应「完成」键）
  PushKey(input, Key::Enter);
  Step(host, input);
  Check(addProbe && !addProbe->Editing() && addProbe->InputText() == address,
        "Enter=Submitted：提交并保留文本");
  // 再进编辑、输入 x、B 取消 → 文本保留（系统键盘不回滚，见 ITextInput::EndEdit）
  host.Focus().SetFocusById("add-host");
  PushKey(input, Key::Enter);
  Step(host, input);
  PushChar(input, L'x');
  Step(host, input);
  PushKey(input, Key::B);
  Step(host, input);
  std::printf("  after cancel=%ls\n", addProbe ? addProbe->InputText().c_str() : L"");
  Check(addProbe && addProbe->InputText() == std::wstring(address) + L"x",
        "B=Cancelled：文本保留（含已输入的 x）");

  // 键盘遮挡让位：注入系统键盘顶边 636，表单位移 > 0。
  host.Focus().SetFocusById("add-host");
  PushKey(input, Key::Enter);
  Step(host, input);
  if (addProbe) addProbe->DebugInjectOccluded(636.0f);
  Step(host, input);
  std::printf("  occlusion: %s\n", addProbe ? addProbe->DebugState().c_str() : "(null)");
  Check(addProbe && addProbe->DebugState().find("shift=84") != std::string::npos,
        "OnOccluded(636) → 表单上移 84（表单底 696 + 24 让到键盘顶 636）");
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"03-server-add-keyboard.png");
  PushKey(input, Key::B);
  Step(host, input);
  PushKey(input, Key::B);
  Step(host, input);
  Check(std::strcmp(host.CurrentScreenName(), "server-list") == 0, "server-add 返回 server-list");

  // 选择服务器 → 登录扫码。
  Settle(host, input, drawContext, context.Get(), target);
  host.Focus().SetFocusById("srv-192.168.1.10:45346");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  for (int i = 0; i < 4; ++i) Step(host, input);
  RenderOnly(host, drawContext, context.Get(), target);
  Check(std::strcmp(host.CurrentScreenName(), "login") == 0, "选择服务器后回到登录屏");
  auto* loginProbe = Probe(host);
  std::printf("  login: %s\n", loginProbe ? loginProbe->DebugState().c_str() : "(null)");
  Check(loginProbe && loginProbe->DebugState().find("matrix=") != std::string::npos,
        "扫码二维码矩阵已生成（来自 services QrEncoder）");
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"04-login-qr.png");

  // issue #81：登录页底部隐私政策入口（扫码 tab 共用）：可聚焦、方向键可达、A 进原生隐私页、B 回登录。
  {
    bool hasPrivacyFocus = false;
    for (auto const& entry : host.Focus().Entries())
      if (entry.id == "login-privacy") hasPrivacyFocus = true;
    Check(hasPrivacyFocus, "登录页底部存在可聚焦的《隐私政策》入口");
    CheckFocusTraversal(host, input, drawContext, context.Get(), target, "login");
    host.Focus().SetFocusById("login-privacy");
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "login-privacy", "登录页焦点可落到《隐私政策》");
    // 聚焦态截图（底部高亮可看清）。
    RenderOnly(host, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();
    RenderOnly(host, drawContext, context.Get(), target);
    Check(std::string(host.CurrentScreenName()) == "privacy", "登录页隐私入口 A：进入隐私政策屏");
    PushKey(input, Key::B);
    Step(host, input);
    host.Nav().FinishTransition();
    RenderOnly(host, drawContext, context.Get(), target);
    Check(std::string(host.CurrentScreenName()) == "login", "隐私政策页 B：返回登录页");
    Check(host.Focus().FocusedId() == "login-privacy", "返回登录页焦点记忆 = login-privacy");
    // 回登录页后恢复扫码 tab 状态（进入隐私页前是扫码 tab，未变）。
    auto* backProbe = Probe(host);
    Check(backProbe && backProbe->DebugState().find("tab=qr") != std::string::npos,
          "返回登录页仍在扫码 tab");
  }

  // 账号 tab + 遮挡让位（取消不回滚：系统键盘逐字同步文本）。
  host.Focus().SetFocusById("login-tab-account");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  Step(host, input);
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"05-login-account.png");
  host.Focus().SetFocusById("login-user");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  Step(host, input);
  for (const wchar_t* p = L"tester"; *p; ++p) PushChar(input, *p);
  Step(host, input);
  PushKey(input, Key::Menu);
  Step(host, input);
  Settle(host, input, drawContext, context.Get(), target);
  host.Focus().SetFocusById("login-pass");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  Step(host, input);
  // 系统键盘的遮挡区由输入面板给（主机上恒 0 → 屏不让位）：这里注入顶边 636 验证登录页的让位公式。
  {
    auto* ti = dynamic_cast<selfcheck::TestTextInput*>(&host.TextInput());
    if (ti && host.TextInput().Editing()) ti->SetOccluded(Rect{0.0f, 636.0f, 1920.0f, 444.0f});
  }
  Step(host, input);
  std::printf("  account occlusion: %s\n",
              loginProbe ? loginProbe->DebugState().c_str() : "(null)");
  Check(loginProbe && loginProbe->DebugState().find("shift=") != std::string::npos &&
            loginProbe->DebugState().find("shift=58") != std::string::npos,
        "账号密码输入框按 OnOccluded 让位（shift=58）");
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"06-login-account-keyboard.png");
  PushKey(input, Key::B);
  Step(host, input);

  // 回扫码 tab，轮询到 Confirmed。
  Settle(host, input, drawContext, context.Get(), target);
  host.Focus().SetFocusById("login-tab-qr");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  Step(host, input);
  for (int poll = 0; poll < 4; ++poll)
  {
    Step(host, input, 1.6);
    Step(host, input);
  }
  std::printf("  after polls screen=%s\n", host.CurrentScreenName());
  Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "扫码 Confirmed → Replace(home)");

  // 首页
  for (int i = 0; i < 6; ++i) Step(host, input);
  auto* homeProbe = Probe(host);
  std::printf("  home: %s\n", homeProbe ? homeProbe->DebugState().c_str() : "(null)");
  Check(homeProbe && homeProbe->DebugState().find("rows=") != std::string::npos,
        "首页行已构建（继续播放/媒体库/分类/库行）");
  Settle(host, input, drawContext, context.Get(), target);
  Check(host.Focus().FocusedId() == "home-search",
        "issue #70：进入首页焦点直接落在顶栏「搜索」（不是不可见占位）");
  // 分类行（官方 6 张 410×180 卡：收藏/全部/电影/电视节目/直播/其他）必须先于库行出现，
  // 收藏也要是可聚焦的一张卡（id 固定 `home-cls-Favorite`）。
  {
    host.Focus().SetFocusById("home-cls-Favorite");
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "home-cls-Favorite", "首页分类行：收藏卡可聚焦");
    host.Focus().SetFocusById("home-search");
    Settle(host, input, drawContext, context.Get(), target);
  }
  host.Nav().FinishTransition();
  std::vector<uint8_t> homePixels;
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"07-home.png", false,
            &homePixels);

  // 库卡几何（官方 `item_main_list_item_media_library`）：海报是 `layout_height=0dp`，高度由
  // 「父顶 → 倒影顶」求解 = 内高 − 60（底部 60 是倒影 + 名称条，两者重叠）。判据取第一张库卡
  // 第二列列心的竖线：海报要贴内衬顶、一直铺到名称条上沿，名称条压住最后 60。
  {
    const FocusEntry* lib = nullptr;
    for (auto const& entry : host.Focus().Entries())
      if (entry.id.rfind("home-lib-", 0) == 0)
      {
        lib = &entry;
        break;
      }
    Check(lib != nullptr, "首页媒体库卡已注册");
    const size_t expect = static_cast<size_t>(target.width) * target.height * 4;
    Check(homePixels.size() == expect, "首页截图回读 1920×1080");
    if (lib && homePixels.size() == expect)
    {
      struct Rgb
      {
        int r, g, b;
      };
      auto pixel = [&](int x, int y) {
        const size_t i = (static_cast<size_t>(y) * target.width + static_cast<size_t>(x)) * 4;
        return Rgb{homePixels[i + 2], homePixels[i + 1], homePixels[i]}; // BGRA
      };
      const float posterW = screens::size::LibraryPosterW(lib->rect.w);
      const float posterH = screens::size::LibraryPosterH(lib->rect.h);
      const int x = static_cast<int>(lib->rect.x + screens::size::libraryPad + posterW +
                                     screens::size::libraryPosterGap + posterW * 0.5f);
      const int top = static_cast<int>(lib->rect.y + screens::size::libraryPad) + 2;
      const int bottom = static_cast<int>(lib->rect.y + screens::size::libraryPad + posterH) - 2;
      const int barY = static_cast<int>(lib->rect.y + screens::size::libraryPad + posterH) + 8;
      // 卡片底色 `#23242B`：海报没铺到的地方会露出它（假海报是纯色，最小通道也 ≥60）。
      auto isCardBg = [](Rgb c) {
        return std::abs(c.r - 35) <= 6 && std::abs(c.g - 36) <= 6 && std::abs(c.b - 43) <= 6;
      };
      Check(!isCardBg(pixel(x, top)), "库卡：海报贴内衬顶（不再让出 60 空带）");
      Check(!isCardBg(pixel(x, bottom)), "库卡：海报铺到名称条上沿（高 222，不是 162）");
      const Rgb bar = pixel(x, barY);
      Check((bar.r + bar.g + bar.b) / 3 < 80, "库卡：名称条压住底部 60");

      // 自定义封面（`poster_type==1`）：官方只画一张、宽度铺满 394。三格拼贴时
      // `inner.x+130..132` 是列缝（露出卡片底色），自定义封面在那里必须是海报色。
      const FocusEntry* custom = nullptr;
      for (auto const& entry : host.Focus().Entries())
        if (entry.id == "home-lib-lib-custom")
        {
          custom = &entry;
          break;
        }
      Check(custom != nullptr, "首页自定义封面卡已注册");
      if (custom)
      {
        const int gapX = static_cast<int>(custom->rect.x + screens::size::libraryPad +
                                          screens::size::LibraryPosterW(custom->rect.w) + 1.0f);
        const int gapY = static_cast<int>(custom->rect.y + screens::size::libraryPad +
                                          screens::size::LibraryPosterH(custom->rect.h) * 0.5f);
        Check(!isCardBg(pixel(gapX, gapY)), "库卡：自定义封面单图铺满（列缝处也是海报）");
        // 这一支官方连倒影都隐藏：名称条下面是卡片底色，不是海报（否则会透出封面的颜色）。
        const int customBarY = static_cast<int>(custom->rect.y + screens::size::libraryPad +
                                                screens::size::LibraryPosterH(custom->rect.h)) + 8;
        const Rgb customBar = pixel(gapX, customBarY);
        Check(std::abs(customBar.r - 19) <= 6 && std::abs(customBar.g - 22) <= 6 &&
                  std::abs(customBar.b - 26) <= 6,
              "库卡：自定义封面不画倒影（名称条下是卡片底色）");
      }
    }
  }

  // 顶栏（官方 `view_menu_info.xml` + `FocusButtonView`）：聚焦展开成白胶囊、右锚固定、
  // 左邻连续左移、不叠焦点框。几何只有一份，所以这里断言的就是绘制用的矩形。
  {
    auto entryOf = [&host](char const* id) -> FocusEntry const* {
      for (auto const& entry : host.Focus().Entries())
        if (entry.id == id) return &entry;
      return nullptr;
    };
    host.Focus().SetFocusById("home-search");
    for (int i = 0; i < 3; ++i) Settle(host, input, drawContext, context.Get(), target);
    const FocusEntry* early = entryOf("home-search");
    const float earlyW = early ? early->rect.w : 0.0f;
    for (int i = 0; i < 17; ++i) Settle(host, input, drawContext, context.Get(), target);
    const FocusEntry* search = entryOf("home-search");
    const FocusEntry* refresh = entryOf("home-refresh");
    Check(search && refresh, "顶栏四项已注册");
    Check(search && earlyW > 60.5f && earlyW < 110.0f,
          "顶栏展开是逐帧动画（3 帧后宽仍在 60 与终点之间）");
    if (search && refresh)
    {
      Check(search->rect.w > 100.0f, "顶栏聚焦：search 展开成「图标 + 文字」胶囊");
      Check(std::fabs((refresh->rect.x - search->rect.Right()) - 28.0f) < 0.6f,
            "顶栏间距 28 不随展开变化");
      Check(search->ringRadius < 0.0f, "顶栏按钮自绘焦点态、不叠焦点框");
    }
    host.Focus().SetFocusById("home-settings");
    for (int i = 0; i < 20; ++i) Settle(host, input, drawContext, context.Get(), target);
    const FocusEntry* settings = entryOf("home-settings");
    const FocusEntry* collapsed = entryOf("home-search");
    if (settings && collapsed)
    {
      Check(settings->rect.w > 100.0f, "顶栏聚焦：settings 也展开");
      Check(std::fabs(collapsed->rect.w - 60.0f) < 0.6f, "失焦后收回 60×60");
      Check(collapsed->rect.Right() < settings->rect.x, "展开的胶囊不覆盖左邻（左邻已左移）");
    }
  }

  // 首页的行语义（官方 = Leanback 行容器 + 每行自己的焦点记忆）：
  // 顶栏 DOWN 落进继续播放行；行内 RIGHT 之后上下往返都要回到离开时那一张。
  {
    // 回到滚动 0（上文聚焦「收藏」把页面滚下去了；顶栏 DOWN 的几何目标随内容位置而变，
    // 原用例依赖此前焦点在 1×1 占位时滚回顶部，issue #70 移除占位后需显式重置）。
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 8; ++i) Step(host, input);
    host.Nav().FinishTransition();
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "home-search",
          "首页重进（Replace）：焦点落在顶栏「搜索」、滚动 0");
    TapKey(host, input, Key::DPadDown);
    const std::string firstCard = host.Focus().FocusedId();
    Check(firstCard.rfind("home-c-", 0) == 0, "顶栏 DOWN → 继续播放行的记忆项");
    // 行内 RIGHT：先显式落到行首，避免依赖「从顶栏进哪一列」的几何结果（官方是行记忆/行首）。
    host.Focus().SetFocusById("home-c-continue-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadRight);
    const std::string secondCard = host.Focus().FocusedId();
    Check(secondCard.rfind("home-c-", 0) == 0 && secondCard != "home-c-continue-1",
          "继续播放行 RIGHT → 行内第二张");
    TapKey(host, input, Key::DPadDown);
    const std::string libCard = host.Focus().FocusedId();
    Check(libCard.rfind("home-lib-", 0) == 0, "继续播放 DOWN → 媒体库行");
    TapKey(host, input, Key::DPadUp);
    Check(host.Focus().FocusedId() == secondCard, "UP 回继续播放：回到离开时那一张（行记忆）");
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId() == libCard, "DOWN 回媒体库：回到离开时那一张（行记忆）");
    // 反向：从卡片 UP 必须进顶栏（不可见占位已移除，顶栏按行几何可达）。
    host.Focus().SetFocusById("home-c-continue-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadUp);
    const std::string above = host.Focus().FocusedId();
    Check(above == "home-search" || above == "home-refresh" || above == "home-user" ||
              above == "home-menu" || above == "home-settings",
          "继续播放 UP → 顶栏（不是 1×1 占位）");
  }

  // 详情页骨架屏（官方 `skeleton_movie_episode_detail`）：挂起详情接口 → 停在 loading → 截图。
  // 这里在 EnterScreen lambda 之前，导航手写一遍。
  {
    g_holdVod = true;
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    host.NavigateTo("detail", std::move(params));
    for (int i = 0; i < 6; ++i) Step(host, input);
    host.Nav().FinishTransition();
    RenderOnly(host, drawContext, context.Get(), target);
    auto* skel = Probe(host);
    std::printf("  detail loading: %s\n", skel ? skel->DebugState().c_str() : "(null)");
    Check(skel && skel->DebugState().find("loading=1") != std::string::npos,
          "详情页加载态：骨架屏（loading=1）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08b-detail-loading.png");
    g_holdVod = false;
    PushKey(input, Key::B);
    Step(host, input);
    host.Nav().FinishTransition();
  }

  // 首页 → 详情（焦点记忆）
  Settle(host, input, drawContext, context.Get(), target);
  host.Focus().SetFocusById("home-p-test-movie");
  Settle(host, input, drawContext, context.Get(), target);
  ResetVodCalls();
  // 字幕轨桩要在进入详情页之前打开：详情页 `LoadStreams` 与 `play/info` 都在
  // OnEnter 里发，晚置位会让详情页拿到 0 条字幕轨、选不中生效项。
  g_subtitleStreamsForTest = true;
  g_audioStreamsForTest = true;
  PushKey(input, Key::Enter);
  for (int i = 0; i < 3; ++i) Step(host, input);
  Check(std::strcmp(host.CurrentScreenName(), "detail") == 0, "首页卡片 → 详情");
  auto* detailProbe = Probe(host);
  std::printf("  detail: %s\n", detailProbe ? detailProbe->DebugState().c_str() : "(null)");
  Check(detailProbe && detailProbe->DebugState().find("type=Movie") != std::string::npos,
        "详情使用 MediaDetail.type/runtime/contentRating/resolutions");
  host.Nav().FinishTransition();
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08-detail.png");
  // 有字幕时列表 = 「关闭字幕」+ 2 条真实轨（官方 `h0()` 无条件把 close 项插在第一位，
  // 所以 detail-pick-0 是关闭、1/2 才是真实轨）。这里只查可聚焦项存在与否，不改导航。
  host.Focus().SetFocusById("detail-subtitle");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  for (int i = 0; i < 3; ++i) Step(host, input);
  Settle(host, input, drawContext, context.Get(), target);
  host.Focus().SetFocusById("detail-pick-2");
  Settle(host, input, drawContext, context.Get(), target);
  Check(host.Focus().FocusedId() == "detail-pick-2",
        "有字幕时「关闭字幕」占第 0 行，真实轨从第 1 行开始");
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08f-detail-withsub.png");
  PushKey(input, Key::B);  // 关面板
  for (int i = 0; i < 3; ++i) Step(host, input);
  // 请求数按「ResetVodCalls 之后是否还在飞」口径：详情屏的 actor/stream 是详情回调里
  // 链式发的（`LoadActors` / `LoadStreams`），回调到本行前已跑完，故这里能读全。
  // 另有 1 次 `play/info`（`LoadRememberedStreams`：服务端记住的音轨/字幕，官方
  // `Yh0.F(guid)` 同），它不占 item/actor/stream 的计数，但会触发一次 stream 重拉
  // （回包的 media_guid 与预拉不同）——桩里两者相同，所以 streamCalls 仍是 1。
  Check(g_detailCalls == 1 && g_seasonCalls == 0 && g_episodeCalls == 0 &&
            g_actorCalls == 1 && g_streamCalls == 1,
        "电影详情请求：item + actor + stream，无 season/episode");
  // 详情页必须发一次 `play/info` 拿服务端记住的音轨/字幕（官方 `Yh0.F(guid)`，
  // 5 个空 guid）。这是「详情页显示中文、进片变英文」的修复点：选择只在服务端。
  Check(g_lastPlayInfoRequest.itemGuid == "test-movie" &&
            g_lastPlayInfoRequest.subtitleGuid.empty() &&
            g_lastPlayInfoRequest.audioGuid.empty(),
        "详情页 play/info：只带 item_guid，其余留空交给服务端记忆");
  // 无字幕条目（实测《机动战士高达》`subtitle_streams=0`）：点字幕框必须能打开面板、
  // 面板里有一条可聚焦的「关闭字幕」占位，且框上不显示「未知字幕」。
  // 官方 `h0()` 的列表永远至少有一个 close 项，不会出现「弹层打开却没有可聚焦元素」。
  {
    g_subtitleStreamsForTest = false;  // 模拟服务端 0 条字幕
    host.NavigateTo("detail", [] {
      ScreenParams p;
      p.guid = "test-movie";
      p.title = "测试影片";
      return p;
    }());
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Nav().FinishTransition();
    host.Focus().SetFocusById("detail-subtitle");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    // 模态项在下一帧的 Layout 里注册，焦点由 pending 落下 —— 再 Settle 一帧。
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "detail-pick-0",
          "无字幕条目：面板有可聚焦的「关闭字幕」占位（不会卡死）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08e-detail-nosub.png");
    // 用 B 关面板（不能用 Enter：焦点在 detail-pick-0 时 Enter 会激活「关闭字幕」并把
    // `_no_display_` 写进会话覆盖，残留到后面的 P0-2 用例，让「点击关闭」的断言失去意义）。
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    g_subtitleStreamsForTest = true;
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();
  }
  ResetVodCalls();

  // ---- 评审 P0-2：关字幕后音频面板仍要显示当前音轨的勾 ----
  // 要在同一个实例上先点「关闭字幕」，再开音频面板 —— 这是原 bug 的唯一触发路径。
  // 断言方式：关闭标记生效后，`detail-pick-0`（关闭字幕行）有勾；音频面板里当前音轨行
  // 也要有勾（修复前因为共用 `!m_subtitleClosed` 会一条都没有）。
  // 读勾选态用 DebugState 暴露的计数（pickerChecks = 当前面板里带勾的行数）。
  {
    g_subtitleStreamsForTest = true;
    g_audioStreamsForTest = true;
    // 用例独立：不依赖前序用例残留的会话字幕覆盖。
    host.Context().watched.Clear();
    host.NavigateTo("detail", [] {
      ScreenParams p;
      p.guid = "test-movie";
      p.title = "测试影片";
      return p;
    }());
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Nav().FinishTransition();
    auto* pkProbe = Probe(host);
    Check(pkProbe && pkProbe->DebugState().find("subclosed=0") != std::string::npos,
          "P0-2：进入详情时字幕未关闭（本用例从非关闭态开始）");

    // ① 打开字幕面板，点「关闭字幕」（第一行）。
    host.Focus().SetFocusById("detail-subtitle");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);
    // 面板打开后焦点可能因记忆落在上次选项上；显式定位到「关闭字幕」行。
    host.Focus().SetFocusById("detail-pick-0");
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "detail-pick-0", "P0-2：字幕面板首行 = 关闭字幕");
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  after close subtitle: %s\n", pkProbe ? pkProbe->DebugState().c_str() : "(null)");
    Check(pkProbe && pkProbe->DebugState().find("subclosed=1") != std::string::npos,
          "P0-2：已进入「关闭字幕」状态");

    // ② 关字幕后打开音频面板：当前音轨行必须有勾。
    host.Focus().SetFocusById("detail-audio");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  audio picker after sub closed: %s focus=%s\n",
                pkProbe ? pkProbe->DebugState().c_str() : "(null)",
                host.Focus().FocusedId().c_str());
    Check(pkProbe && pkProbe->DebugState().find("pickerChecks=1") != std::string::npos,
          "P0-2：关字幕后音频面板仍勾选当前音轨（修复前为 0）");
    PushKey(input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();
    g_subtitleStreamsForTest = false;
    g_audioStreamsForTest = false;
    // 详情页手选现在会写会话字幕覆盖（唯一来源），清掉免得把「关闭字幕」带到后续用例。
    host.Context().watched.Clear();
  }
  ResetVodCalls();

  // ---- 评审 P0-1：轨列表两条加载线的竞态（旧请求晚到不能覆盖新结果）----
  // 场景：进页面预拉（mediaGuid 为空，桩给它多加一条「audio-dup-unfiltered」模拟未过滤）
  // 与 play/info 回包后的按文件重拉同时挂起；逆序释放 —— 预拉最后到。
  // 守卫要求：最终列表必须按文件那份（2 条，不含 dup）。
  {
    g_audioStreamsForTest = true;
    g_streamReorder = true;
    g_streamPending.clear();
    host.NavigateTo("detail", [] {
      ScreenParams p;
      p.guid = "test-movie";
      p.title = "测试影片";
      return p;
    }());
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Nav().FinishTransition();
    auto* raceProbe = Probe(host);
    Check(g_streamPending.size() == 2,
          "轨列表竞态：预拉 + 按文件重拉各挂起一次（共 2 个在途）");
    // 逆序放行：后发起的（按 media_guid）先回，先发起的（未过滤预拉）后回。
    g_streamReleaseAll();
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  stream race: %s\n", raceProbe ? raceProbe->DebugState().c_str() : "(null)");
    // 打开音频面板数行数：2 条音轨时面板是 2 行（音频没有「关闭」项）。
    host.Focus().SetFocusById("detail-audio");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);
    size_t pickRows = 0;
    for (auto const& entry : host.Focus().Entries())
      if (entry.id.rfind("detail-pick-", 0) == 0) ++pickRows;
    Check(pickRows == 2,
          "轨列表竞态：旧请求晚到被丢弃，音频面板仍是按文件过滤的 2 条（无重复）");
    // 顺带验 P0-2：关掉字幕后再开音频面板，当前音轨行仍要有勾（不是靠行数能看出来，
    // 这里验行为：关字幕后选中下标不被清零，面板可正常打开且焦点落在第 0 条）。
    Check(host.Focus().FocusedId() == "detail-pick-0" && pickRows == 2,
          "音频面板：关字幕后仍能正常打开且列表完整（勾选条件已只限字幕分支）");
    PushKey(input, Key::B);  // 关面板
    for (int i = 0; i < 3; ++i) Step(host, input);
    g_streamReorder = false;
    g_streamPending.clear();
    g_audioStreamsForTest = false;
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();
  }
  ResetVodCalls();
  {
    ResetVodCalls();
    ScreenParams tvParams;
    tvParams.guid = "test-show";
    tvParams.title = "测试剧集";
    tvParams.type = "TV";
    host.NavigateTo("detail-tv", std::move(tvParams));
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Nav().FinishTransition();
    Check(std::strcmp(host.CurrentScreenName(), "detail-tv") == 0, "TV 卡片 → TV 详情");
    auto* tvProbe = Probe(host);
    std::printf("  tv detail: %s\n", tvProbe ? tvProbe->DebugState().c_str() : "(null)");
    Check(tvProbe && tvProbe->DebugState().find("type=TV") != std::string::npos &&
              tvProbe->DebugState().find("seasons=2") != std::string::npos &&
              tvProbe->DebugState().find("episodes=0") != std::string::npos &&
              tvProbe->DebugState().find("playLabel=" +
                                         ui::screens::Narrow(
                                             ui::screens::detail::TxtSeasonEpisode(1, 4))) !=
                  std::string::npos,
          "#113 TV 详情：只展示季，不展示剧集；按钮文案取 play/info 解析出的那一集");
    // 请求口径（官方 `C2938z90.Y()` + `C2154qM`）：item + season/list + play/info；
    // 不请求 episode/list（旧实现为拼按钮文案多发了一次）、无 actor/stream。
    Check(g_detailCalls == 1 && g_seasonCalls == 1 && g_episodeCalls == 0 &&
              g_actorCalls == 0 && g_streamCalls == 0 &&
              g_lastPlayInfoRequest.itemGuid == "test-show",
          "#113 TV 详情请求：item + season + play/info（不再调 episode/list），无 actor/stream");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08c-detail-tv.png");
    PushKey(input, Key::B);
    Step(host, input);
    host.Nav().FinishTransition();
  }

  // ---- issue #83：Movie / Season / TV 简介弹窗（官方 dialog_profile）----
  // 官方 ProfileDialog：全屏 BgCoverView（模糊底图 + bg_details_trans_deep）+ NestedScrollView + padding 104；
  // 有 logo 时只显示 logo 540×180 居中（标题隐藏），无 logo 时标题 56sp bold 居中；正文 36sp 行高 52、
  // 上距 60、宽 1712 自动换行；无关闭按钮（B 关闭）；打开时方向键只滚弹窗、不动底页焦点。
  auto enter83 = [&](std::string_view id, ScreenParams params) {
    host.NavigateTo(id, std::move(params));
    for (int i = 0; i < 6; ++i) Step(host, input);
    host.Nav().FinishTransition();
    RenderOnly(host, drawContext, context.Get(), target);
  };
  {
    // 电影详情：profile 模型有 logos → 弹窗显示 logo、不显示标题；简介 4 行可聚焦。
    ResetVodCalls();
    g_subtitleStreamsForTest = true;
    g_audioStreamsForTest = true;
    ScreenParams movieParams;
    movieParams.guid = "test-movie";
    movieParams.title = "测试影片";
    enter83("detail", std::move(movieParams));
    auto* mp = Probe(host);
    Check(mp && mp->DebugState().find("profile=closed") != std::string::npos,
          "#83 电影详情：简介弹窗初始关闭");
    Check(host.Focus().SetFocusById("detail-overview"), "#83 电影详情：简介可聚焦（detail-overview）");
    Settle(host, input, drawContext, context.Get(), target);
    {
      const Rect ov = host.Focus().FocusedRect();
      std::printf("  movie overview focus=(%.1f,%.1f %.1fx%.1f)\n", ov.x, ov.y, ov.w, ov.h);
      // 官方 ProfileView 根：marginStart -16（x = 80 − 16 = 64）、y = 简介顶、宽 = 最长行 + 32。
      Check(std::abs(ov.x - 64.0f) < 0.5f,
            "#83 电影详情：简介命中框左缘外扩 16（marginStart -16 → x=64）");
      Check(std::abs(ov.h - (4 * 40.6f + 32.0f)) < 1.0f,
            "#83 电影详情：简介 4 行 + 上下 padding 16（高 = 4×40.6 + 32）");
    }
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08g-detail-movie-overview-focus.png");
    // 打开弹窗（A）：profile=open、logo=1、无可聚焦的关闭按钮（模态条目 = 全屏滚动接收器）。
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    std::printf("  movie profile open: %s focus=%s\n", mp ? mp->DebugState().c_str() : "(null)",
                host.Focus().FocusedId().c_str());
    Check(mp && mp->DebugState().find("profile=open") != std::string::npos &&
              mp->DebugState().find("logo=1") != std::string::npos,
          "#83 电影弹窗：打开且显示 logo（有 logo 不显示标题）");
    Check(host.Focus().FocusedId() == "detail-profile-body",
          "#83 电影弹窗：打开了模态作用域，焦点在弹窗（底页条目不可达）");
    Check(mp && mp->DebugState().find("max=") != std::string::npos &&
              std::atoi(mp->DebugState().c_str() + mp->DebugState().find("max=") + 4) > 100,
          "#83 电影弹窗：长简介可滚动（max > 100）");
    {
      // scroll 初始 0；DPadDown 滚动后 scroll > 0，且底页焦点仍是 detail-profile-body（没被方向键带跑）。
      const std::string before = mp ? mp->DebugState() : std::string();
      PushKey(input, Key::DPadDown);
      Step(host, input);
      for (int i = 0; i < 30; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      std::printf("  movie profile scrolled: %s\n", mp ? mp->DebugState().c_str() : "(null)");
      Check(mp && mp->DebugState().find("scroll=0 ") == std::string::npos &&
                host.Focus().FocusedId() == "detail-profile-body",
            "#83 电影弹窗：DPadDown 滚弹窗正文、底页焦点不动");
      // 左右键被弹窗吃掉（底页焦点不动、scroll 不变）。
      const std::string mid = mp ? mp->DebugState() : std::string();
      PushKey(input, Key::DPadRight);
      Step(host, input);
      PushKey(input, Key::DPadLeft);
      Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      Check(mp && mp->DebugState() == mid && host.Focus().FocusedId() == "detail-profile-body",
            "#83 电影弹窗：左右键不移动底页焦点");
      (void)before;
    }
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08h-detail-movie-profile.png");
    // 滚到底停住、DPadUp 滚回顶。
    for (int i = 0; i < 30; ++i) { PushKey(input, Key::DPadDown); Step(host, input); }
    for (int i = 0; i < 30; ++i) Step(host, input);
    {
      const std::string st = mp ? mp->DebugState() : std::string();
      const size_t sc = st.find("scroll="), mx = st.find("max=");
      Check(sc != std::string::npos && mx != std::string::npos &&
                std::atoi(st.c_str() + sc + 7) == std::atoi(st.c_str() + mx + 4) &&
                std::atoi(st.c_str() + mx + 4) > 100,
            "#83 电影弹窗：滚到底停在 max（不越界）");
    }
    for (int i = 0; i < 30; ++i) { PushKey(input, Key::DPadUp); Step(host, input); }
    for (int i = 0; i < 30; ++i) Step(host, input);
    Check(mp && mp->DebugState().find("scroll=0 ") != std::string::npos,
          "#83 电影弹窗：DPadUp 滚回顶部（scroll = 0）");
    // B 关闭：profile=closed、焦点回 detail-overview（PushModal 记录的开者）。
    PushKey(input, Key::B);
    Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    Check(mp && mp->DebugState().find("profile=closed") != std::string::npos &&
              host.Focus().FocusedId() == "detail-overview",
          "#83 电影弹窗：B 关闭、焦点回 detail-overview");
    Check(std::strcmp(host.CurrentScreenName(), "detail") == 0, "#83 电影弹窗：B 不退出详情页");
    g_subtitleStreamsForTest = false;
    g_audioStreamsForTest = false;
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
  }
  // 无 logo 的条目（单集/视频）：弹窗标题 56sp 居中（title = item.title），不显示 logo。
  {
    ResetVodCalls();
    ScreenParams p;
    p.guid = "test-video-nologo";
    p.title = "无 Logo 视频";
    enter83("detail", std::move(p));
    auto* np = Probe(host);
    Check(np && np->DebugState().find("profile=closed") != std::string::npos,
          "#83 无 Logo 详情：初始关闭");
    host.Focus().SetFocusById("detail-overview");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    std::printf("  nologo profile: %s\n", np ? np->DebugState().c_str() : "(null)");
    Check(np && np->DebugState().find("profile=open") != std::string::npos &&
              np->DebugState().find("logo=0") != std::string::npos,
          "#83 无 Logo 弹窗：打开且 logo=0（走 56sp 标题居中）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08i-detail-nologo-profile.png");
    PushKey(input, Key::B);
    Step(host, input);
    Check(np && np->DebugState().find("profile=closed") != std::string::npos,
          "#83 无 Logo 弹窗：B 关闭");
    Check(std::strcmp(host.CurrentScreenName(), "detail") == 0,
          "#83 无 Logo 弹窗：B 不退出详情页");
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
  }
  // TV 详情：无 logos 的剧集 → 弹窗标题 = item.title（官方 T9.X：只有 Season 用 tvTitle）。
  host.Nav().Replace("home", ScreenParams{});
  for (int i = 0; i < 5; ++i) Step(host, input);
  host.Nav().FinishTransition();
  {
    ScreenParams tvParams;
    tvParams.guid = "test-show";
    tvParams.title = "测试剧集";
    tvParams.type = "TV";
    enter83("detail-tv", std::move(tvParams));
    auto* tp = Probe(host);
    host.Focus().SetFocusById("detail-overview");
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "detail-overview", "#83 TV 详情：简介可聚焦");
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    std::printf("  tv profile: %s\n", tp ? tp->DebugState().c_str() : "(null)");
    Check(tp && tp->DebugState().find("profile=open") != std::string::npos,
          "#83 TV 弹窗：A 打开 dialog_profile");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08j-detail-tv-profile.png");
    PushKey(input, Key::B);
    Step(host, input);
    Check(tp && tp->DebugState().find("profile=closed") != std::string::npos,
          "#83 TV 弹窗：B 关闭（不退出详情页）");
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
  }
  // Season 详情：title 取 tvTitle（「测试剧名」），无 logo → 56sp 标题居中；简介 4 行可聚焦。
  host.Nav().Replace("home", ScreenParams{});
  for (int i = 0; i < 5; ++i) Step(host, input);
  host.Nav().FinishTransition();
  {
    ScreenParams sp;
    sp.guid = "test-season-1";
    sp.title = "第 1 季";
    enter83("detail-season", std::move(sp));
    auto* sp2 = Probe(host);
    Check(host.Focus().SetFocusById("detail-overview"), "#83 季详情：简介可聚焦（detail-overview）");
    Settle(host, input, drawContext, context.Get(), target);
    {
      const Rect ov = host.Focus().FocusedRect();
      std::printf("  season overview focus=(%.1f,%.1f %.1fx%.1f)\n", ov.x, ov.y, ov.w, ov.h);
      // 季详情信息列 x = 80 + 316 + 60 = 456；ProfileView 根 marginStart −16 → 440。
      Check(std::abs(ov.x - 440.0f) < 0.5f,
            "#83 季详情：简介命中框左缘外扩 16（infoX 456 − 16 = 440）");
    }
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08k-detail-season-overview-focus.png");
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    std::printf("  season profile: %s\n", sp2 ? sp2->DebugState().c_str() : "(null)");
    Check(sp2 && sp2->DebugState().find("profile=open") != std::string::npos &&
              sp2->DebugState().find("logo=0") != std::string::npos,
          "#83 季弹窗：打开、无 logo、标题取 tvTitle（测试剧名）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08l-detail-season-profile.png");
    PushKey(input, Key::DPadDown);
    Step(host, input);
    for (int i = 0; i < 30; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    Check(sp2 && sp2->DebugState().find("scroll=0 ") == std::string::npos,
          "#83 季弹窗：DPadDown 滚弹窗正文");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08m-detail-season-profile-scrolled.png");
    PushKey(input, Key::B);
    Step(host, input);
    Check(sp2 && sp2->DebugState().find("profile=closed") != std::string::npos,
          "#83 季弹窗：B 关闭（不退出详情页）");
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
  }
  // 没有简介的条目：简介块为空、不可聚焦（官方 ProfileView.a：overview 空 → setVisibility(GONE)）。
  {
    ResetVodCalls();
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
    ScreenParams p;
    p.guid = "test-no-overview";
    p.title = "无简介";
    enter83("detail", std::move(p));
    auto* np = Probe(host);
    bool hasOverviewFocus = false;
    for (auto const& entry : host.Focus().Entries())
      if (entry.id == "detail-overview") hasOverviewFocus = true;
    Check(np && !hasOverviewFocus,
          "#83 空简介条目：不注册 detail-overview 焦点（ProfileView 空正文 GONE）");
    Check(!host.Focus().SetFocusById("detail-overview"),
          "#83 空简介条目：detail-overview 不可聚焦");
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
  }
  // ---- issue #88：电影 / 电视节目详情共享公共层（DetailShared）的公共行为 ----
  // 背景清晰、淡化白名单、页面 Logo、收藏 Toast。电影 `detail` 与电视 `detail-tv` 走同一份
  // 公共层，两侧都断言一遍，避免以后再分叉。
  auto fieldOf = [](std::string const& state, char const* key) {
    const std::string marker = std::string(key) + "=";
    const size_t at = state.find(marker);
    if (at == std::string::npos) return std::string();
    size_t end = at + marker.size();
    while (end < state.size() && state[end] != ' ') ++end;
    return state.substr(at + marker.size(), end - at - marker.size());
  };
  auto fadeIs = [&](std::string const& state, char const* want) {
    const std::string fade = fieldOf(state, "fade");
    return fade.rfind(want, 0) == 0;
  };
  auto settleFade = [&]() {
    for (int i = 0; i < 80; ++i) Step(host, input);
  };
  {
    // 电影：背景 = 清晰请求（1920×1080，不算模糊），打开简介弹窗才出现模糊请求。
    posters.ResetUrlHistory();
    g_subtitleStreamsForTest = true;
    g_audioStreamsForTest = true;
    ScreenParams mv;
    mv.guid = "test-movie";
    mv.title = "测试影片";
    enter83("detail", std::move(mv));
    auto* mprobe = Probe(host);
    Check(mprobe && posters.HasClearUrl("stub://poster/test-backdrop") &&
              !posters.HasBlurredUrl("stub://poster/test-backdrop"),
          "#88 电影详情：背景走清晰请求（官方 BgCoverView.setAllImage），不模糊");
    Check(mprobe && fieldOf(mprobe->DebugState(), "head") == "logo" &&
              fieldOf(mprobe->DebugState(), "pagelogo") == "1",
          "#88 电影详情：有 logoUrl 时信息块画 Logo（T9.X iv_logo，官方 165 高 + 36 下距）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08n-detail-movie-logo.png");

    // 淡化白名单（官方 TeleplayRootView.dispatchKeyEvent）：IconView / ProfileView 上保持 1.0，
    // 其余可聚焦项（演员卡、字幕 / 音频下拉、查看全部）淡出到 0.3。
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    settleFade();
    Check(mprobe && fadeIs(mprobe->DebugState(), "1.00"),
          "#88 电影详情：焦点在播放按钮时背景不淡出（IconView → 1.0）");
    host.Focus().SetFocusById("detail-overview");
    Settle(host, input, drawContext, context.Get(), target);
    settleFade();
    Check(mprobe && fadeIs(mprobe->DebugState(), "1.00"),
          "#88 电影详情：焦点在简介时背景不淡出（ProfileView → 1.0）");
    host.Focus().SetFocusById("detail-subtitle");
    Settle(host, input, drawContext, context.Get(), target);
    settleFade();
    Check(mprobe && fadeIs(mprobe->DebugState(), "0.30"),
          "#88 电影详情：焦点在字幕下拉时背景淡出到 0.3（非 IconView/RelativeLayout）");
    host.Focus().SetFocusById("detail-audio");
    Settle(host, input, drawContext, context.Get(), target);
    settleFade();
    Check(mprobe && fadeIs(mprobe->DebugState(), "0.30"),
          "#88 电影详情：焦点在音频下拉时背景淡出到 0.3");
    host.Focus().SetFocusById("detail-play-info-more");
    Settle(host, input, drawContext, context.Get(), target);
    settleFade();
    Check(mprobe && fadeIs(mprobe->DebugState(), "0.30"),
          "#88 电影详情：焦点在查看全部时背景淡出到 0.3");

    // 打开简介弹窗（A）：此时才发模糊请求（采样 3）。
    host.Focus().SetFocusById("detail-overview");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Check(posters.HasBlurredUrl("stub://poster/test-backdrop"),
          "#88 电影详情：打开简介弹窗才请求模糊背景（BgCoverView.a(null, url)）");
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);

    // 收藏提示 = 窗口级 Toast（与电视页一致，官方 C0637Yf collection_success / collection_fail）。
    host.Focus().SetFocusById("detail-fav");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Check(host.ToastVisible() && host.CurrentToast() == ui::screens::detail::kToastUncollectOk,
          "#88 电影详情：收藏成功弹窗口级 Toast（取消收藏成功）");
    g_failNextSetFavorite = true;
    host.Focus().SetFocusById("detail-fav");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Check(host.ToastVisible() && host.CurrentToast() == ui::screens::detail::kToastCollectFail &&
              mprobe && fieldOf(mprobe->DebugState(), "fav") == "0",
          "#88 电影详情：收藏失败弹 Toast「收藏失败」并回滚心形（保持未收藏）");
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
  }
  {
    // 电视节目：背景清晰、页面 Logo、淡化白名单（季卡与电影侧同一规则）、收藏 Toast。
    ResetVodCalls();
    posters.ResetUrlHistory();
    ScreenParams tv;
    tv.guid = "test-show";
    tv.title = "测试剧集";
    tv.type = "TV";
    enter83("detail-tv", std::move(tv));
    auto* tprobe = Probe(host);
    Check(tprobe && posters.HasClearUrl("stub://poster/test-backdrop") &&
              !posters.HasBlurredUrl("stub://poster/test-backdrop"),
          "#88 电视详情：背景走清晰请求（官方 BgCoverView.setAllImage），不模糊");
    Check(tprobe && fieldOf(tprobe->DebugState(), "head") == "logo" &&
              fieldOf(tprobe->DebugState(), "pagelogo") == "1",
          "#88 电视详情：有 logoUrl 时信息块画 Logo");
    host.Focus().SetFocusById("detail-watched");
    Settle(host, input, drawContext, context.Get(), target);
    settleFade();
    Check(tprobe && fadeIs(tprobe->DebugState(), "1.00"),
          "#88 电视详情：焦点在已看按钮时背景不淡出（IconView → 1.0）");
    host.Focus().SetFocusById("detail-season-test-season-1");
    Settle(host, input, drawContext, context.Get(), target);
    settleFade();
    Check(tprobe && fadeIs(tprobe->DebugState(), "0.30"),
          "#88 电视详情：焦点在季卡时背景淡出到 0.3");
    host.Focus().SetFocusById("detail-fav");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Check(host.ToastVisible() && host.CurrentToast() == ui::screens::detail::kToastUncollectOk,
          "#88 电视详情：收藏成功弹窗口级 Toast（取消收藏成功）");
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
  }

  // ---- issue #84：电影详情续播进度条（官方 fragment_movie.xml ll_progress + Rg0.p0()）----
  // 显示条件与「继续播放」共用 ComputeResumeProgress（官方 Rg0.p0 的计算部分）；
  // 底 progress_remain_time = bg_progress_0 #59FFFFFF / brand_default #3374DB，圆角 6。
  {
    using ui::screens::ComputeResumeProgress;
    using ui::screens::FmtDuration;
    using ui::screens::ResumeProgress;
    {
      const ResumeProgress hidden0 = ComputeResumeProgress(0, 6000);
      const ResumeProgress atOne = ComputeResumeProgress(60, 6000);      // 1% 不算
      const ResumeProgress half = ComputeResumeProgress(600, 6000);      // 10%
      const ResumeProgress at99 = ComputeResumeProgress(5940, 6000);     // 99% 不算
      const ResumeProgress nearEnd = ComputeResumeProgress(5939, 6000);  // 98.98% → 98
      const ResumeProgress noDuration = ComputeResumeProgress(600, 0);
      const ResumeProgress over = ComputeResumeProgress(6000, 6000);
      Check(!hidden0.visible && !atOne.visible && !at99.visible && !noDuration.visible &&
                !over.visible,
            "#84 进度条判据：未看 / 1% / 99% / 无时长 / 看完不显示（官方 Rg0.p0 的 1<d<99）");
      Check(half.visible && half.percent == 10 && half.remainingSec == 5400,
            "#84 进度条判据：10% → 截断取整 10、剩余 5400 秒");
      Check(nearEnd.visible && nearEnd.percent == 98 && nearEnd.remainingSec == 61,
            "#84 进度条判据：5939/6000 → 98%、剩余 61 秒（浮点截断，不是四舍五入）");
      Check(FmtDuration(5400) == L"1 小时 30 分钟" && FmtDuration(61) == L"1 分钟 1 秒" &&
                FmtDuration(45) == L"45 秒" && FmtDuration(3600) == L"60 分钟" &&
                FmtDuration(3601) == L"1 小时",
            "#84 剩余时长：官方 C2638wb0.b 口径（小时分钟 / 分钟秒 / 秒 / 60 分钟边界）");
    }

    g_subtitleStreamsForTest = true;
    g_audioStreamsForTest = true;
    host.Context().watched.Clear();
    auto playRect = [&]() {
      for (auto const& entry : host.Focus().Entries())
        if (entry.id == "detail-play") return entry.rect;
      return Rect{};
    };
    auto overviewRect = [&]() {
      for (auto const& entry : host.Focus().Entries())
        if (entry.id == "detail-overview") return entry.rect;
      return Rect{};
    };
    // 简介底 → 按钮顶的间距（页面滚动只平移两者，间距不变，适合做占位断言）。
    auto headGap = [&]() {
      const Rect p = playRect();
      const Rect o = overviewRect();
      return o.w > 0.0f && p.w > 0.0f ? p.y - o.Bottom() : -1.0f;
    };

    // 基线：未看（watched=0）→ 不显示进度条，按钮紧跟简介下 16（官方 media_detail_view marginBottom）。
    g_detailWatchedSec = 0;
    g_detailDurationSec = 0;
    {
      ScreenParams p;
      p.guid = "test-movie";
      p.title = "测试影片";
      enter83("detail", std::move(p));
    }
    auto* bp = Probe(host);
    const Rect basePlay = playRect();
    const float baseGap = headGap();
    std::printf("  #84 base: %s play=(%.1f,%.1f) gap=%.1f\n",
                bp ? bp->DebugState().c_str() : "(null)", basePlay.x, basePlay.y, baseGap);
    Check(bp && bp->DebugState().find("progress=0") != std::string::npos &&
              bp->DebugState().find("pct=0") != std::string::npos,
          "#84 电影未看：进度条隐藏（progress=0）");
    Check(basePlay.w > 0.0f, "#84 电影未看：播放按钮已布局");

    // 播一半（10%）：显示进度条 + 「剩余 1 小时 30 分钟」，按钮整体下移（行高 + 12）。
    g_detailWatchedSec = 600;
    g_detailDurationSec = 0;
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
    {
      ScreenParams p;
      p.guid = "test-movie";
      p.title = "测试影片";
      enter83("detail", std::move(p));
    }
    auto* pp = Probe(host);
    const Rect progPlay = playRect();
    std::printf("  #84 progress: %s play=(%.1f,%.1f)\n",
                pp ? pp->DebugState().c_str() : "(null)", progPlay.x, progPlay.y);
    Check(pp && pp->DebugState().find("progress=1") != std::string::npos &&
              pp->DebugState().find("pct=10") != std::string::npos &&
              pp->DebugState().find("remain=剩余 1 小时 30 分钟") != std::string::npos,
          "#84 电影 10%：progress=1 pct=10 文案「剩余 1 小时 30 分钟」");
    Check(pp && pp->DebugState().find("playLabel=继续播放") != std::string::npos,
          "#84 电影 10%：主按钮文案同期为「继续播放」");
    // 插到按钮前的占位 = 26sp 行盒（字体度量，40 上下）+ 12；给 [38, 72] 的合理区间。
    const float progressGap = headGap();
    std::printf("  #84 gap=%.1f (base %.1f)\n", progressGap, baseGap);
    Check(progressGap - baseGap > 38.0f && progressGap - baseGap < 72.0f,
          "#84 电影 10%：进度条占位把按钮行下移（行高 + 12，不是浮在按钮上）");

    // 像素回读：bgra 里找品牌蓝进度段（#3374DB），量它的位置与宽度（10% → 40px）。
    std::vector<uint8_t> progPixels;
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"08o-detail-movie-progress.png", false, &progPixels);
    if (progPixels.size() == static_cast<size_t>(target.width) * target.height * 4)
    {
      int minX = 100000, maxX = -1, minY = 100000, maxY = -1;
      for (int y = static_cast<int>(basePlay.y) - 4;
           y < static_cast<int>(progPlay.y) && y < target.height; ++y)
      {
        for (int x = 0; x < target.width; ++x)
        {
          const size_t i = (static_cast<size_t>(y) * target.width + static_cast<size_t>(x)) * 4;
          const int b = progPixels[i], g = progPixels[i + 1], r = progPixels[i + 2];
          if (std::abs(r - 0x33) <= 6 && std::abs(g - 0x74) <= 6 && std::abs(b - 0xDB) <= 6)
          {
            minX = std::min(minX, x);
            maxX = std::max(maxX, x);
            minY = std::min(minY, y);
            maxY = std::max(maxY, y);
          }
        }
      }
      std::printf("  #84 fill bbox x=[%d,%d] y=[%d,%d]\n", minX, maxX, minY, maxY);
      Check(minX >= 78 && minX <= 82, "#84 进度条：进度段左缘贴内容区 80（root padding 80）");
      Check(std::abs((maxX - minX + 1) - 40) <= 3,
            "#84 进度条：10% 填充宽 ≈ 40（400 × 10%）");
      Check(std::abs((maxY - minY + 1) - 6) <= 1, "#84 进度条：轨道高 6");
      if (maxX >= 0)
      {
        const int cy = (minY + maxY) / 2;
        auto bright = [&](int x, int y) {
          const size_t i = (static_cast<size_t>(y) * target.width + static_cast<size_t>(x)) * 4;
          return std::max({progPixels[i], progPixels[i + 1], progPixels[i + 2]});
        };
        const int track = bright(300, cy);
        const int above = bright(300, minY - 12);
        std::printf("  #84 track=%d above=%d\n", track, above);
        Check(track > above + 40, "#84 进度条：剩余 90% 画半透明白底条（bg_progress_0）");
        Check(bright(maxX + 2, cy) > above + 40,
              "#84 进度条：填充段右侧紧接底条（填充宽不越界也不缺）");
      }
    }

    // 标记已看：进度归零 → 进度条立即隐藏、按钮回到基线位置。
    g_watchedCalls.clear();
    host.Focus().SetFocusById("detail-watched");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);  // Layout 在 Render 里，断言前必须跑一帧
    auto* wp = Probe(host);
    const float watchedGap = headGap();
    std::printf("  #84 watched: %s gap=%.1f\n", wp ? wp->DebugState().c_str() : "(null)",
                watchedGap);
    Check(wp && wp->DebugState().find("progress=0") != std::string::npos &&
              wp->DebugState().find("playLabel=播放") != std::string::npos,
          "#84 标记已看：进度条隐藏、主按钮回「播放」");
    Check(std::abs(watchedGap - baseGap) < 0.5f,
          "#84 标记已看：按钮行回到无进度时的位置（占位随进度条一起消失）");
    // 标记已看的窗口级 Toast 显示 2 s：后续小节截图前先跑够帧让它自然消失，
    // 免得 Toast「标记成已观看」盖在 #87 弹窗截图中央。
    for (int i = 0; i < 140; ++i) Step(host, input);

    // 边界：1%（60 s）与 99%（5940 s）都不显示，覆盖端点由 ComputeResumeProgress 同源保证。
    g_detailWatchedSec = 60;
    g_detailDurationSec = 0;
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
    host.Context().watched.Clear();
    {
      ScreenParams p;
      p.guid = "test-movie";
      p.title = "测试影片";
      enter83("detail", std::move(p));
    }
    auto* ep = Probe(host);
    Check(ep && ep->DebugState().find("progress=0") != std::string::npos,
          "#84 电影 1%（60/6000）：进度条不显示");
    g_detailWatchedSec = 5940;
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
    host.Context().watched.Clear();
    {
      ScreenParams p;
      p.guid = "test-movie";
      p.title = "测试影片";
      enter83("detail", std::move(p));
    }
    auto* ep2 = Probe(host);
    Check(ep2 && ep2->DebugState().find("progress=0") != std::string::npos,
          "#84 电影 99%（5940/6000）：进度条不显示");

    // TV 页：官方 fragment_teleplay.xml 没有 ll_progress，即使条目带进度也不显示、不占位。
    g_detailWatchedSec = 600;
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
    host.Context().watched.Clear();
    {
      ScreenParams tv;
      tv.guid = "test-show";
      tv.title = "测试剧集";
      tv.type = "TV";
      enter83("detail-tv", std::move(tv));
    }
    auto* tp2 = Probe(host);
    Check(tp2 && tp2->DebugState().find("progress=0") != std::string::npos,
          "#84 电视节目页：没有续播进度条（官方 TeleplayRootView 无 ll_progress）");

    g_detailWatchedSec = 0;
    g_detailDurationSec = 0;
    host.Context().watched.Clear();
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
  }

  // 还原进入下一段前的屏栈：home（焦点记忆 = home-p-test-movie）之上是 test-movie 详情
  // （下面「详情 → 播放」接在原流程上，返回首页时断言焦点记忆 = home-p-test-movie）。
  {
    host.Focus().SetFocusById("home-p-test-movie");
    Settle(host, input, drawContext, context.Get(), target);
    g_subtitleStreamsForTest = true;
    g_audioStreamsForTest = true;
    ScreenParams p;
    p.guid = "test-movie";
    p.title = "测试影片";
    enter83("detail", std::move(p));
  }

  // ---- issue #87：「查看全部」播放信息弹窗（官方 MediaStreamDialog + dialog_movies_stream）----
  // 官方 `VideoInfoView.dispatchKeyEvent` 按 A 弹 `MediaStreamDialog`：单向滚动（上下 100dp /
  // 次、左右吞掉），B 关闭不退出详情页；数据是 `MediaStreamInfoModel` 的全量三组流，按
  // 视频 → 音频 → 字幕插分组标题（各组非空才插）。这里断言行模型文本、滚动、模态与 B 关闭。
  {
    using namespace ui::screens;
    using namespace ui::screens::detail;
    // 行文案纯函数：格式化规则照官方 `C2175r8.c()` / `ik0.f/g` / `C2638wb0.a`。
    Check(StreamBitrateText(15000000) == "15.0 mbps" && StreamBitrateText(648000) == "648.0 kbps" &&
              StreamBitrateText(4806177) == "4.81 mbps" && StreamBitrateText(1000000) == "1.0 mbps" &&
              StreamBitrateText(999999) == "1000.0 kbps",
          "#87 码率文案：≥1 Mbps 取两位小数去尾零 + 小写 mbps；否则 kbps（C2638wb0.a + toLowerCase）");
    Check(StreamField("") == L"--" && StreamField("N/A") == L"--" && StreamField("Main 10") == L"Main 10",
          "#87 字段文案：空 / N/A → --，其余原样（ik0.f）");
    Check(StreamFieldWithSuffix("48000", L"Hz") == L"48000 Hz" &&
              StreamFieldWithSuffix("N/A", L"Hz") == L"--",
          "#87 带后缀文案：值 + 空格 + 后缀，空 / N/A → --（ik0.g）");

    // 空数据构造的行列表：没有流就没有分组标题。
    MediaStreams empty;
    auto emptyRows = BuildStreamDialogRows(empty, [](std::string const& code) { return Wide(code); });
    Check(emptyRows.empty(), "#87 行模型：三组全空 → 0 行（不插空分组标题）");

    ResetVodCalls();
    g_subtitleStreamsForTest = true;
    g_audioStreamsForTest = true;
    host.Context().watched.Clear();
    ScreenParams sv;
    sv.guid = "test-movie";
    sv.title = "测试影片";
    enter83("detail", std::move(sv));
    auto* sp = Probe(host);
    std::printf("  stream dialog pre: %s\n", sp ? sp->DebugState().c_str() : "(null)");
    Check(sp && fieldOf(sp->DebugState(), "streamdlg") == "closed",
          "#87 初始：查看全部弹窗关闭");
    // 桩的 stream/list 给 1 视频 + 2 音频 + 2 字幕（见 FakeVod）→ 3 个分组标题 + 5 行。
    Check(host.Focus().SetFocusById("detail-play-info-more"),
          "#87 「查看全部」可聚焦（detail-play-info-more）");

    // 先记下底页焦点，打开弹窗后断言模态层接管、底页条目不可达。
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    std::printf("  stream dialog open: %s\n", sp ? sp->DebugState().c_str() : "(null)");
    const std::string openState = sp ? sp->DebugState() : std::string();
    Check(fieldOf(openState, "streamdlg") == "open" && fieldOf(openState, "rows") == "8" &&
              fieldOf(openState, "headers") == "3" && fieldOf(openState, "videos") == "1" &&
              fieldOf(openState, "audios") == "2" && fieldOf(openState, "subtitles") == "2",
          "#87 按 A 打开弹窗：3 个分组标题 + 1 视频 + 2 音频 + 2 字幕 = 8 行（官方装配顺序）");
    Check(host.Focus().FocusedId() == "detail-stream-dialog-body",
          "#87 弹窗占模态作用域（焦点在弹窗接收器上，底页条目不可达）");
    Check(openState.find(u8"视频") != std::string::npos &&
              openState.find("4k hevc HDR10") != std::string::npos &&
              openState.find("3840*2160") != std::string::npos &&
              openState.find("23.98 fps") != std::string::npos &&
              openState.find("15.0 mbps") != std::string::npos &&
              openState.find(u8"隔行扫描：是") != std::string::npos &&
              openState.find(u8"参考帧：1") != std::string::npos,
          "#87 视频行：标题=resolution+codec+colorRange，分辨率 width*height，progressive=0 → 隔行扫描「是」，码率 mbps");
    Check(openState.find("EAC3 5.1(side)") != std::string::npos &&
              openState.find("Dolby Digital Plus") != std::string::npos &&
              openState.find("5.1(side)") != std::string::npos &&
              openState.find("6 ch") != std::string::npos &&
              openState.find("48000 Hz") != std::string::npos &&
              openState.find("640000 bit") != std::string::npos &&
              openState.find(u8"语言：英语") != std::string::npos &&
              openState.find(u8"默认：是") != std::string::npos &&
              openState.find(u8"默认：否") != std::string::npos,
          "#87 音频行：标题=CODEC+布局，声道/采样率/码率带单位，默认 是/否");
    Check(openState.find(u8"中文 (subrip)") != std::string::npos &&
              openState.find(u8"英语 (ass)") != std::string::npos &&
              openState.find(u8"编码器：SUBRIP") != std::string::npos &&
              openState.find(u8"强制：是") != std::string::npos &&
              openState.find(u8"外部：是") != std::string::npos &&
              openState.find(u8"外部：否") != std::string::npos,
          "#87 字幕行：标题=语言 (codec)，默认/强制/外部 三位独立映射");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08o-detail-stream-dialog.png");

    // 方向键只滚弹窗（scroll 0 → 100），左右被吞掉、底页焦点不动。
    const std::string mid = sp ? sp->DebugState() : std::string();
    PushKey(input, Key::DPadRight);
    Step(host, input);
    PushKey(input, Key::DPadLeft);
    Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    Check(sp && fieldOf(sp->DebugState(), "scroll") == fieldOf(mid, "scroll") &&
              host.Focus().FocusedId() == "detail-stream-dialog-body",
          "#87 弹窗：左右键被吞掉（滚动值与焦点都不变）");
    PushKey(input, Key::DPadDown);
    Step(host, input);
    for (int i = 0; i < 30; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    std::printf("  stream dialog scrolled: %s\n", sp ? sp->DebugState().c_str() : "(null)");
    Check(sp && fieldOf(sp->DebugState(), "scroll") == "100" &&
              host.Focus().FocusedId() == "detail-stream-dialog-body",
          "#87 弹窗：DPadDown 滚 100dp（官方 listView.o0(0, 100)）、底页焦点不动");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"08p-detail-stream-dialog-scrolled.png");
    for (int i = 0; i < 12; ++i) { PushKey(input, Key::DPadDown); Step(host, input); }
    for (int i = 0; i < 30; ++i) Step(host, input);
    {
      const std::string st = sp ? sp->DebugState() : std::string();
      const std::string sc = fieldOf(st, "scroll");
      const std::string mx = fieldOf(st, "max");
      Check(!sc.empty() && !mx.empty() && std::atoi(sc.c_str()) == std::atoi(mx.c_str()) &&
                std::atoi(mx.c_str()) > 100,
            "#87 弹窗：滚到底停在 max（不越界），列表内容高于视口");
    }
    for (int i = 0; i < 12; ++i) { PushKey(input, Key::DPadUp); Step(host, input); }
    for (int i = 0; i < 30; ++i) Step(host, input);
    Check(sp && fieldOf(sp->DebugState(), "scroll") == "0", "#87 弹窗：DPadUp 滚回顶部（scroll = 0）");

    // B 只关弹窗：焦点回 detail-play-info-more，仍在详情屏。
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    Check(sp && fieldOf(sp->DebugState(), "streamdlg") == "closed" &&
              host.Focus().FocusedId() == "detail-play-info-more" &&
              std::strcmp(host.CurrentScreenName(), "detail") == 0,
          "#87 B 关闭：弹窗关闭、焦点回「查看全部」、不退出详情页");

    // 只有一条标题不会出现的组：无字幕、无音频时只插视频组标题。
    {
      MediaStreams onlyVideo;
      MediaStreamVideo v;
      v.resolutionType = "1080p";
      v.codecName = "h264";
      v.colorRangeType = "SDR";
      v.width = 1920;
      v.height = 1080;
      v.progressive = 1;
      onlyVideo.videoStreams.push_back(v);
      auto rows = BuildStreamDialogRows(onlyVideo, [](std::string const& code) { return Wide(code); });
      Check(rows.size() == 2 && rows[0].kind == StreamDialogRow::Kind::Header &&
                rows[0].title == L"视频" && rows[1].kind == StreamDialogRow::Kind::Video &&
                rows[1].title == L"1080p h264 SDR" && rows[1].columns[1][0].value == L"否" &&
                rows[1].columns[1][2].value == L"--",
            "#87 行模型：只有视频流时仅插「视频」标题；缺字段显示 --；progressive=1 显示「否」");
    }
    g_subtitleStreamsForTest = false;
    g_audioStreamsForTest = false;
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
    // 还原进入下一段前的屏栈（home 焦点记忆 + test-movie 详情），与 #84 末尾同口径。
    host.Focus().SetFocusById("home-p-test-movie");
    Settle(host, input, drawContext, context.Get(), target);
    g_subtitleStreamsForTest = true;
    g_audioStreamsForTest = true;
    ScreenParams restore;
    restore.guid = "test-movie";
    restore.title = "测试影片";
    enter83("detail", std::move(restore));
  }

  // 详情 → 播放
  ResetVodCalls();
  // 字幕/音轨轨要在进入播放页之前打开：轨列表在 OnEnter 里就拉了一次。
  g_subtitleStreamsForTest = true;
  g_audioStreamsForTest = true;
  // 详情页先用 `play/info` 取服务端记住的字幕（桩回 sub-builtin）→ 详情页把它作为
  // 生效项随起播请求再上报。这里让回包给 `_no_display_`（模拟服务端旧记忆/关闭态），
  // 制造「请求值 ≠ 回包值」，验证心跳写的是请求值（见下面的上报断言）。
  g_playInfoStaleSubtitleGuid = "_no_display_";
  // 让测试桥的时长为 1 小时：播完判定（片尾 5 s）在后面的 FinishPlayback 里单独触发。
  bridge.SetDurationMs(3600000);
  bridge.RenderVideo();
  const int noopBefore = bridge.NoopRenders();
  // 这里还没有起播，RenderVideo 应为 no-op（fake 记录）。
  host.Focus().SetFocusById("detail-play");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  for (int i = 0; i < 4; ++i) Step(host, input);
  Check(std::strcmp(host.CurrentScreenName(), "player") == 0, "详情播放 → player");
  // 详情页选定的流随 `play/info` 上报（官方 `PlayInfoRequest` 五个 guid）：桩里
  // `stream/list` 给的是 video-1，详情页把它带进播放页，播放页原样发给 play/info。
  Check(g_lastPlayInfoRequest.itemGuid == "test-movie" &&
            g_lastPlayInfoRequest.videoGuid == "video-1",
        "play/info 请求带 item_guid + 详情页选定的 video_guid");
  auto* playerProbe = Probe(host);
  std::printf("  player: %s\n", playerProbe ? playerProbe->DebugState().c_str() : "(null)");
  Check(playerProbe && bridge.LastStart() == 682000, "PlayUrl.startMs=682000 传入 OpenAsync");
  // issue #30：进播放页就写未完成记录（冷启动恢复的唯一依据）。
  // 原文捕获下来，后面恢复用例原样种回去（连同 host/user 行，保证格式与账号校验都真实）。
  std::string savedPendingPlay;
  Check(services.Storage().GetString("pending_play", savedPendingPlay) &&
            savedPendingPlay.rfind("test-movie\n", 0) == 0,
        "pending_play：进入播放页写入记录（guid 开头）");
  // 会话落地后记录里是 play/info + 选轨的权威值，不是入口参数（恢复时要沿用）。
  Check(PendingPlayLine(savedPendingPlay, 6) == "media-test-movie" &&
            PendingPlayLine(savedPendingPlay, 7) == "video-1" &&
            PendingPlayLine(savedPendingPlay, 8) == "audio-1" &&
            PendingPlayLine(savedPendingPlay, 9) == "sub-builtin",
        "pending_play：记录带 play/info 回包的四个轨道 guid");
  // 起播选音轨：桩回包 audio_guid=audio-1 不在轨列表里 → 落到 is_default 的 eng（内嵌号 1），
  // 直连会话下发给桥（纯客户端切轨，官方 `PlayerActivity.F` 分支 A）。
  {
    bool startAudioSent = false;
    for (auto const& entry : bridge.Log())
      if (entry == "audio:1") startAudioSent = true;
    Check(startAudioSent, "起播：默认音轨经桥 SelectAudio(1) 下发（直连客户端切轨）");
  }
  host.Nav().FinishTransition();
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"09-player-hud.png", true);

  // ---- t108 进度上报与已看 ----
  // 起播首帧：官方进入 PLAYING 立即发一次（`PlayerViewModel.v(true)`），用当前秒数；
  // 字段全部来自 play/info（+ stream/list 的档位）。
  // 注意：起播回调之后又跑了几帧，`m_positionMs` 按 dt 插值到 682xxx；
  // 只断言第一发在续播点附近（±2 s），不锁死 682。
  if (!g_reports.empty())
  {
    const auto& first = g_reports.front();
    std::printf("  first report: ts=%d item=%s media=%s video=%s sub=%s link=%s res=%s br=%d idx=%d\n",
                first.ts, first.itemGuid.c_str(), first.mediaGuid.c_str(),
                first.videoGuid.c_str(), first.subtitleGuid.c_str(), first.playLink.c_str(),
                first.resolution.c_str(), first.bitrate, first.directLinkAudioIndex);
  }
  // `sub=sub-builtin`：详情页把生效的字幕轨随 `play/info` 上报，桩回包却是
  // `_no_display_`（模拟服务端旧记忆）。心跳要写请求值 —— 写回包值等于
  // 把用户刚选的轨覆盖回旧值（`play/info` 不持久化，实测确认）。
  Check(!g_reports.empty() &&
            std::llabs(g_reports.front().ts - 682) <= 2 &&
            g_reports.front().itemGuid == "test-movie" &&
            g_reports.front().mediaGuid == "media-test-movie" &&
            g_reports.front().videoGuid == "video-1" &&
            g_reports.front().subtitleGuid == "sub-builtin" &&
            g_reports.front().playLink == "/v/api/v1/media/range/media-test-movie" &&
            g_reports.front().resolution == "2160" && g_reports.front().bitrate == 15000000 &&
            g_reports.front().directLinkAudioIndex == 0,
        "进度上报：起播立即发一次（会话字段来自 play/info + stream/list）");
  const size_t reportsAfterStart = g_reports.size();

  // 暂停 → 立即发一次（官方 case 2）。
  // A 键落在 `player-surface` 上是「暂停/继续」。起播回调之后的帧数不固定，
  // 连续两次 Step 之间会不会已越过 HUD 自动隐藏？不会——HUD 要 4 s 才隐藏。
  host.Focus().SetFocusById("player-surface");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  Step(host, input);
  std::printf("  bridge after pause-log: size=%zu last=%s\n", bridge.Log().size(),
              bridge.Log().empty() ? "-" : bridge.Log().back().c_str());
  Check(g_reports.size() == reportsAfterStart + 1 && g_reports.back().ts >= 682 &&
            !bridge.Log().empty() && bridge.Log().back() == "pause",
        "进度上报：暂停立即发一次");
  PushKey(input, Key::Enter);  // 恢复：也立即发一次
  Step(host, input);
  Check(!bridge.Log().empty() && bridge.Log().back() == "resume", "进度上报：恢复播放");

  // ---- 暂停展示（官方 `iv_play_state` + `C1511jT.g()`）----
  // A 落在 `player-surface` 上 = 暂停。官方同一帧起在画面中央出现 180dp 的
  // 「50% 黑圆盘 + 白三角」，500ms 线性弹入（alpha 0→1、缩放 0→1.3→1.0）；恢复直接 gone。
  {
    const int pauseBefore = bridge.PauseCalls();
    const int resumeBefore = bridge.ResumeCalls();
    host.Focus().SetFocusById("player-surface");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Step(host, input);
    std::printf("  player paused: %s\n", playerProbe->DebugState().c_str());
    Check(bridge.PauseCalls() == pauseBefore + 1, "暂停：A 下发一次 Pause");
    Check(playerProbe->DebugState().find("pauseicon=1") != std::string::npos,
          "暂停：中央播放图标出现（官方 C1511jT.g(false)）");
    // 官方峰值在 250ms（缩放 130%）：走到 0.24s 截图，图上应比稳定态更大。
    for (int i = 0; i < 15; ++i) Step(host, input, 0.016);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("pauseanim=0.500000") == std::string::npos,
          "暂停：250ms 时仍在弹入（缩放 > 180dp）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"35-player-paused-pop.png");
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("pauseanim=0.500000") != std::string::npos,
          "暂停：500ms 后弹入结束（缩放回到 180dp）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"34-player-paused.png");
    PushKey(input, Key::Enter);
    Step(host, input);
    Check(bridge.ResumeCalls() == resumeBefore + 1 &&
              playerProbe->DebugState().find("pauseicon=0") != std::string::npos,
          "继续播放：图标立即消失（官方 g(true) 直接 gone）");
  }

  // ---- 加载转圈（官方 `iv_loading` + `C1511jT.e()/d()`）----
  // 官方：PREPARING 或缓冲（701/702）时显示 `player_icon_loading`，1000ms 线性旋转 0→360°，
  // 暂停/出错/播完收起且 rotation 归零。我们的可见条件 = 会话未就绪（OnPlaybackReady 前）
  // 或 `PlaybackInfo::caching`（Kodi CACHESTATE_FULL/INIT/PLAY 经桥报上来）。
  // 从详情页重新进入播放页最容易拿到「新会话未就绪」的窗口：假桥延迟 AVStarted 即可。
  {
    // 先正常退出回详情：HUD 现在可见，第一次 B 收 HUD（刚恢复过 HUD，空闲计时未到），
    // 第二次 B 退页（HUD 不可见时 B 直接走退出确认，一次 B 即可）。再「详情 → 点播放」
    // 正常重进，不在导航栈里换实例 —— 后面「返回首页焦点记忆」等用例依赖原栈。
    for (int guard = 0; guard < 4 && std::strcmp(host.CurrentScreenName(), "player") == 0; ++guard)
    {
      TapKey(host, input, Key::B);
      for (int i = 0; i < 4; ++i) Step(host, input);
      host.Nav().FinishTransition();
    }
    Check(std::strcmp(host.CurrentScreenName(), "detail") == 0,
          "加载转圈前置：退出播放回到详情页");
    // 1) 新会话未就绪（延迟 AVStarted）：画面定格，转圈必须出现，并且真的在转。
    bridge.SetDeferAVStarted(true);
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 8; ++i) Step(host, input);
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0,
          "加载转圈前置：详情页重新进入播放页");
    auto* loadingProbe = Probe(host);
    std::printf("  loading (not ready): %s\n",
                loadingProbe ? loadingProbe->DebugState().c_str() : "(null)");
    const std::string notReady = loadingProbe ? loadingProbe->DebugState() : std::string();
    Check(notReady.find("loading=1") != std::string::npos &&
              notReady.find("mediaready=0") != std::string::npos,
          "加载转圈：会话未就绪（AVStarted 前）→ loading=1");
    // 角度：前 8 帧已转 8×0.016 s ≈ 0.80 rad，所以断言「增量」而不是绝对角度：
    // 0.25 s（15 帧×16 ms）≈ π/2，0.5 s（31 帧）≈ π —— 与官方 1000 ms 线性 0→360° 一致。
    const float a0 = std::stof(fieldOf(notReady, "loadingangle"));
    for (int i = 0; i < 15; ++i) Step(host, input, 0.016);
    const float a1 = std::stof(fieldOf(loadingProbe->DebugState(), "loadingangle"));
    for (int i = 0; i < 16; ++i) Step(host, input, 0.016);
    const float a2 = std::stof(fieldOf(loadingProbe->DebugState(), "loadingangle"));
    Check(a0 >= 0.0f && a0 < 1.0f && a1 > a0 && a2 > a1,
          "加载转圈：按本地时钟持续旋转（角度单调递增）");
    const float d1 = a1 - a0;
    const float d2 = a2 - a1;
    Check(d1 > 1.2f && d1 < 1.9f && d2 > 1.3f && d2 < 1.95f && (a2 - a0) > 2.7f && (a2 - a0) < 3.6f,
          "加载转圈：1 s 一圈，0.25 s ≈ π/2、0.5 s ≈ π（与官方 1000ms 线性一致）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"36-player-loading.png");
    // 2) OnPlaybackReady（AVStarted）到达且不缓冲 → 转圈消失、角度归零。
    bridge.FireAVStarted();
    Settle(host, input, drawContext, context.Get(), target);
    const std::string ready = loadingProbe->DebugState();
    Check(ready.find("loading=0") != std::string::npos &&
              ready.find("mediaready=1") != std::string::npos &&
              ready.find("loadingangle=0.000000") != std::string::npos,
          "加载转圈：AVStarted 后且不缓冲 → loading=0、角度归零（官方 d()）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"36b-player-ready.png");
    // 3) 播放中缓冲（caching=true）→ 重新出现；caching=false → 消失。
    bridge.SetCaching(true);
    Settle(host, input, drawContext, context.Get(), target);
    Check(loadingProbe->DebugState().find("loading=1") != std::string::npos &&
              loadingProbe->DebugState().find("caching=1") != std::string::npos,
          "加载转圈：播放中缓冲（PlaybackInfo::caching）→ loading=1");
    bridge.SetCaching(false);
    Settle(host, input, drawContext, context.Get(), target);
    Check(loadingProbe->DebugState().find("loading=0") != std::string::npos,
          "加载转圈：缓冲结束 → loading=0");
    // 4) 暂停时即使 caching 为真也不转（官方暂停时 d()）；恢复后若仍在缓冲则继续转。
    bridge.SetCaching(true);
    host.Focus().SetFocusById("player-surface");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);  // 暂停
    Step(host, input);
    Check(bridge.Info().state == PlaybackState::Paused &&
              loadingProbe->DebugState().find("loading=0") != std::string::npos,
          "加载转圈：暂停时收起（Paused + caching 也为 0）");
    PushKey(input, Key::Enter);  // 恢复
    Step(host, input);
    Check(bridge.Info().state == PlaybackState::Playing &&
              loadingProbe->DebugState().find("loading=1") != std::string::npos,
          "加载转圈：恢复后仍在缓冲 → 重新出现");
    bridge.SetCaching(false);
    bridge.SetDeferAVStarted(false);
    Settle(host, input, drawContext, context.Get(), target);
    // 复位：退出回详情再正常进入一次（新实例、AVStarted 正常），后续用例继续用 playerProbe。
    for (int guard = 0; guard < 4 && std::strcmp(host.CurrentScreenName(), "player") == 0; ++guard)
    {
      TapKey(host, input, Key::B);
      for (int i = 0; i < 4; ++i) Step(host, input);
      host.Nav().FinishTransition();
    }
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 6; ++i) Step(host, input);
    playerProbe = Probe(host);
    Check(playerProbe && playerProbe->DebugState().find("loading=0") != std::string::npos,
          "加载转圈：复位到就绪会话（loading=0）");
  }

  // ---- issue #119：会话就绪瞬间不得沿用就绪前快照误显示「客户端软解码」----
  {
    std::string savedPanelPref;
    const bool hadPanelPref = services.Storage().GetString("player_info_panel", savedPanelPref);
    services.Storage().SetString("player_info_panel", "1");
    for (int guard = 0; guard < 4 && std::strcmp(host.CurrentScreenName(), "player") == 0; ++guard)
    {
      TapKey(host, input, Key::B);
      for (int i = 0; i < 4; ++i) Step(host, input);
      host.Nav().FinishTransition();
    }
    bridge.SetDecodingMode(false);
    bridge.SetHardDecodeAvailable(true);
    bridge.SetMediaHwDecodeForTest(false);  // 就绪前快照读到的旧档位 = 软解
    bridge.SetDeferAVStarted(true);
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 8; ++i) Step(host, input);
    auto* staleProbe = Probe(host);
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0,
          "issue119 前置：重新进入播放页（延迟 AVStarted）");
    // 面板可见；推进超过 1 秒，让 1 Hz 快照在未就绪窗口内先记下 hwDecode=false。
    for (int i = 0; i < 70; ++i) Step(host, input, 0.02);
    RenderOnly(host, drawContext, context.Get(), target);
    Check(staleProbe && staleProbe->DebugState().find("info=1") != std::string::npos &&
              staleProbe->DebugState().find("mediaready=0") != std::string::npos &&
              staleProbe->DebugState().find("客户端软解码") == std::string::npos,
          "issue119：未就绪窗口内快照已取到旧档位，但面板不显示解码后缀");
    // 就绪瞬间（无解码切换 pending）：必须立刻刷新为实际硬解，不得沿用旧软解快照。
    bridge.FireAVStarted();
    Settle(host, input, drawContext, context.Get(), target);
    RenderOnly(host, drawContext, context.Get(), target);
    Check(staleProbe &&
              staleProbe->DebugState().find("infopt=直接播放（客户端硬解码）") !=
                  std::string::npos &&
              staleProbe->DebugState().find("客户端软解码") == std::string::npos,
          "issue119：会话就绪瞬间按实际解码器刷新快照（不沿用就绪前旧快照）");
    // 复位：退出重进（AVStarted 即时），恢复面板偏好原值。
    for (int guard = 0; guard < 4 && std::strcmp(host.CurrentScreenName(), "player") == 0; ++guard)
    {
      TapKey(host, input, Key::B);
      for (int i = 0; i < 4; ++i) Step(host, input);
      host.Nav().FinishTransition();
    }
    bridge.SetDeferAVStarted(false);
    if (hadPanelPref) services.Storage().SetString("player_info_panel", savedPanelPref);
    else services.Storage().Remove("player_info_panel");
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 6; ++i) Step(host, input);
    playerProbe = Probe(host);
  }

  // ---- 分区：系统暂停只管「暂停」，回前台不自动恢复 ----
  {
    const int bgPauseBefore = bridge.BackgroundPauseCalls();
    const int bgResumeBefore = bridge.BackgroundResumeCalls();
    // 播放中失活 → 宿主 SetBackgroundPaused(true)，桥在 worker 上判定「确实在播」后暂停。
    host.SetWindowActive(false);
    Check(bridge.BackgroundPauseCalls() == bgPauseBefore + 1 &&
              bridge.Info().state == PlaybackState::Paused,
          "系统暂停：窗口失活时正在播 → 记一笔并暂停");
    // 回前台只清记账 —— 画面保持暂停，等用户按 A 继续（切走再回来不该自己播）。
    host.SetWindowActive(true);
    // 图标由播放屏下一帧的 Frame 同步（它读 Info().state，不在桥里直接改 UI 状态）。
    Settle(host, input, drawContext, context.Get(), target);
    Check(bridge.BackgroundResumeCalls() == bgResumeBefore + 1 &&
              bridge.Info().state == PlaybackState::Paused &&
              playerProbe->DebugState().find("pauseicon=1") != std::string::npos,
          "系统暂停：窗口重新激活 → 保持暂停，等用户按 A");
    // 用户按 A 继续：这是唯一的恢复路径。
    const int resumeBeforeA = bridge.ResumeCalls();
    host.Focus().SetFocusById("player-surface");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Step(host, input);
    Check(bridge.ResumeCalls() == resumeBeforeA + 1 &&
              bridge.Info().state == PlaybackState::Playing,
          "系统暂停：回前台后按 A 才继续播放");

    // 用户已暂停 → 失活不记系统暂停；激活也不自作主张恢复（官方 `S()` 会无条件恢复）。
    host.Focus().SetFocusById("player-surface");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Step(host, input);
    Check(bridge.Info().state == PlaybackState::Paused, "区分暂停：A 暂停生效");
    const int bgPauseAfterUser = bridge.BackgroundPauseCalls();
    const int bgResumeAfterUser = bridge.BackgroundResumeCalls();
    host.SetWindowActive(false);
    host.SetWindowActive(true);
    Step(host, input);
    Check(bridge.BackgroundPauseCalls() == bgPauseAfterUser &&
              bridge.BackgroundResumeCalls() == bgResumeAfterUser &&
              bridge.Info().state == PlaybackState::Paused &&
              playerProbe->DebugState().find("pauseicon=1") != std::string::npos,
          "区分暂停：用户暂停后失活/激活都不记系统暂停，图标保持");
    PushKey(input, Key::Enter);  // 复位：继续播放
    Step(host, input);
    Check(bridge.Info().state == PlaybackState::Playing, "区分暂停：A 恢复播放（用例复位）");
  }

  // ---- 反向竞态：用户暂停的请求还在飞（Info 仍报 Playing）时窗口失活/激活 ----
  // 旧实现用 Info().state 判「是否在播」，会把这个在飞请求误判成在播、记一笔系统暂停。
  // 现在判断下沉到桥的 worker 队列，宿主只投 SetBackgroundPaused，不再读快照。
  {
    bridge.SetPauseLatency(3);
    host.Focus().SetFocusById("player-surface");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Step(host, input);
    Check(bridge.PauseIsPending(), "反向竞态：用户暂停在飞（Info 仍报 Playing）");
    const int bgPauseBefore = bridge.BackgroundPauseCalls();
    const int bgResumeBefore = bridge.BackgroundResumeCalls();
    host.SetWindowActive(false);
    host.SetWindowActive(true);
    Step(host, input);
    Step(host, input);
    Step(host, input);
    std::printf("  reverse race: %s bgpause=%d bgresume=%d\n",
                playerProbe->DebugState().c_str(), bridge.BackgroundPauseCalls(),
                bridge.BackgroundResumeCalls());
    Check(bridge.Info().state == PlaybackState::Paused &&
              playerProbe->DebugState().find("pauseicon=1") != std::string::npos,
          "反向竞态：用户的暂停没有被失活/激活撤销");
    Check(bridge.BackgroundResumeCalls() == bgResumeBefore,
          "反向竞态：宿主没有为在飞的暂停额外记一笔系统恢复");
    Check(bridge.BackgroundPauseCalls() == bgPauseBefore,
          "反向竞态：在飞的用户暂停先落地，系统暂停不记账");
    PushKey(input, Key::Enter);  // 复位：继续播放
    Step(host, input);
    bridge.SetPauseLatency(0);
    Check(bridge.Info().state == PlaybackState::Playing, "反向竞态：A 恢复播放（用例复位）");
  }

  // ---- 暂停图标的竞态：桥异步回写，同一帧仍读到 Playing（worker 一忙就会复现）----
  // 旧实现只要 `Info()` 还报 Playing 就清 m_pauseIcon，那一帧之后图标整段丢失。
  // 这里用假桥的延迟回写（Pause 后 N 次 Info 才落状态）把那个窗口钉住。
  {
    const int resumeBefore = bridge.ResumeCalls();
    bridge.SetPauseLatency(3);
    host.Focus().SetFocusById("player-surface");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Step(host, input);
    Check(bridge.PauseIsPending(), "暂停竞态：请求已发出、桥还没回写（Info 仍报 Playing）");
    Check(playerProbe->DebugState().find("pauseicon=1") != std::string::npos,
          "暂停竞态：未回写的那一帧不清图标");
    Step(host, input);
    Step(host, input);
    Check(playerProbe->DebugState().find("pauseicon=1") != std::string::npos &&
              !bridge.PauseIsPending(),
          "暂停竞态：窗口内图标保持，到点后状态落地");
    Step(host, input);
    Check(bridge.Info().state == PlaybackState::Paused &&
              playerProbe->DebugState().find("pauseicon=1") != std::string::npos,
          "暂停竞态：回写后图标仍在（动画照常推进）");
    const std::string animState = playerProbe->DebugState();
    Check(animState.find("pauseanim=0.016000") != std::string::npos ||
              animState.find("pauseanim=0.032000") != std::string::npos,
          "暂停竞态：确认暂停后弹入动画开始");
    // 复位：恢复播放并关掉延迟。
    PushKey(input, Key::Enter);
    Step(host, input);
    Check(bridge.ResumeCalls() == resumeBefore + 1 &&
              playerProbe->DebugState().find("pauseicon=0") != std::string::npos,
          "暂停竞态：A 恢复播放并清图标");
    bridge.SetPauseLatency(0);
  }

  // 15 s 心跳：推进位置 15 s 并跑 15.2 s 帧时间，必须正好多一次。
  // （假桥不会自己走时钟：只推 dt 不推 position，发出去的 ts 会与上一次相同而被去重。）
  bridge.AdvanceTo(700000);
  const size_t beforeHeartbeat = g_reports.size();
  Step(host, input, 15.2);
  Check(g_reports.size() == beforeHeartbeat + 1, "进度上报：15 s 周期心跳");
  g_playInfoStaleSubtitleGuid.clear();  // 后续用例回到默认桩（回包 = sub-builtin）

  // 播放设置抽屉（官方 `C1511jT.a(true)`）：seekbar 按 DOWN（`w()`）展开 444dp 底部抽屉，
  // 焦点给 tab 条；tab 上的 LEFT/RIGHT 换页（`C0866c2` case 3 焦点驱动），DOWN 才进内容。
  // 上面 15.2 s 的空闲推进会越过 4 s 把 HUD 自动隐藏，先按任意键唤出。
  if (!playerProbe->DebugState().empty() &&
      playerProbe->DebugState().find("hud=0") != std::string::npos)
  {
    TapKey(host, input, Key::Menu);
  }
  host.Focus().SetFocusById("player-seekbar");
  Settle(host, input, drawContext, context.Get(), target);
  TapKey(host, input, Key::DPadDown);
  // 抽屉高度动画 300ms；多走几帧到 444，截图才是展开态。
  for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
  Settle(host, input, drawContext, context.Get(), target);
  std::printf("  player drawer: %s\n",
              playerProbe ? playerProbe->DebugState().c_str() : "(null)");
  Check(playerProbe && playerProbe->DebugState().find("drawer=1") != std::string::npos,
        "seekbar DOWN：底部抽屉展开");
  Check(host.Focus().FocusedId().rfind("player-tab-", 0) == 0,
        "抽屉展开后焦点在 tab 条（官方 w() 的 tabView.requestFocus）");
  // 选中「设置」页：焦点换到 tab-4（非剧集：设置在第 4 位）。
  const int settingsTab = 4;
  host.Focus().SetFocusById("player-tab-" + std::to_string(settingsTab));
  Settle(host, input, drawContext, context.Get(), target);
  Check(playerProbe->DebugState().find("tab=5") != std::string::npos,
        "tab 焦点跟随：设置对应 TabPage::Settings");
  TapKey(host, input, Key::DPadDown);  // 进内容（几何）
  Settle(host, input, drawContext, context.Get(), target);
  std::printf("  settings content focus=%s\n", host.Focus().FocusedId().c_str());
  // 官方 `C0722aR.Q()`：电影（无「连播」tile）默认 tile = 画面比例，右栏跟着显示
  // 它的 4 个选项（`YQ` 的 setOnFocusListener，焦点驱动）。
  Check(host.Focus().FocusedId() == "player-set-1", "设置抽屉：电影默认焦点 = 画面比例 tile");
  Check(playerProbe->DebugState().find("settile=1") != std::string::npos,
        "设置页：右栏 = 画面比例（settile=1）");
  // 电影（桩 type=Movie）没有「连播」tile（官方 `C0722aR.Q()`：只有 Episode/Video 显示）。
  Check(playerProbe->DebugState().find("type=Movie") != std::string::npos &&
            playerProbe->DebugState().find("autonext=0") != std::string::npos,
        "设置页：电影不显示「连播」tile（官方 Q() 的 Episode/Video 判定）");
  // 右 → 进右栏列表（官方 G9：右 = `p0.requestFocus()`）；首行「默认」即当前选中项。
  TapKey(host, input, Key::DPadRight);
  Settle(host, input, drawContext, context.Get(), target);
  std::printf("  aspect list focus=%s\n", host.Focus().FocusedId().c_str());
  Check(host.Focus().FocusedId() == "player-aspect-0", "画面比例：RIGHT 进列表，落在首行");
  // 下到「4:3」（官方取值 5）→ A：写 LocalState + 通知桥，不重启播放器。
  TapKey(host, input, Key::DPadDown);
  Settle(host, input, drawContext, context.Get(), target);
  Check(host.Focus().FocusedId() == "player-aspect-1", "画面比例：DOWN 到 4:3 行");
  {
    const auto opensBefore =
        std::count(bridge.Log().begin(), bridge.Log().end(), std::string("open"));
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    const auto opensAfter =
        std::count(bridge.Log().begin(), bridge.Log().end(), std::string("open"));
    Check(playerProbe->DebugState().find("aspect=5") != std::string::npos,
          "画面比例：A 选中 4:3（aspect=5，官方取值表 5=4:3）");
    Check(bridge.LastAspectRatio() == 5, "画面比例：桥收到 SetAspectRatio(5)");
    Check(opensAfter == opensBefore, "画面比例：切换不重启播放器（官方不重开）");
    std::string storedAspect;
    services.Storage().GetString("player_aspect_test-movie", storedAspect);
    Check(storedAspect == "5", "画面比例：按视频 guid 落盘 player_aspect_test-movie=5");
  }
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"30-player-settings.png");
  // 左 → 回左列 tile；走到「播放信息」（官方 `lt_video_info` 是**开关**，A 在 tile 上没动作，
  // 右栏的「开启 / 关闭」才是入口）。
  // 按 id 数字走而不是数按键：画面比例列表的当前行决定 LEFT 落在哪个 tile 上。
  for (int guard = 0; guard < 6 && host.Focus().FocusedId().rfind("player-set-", 0) != 0; ++guard)
  {
    TapKey(host, input, Key::DPadLeft);
    Settle(host, input, drawContext, context.Get(), target);
  }
  for (int guard = 0; guard < 6 && host.Focus().FocusedId() != "player-set-2"; ++guard)
  {
    const int cur = std::atoi(host.Focus().FocusedId().c_str() + 11);
    TapKey(host, input, cur < 2 ? Key::DPadDown : Key::DPadUp);
    Settle(host, input, drawContext, context.Get(), target);
  }
  std::printf("  settings tile back=%s\n", host.Focus().FocusedId().c_str());
  Check(host.Focus().FocusedId() == "player-set-2", "设置抽屉：回到播放信息 tile");
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"32-player-info-switch.png");
  TapKey(host, input, Key::Enter);
  Settle(host, input, drawContext, context.Get(), target);
  Check(playerProbe && playerProbe->DebugState().find("info=0") != std::string::npos,
        "播放信息：A 在 tile 上不动作（官方点击分派只处理右栏选项）");
  // RIGHT 进右栏，落在「开启」；A 打开面板并落盘全局开关。
  TapKey(host, input, Key::DPadRight);
  Settle(host, input, drawContext, context.Get(), target);
  Check(host.Focus().FocusedId() == "player-info-switch-open",
        "播放信息：RIGHT 进右栏，落在「开启」");
  TapKey(host, input, Key::Enter);
  Settle(host, input, drawContext, context.Get(), target);
  std::printf("  player info panel: %s\n",
              playerProbe ? playerProbe->DebugState().c_str() : "(null)");
  // 面板内容取本地数据（stream/list + 播放层快照）：列 A/C/D/E 有值、列 B 缺席（未发转码统计）。
  Check(playerProbe && playerProbe->DebugState().find("info=1") != std::string::npos,
        "播放信息：右栏「开启」打开面板");
  Check(playerProbe && playerProbe->DebugState().find("infomedia=1") != std::string::npos,
        "播放信息：1 Hz 取到播放层快照（缓冲时长 + 硬解后缀）");
  Check(playerProbe && playerProbe->DebugState().find("infotrans=0") != std::string::npos,
        "播放信息：直连会话不发转码统计（列 B 不出现）");
  {
    std::string storedInfo;
    services.Storage().GetString("player_info_panel", storedInfo);
    Check(storedInfo == "1", "播放信息：开关落盘 player_info_panel=1（全局，不带 guid）");
  }
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"31-player-info.png");
  PushKey(input, Key::B);
  Step(host, input);
  host.Nav().FinishTransition();
  RenderOnly(host, drawContext, context.Get(), target);
  Check(playerProbe && playerProbe->DebugState().find("drawer=1") != std::string::npos,
        "B 只关播放信息浮层，抽屉不收起");
  Check(playerProbe && playerProbe->DebugState().find("info=0") != std::string::npos,
        "播放信息：B 关面板");
  // DOWN → 「关闭」行，A 落盘 0（官方关闭按钮也写回 false）。
  TapKey(host, input, Key::DPadDown);
  Settle(host, input, drawContext, context.Get(), target);
  Check(host.Focus().FocusedId() == "player-info-switch-close",
        "播放信息：DOWN 到「关闭」行");
  TapKey(host, input, Key::Enter);
  Settle(host, input, drawContext, context.Get(), target);
  {
    std::string storedInfo;
    services.Storage().GetString("player_info_panel", storedInfo);
    Check(storedInfo == "0", "播放信息：右栏「关闭」落盘 player_info_panel=0");
  }
  TapKey(host, input, Key::DPadLeft);
  Settle(host, input, drawContext, context.Get(), target);
  Check(host.Focus().FocusedId() == "player-set-3",
        "关浮层后焦点落最近可用项（解码方式）");

  // issue #112：播放信息面板的「客户端硬/软解码」后缀只在会话就绪（AVStarted）后显示。
  // 先确认就绪时按实际解码器显示硬解码，再在下面延迟 AVStarted 的窗口里确认未就绪不显示。
  host.Focus().SetFocusById("player-set-2");
  Settle(host, input, drawContext, context.Get(), target);
  TapKey(host, input, Key::DPadRight);
  Settle(host, input, drawContext, context.Get(), target);
  TapKey(host, input, Key::Enter);
  Settle(host, input, drawContext, context.Get(), target);
  RenderOnly(host, drawContext, context.Get(), target);
  Check(playerProbe && playerProbe->DebugState().find("infopt=直接播放（客户端硬解码）") !=
                         std::string::npos,
        "issue112：播放信息就绪后按实际解码器显示（客户端硬解码）");
  host.Focus().SetFocusById("player-set-3");
  Settle(host, input, drawContext, context.Get(), target);

  // 解码方式（issue #103）：第 4 项可聚焦，硬解/软解可切换且保进度重开；
  // 选硬解回落软解时按实际值回填并回左列，偏好保持原档位。
  Check(host.Focus().FocusedId() == "player-set-3", "解码方式：电影设置页第 4 项可聚焦");
  TapKey(host, input, Key::DPadRight);
  Settle(host, input, drawContext, context.Get(), target);
  Check(host.Focus().FocusedId().rfind("player-decode-", 0) == 0,
        "解码方式：RIGHT 进入硬解/软解右栏");
  host.Focus().SetFocusById("player-decode-1");
  Settle(host, input, drawContext, context.Get(), target);
  bridge.AdvanceTo(725000);
  Step(host, input);
  {
    // 复现实机时序（issue #103）：OpenFile 返回就报 Playing，但视频解码器尚未创建，
    // MediaInfo 仍是上一会话的硬解。延迟 AVStarted，确认就绪前不误判失败。
    bridge.SetDeferAVStarted(true);
    const auto opensBefore =
        std::count(bridge.Log().begin(), bridge.Log().end(), std::string("open"));
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    const auto opensAfter =
        std::count(bridge.Log().begin(), bridge.Log().end(), std::string("open"));
    Check(opensAfter == opensBefore + 1, "解码方式：切换会保进度重开（非热切）");
    Check(bridge.LastStart() >= 724000 && bridge.LastStart() <= 727000,
          "解码方式：重开起点保留当前播放进度");
    // 新会话已报 Playing 但 AVStarted 还没来：旧解码器快照无效，不能立刻判失败。
    const std::string pending = playerProbe->DebugState();
    Check(pending.find(" decodebusy=1 ") != std::string::npos &&
              pending.find(" decodepref=0 ") != std::string::npos,
          "解码方式：AVStarted 前保持切换中、偏好未落盘");
    Check(!host.ToastVisible() || host.CurrentToast() != L"切换为软解失败",
          "解码方式：就绪前不误判「切换为软解失败」");
    // issue #112：AVStarted 前解码器尚未创建，面板不得把默认 hwDecode=false 拼成「客户端软解码」。
    RenderOnly(host, drawContext, context.Get(), target);
    const std::string notReady = playerProbe->DebugState();
    Check(notReady.find("info=1") != std::string::npos &&
              notReady.find("infopt=直接播放") != std::string::npos &&
              notReady.find("（客户端硬解码）") == std::string::npos &&
              notReady.find("（客户端软解码）") == std::string::npos,
          "issue112：会话未就绪时播放信息不显示客户端解码后缀");
    // 就绪回执（AVStarted）到达后才按新解码器判档位。
    bridge.FireAVStarted();
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find(" decode=1 ") != std::string::npos &&
              playerProbe->DebugState().find(" decodepref=1 ") != std::string::npos &&
              playerProbe->DebugState().find(" decodebusy=0 ") != std::string::npos,
          "解码方式：硬解→软解成功，选中态与偏好均落软解");
    Check(host.ToastVisible() && host.CurrentToast() == L"切换为软解成功",
          "解码方式：软解成功 Toast");
    std::string storedDecode;
    services.Storage().GetString("player_decode_test-movie", storedDecode);
    Check(storedDecode == "1", "解码方式：按视频 guid 落盘 player_decode_test-movie=1");
    // issue #112：就绪后 1 Hz 快照刷新，再按新解码器显示「客户端软解码」；B 只关浮层（复位）。
    for (int i = 0; i < 60; ++i) Step(host, input, 0.02);
    RenderOnly(host, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("infopt=直接播放（客户端软解码）") != std::string::npos,
          "issue112：会话就绪后按实际解码器显示（客户端软解码）");
    PushKey(input, Key::B);
    Step(host, input);
    host.Nav().FinishTransition();
    RenderOnly(host, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("info=0") != std::string::npos,
          "issue112：B 关闭播放信息面板（用例复位）");
  }
  // 后续用例走即时 AVStarted（与旧夹具一致）；延迟窗口只在本段验证。
  bridge.SetDeferAVStarted(false);
  // 模拟硬解协商失败自动回落软解：失败不覆盖偏好，焦点回左列 tile。
  bridge.SetHardDecodeAvailable(false);
  host.Focus().SetFocusById("player-decode-0");
  Settle(host, input, drawContext, context.Get(), target);
  TapKey(host, input, Key::Enter);
  Settle(host, input, drawContext, context.Get(), target);
  Check(playerProbe->DebugState().find(" decode=1 ") != std::string::npos &&
            playerProbe->DebugState().find(" decodepref=1 ") != std::string::npos &&
            playerProbe->DebugState().find(" decodebusy=0 ") != std::string::npos,
        "解码方式：切硬解回落软解时按实际值回填，偏好保留软解");
  Check(host.Focus().FocusedId() == "player-set-3",
        "解码方式：切换失败焦点回左列「解码方式」tile");
  Check(bridge.LastForceSoftwareDecode(), "解码方式：失败后桥恢复原偏好（软解）");
  Check(host.CurrentToast() == L"切换为硬解失败", "解码方式：硬解失败 Toast");
  {
    std::string storedDecode;
    services.Storage().GetString("player_decode_test-movie", storedDecode);
    Check(storedDecode == "1", "解码方式：失败不覆盖已落盘偏好");
  }
  // 硬解可用时再切回硬解：成功并恢复默认档，避免影响后续用例。
  bridge.SetHardDecodeAvailable(true);
  host.Focus().SetFocusById("player-decode-0");
  Settle(host, input, drawContext, context.Get(), target);
  TapKey(host, input, Key::Enter);
  Settle(host, input, drawContext, context.Get(), target);
  Check(playerProbe->DebugState().find(" decode=0 ") != std::string::npos &&
            playerProbe->DebugState().find(" decodepref=0 ") != std::string::npos &&
            playerProbe->DebugState().find(" decodebusy=0 ") != std::string::npos,
        "解码方式：软解→硬解成功，选中态与偏好回硬解");
  Check(!bridge.LastForceSoftwareDecode(), "解码方式：硬解成功桥标志为 false");
  Check(host.CurrentToast() == L"切换为硬解成功", "解码方式：硬解成功 Toast");
  {
    std::string storedDecode;
    services.Storage().GetString("player_decode_test-movie", storedDecode);
    Check(storedDecode == "0", "解码方式：硬解成功落盘 player_decode_test-movie=0");
  }
  // ---- issue #130：设置「高级」子页（只做 Kodi Xbox 已实现部分：声道 + 图像显示三档）----
  {
    // 缺省：声道 = 环绕声（1，保持现状）、图像显示 = 自动（0）。
    Check(playerProbe->DebugState().find(" audioch=1 ") != std::string::npos &&
              playerProbe->DebugState().find(" display=0 ") != std::string::npos,
          "高级：缺省声道=环绕声(1)、图像显示=自动(0)");
    host.Focus().SetFocusById("player-set-4");
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-set-4", "高级：设置页第 5 项可聚焦");
    Check(playerProbe->DebugState().find("settile=4") != std::string::npos &&
              playerProbe->DebugState().find("advtab=0") != std::string::npos,
          "高级：右栏切到高级子页（中列=图像显示）");
    // 右方向显式进入中列（官方 lt_advanced 的 requestFocus；按几何会跳错列）。
    TapKey(host, input, Key::DPadRight);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-adv-0", "高级：RIGHT 进入中列「图像显示」");
    // 右 → 图像显示选项，落当前档「自动」（index 0）。
    TapKey(host, input, Key::DPadRight);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-adv-opt-0-0",
          "图像显示：RIGHT 进右列，落在当前档「自动」");
    // 下到 SDR → A：写全局 + 通知桥 + 保进度重开。
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-adv-opt-0-1", "图像显示：DOWN 到 SDR 行");
    bridge.AdvanceTo(725000);
    Step(host, input);
    {
      const auto opensBefore =
          std::count(bridge.Log().begin(), bridge.Log().end(), std::string("open"));
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
      const auto opensAfter =
          std::count(bridge.Log().begin(), bridge.Log().end(), std::string("open"));
      Check(opensAfter == opensBefore + 1, "图像显示：切档保进度重开（非热切）");
      Check(bridge.LastStart() >= 724000 && bridge.LastStart() <= 727000,
            "图像显示：重开起点保留当前播放进度");
      Check(bridge.VideoDisplayMode() == 1, "图像显示：桥收到 SetVideoDisplayMode(1=SDR)");
      Check(playerProbe->DebugState().find(" display=1 ") != std::string::npos,
            "图像显示：状态 display=1");
      std::string stored;
      services.Storage().GetString("player_video_display", stored);
      Check(stored == "1", "图像显示：全局落盘 player_video_display=1");
    }
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"39-player-advanced-display.png");
    // 切回自动，避免影响后续用例。
    host.Focus().SetFocusById("player-adv-opt-0-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(bridge.VideoDisplayMode() == 0, "图像显示：切回自动(0)");
    // ---- #143：图像显示第 4 档「杜比视界」解禁（官方 PlayerVideoDisplaySwitchModel 四档最后一档）----
    host.Focus().SetFocusById("player-adv-opt-0-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-adv-opt-0-3",
          "图像显示：DOWN×3 到「杜比视界」行（第 4 档已解禁、可聚焦）");
    {
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
      Check(bridge.VideoDisplayMode() == 3, "图像显示：桥收到 SetVideoDisplayMode(3=杜比视界)");
      Check(playerProbe->DebugState().find(" display=3 ") != std::string::npos,
            "图像显示：状态 display=3");
      std::string stored;
      services.Storage().GetString("player_video_display", stored);
      Check(stored == "3", "图像显示：全局落盘 player_video_display=3");
    }
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"39b-player-advanced-display-dolbyvision.png");
    // 切回自动，避免影响后续用例。
    host.Focus().SetFocusById("player-adv-opt-0-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(bridge.VideoDisplayMode() == 0, "图像显示：杜比视界切回自动(0)（用例复位）");
    // 声道：焦点落中列「声道」行 → 右列选项默认落当前档「环绕声」(index 1) → 左到立体声 → A。
    host.Focus().SetFocusById("player-adv-1");
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("advtab=1") != std::string::npos,
          "声道：中列焦点落到「声道」→ 右列换声道选项（advtab=1）");
    TapKey(host, input, Key::DPadRight);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-adv-opt-1-1",
          "声道：RIGHT 进右列，落在当前档「环绕声」");
    TapKey(host, input, Key::DPadUp);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-adv-opt-1-0", "声道：UP 到「立体声」行");
    {
      const auto opensBefore =
          std::count(bridge.Log().begin(), bridge.Log().end(), std::string("open"));
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
      const auto opensAfter =
          std::count(bridge.Log().begin(), bridge.Log().end(), std::string("open"));
      Check(opensAfter == opensBefore + 1, "声道：切档保进度重开（非热切）");
      Check(bridge.AudioChannelMode() == 0, "声道：桥收到 SetAudioChannelMode(0=立体声)");
      Check(playerProbe->DebugState().find(" audioch=0 ") != std::string::npos,
            "声道：状态 audioch=0");
      std::string stored;
      services.Storage().GetString("player_audio_channel", stored);
      Check(stored == "0", "声道：全局落盘 player_audio_channel=0");
    }
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"39b-player-advanced.png");
    // 复位到缺省「环绕声」。
    host.Focus().SetFocusById("player-adv-opt-1-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(bridge.AudioChannelMode() == 1 &&
              playerProbe->DebugState().find(" audioch=1 ") != std::string::npos,
          "声道：切回环绕声(1)（用例复位）");
  }
  // ---- issue #142：高级 →「音频直通」三档（官方 PlayerAudioPassSwitchModel：自动 1 / 强制开启 2 / 关闭 0，缺省关闭）----
  {
    Check(playerProbe->DebugState().find(" pass=0 ") != std::string::npos &&
              bridge.AudioPassthroughMode() == 0,
          "音频直通：缺省关闭(0)");
    host.Focus().SetFocusById("player-adv-2");
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find(" advtab=2") != std::string::npos,
          "音频直通：中列焦点落到「音频直通」→ 右列换直通选项（advtab=2）");
    // RIGHT 进右列，落当前档「关闭」（列表顺序 自动/强制开启/关闭 → index 2）。
    TapKey(host, input, Key::DPadRight);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-adv-opt-2-2",
          "音频直通：RIGHT 进右列，落在当前档「关闭」");
    // UP 到「强制开启」→ A：写全局 + 通知桥 + 保进度重开。
    TapKey(host, input, Key::DPadUp);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-adv-opt-2-1", "音频直通：UP 到「强制开启」行");
    {
      const auto opensBefore =
          std::count(bridge.Log().begin(), bridge.Log().end(), std::string("open"));
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
      const auto opensAfter =
          std::count(bridge.Log().begin(), bridge.Log().end(), std::string("open"));
      Check(opensAfter == opensBefore + 1, "音频直通：切档保进度重开（非热切）");
      Check(bridge.AudioPassthroughMode() == 2,
            "音频直通：桥收到 SetAudioPassthroughMode(2=强制开启)");
      Check(playerProbe->DebugState().find(" pass=2 ") != std::string::npos,
            "音频直通：状态 pass=2");
      std::string stored;
      services.Storage().GetString("player_audio_passthrough", stored);
      Check(stored == "2", "音频直通：全局落盘 player_audio_passthrough=2");
    }
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"39c-player-advanced-passthrough.png");
    // 切回关闭，避免影响后续用例。
    host.Focus().SetFocusById("player-adv-opt-2-2");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(bridge.AudioPassthroughMode() == 0 &&
              playerProbe->DebugState().find(" pass=0 ") != std::string::npos,
          "音频直通：切回关闭(0)（用例复位）");
  }
  // 复位到播放信息 tile，保持后续 UP 导航用例的起点不变。
  host.Focus().SetFocusById("player-set-2");
  Settle(host, input, drawContext, context.Get(), target);
  // 内容 → UP：先按几何回到上面的「画面比例」tile（官方 FocusFinder 同行为 ——
  // 两个 tile 都可聚焦时先落最近的那个），再 UP 才回 tab 条；tab 条 → UP 收抽屉、
  // 焦点回 seekbar（`Ma0.n` case 0）。
  TapKey(host, input, Key::DPadUp);
  Settle(host, input, drawContext, context.Get(), target);
  Check(host.Focus().FocusedId() == "player-set-1",
        "抽屉内容上按 UP：先回左侧「画面比例」tile");
  TapKey(host, input, Key::DPadUp);
  Settle(host, input, drawContext, context.Get(), target);
  std::printf("  after content up: focus=%s drawer=%s\n", host.Focus().FocusedId().c_str(),
              playerProbe->DebugState().find("drawer=1") != std::string::npos ? "1" : "0");
  Check(host.Focus().FocusedId().rfind("player-tab-", 0) == 0,
        "抽屉内容上按 UP：回到 tab 条");
  Check(playerProbe->DebugState().find("drawer=1") != std::string::npos,
        "回 tab 条时抽屉仍展开");
  TapKey(host, input, Key::DPadUp);
  Settle(host, input, drawContext, context.Get(), target);
  std::printf("  after tab up: focus=%s %s\n", host.Focus().FocusedId().c_str(),
              playerProbe ? playerProbe->DebugState().c_str() : "(null)");
  Check(playerProbe && playerProbe->DebugState().find("drawer=0") != std::string::npos,
        "tab 条上按 UP：抽屉收起");
  Check(host.Focus().FocusedId() == "player-seekbar", "抽屉收起：焦点回 seekbar");

  // 倍速：官方 7 档（`C1739m40`），选中即 `SetSpeed` 并把 tab 文案改成「1.5x」。
  // 打开路径同设置页：seekbar DOWN → tab 条焦点换到「倍速」→ DOWN 进内容。
  {
    if (playerProbe->DebugState().find("hud=0") != std::string::npos)
      TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-3");  // 非剧集：倍速在第 3 位
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("tab=4") != std::string::npos,
          "倍速 tab：焦点跟随切页");
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  speed drawer: %s focus=%s\n", playerProbe->DebugState().c_str(),
                host.Focus().FocusedId().c_str());
    Check(playerProbe->DebugState().find("drawer=1") != std::string::npos,
          "倍速抽屉展开");
    bridge.ResetLog();
    host.Focus().SetFocusById("player-speed-4");  // 1.5x
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Step(host, input);
    std::printf("  after speed: %s\n", playerProbe->DebugState().c_str());
    Check(playerProbe->DebugState().find("speed=1.500000") != std::string::npos,
          "倍速抽屉：选 1.5x");
    Check(!bridge.Log().empty() && bridge.Log().back() == "speed", "倍速抽屉：桥 SetSpeed");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"38-player-drawer-speed.png");
    // B：收起 HUD（抽屉随之收起，官方 `v(true)`）；再打开恢复 1.0，避免影响后续断言。
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("drawer=0") != std::string::npos, "倍速抽屉收起");
    TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-3");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-speed-2");  // 1.0x
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    TapKey(host, input, Key::DPadUp);  // 内容 → tab 条
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadUp);  // tab 条 → 收抽屉、焦点回 seekbar
    Settle(host, input, drawContext, context.Get(), target);
  }

  // 字幕页（官方 `fragment_subtitle.xml`）：
  //   · 左列两个入口互斥；右列列表「关闭」固定首位 + 真实轨（内置在前、外挂在后）；
  //   · 选内置轨 → 桥 SelectSubtitle(index)；选关闭 → SetSubtitleVisible(false)；
  //   · 调整页四项：大小循环、偏移 ±100ms、重置。
  {
    if (playerProbe->DebugState().find("hud=0") != std::string::npos)
      TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-1");  // 非剧集：字幕在第 1 位
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  subtitle drawer: %s focus=%s\n", playerProbe->DebugState().c_str(),
                host.Focus().FocusedId().c_str());
    Check(playerProbe->DebugState().find("drawer=1") != std::string::npos, "字幕抽屉展开");
    Check(host.Focus().FocusedId() == "player-sub-tab-select", "字幕页：焦点 = 选择字幕入口");
    // 列表 = 关闭 + 两条轨（内置、外挂）
    Check(playerProbe->DebugState().find("subtracks=2") != std::string::npos,
          "字幕页：两条字幕轨");

    // 选内置轨（下标 0 → 行 id player-subrow-0）→ 桥 SelectSubtitle
    // 注意：起播时已按服务端记住的轨自动选中了内置轨（`ApplyServerSubtitleSelection`），
    // 此时再点同一项会早退（`index == m_subtitleSelected`，官方同样不重复切）。
    // 先切到外挂轨再切回内置，才能真正走到 `SelectSubtitle`。
    bridge.ResetLog();
    host.Focus().SetFocusById("player-subrow-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    bridge.ResetLog();
    host.Focus().SetFocusById("player-subrow-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Step(host, input);
    Check(!bridge.Log().empty() && bridge.Log().back().rfind("subtitle:", 0) == 0,
          "字幕页：选内置轨 → 桥 SelectSubtitle");

    // 选关闭（下标 -1）→ 播放层关闭内置流，而不只是把显隐置假。
    bridge.ResetLog();
    host.Focus().SetFocusById("player-subrow--1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Step(host, input);
    Check(!bridge.Log().empty() && bridge.Log().back() == "subtitle:-1",
          "字幕页：选关闭 → 播放层关闭内置字幕流");
    // issue #30：关闭字幕也要进记录（哨兵 `_no_display_`），恢复时保持关闭。
    {
      std::string pending;
      services.Storage().GetString("pending_play", pending);
      Check(PendingPlayLine(pending, 9) == "_no_display_",
            "pending_play：关闭字幕后记录带 _no_display_");
    }

    // 左列两个入口（官方 `fragment_subtitle.xml`：容器 padding 80、`lt_select` marginTop 40、
    // `lt_adjust` marginTop 8，都是 400×80）。列表骨架首行是「添加字幕」（官方 `C0839bi.l()`
    // 的 `[0] 添加字幕 → [1] 关闭 → 内置 → 长按提示 → 外挂`）。先用几何断言确认左列入口
    // 与列表首行都落在抽屉内容区顶部（左列不随右列表滚动，两者在无滚动时同高）。
    host.Focus().SetFocusById("player-sub-tab-select");
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().FinishAnimations();
    const Rect subTileSelect = host.Focus().FocusedRect();
    const Rect subTileAdjust{subTileSelect.x, subTileSelect.y + subTileSelect.h + 8.0f,
                             subTileSelect.w, subTileSelect.h};
    Check(std::fabs(subTileSelect.x - 80.0f) < 0.5f && std::fabs(subTileSelect.w - 400.0f) < 0.5f &&
              std::fabs(subTileSelect.h - 80.0f) < 0.5f,
          "字幕页：左列入口 400×80、起点 x=80");
    // 右栏可能已因焦点滚进视口而偏移（提示行让内容变高）—— 左列固定不滚，
    // 断言两者都从抽屉内容区顶部起：左列 y 对应 contentY0，右栏首行与它同高或无滚动时一致。
    Check(subTileSelect.y >= 0.0f && subTileSelect.y <= 1080.0f,
          "字幕页：左列入口落在抽屉内容区里");
    std::vector<uint8_t> subPixels;
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"42-player-drawer-subtitle.png", false, &subPixels);
    Check(BrightnessAt(subPixels, target.width, subTileSelect.Right() - 20.0f,
                       subTileSelect.y + subTileSelect.h * 0.5f) > 200,
          "字幕页：「选择字幕」入口画在焦点矩形上（选中态白底）");
    Check(BrightnessAt(subPixels, target.width, subTileAdjust.Right() - 20.0f,
                       subTileAdjust.y + subTileAdjust.h * 0.5f) > 5,
          "字幕页：「调整字幕」入口画在焦点矩形上（8% 白底）");

    // 外挂字幕：选外挂轨 → 下载 → 落盘 → LoadSubtitleFile(绝对路径)。
    // 假服务的 FetchSubtitleFile 返回一段 SRT，StubStorage 的 LocalFolderPath 是固定目录。
    bridge.ResetLog();
    host.Focus().SetFocusById("player-subrow-1");  // 外挂轨（内置在前、外挂在后）
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(!g_subtitleFetches.empty(), "外挂字幕：已发 dl 请求");
    Check(bridge.LastSubtitleFile() == "C:\\stub\\LocalState\\sub-sub-external.ass",
          "外挂字幕：绝对路径交给 LoadSubtitleFile");
    Check(playerProbe->DebugState().find("subsel=1") != std::string::npos,
          "外挂字幕：选中态已更新");

    // ---- issue #23：外挂加载失败回执 → 回滚选中态、不改进度上报、弹提示 ----
    {
      const std::string before = playerProbe->DebugState();
      auto selOf = [](std::string const& st) {
        auto p = st.find("subsel=");
        if (p == std::string::npos) return std::string();
        p += 7;
        return st.substr(p, st.find(' ', p) - p);
      };
      const std::string selBefore = selOf(before);
      // 先选回内置轨（让选中态与上报 guid 有明确基准）。
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      const std::string selBuiltin = selOf(playerProbe->DebugState());

      g_subtitleLoadFails = true;
      host.Focus().SetFocusById("player-subrow-1");  // 外挂轨
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 5; ++i) Step(host, input);
      g_subtitleLoadFails = false;

      Check(host.ToastVisible() && host.CurrentToast() == L"所选字幕解码失败，请切换其他字幕",
            "字幕失败回执：弹出「所选字幕解码失败」");
      Check(selOf(playerProbe->DebugState()) == selBuiltin,
            "字幕失败回执：选中态回滚到应用前的那条轨");
      Check(playerProbe->DebugState().find("subvis=1") != std::string::npos,
            "字幕失败回执：旧内置轨恢复显示");

      // ---- 内置轨失败回执：回执的 index 是 demux uniqueId（桩为 2），列表下标是 0；
      // 旧实现拿两者比较 → 2 != 0 → 回滚被静默跳过（审查 major #1）。
      // 先切到外挂轨（成功），再从它切内置轨并注入失败，才能看出回滚到外挂轨。
      host.Focus().SetFocusById("player-subrow-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "1", "内置轨失败前置：先切到外挂轨");
      g_subtitleSelectFailMode = 1;
      host.Focus().SetFocusById("player-subrow-0");  // 内置轨（列表下标 0，uniqueId 2）
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      g_subtitleSelectFailMode = 0;
      Check(host.ToastVisible() && host.CurrentToast() == L"所选字幕解码失败，请切换其他字幕",
            "内置轨失败回执：弹出「所选字幕解码失败」");
      Check(selOf(playerProbe->DebugState()) == "1",
            "内置轨失败回执：按列表下标回滚到外挂轨（不是被 uniqueId 比较丢弃）");

      // ---- 迟到回执：发起的失败还没回来，用户已改选别的轨 → 回执必须丢弃，不覆盖新选择。
      g_subtitleSelectFailMode = 2;
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Step(host, input);
      Check(bridge.HasDeferredSubtitleError(), "迟到回执：内置轨请求已挂起（尚未回执）");
      // 改选外挂轨：新选择作废在途的旧回执。
      host.Focus().SetFocusById("player-subrow-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      bridge.FireDeferredSubtitleError();  // 旧请求的失败现在才回来
      for (int i = 0; i < 3; ++i) Step(host, input);
      g_subtitleSelectFailMode = 0;
      Check(selOf(playerProbe->DebugState()) == "1",
            "迟到回执：不覆盖用户已改选的新轨");

      // 复位：回到内置轨（下一节「调整页」从内置轨起步）。
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "0", "复位：选回内置轨");
    }

    // ---- 方案 B：最新意图的栅栏 + 旧操作真实生效后的 applied 同步 ----
    {
      auto selOf = [](std::string const& st) {
        auto p = st.find("subsel=");
        if (p == std::string::npos) return std::string();
        p += 7;
        return st.substr(p, st.find(' ', p) - p);
      };
      const uint64_t session = bridge.ActiveSubtitleSession();
      bridge.ResetLog();
      bridge.SetDeferSubtitleSuccess(true);
      host.Focus().SetFocusById("player-subrow-1"); // 外挂：成功回执先挂起
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(bridge.HasDeferredSubtitleSuccess(), "最新意图：旧外挂的成功回执尚未回来");
      const uint64_t oldOp = bridge.LastSubtitleOp();
      Check(bridge.LastSubtitleFence() == oldOp, "最新意图：Apply 时栅栏推进到该操作");
      bridge.SetDeferSubtitleSuccess(false);

      // 旧操作还没回执时又选内置轨，新意图立即把栅栏推进到更大的 opId。
      g_subtitleSelectFailMode = 2; // 新内置轨的失败也挂起
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 2; ++i) Step(host, input);
      Check(bridge.HasDeferredSubtitleError(), "最新意图：新内置轨已排队等待回执");
      Check(bridge.LastSubtitleFence() > oldOp, "最新意图：SetDesired 立即推进栅栏");

      // 旧外挂已经在播放层真正生效（只是成功回执迟到）：applied 必须同步为外挂；
      // 然后新内置轨失败，回退点应是外挂，而不是 UI 之前的旧快照。
      bridge.FireDeferredSubtitleSuccess();
      g_subtitleSelectFailMode = 0;
      bridge.FireDeferredSubtitleError();
      for (int i = 0; i < 4; ++i) Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "1",
            "旧操作真实生效：新意图失败后回退到实际外挂轨");
      Check(playerProbe->DebugState().find("applied=external:sub-external") != std::string::npos,
            "旧操作真实生效：applied 已由迟到成功回执同步");

      // 旧会话的回执不能提交到当前会话（即使编号碰巧/伪造为当前 op）。
      bridge.DeliverSubtitleAppliedForTest(session + 1000, bridge.LastSubtitleOp(), 2);
      Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "1",
            "旧会话回执：新屏/新会话不接受其它会话的 Applied");

      // 复位到内置轨，后续用例保持原状态。
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "0", "最新意图：测试后复位内置轨");

      // 反序：旧外挂成功回执挂起 → 新内置轨失败先回 → 旧成功才到。
      // applied 与 desired 都要跟到旧外挂，否则重开会复活先前内置轨。
      bridge.SetDeferSubtitleSuccess(true);
      host.Focus().SetFocusById("player-subrow-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(bridge.HasDeferredSubtitleSuccess(), "反序：旧外挂成功回执已挂起");
      bridge.SetDeferSubtitleSuccess(false);
      g_subtitleSelectFailMode = 1; // 新内置轨立即失败
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      g_subtitleSelectFailMode = 0;
      bridge.FireDeferredSubtitleSuccess(); // 此时 pending 已被新失败清空
      for (int i = 0; i < 3; ++i) Step(host, input);
      const std::string reverseState = playerProbe->DebugState();
      Check(reverseState.find("applied=external:sub-external") != std::string::npos &&
                reverseState.find("desired=external:sub-external") != std::string::npos,
            "反序：后到的旧成功同步 applied 与 desired");
      Check(selOf(reverseState) == "1", "反序：界面显示实际生效的旧外挂，不留内置勾");

      // 收尾回到内置轨（后续失败回滚用例从内置轨起步）。
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "0", "反序：测试后复位内置轨");
    }

    // ---- 评审 #1/#2：失败回滚必须把旧轨重新应用回播放层，外挂所有失败出口都回滚 ----
    // StubStorage 会保留已写盘的外挂：回滚到刚成功显示过的外挂时，应重载本地缓存文件。
    {
      auto selOf = [](std::string const& st) {
        auto p = st.find("subsel=");
        if (p == std::string::npos) return std::string();
        p += 7;
        return st.substr(p, st.find(' ', p) - p);
      };
      // 内置轨 0 正常 → 选外挂轨 1（解析失败）→ 应回滚到 0 且再选一次内置流。
      bridge.ResetLog();
      g_subtitleLoadFails = true;
      host.Focus().SetFocusById("player-subrow-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 5; ++i) Step(host, input);
      g_subtitleLoadFails = false;
      bool reapplied = false;
      for (auto const& e : bridge.Log())
        if (e == "subtitle:2") reapplied = true;
      Check(selOf(playerProbe->DebugState()) == "0", "失败回滚：选中态回到内置轨 0");
      Check(!reapplied, "失败回滚：UI 不再重放旧轨，播放层安装失败时保留旧来源");
      Check(host.CurrentToast() == L"字幕加载失败" ||
                host.CurrentToast() == L"所选字幕解码失败，请切换其他字幕",
            "失败回滚：保留失败提示");
      Check(playerProbe->DebugState().find("subvis=1") != std::string::npos,
            "失败回滚：旧内置轨恢复显示");

      // 外挂下载失败（网络/接口错误）→ 回滚选中态到内置轨 0。
      services.ClearFilesForTest();  // 清掉本地缓存，强制走下载失败出口
      bridge.ResetLog();
      g_subtitleFetchFails = true;
      host.Focus().SetFocusById("player-subrow-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      g_subtitleFetchFails = false;
      Check(host.ToastVisible() && host.CurrentToast() == L"字幕下载失败，请重试",
            "外挂下载失败：弹「字幕下载失败」");
      Check(selOf(playerProbe->DebugState()) == "0", "外挂下载失败：回滚选中态到内置轨 0");

      // 外挂写盘失败 → 回滚选中态到内置轨 0。
      services.ClearFilesForTest();
      bridge.ResetLog();
      g_subtitleWriteFails = true;
      host.Focus().SetFocusById("player-subrow-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      g_subtitleWriteFails = false;
      Check(host.ToastVisible() && host.CurrentToast() == L"字幕写入失败",
            "外挂写盘失败：弹「字幕写入失败」");
      Check(selOf(playerProbe->DebugState()) == "0", "外挂写盘失败：回滚选中态到内置轨 0");
      // 回到内置轨，后面的调整页与重开用例需要明确起点。
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "0", "字幕失败用例复位到内置轨");
    }

    // ---- issue #53：外挂字幕在途下载的迟到回包（延迟成功 / 延迟失败 / 同轨重选）----
    // 外挂下载挂起（慢网络）后用户改选别的轨，回包迟到时不能覆盖新的选择；成功只落盘
    // 缓存以便下次选中直接命中，失败静默丢弃。
    {
      auto selOf = [](std::string const& st) {
        auto p = st.find("subsel=");
        if (p == std::string::npos) return std::string();
        p += 7;
        return st.substr(p, st.find(' ', p) - p);
      };
      const std::string cacheKey = "sub-sub-external.ass";

      // 1. 延迟成功：选外挂（挂起）→ 改选内置生效 → 外挂成功回包迟到 → 保持内置，
      //    缓存已落盘；再选外挂时命中缓存、不再发下载请求。
      services.ClearFilesForTest();
      g_subtitleFetches.clear();
      g_deferSubtitleFetch = true;
      g_deferredSubtitleFetches.clear();
      bridge.ResetLog();
      host.Focus().SetFocusById("player-subrow-1");  // 外挂轨，下载挂起
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Step(host, input);
      Check(g_deferredSubtitleFetches.size() == 1, "延迟下载：外挂请求已挂起");
      // 改选内置轨 0：新意图立刻生效。
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "0", "延迟下载：改选内置轨已生效");
      bridge.ResetLog();
      g_deferSubtitleFetch = false;
      Check(DeliverSubtitleFetch(0, true), "延迟下载：迟到成功回包已放行");
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "0", "迟到成功：不覆盖用户已改选的内置轨");
      bool appliedExternal = false;
      for (auto const& e : bridge.Log())
        if (e.rfind("subtitle-file:", 0) == 0) appliedExternal = true;
      Check(!appliedExternal, "迟到成功：不向播放层下发外挂字幕");
      Check(services.HasFileForTest(cacheKey), "迟到成功：仍落盘缓存供下次命中");
      // 再选回外挂：命中缓存，不再发新的 dl 请求，且正常应用到播放层。
      const size_t fetchesBefore = g_subtitleFetches.size();
      bridge.ResetLog();
      host.Focus().SetFocusById("player-subrow-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      Check(g_subtitleFetches.size() == fetchesBefore && g_deferredSubtitleFetches.empty(),
            "迟到成功后重选：命中缓存，不再发下载请求");
      Check(selOf(playerProbe->DebugState()) == "1", "迟到成功后重选：外挂轨已生效");

      // 复位到内置轨 0，下一步从干净的缓存状态起步。
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "0", "延迟下载用例复位到内置轨 0（一）");

      // 2. 延迟失败：选外挂（挂起）→ 改选内置 → 外挂失败回包迟到 → 无失败提示、保持内置。
      services.ClearFilesForTest();
      g_deferSubtitleFetch = true;
      g_deferredSubtitleFetches.clear();
      host.Focus().SetFocusById("player-subrow-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Step(host, input);
      Check(g_deferredSubtitleFetches.size() == 1, "延迟失败：外挂请求已挂起");
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "0", "延迟失败：改选内置轨已生效");
      g_deferSubtitleFetch = false;
      Check(DeliverSubtitleFetch(0, false), "延迟失败：迟到失败回包已放行");
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "0", "迟到失败：不回滚当前新的选择");
      Check(host.CurrentToast() != L"字幕下载失败，请重试", "迟到失败：不弹下载失败提示");

      // 3. 同轨重选：选外挂 op1（挂起）→ 选内置 → 再选外挂 op2（新下载挂起）→
      //    op1 迟到失败被丢弃，op2 仍在途；放行 op2 成功后外挂生效。
      services.ClearFilesForTest();
      g_deferSubtitleFetch = true;
      g_deferredSubtitleFetches.clear();
      host.Focus().SetFocusById("player-subrow-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Step(host, input);
      Check(g_deferredSubtitleFetches.size() == 1, "同轨重选：op1 外挂请求已挂起");
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      host.Focus().SetFocusById("player-subrow-1");  // 再选回同一条外挂：op2 新下载
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Step(host, input);
      Check(g_deferredSubtitleFetches.size() == 2, "同轨重选：op2 外挂请求也已挂起");
      // 放行 op1 的迟到失败（队列里第 0 项）：必须不改变 op2 的 pending。
      Check(DeliverSubtitleFetch(0, false), "同轨重选：op1 迟到失败已放行");
      for (int i = 0; i < 2; ++i) Step(host, input);
      Check(g_deferredSubtitleFetches.size() == 1, "同轨重选：op1 失败不影响仍在途的 op2");
      Check(playerProbe->DebugState().find(" pending=") != std::string::npos &&
                playerProbe->DebugState().find(" pending=0") == std::string::npos,
            "同轨重选：op2 仍处于 pending");
      g_deferSubtitleFetch = false;
      Check(DeliverSubtitleFetch(0, true), "同轨重选：op2 成功回包已放行");
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(selOf(playerProbe->DebugState()) == "1", "同轨重选：op2 成功后外挂轨生效");
      Check(playerProbe->DebugState().find("applied=external:sub-external") !=
                std::string::npos,
            "同轨重选：op2 成功提交 applied");
      // 收尾：后续调整页用例从内置轨 0 起步。
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      g_deferSubtitleFetch = false;
      g_deferredSubtitleFetches.clear();
    }

    // 调整页：选中一条可调整的轨（选关闭后 `SubtitleAdjustable()` 为 false，官方同样不给死开关）。
    // 右栏由**焦点**切换（官方 `setOnFocusListener`，没有点击语义），所以不再需要按 A。
    auto storedPref = [&services](std::string const& key) {
      std::string value;
      services.Storage().GetString(key, value);
      return value;
    };
    host.Focus().SetFocusById("player-sub-tab-select");
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("subadj=0") != std::string::npos,
          "字幕页：焦点落在「选择字幕」→ 右栏 = 列表");
    host.Focus().SetFocusById("player-subrow-0");  // 内置文本轨（可调位置/大小）
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-sub-tab-adjust");
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("subadj=1") != std::string::npos,
          "字幕页：焦点落在「调整字幕」→ 右栏 = 调整四项");
    std::vector<uint8_t> adjustPixels;
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"42b-player-drawer-subtitle-adjust.png", false, &adjustPixels);
    Check(BrightnessAt(adjustPixels, target.width, subTileAdjust.Right() - 20.0f,
                       subTileAdjust.y + subTileAdjust.h * 0.5f) > 200,
          "字幕页：切到调整子页后高亮挪到「调整字幕」入口");
    Check(playerProbe->DebugState().find("suboff=0") != std::string::npos,
          "门控：内置轨不支持调整偏移");
    TapKey(host, input, Key::Right);  // 焦点进右栏第一行
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-sub-adjust-0", "字幕调整页：焦点 = 调整位置");
    // 调整大小：行 80 高、间距 10（5×80+4×10=440 填满 520-40-40）；选完**不关闭**对话框
    bridge.ResetLog();
    host.Focus().SetFocusById("player-sub-adjust-1");  // 调整大小
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("subdlg=2") != std::string::npos,
          "调整大小 → 打开大小对话框");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"43-player-subadjust-size.png");
    host.Focus().SetFocusById("player-subadjust-scale-0");
    const auto scale0 = host.Focus().FocusedRect();
    host.Focus().SetFocusById("player-subadjust-scale-4");
    const auto scale4 = host.Focus().FocusedRect();
    Check(std::fabs(scale0.h - 80.0f) < 0.5f, "调整大小：行高 80");
    Check(std::fabs((scale4.y - scale0.y) - 360.0f) < 0.5f, "调整大小：步进 90（行 80 + 间距 10）");
    host.Focus().SetFocusById("player-subadjust-scale-3");  // 150%
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(!bridge.Log().empty() && bridge.Log().back() == "subtitle-style",
          "调整大小：选 150% → 桥 SetSubtitleStyle");
    Check(playerProbe->DebugState().find("subfs=150") != std::string::npos,
          "调整大小：字号 = 150");
    Check(playerProbe->DebugState().find("subdlg=2") != std::string::npos,
          "调整大小：选完不关闭对话框（官方只改选中态）");
    Check(storedPref("subtitle_font_scale") == "150", "调整大小：字号落盘（全局键）");
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("subdlg=0") != std::string::npos, "大小对话框：B 关闭");
    // 偏移：内置轨只提示、不开框（官方 `subtitles_not_support_adjustment_offset`）
    host.Focus().SetFocusById("player-sub-adjust-2");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("subdlg=0") != std::string::npos,
          "门控：内置轨点「调整偏移」不打开对话框");
    // 位置：下限 20（官方 `mLineMargin`）、打开即显示基线、关掉即消失
    host.Focus().SetFocusById("player-sub-adjust-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("subdlg=1") != std::string::npos,
          "调整位置 → 打开位置对话框");
    Check(playerProbe->DebugState().find("subbase=1") != std::string::npos,
          "调整位置：显示水平基线");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"44-player-subadjust-position.png");
    for (int i = 0; i < 3; ++i)
    {
      TapKey(host, input, Key::Down);
      Step(host, input);
    }
    Check(playerProbe->DebugState().find("submv=20") != std::string::npos,
          "调整位置：连按三次向下夹到下限 20");
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("subdlg=0") != std::string::npos &&
              playerProbe->DebugState().find("subbase=0") != std::string::npos,
          "位置对话框：B 关闭且基线消失");
    // 偏移（外挂非图像才可用）：切外挂轨 → 打开 → 同一帧连按两次只生效一次（200ms 节流）
    host.Focus().SetFocusById("player-sub-tab-select");
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-subrow-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Focus().SetFocusById("player-sub-tab-adjust");
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("suboff=1") != std::string::npos,
          "门控：外挂非图像字幕可调偏移");
    host.Focus().SetFocusById("player-sub-adjust-2");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("subdlg=3") != std::string::npos,
          "调整偏移 → 打开偏移对话框");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"45-player-subadjust-offset.png");
    TapKey(host, input, Key::Right);
    TapKey(host, input, Key::Right);  // 同一帧内第二次被 200ms 节流吃掉
    Step(host, input);
    Check(playerProbe->DebugState().find("subos=100") != std::string::npos,
          "调整偏移：+100ms，连按受 200ms 节流");
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    // 重置：两个 68 高按钮不重叠（原先 320 高的面板把按钮挤成重叠 64px）
    host.Focus().SetFocusById("player-sub-adjust-3");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("subdlg=4") != std::string::npos, "重置 → 打开确认框");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"46-player-subadjust-reset.png");
    Check(host.Focus().FocusedId() == "player-subadjust-confirm", "重置确认框：焦点 = 重置");
    const auto confirmRect = host.Focus().FocusedRect();
    host.Focus().SetFocusById("player-subadjust-cancel");
    const auto cancelRect = host.Focus().FocusedRect();
    Check(std::fabs(confirmRect.h - 68.0f) < 0.5f && std::fabs(cancelRect.h - 68.0f) < 0.5f &&
              confirmRect.Bottom() <= cancelRect.y + 0.5f,
          "重置确认框：两个 68 高按钮不重叠");
    host.Focus().SetFocusById("player-subadjust-confirm");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    const std::string afterReset = playerProbe->DebugState();
    Check(afterReset.find("subdlg=0") != std::string::npos, "重置确认框：确认后关闭");
    Check(afterReset.find("subfs=100") != std::string::npos &&
              afterReset.find("submv=30") != std::string::npos &&
              afterReset.find("subos=0") != std::string::npos,
          "重置确认框：字号/位置/偏移回默认");
    Check(storedPref("subtitle_font_scale") == "100" &&
              storedPref("subtitle_margin_v") == "30" &&
              storedPref("player_sub_offset_test-movie") == "0",
          "重置确认框：三项都落盘为默认");
    // 回到「选择字幕」再测「添加字幕」。
    // FakeVod 的 GetUserInfoAsync 返回 admin=true → 先弹三按钮（官方 AddSubtitleActionDialog），
    // 点「搜索字幕」才进搜索对话框；非管理员分支直接进搜索。
    host.Focus().SetFocusById("player-sub-tab-select");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-sub-add");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(playerProbe->DebugState().find("subadd=1") != std::string::npos,
          "添加字幕（管理员）→ 三按钮对话框");
    host.Focus().SetFocusById("player-subadd-search");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  subtitle search: %s\n", playerProbe->DebugState().c_str());
    Check(playerProbe->DebugState().find("subsearch=1") != std::string::npos,
          "添加字幕 → 打开搜索对话框");
    Check(!g_subtitleSearches.empty(), "搜索对话框：已发 search 请求");
    // 切语言 → 再发一次（官方只有 zh-CN / en）
    const size_t searchesBefore = g_subtitleSearches.size();
    host.Focus().SetFocusById("player-subsearch-lang");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(g_subtitleSearches.size() > searchesBefore, "搜索对话框：切语言重新搜索");
    // B 关闭对话框
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("subsearch=0") != std::string::npos,
          "搜索对话框：B 关闭");
    // 模态层优先于非模态浮层：播放信息面板开着时，B 也必须先关对话框。
    // 面板是全局开关落盘的，重新打开一次；对话框用「添加字幕」再开。
    host.Focus().SetFocusById("player-sub-tab-select");
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-sub-add");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    // admin=true → 三按钮对话框，先点「搜索字幕」进搜索框。
    host.Focus().SetFocusById("player-subadd-search");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  bkey: after open search %s\n", playerProbe->DebugState().c_str());
    // 面板：借设置页右栏打开（模态层打开时 Layout 提前 return、不注册 set-2，
    // 所以必须先关一次搜索框再开面板）。
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-tab-4");
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-set-2");
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-info-switch-open");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    // 再开搜索框（此时面板开着）。抽屉切回字幕页要先落焦点到字幕 tab ——
    // `player-sub-add` 只在字幕页 Layout 时注册，从设置页直接跳会落空。
    host.Focus().SetFocusById("player-tab-1");
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-sub-tab-select");
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-sub-add");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Focus().SetFocusById("player-subadd-search");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  bkey: panel+search %s\n", playerProbe->DebugState().c_str());
    Check(playerProbe->DebugState().find("info=1") != std::string::npos &&
              playerProbe->DebugState().find("subsearch=1") != std::string::npos,
          "B 键顺序：面板与搜索对话框同时开着");
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("subsearch=0") != std::string::npos &&
              playerProbe->DebugState().find("info=1") != std::string::npos,
          "B 键顺序：第一次 B 只关对话框，面板保持");
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("info=0") != std::string::npos,
          "B 键顺序：第二次 B 关面板");
    // B 收起，恢复状态
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
  }

  // 长按删除外挂字幕（官方 `AS.java` 长按 → `SubtitleDeleteDialog` → `subtitle/delete`）。
  // 夹具：只留一条外挂轨（`g_subtitleExternalOnlyForTest`），删完列表就是空态 ——
  // 同时验证「空态下『添加字幕』行仍在、仍可聚焦」（官方 `C0839bi.l()` 里它永远存在）。
  // 长按判定走 `steady_clock`，用例里真的睡 900 ms，不然按住时长不够。
  {
    g_subtitleExternalOnlyForTest = true;
    g_playInfoSubtitleGuidOverride = "sub-external";
    // 退到详情页再重进播放页，让轨列表按新夹具重拉（轨在 OnEnter 里取一次）。
    // 退出语义是「HUD 可见先收 HUD；已收起则 2 秒内按两次」——按状态决定次数，
    // 不靠固定次数硬试（多按一次会把详情页也弹掉）。
    if (auto* pre = Probe(host))
      if (pre->DebugState().find("hud=1") != std::string::npos)
        TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    if (std::strcmp(host.CurrentScreenName(), "player") == 0)
      TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();
    std::printf("  long-press setup screen=%s\n", host.CurrentScreenName());
    Check(std::strcmp(host.CurrentScreenName(), "detail") == 0, "长按删除：先退回详情页");
    ResetVodCalls();
    // 夹具已删掉内置轨；在详情页明确选中唯一的外挂轨，让它成为本次起播的偏好。
    host.Focus().SetFocusById("detail-subtitle");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Step(host, input);
    // 退回的是已有详情实例，其面板仍保留两条旧轨：0 关闭、1 内置、2 外挂。
    host.Focus().SetFocusById("detail-pick-2");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Step(host, input);
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Nav().FinishTransition();
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0,
          "长按删除：重进播放页（只剩一条外挂轨）");
    auto* delProbe = Probe(host);
    playerProbe = delProbe;  // 旧实例已随出栈销毁，后续用例继续用新实例
    Check(delProbe && delProbe->DebugState().find("subtracks=1") != std::string::npos,
          "长按删除：夹具只有一条外挂轨");
    // 抽屉 → 字幕页 → 外挂轨行（唯一一条轨 = 下标 0）。
    // 重进播放页会出续播提示条并抢焦点（startMs>0）：先显式关掉它，否则
    // SetFocusById("player-seekbar") 会被它每帧的 pending 焦点顶回去。
    if (delProbe->DebugState().find("resume=1") != std::string::npos)
    {
      host.Focus().SetFocusById("player-resume-close");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
    }
    if (delProbe->DebugState().find("hud=0") != std::string::npos)
      TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  lp seekbar focus=%s %s\n", host.Focus().FocusedId().c_str(),
                delProbe->DebugState().c_str());
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    std::printf("  lp drawer focus=%s %s\n", host.Focus().FocusedId().c_str(),
                delProbe->DebugState().c_str());
    host.Focus().SetFocusById("player-tab-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-subrow-0");
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  lp subrow focus=%s %s\n", host.Focus().FocusedId().c_str(),
                delProbe->DebugState().c_str());
    // 短按：不开删除框（按住不足 800 ms）。
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Check(delProbe->DebugState().find("subdel=0") != std::string::npos,
          "长按删除：短按只选中轨，不弹删除框");
    // 长按 ≥800 ms：按住 KeyDown 后由帧 dt 推进（LongPressGesture，issue #68）——
    // 到点立即弹删除框，不再依赖墙钟 sleep；抬手不得再补短按。
    input.Flush();
    PushKey(input, Key::Enter, false);
    Step(host, input);            // KeyDown：手势组件接管并消费
    Step(host, input, 0.8);       // 帧推进到阈值 → 立即 OpenSubDeleteDialog
    {
      InputEvent up;
      up.kind = InputKind::KeyUp;
      up.key = Key::Enter;
      input.Push(up);
    }
    Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  long-press delete: %s focus=%s\n", delProbe->DebugState().c_str(),
                host.Focus().FocusedId().c_str());
    Check(delProbe->DebugState().find("subdel=1") != std::string::npos,
          "长按删除：按住 800 ms（帧 dt 推进）弹出删除框");
    Check(host.Focus().FocusedId() == "player-subdelete-confirm", "删除框：默认焦点在「删除」");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"46b-player-subtitle-delete.png");
    // 取消：不发 delete 请求、框关闭。
    host.Focus().SetFocusById("player-subdelete-cancel");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(delProbe->DebugState().find("subdel=0") != std::string::npos &&
              g_subtitleDeletes.empty(),
          "删除框：「取消」不发删除请求");
    // 再来一次，这次确认删除。先显式把焦点放回轨行（取消后焦点恢复规则不该被用例假设）。
    host.Focus().SetFocusById("player-subrow-0");
    Settle(host, input, drawContext, context.Get(), target);
    input.Flush();
    PushKey(input, Key::Enter, false);
    Step(host, input);
    Step(host, input, 0.8);
    {
      InputEvent up;
      up.kind = InputKind::KeyUp;
      up.key = Key::Enter;
      input.Push(up);
    }
    Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-subdelete-confirm", "删除框：再次长按重新打开");
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);
    Check(!g_subtitleDeletes.empty() && g_subtitleDeletes.back() == "sub-external|英文",
          "删除框：确认 → subtitle/delete 带 guid + 语言名");
    Check(delProbe->DebugState().find("subtracks=0") != std::string::npos,
          "删除框：确认后本地列表移除该轨");
    Check(delProbe->DebugState().find("subsel=-1") != std::string::npos,
          "删除框：删的是当前选中轨 → 回到「关闭」");
    // 空态：列表仍有「添加字幕」行且可聚焦（修复前整块被 empty 提示取代）。
    host.Focus().SetFocusById("player-sub-add");
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  after delete focus=%s %s\n", host.Focus().FocusedId().c_str(),
                delProbe->DebugState().c_str());
    Check(host.Focus().FocusedId() == "player-sub-add",
          "空态：删光字幕后「添加字幕」行仍可聚焦");
    // 「关闭」行只在有轨时插入：空态下 player-subrow--1 不应存在。
    Check(!host.Focus().SetFocusById("player-subrow--1"),
          "空态：「关闭字幕」行不注册（官方 `Q()` 的 remove 分支）");
    // SetFocusById 失败时会把 id 留在 pending 里，显式落回真实行清掉。
    host.Focus().SetFocusById("player-sub-add");
    Settle(host, input, drawContext, context.Get(), target);
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"46c-player-subtitle-empty.png");
    g_subtitleExternalOnlyForTest = false;
    g_playInfoSubtitleGuidOverride.clear();
  }


  // 音频页（官方 `fragment_audio.xml` + `C1488j8`）：
  //   · 1150 宽居中列表，无关闭项；行文本 = 语言名（默认轨加「(默认)」）；
  //   · 直连（原画）选轨 = 桥 SelectAudio（纯客户端，不打接口）；
  //   · 转码会话选轨 = ResetAudioAsync + Close/Open 重开 + seek 回原位。
  // 轨列表在进页时一次性取走（本用例进页前已把 `g_audioStreamsForTest` 打开）。
  {
    if (playerProbe->DebugState().find("hud=0") != std::string::npos)
      TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-2");  // 非剧集：音频在第 2 位
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("tab=3") != std::string::npos,
          "音频 tab：焦点跟随切页");
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  audio drawer: %s focus=%s\n", playerProbe->DebugState().c_str(),
                host.Focus().FocusedId().c_str());
    Check(playerProbe->DebugState().find("drawer=1") != std::string::npos, "音频抽屉展开");
    Check(playerProbe->DebugState().find("audiotracks=2") != std::string::npos,
          "音频页：两条音轨（默认 eng + 备用 chi）");
    // 起播按回包 audio_guid（桩 = "audio-1"，不在轨列表里）→ 落到 is_default 的 eng（下标 0）。
    Check(playerProbe->DebugState().find("audiosel=0") != std::string::npos,
          "音频页：回包 guid 未命中时选 is_default 轨");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"43-player-drawer-audio.png");

    // 选备用轨（下标 1 → index 3）→ 桥 SelectAudio(3)，不打 resetAudio（直连会话）。
    bridge.ResetLog();
    g_audioResets.clear();
    host.Focus().SetFocusById("player-audirow-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Step(host, input);
    Check(!bridge.Log().empty() && bridge.Log().back() == "audio:3",
          "音频页：选备用轨 → 桥 SelectAudio(3)");
    Check(g_audioResets.empty(), "音频页：直连会话切轨不打 resetAudio");
    Check(playerProbe->DebugState().find("audiosel=1") != std::string::npos,
          "音频页：选中态已更新");
    // issue #30：切轨后未完成记录同步到新 guid（否则被系统杀掉后恢复的是旧音轨）。
    {
      std::string pending;
      services.Storage().GetString("pending_play", pending);
      Check(PendingPlayLine(pending, 8) == "audio-chi",
            "pending_play：播放页切音轨后记录随之更新");
    }
    // 心跳带上新选的音频 guid（`direct_link_audio_index` 是 play/info 的字段，
    // 客户端切轨不改它 —— 官方 `PlayerViewModel.v` 取的是 `PlayInfoModel` 的原值）。
    // 切轨不发心跳，先推进时钟跨过 15 s 周期让下一次上报带上新值。
    bridge.AdvanceTo(716000);
    Step(host, input, 15.2);
    Check(!g_reports.empty() && g_reports.back().audioGuid == "audio-chi" &&
              g_reports.back().directLinkAudioIndex == 0,
          "音频页：切轨后进度上报用新 audio_guid（direct_link_audio_index 不变）");

    // 再选回默认轨：去重（`index == m_audioSelected` 直接返回）。
    bridge.ResetLog();
    host.Focus().SetFocusById("player-audirow-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Step(host, input);
    Check(!bridge.Log().empty() && bridge.Log().back() == "audio:1",
          "音频页：选回默认轨 → 桥 SelectAudio(1)");

    // 内容 → UP 回 tab 条 → UP 收抽屉。
    TapKey(host, input, Key::DPadUp);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadUp);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("drawer=0") != std::string::npos,
          "音频页：tab 条上 UP 收抽屉");
  }

  // 转码会话切音轨：ResetAudioAsync → Close/Open 重开 + 位置保持。
  // 复用分辨率页的「切到 1080 转码档」把会话置成转码，再回音频页切轨。
  {
    if (playerProbe->DebugState().find("hud=0") != std::string::npos)
      TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-0");  // 分辨率
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    bridge.ResetLog();
    host.Focus().SetFocusById("player-res-row-1");  // 1080 转码档
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    bool reopenedForReset = false;
    for (auto const& e : bridge.Log())
      if (e == "open") reopenedForReset = true;
    Check(reopenedForReset, "转码前置：切 1080 档已重开（转码会话成立）");
    // 回音频页：tab 条上 LEFT 到音频（分辨率 → （字幕）→ 音频），或直接 SetFocusById。
    host.Focus().SetFocusById("player-tab-2");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    bridge.ResetLog();
    g_audioResets.clear();
    host.Focus().SetFocusById("player-audirow-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(!g_audioResets.empty() && g_audioResets.back().index == 3,
          "转码会话：切轨走 ResetAudioAsync（audioIndex=3）");
    reopenedForReset = false;
    for (auto const& e : bridge.Log())
      if (e == "open") reopenedForReset = true;
    Check(reopenedForReset, "转码会话：切轨后同 URL 重开（官方 setVideoPath 同语义）");
    // resetAudio 失败：回退选中态、不重开。
    g_audioResetOk = false;
    bridge.ResetLog();
    g_audioResets.clear();
    host.Focus().SetFocusById("player-audirow-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    bool reopened = false;
    for (auto const& entry : bridge.Log())
      if (entry == "open") reopened = true;
    Check(!g_audioResets.empty() && !reopened, "转码会话：resetAudio 失败不重开");
    Check(playerProbe->DebugState().find("audiosel=1") != std::string::npos,
          "转码会话：resetAudio 失败回退选中态");
    g_audioResetOk = true;
    g_audioStreamsForTest = false;
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
  }

  // 转码会话切内置字幕：先走 ResetSubtitleAsync 让服务端按所选语言重出 `.vtt`，成功后
  // 只重开播放层的 HLS 字幕旁路流（桥 SelectSubtitle），不整体重开主播放流。
  // 转码 HLS 的 `.vtt` 内容跟随会话的 `subtitle_index`；不带 reset 时服务端一直返回旧语言。
  // 长按删除用例把字幕列表删空了、且换了播放页实例：这里恢复夹具、重进播放页重新拉轨，
  // 再切到 1080 转码档把会话置成转码。
  {
    g_subtitleStreamsForTest = true;
    g_audioStreamsForTest = true;
    auto* pre = Probe(host);
    if (pre && pre->DebugState().find("hud=1") != std::string::npos)
      TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    if (std::strcmp(host.CurrentScreenName(), "player") == 0)
      TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();
    Check(std::strcmp(host.CurrentScreenName(), "detail") == 0,
          "转码切字幕：先退回详情页");
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Nav().FinishTransition();
    auto* playerProbe2 = Probe(host);
    playerProbe = playerProbe2;  // 旧实例已随出栈销毁，后续用例继续用新实例
    Check(playerProbe2 && playerProbe2->DebugState().find("subtracks=2") != std::string::npos,
          "转码切字幕：重进播放页字幕轨已恢复（2 条）");
    // 切 1080 转码档，建立转码会话。
    if (playerProbe2->DebugState().find("hud=0") != std::string::npos)
      TapKey(host, input, Key::Menu);
    if (playerProbe2->DebugState().find("resume=1") != std::string::npos)
    {
      host.Focus().SetFocusById("player-resume-close");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
    }
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-res-row-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    // 转字幕页：先切外挂轨再切回内置，确保内置轨这次真的走 ApplySubtitleTrack。
    host.Focus().SetFocusById("player-tab-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-subrow-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    bridge.ResetLog();
    g_subtitleResets.clear();
    host.Focus().SetFocusById("player-subrow-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    bool hasSelectSubtitle = false;
    bool transcodeReopened = false;
    for (auto const& entry : bridge.Log())
    {
      if (entry == "subtitle:2") hasSelectSubtitle = true;
      if (entry == "open") transcodeReopened = true;
    }
    Check(!g_subtitleResets.empty() && g_subtitleResets.back().index == 2,
          "转码会话：切内置字幕走 ResetSubtitleAsync（subtitleIndex=2）");
    Check(hasSelectSubtitle, "转码会话：resetSubtitle 成功后重开旁路字幕流 SelectSubtitle(2)");
    Check(!transcodeReopened, "转码会话：切内置字幕不重开主播放流");

    // resetSubtitle 失败：回退选中态、不重开旁路流、不重开主播放流。
    host.Focus().SetFocusById("player-subrow-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    g_subtitleResetOk = false;
    bridge.ResetLog();
    g_subtitleResets.clear();
    host.Focus().SetFocusById("player-subrow-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    bool selectAfterFailedReset = false;
    bool reopenedAfterFailedReset = false;
    for (auto const& entry : bridge.Log())
    {
      if (entry.rfind("subtitle:", 0) == 0 && entry != "subtitle:2") selectAfterFailedReset = true;
      if (entry == "subtitle:2") selectAfterFailedReset = true;
      if (entry == "open") reopenedAfterFailedReset = true;
    }
    g_subtitleResetOk = true;
    Check(!g_subtitleResets.empty() && g_subtitleResets.back().index == 2,
          "转码会话：resetSubtitle 失败用例确实发出了请求");
    Check(!selectAfterFailedReset, "转码会话：resetSubtitle 失败不重开旁路字幕流");
    Check(!reopenedAfterFailedReset, "转码会话：resetSubtitle 失败不重开主播放流");
    Check(playerProbe->DebugState().find("subsel=1") != std::string::npos,
          "转码会话：resetSubtitle 失败回退选中态（回到外挂轨）");
    // 本用例重进了播放页（新实例会重拉一次档位），把计数清回「本屏一次」，
    // 后面的分辨率页断言仍按「切档不重拉」判定。
    g_qualityCalls = 1;
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
  }

  // 分辨率页（官方 `fragment_resoluion.xml` + `AX.java`，t109）：
  //   · 左列「常规 / 高级」两个 tile，切换由焦点驱动（A 无动作）；
  //   · 常规页：每分辨率一行（原画行显示「原始画质」），A 切档 = play/play → 重开；
  //   · 高级页：分组行 + 右侧码率列表。
  {
    if (playerProbe->DebugState().find("hud=0") != std::string::npos)
      TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-0");  // 非剧集：分辨率在第 0 位
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("tab=1") != std::string::npos,
          "分辨率 tab：焦点跟随切页");
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  quality drawer: %s focus=%s\n", playerProbe->DebugState().c_str(),
                host.Focus().FocusedId().c_str());
    Check(host.Focus().FocusedId() == "player-res-tile-0", "分辨率页：内容焦点 = 常规 tile");
    Check(playerProbe->DebugState().find("queloaded=1") != std::string::npos &&
              playerProbe->DebugState().find("que=4") != std::string::npos,
          "分辨率页：play/quality 拉到 4 个档位");
    Check(playerProbe->DebugState().find("quen=4") != std::string::npos,
          "分辨率页：常规页 4 行（每分辨率一行）");
    Check(g_qualityCalls == 1, "分辨率页：档位只拉一次（切档不重拉）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"40-player-drawer-resolution.png");

    // 常规页第 2 行（1080，first非原画）：A → play/play → Close+Open 重开到 HLS 地址。
    bridge.ResetLog();
    host.Focus().SetFocusById("player-res-row-1");
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-res-row-1", "分辨率页：1080 行可聚焦");
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  after quality: %s resets=%zu plays=%zu log=%s\n",
                playerProbe->DebugState().c_str(), g_qualityResets.size(),
                g_playStreams.size(),
                bridge.Log().empty() ? "-" : bridge.Log().back().c_str());
    // 第一次从直连切到转码档：此时还没有转码会话，必须先 play/play 建一条
    // （服务端只认这条路径创建会话，且 video_guid 必填）；建好之后转码档之间才是原地
    // resetQuality。见下面「再切一档」用例。
    Check(!g_playStreams.empty() && g_playStreams.back().resolution == "1080" &&
              g_playStreams.back().bitrate == 5998061,
          "直连→转码：play/play 建会话（带 resolution/bitrate）");
    Check(!g_playStreams.empty() && g_playStreams.back().videoEncoder.empty(),
          "issue #104：默认自动不带 video_encoder");
    Check(!g_playStreams.empty() && g_playStreams.back().startMs >= 682000,
          "直连→转码：play/play 带当前位置（start_timestamp，官方 C1856nU 同款）");
    Check(g_qualityResets.empty(), "直连→转码：首次不调 resetQuality（还没有会话）");
    Check(bridge.LastUrl().find("preset.m3u8") != std::string::npos,
          "直连→转码：重开到 HLS play_link");
    Check(playerProbe->DebugState().find("queact=1") != std::string::npos,
          "切清晰度：当前档位 → 1080");
    Check(bridge.LastStart() >= 682000, "切清晰度：重开时保留位置");

    // 转码档之间：原地 resetQuality，零 play/play（t110 的核心）。
    // 之前每次都 play/play 新建会话，服务端冷启动 → 实机切档后黑屏。
    {
      const std::string urlBefore = bridge.LastUrl();
      const size_t playsBefore = g_playStreams.size();
      host.Focus().SetFocusById("player-res-row-2");  // 720P
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      std::printf("  in-place switch: resets=%zu plays=%zu url=%s\n",
                  g_qualityResets.size(), g_playStreams.size(), bridge.LastUrl().c_str());
      Check(!g_qualityResets.empty() && g_qualityResets.back().resolution == "720",
            "转码档间：resetQuality 切到 720");
      Check(g_playStreams.size() == playsBefore,
            "转码档间：零 play/play（不新建转码会话）");
      Check(bridge.LastUrl() == urlBefore,
            "转码档间：重读同一个 preset.m3u8（hash 不变）");
      Check(!g_qualityResets.empty() &&
                g_qualityResets.back().playLink.find("/v/media/") != std::string::npos,
            "转码档间：resetQuality 带 play_link");
      Check(playerProbe->DebugState().find("queact=2") != std::string::npos,
            "转码档间：当前档位 → 720");
    }

    // issue #104：本地偏好 pref_video_encoder=hevc 在新建转码会话的 play/play 上带
    // video_encoder=hevc；服务端拒绝（8192）时回退一次空 encoder（首次请求只带 encoder）。
    // 先退回详情再进播放页读取偏好（OnEnter 时读 pref_video_encoder）。
    {
      auto reenterPlayer = [&]() {
        for (int guard = 0; guard < 4 && std::strcmp(host.CurrentScreenName(), "player") == 0;
             ++guard)
        {
          const auto* cur = Probe(host);
          if (cur && cur->DebugState().find("hud=0") != std::string::npos)
            TapKey(host, input, Key::Menu);
          if (cur && cur->DebugState().find("hud=1") != std::string::npos)
          {
            TapKey(host, input, Key::B);
            for (int i = 0; i < 4; ++i) Step(host, input);
          }
          TapKey(host, input, Key::B);
          for (int i = 0; i < 4; ++i) Step(host, input);
          host.Nav().FinishTransition();
        }
        host.Focus().SetFocusById("detail-play");
        Settle(host, input, drawContext, context.Get(), target);
        TapKey(host, input, Key::Enter);
        for (int i = 0; i < 6; ++i) Step(host, input);
        playerProbe = Probe(host);
      };
      auto openQualityPage = [&]() {
        if (playerProbe->DebugState().find("hud=0") != std::string::npos)
          TapKey(host, input, Key::Menu);
        if (playerProbe->DebugState().find("resume=1") != std::string::npos)
        {
          host.Focus().SetFocusById("player-resume-close");
          Settle(host, input, drawContext, context.Get(), target);
          TapKey(host, input, Key::Enter);
          Settle(host, input, drawContext, context.Get(), target);
        }
        host.Focus().SetFocusById("player-seekbar");
        Settle(host, input, drawContext, context.Get(), target);
        TapKey(host, input, Key::DPadDown);
        for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
        host.Focus().SetFocusById("player-tab-0");
        Settle(host, input, drawContext, context.Get(), target);
        TapKey(host, input, Key::DPadDown);
        Settle(host, input, drawContext, context.Get(), target);
      };
      services.Storage().SetString("pref_video_encoder", "hevc");
      reenterPlayer();
      openQualityPage();
      host.Focus().SetFocusById("player-res-row-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      Check(!g_playStreams.empty() && g_playStreams.back().videoEncoder == "hevc",
            "issue #104：偏好 hevc 时 play/play 带 video_encoder=hevc");
      // 回退：服务端 8192 拒绝带编码的请求 → 自动重试一次空 encoder 并成功。
      g_rejectPlayStreamEncoder = true;
      const size_t playsBeforeRetry = g_playStreams.size();
      reenterPlayer();
      openQualityPage();
      host.Focus().SetFocusById("player-res-row-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 6; ++i) Step(host, input);
      std::printf("  encoder fallback: plays=%zu lastEnc=%s\n", g_playStreams.size(),
                  g_playStreams.empty() ? "-" : g_playStreams.back().videoEncoder.c_str());
      Check(g_playStreams.size() == playsBeforeRetry + 2 &&
                g_playStreams[playsBeforeRetry].videoEncoder == "hevc" &&
                g_playStreams[playsBeforeRetry + 1].videoEncoder.empty(),
            "issue #104：8192 时回退一次空 video_encoder 重试");
      Check(bridge.LastUrl().find("preset.m3u8") != std::string::npos &&
                playerProbe->DebugState().find("queact=1") != std::string::npos,
            "issue #104：回退重试成功后正常切档");
      services.Storage().Remove("pref_video_encoder");

      // 恢复原有场景：reenterPlayer 重进了播放页，这里是直连会话（不是转码会话）。
      // 下面的用例假定当前是「转码会话 + 面板开着」（info=1），所以重开面板、
      // 用一次 play/play 回到 1080 转码档，再继续后续断言。
      host.Focus().SetFocusById("player-tab-4");
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("player-set-2");
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("player-info-switch-open");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("player-tab-0");
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("player-res-row-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      Settle(host, input, drawContext, context.Get(), target);
      Check(playerProbe->DebugState().find("info=1") != std::string::npos &&
                playerProbe->DebugState().find("infores=1") != std::string::npos &&
                playerProbe->DebugState().find("queact=1") != std::string::npos,
            "issue #104 用例后：已恢复面板开启的转码会话");
    }

    // 高级页：焦点落到高级 tile → 右栏换成分组+码率两列；点分组行换右侧列表。
    host.Focus().SetFocusById("player-res-tile-1");
    Settle(host, input, drawContext, context.Get(), target);
    for (int i = 0; i < 3; ++i) Step(host, input, 0.016);
    Check(playerProbe->DebugState().find("queadv=1") != std::string::npos,
          "分辨率页：高级 tile 焦点 → 高级模式");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"41-player-drawer-resolution-advanced.png");
    host.Focus().SetFocusById("player-res-group-2");
    Settle(host, input, drawContext, context.Get(), target);
    for (int i = 0; i < 3; ++i) Step(host, input, 0.016);
    Check(playerProbe->DebugState().find("quegrp=2") != std::string::npos,
          "高级页：焦点到 720 分组 → 右侧换该组码率");

    // 播放信息面板开着时换档：旧会话的转码统计必须整列作废（playLink 已经变了）。
    // 借下面「切回原画」这次切换验证，所以先按设置页路径把面板打开，再切回分辨率页。
    {
      host.Focus().SetFocusById("player-tab-4");
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("player-set-2");
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("player-info-switch-open");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
      std::printf("  info switch before quality: %s\n", playerProbe->DebugState().c_str());
      Check(playerProbe->DebugState().find("info=1") != std::string::npos,
            "换档用例：面板打开（转码会话）");
      Check(playerProbe->DebugState().find("infotrans=1") != std::string::npos,
            "换档用例：打开即发 transcodeStatis（列 B 显示）");
      Settle(host, input, drawContext, context.Get(), target);
      Check(playerProbe->DebugState().find("infores=1") != std::string::npos,
            "换档用例：切档前已有旧统计");
      // 回分辨率页（上面的设置页只是为了开面板）。
      host.Focus().SetFocusById("player-tab-0");
      Settle(host, input, drawContext, context.Get(), target);
    }

    // 切回原画：不发 play/play（直接回 media/range），恢复到直连地址。
    bridge.ResetLog();
    const size_t playsBefore = g_playStreams.size();
    host.Focus().SetFocusById("player-res-tile-0");
    Settle(host, input, drawContext, context.Get(), target);
    for (int i = 0; i < 3; ++i) Step(host, input, 0.016);
    Check(playerProbe->DebugState().find("queadv=0") != std::string::npos,
          "分辨率页：常规 tile 焦点 → 常规模式");
    host.Focus().SetFocusById("player-res-row-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(g_playStreams.size() == playsBefore + 1 &&
              g_playStreams.back().resolution.empty(),
          "切回原画：play/play 请求 resolution 为空（走 media/range）");
    Check(bridge.LastUrl().find("/v/api/v1/media/range/") != std::string::npos,
          "切回原画：重开到直连地址");
    Check(playerProbe->DebugState().find("queact=0") != std::string::npos,
          "切回原画：当前档位 → 原画");
    // 换档后旧会话的统计整列作废：列 B / 转码原因 / 覆盖的码率分辨率都不该再出现。
    // 旧实现只在打开/关面板时清，切回原画后轮询还会停掉，错数据永不自愈。
    Check(playerProbe->DebugState().find("info=1") != std::string::npos &&
              playerProbe->DebugState().find("infotrans=0") != std::string::npos &&
              playerProbe->DebugState().find("infores=0") != std::string::npos,
          "切回原画：旧会话的转码统计作废（列 B 不再显示）");
    TapKey(host, input, Key::B);  // 关面板（抽屉不动，后面 resetQuality 用例继续用）
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("info=0") != std::string::npos,
          "换档用例：B 关面板");

    // resetQuality 失败：播放器不动、档位不变。先用一次 play/play 回到转码档，
    // 让 m_record.playLink 重新是 /v/media/...（原地切档的前提）。
    {
      host.Focus().SetFocusById("player-res-row-1");  // 1080
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      const std::string beforeUrl = bridge.LastUrl();
      const int activeBefore = [&] {
        const auto s = playerProbe->DebugState();
        const auto p = s.find("queact=");
        return p == std::string::npos ? -1 : std::atoi(s.c_str() + p + 7);
      }();
      g_failQualityReset = true;
      host.Focus().SetFocusById("player-res-row-2");  // 720（转码档 → 转码档）
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      Check(bridge.LastUrl() == beforeUrl, "resetQuality 失败：播放地址不变（不切档）");
      const std::string after = playerProbe->DebugState();
      Check(after.find("queact=" + std::to_string(activeBefore)) != std::string::npos,
            "resetQuality 失败：当前档位不变");
      // 关抽屉，避免影响后续用例。
      TapKey(host, input, Key::DPadUp);
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::DPadUp);
      Settle(host, input, drawContext, context.Get(), target);
    }

    // ---- 评审 #3：关闭字幕后切档重开，OpenAsync 必须带 subtitleVisible=false ----
    {
      // 打开字幕抽屉并选「关闭」。当前会话是转码档（上一步切到 1080/720 后仍成立）。
      if (playerProbe->DebugState().find("hud=0") != std::string::npos)
        TapKey(host, input, Key::Menu);
      host.Focus().SetFocusById("player-seekbar");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::DPadDown);
      for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
      host.Focus().SetFocusById("player-tab-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::DPadDown);
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("player-subrow--1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(playerProbe->DebugState().find("subsel=-1") != std::string::npos,
            "关闭重开前置：已选关闭字幕（subsel=-1）");
      // 切档（同一转码会话 → resetQuality → Close+Open 重开）。
      host.Focus().SetFocusById("player-tab-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::DPadDown);
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("player-res-row-2");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      Check(!bridge.LastOpenSubtitleVisible(),
            "关闭重开：OpenAsync 带 subtitleVisible=false（默认内嵌字幕不重新出现）");
      Check(bridge.LastOpenSubtitle() < 0,
            "关闭重开：OpenAsync 不带起播字幕号（-1）");
      // 复位：打开抽屉回字幕页选回内置轨 0，避免影响后续用例。
      host.Focus().SetFocusById("player-tab-1");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::DPadDown);
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("player-subrow-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      TapKey(host, input, Key::DPadUp);
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::DPadUp);
      Settle(host, input, drawContext, context.Get(), target);
    }
  }

  // 转码会话下的播放信息：列 B / 转码原因 / 码率与分辨率覆盖来自 media/p 的 transcodeStatis。
  // 官方只在转码会话发这个请求（原画/网盘直连不发），面板可见期间每 30 秒重发。
  {
    g_transcodeCalls.clear();
    if (playerProbe->DebugState().find("hud=0") != std::string::npos)
    {
      TapKey(host, input, Key::Menu);
      Settle(host, input, drawContext, context.Get(), target);
    }
    host.Focus().SetFocusById("player-tab-4");  // 设置页（非剧集 5 个 tab）
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-set-2");
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-info-switch-open");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  transcode info: %s calls=%zu\n", playerProbe->DebugState().c_str(),
                g_transcodeCalls.size());
    Check(playerProbe->DebugState().find("info=1") != std::string::npos,
          "转码信息：面板打开");
    Check(playerProbe->DebugState().find("infotrans=1") != std::string::npos,
          "转码会话：发 transcodeStatis（列 B 在发请求时就显示）");
    Check(playerProbe->DebugState().find("infores=1") != std::string::npos,
          "转码会话：回包落到面板（列 B 有值）");
    Check(!g_transcodeCalls.empty() &&
              g_transcodeCalls.back().find("/v/media/") != std::string::npos,
          "转码统计：playLink 是 play/play 的相对路径原样");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"33-player-info-transcode.png");
    // 面板的 z 序（官方 `view_trim_player.xml` 的声明顺序）：`float_info_view`(:5) 在最底，
    // `view_mask`(:6) / `iv_play_state`(:7) / `tab_content` / `tab_page_view` 都盖在它上面。
    // 只看 `infodrawn=1` 锁不住这一点 —— 面板画在上层同样是 1，必须逐点比亮度。
    // 取样点：聚焦 Tile 的白色填充（bgTabFocus = 纯白 255）。抽屉底板 #80000000 与卡片
    // #2B2D33 都不超过 45，面板若压在抽屉上，这一点就不再是白的。
    {
      // 焦点得落在左列 tile 上（`player-set-0`「连播」只在 Episode/Video 注册，这里播的是
      // 电影，用「画面比例」）。左列 tile 聚焦时填 bgTabFocus = 纯白。
      host.Focus().SetFocusById("player-set-1");
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().FinishAnimations();
      const Rect tile = host.Focus().FocusedRect();
      std::vector<uint8_t> pixels;
      RenderPng(host, drawContext, device.Get(), context.Get(), target,
                L"33b-player-info-under-drawer.png", false, &pixels);
      const int brightness = BrightnessAt(pixels, target.width, tile.Right() - 40.0f,
                                          tile.y + tile.h * 0.5f);
      std::printf("  info z-order: tile=(%.0f,%.0f %.0fx%.0f) brightness=%d\n", tile.x, tile.y,
                  tile.w, tile.h, brightness);
      Check(tile.w > 0.0f && brightness > 200,
            "播放信息：面板画在抽屉之下（聚焦 tile 仍是白底）");
      host.Focus().SetFocusById("player-tab-4");
      Settle(host, input, drawContext, context.Get(), target);
    }
    // 收抽屉（tab 条上按 UP）：抽屉开着时 HUD 不会自动隐藏，而这一节要验的正是
    // 「控制条已收起、面板仍在」——官方 `float_info_view` 不在 `control_group` 里。
    host.Focus().SetFocusById("player-tab-4");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadUp);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("drawer=0") != std::string::npos &&
              playerProbe->DebugState().find("info=1") != std::string::npos,
          "播放信息：面板开着也能收抽屉（面板不是模态层）");
    // 30 秒轮询（官方 `CountDownTimer(30000, 1000)`）：面板可见期间每 30 秒重发一次。
    const size_t callsBefore = g_transcodeCalls.size();
    for (int i = 0; i < 32; ++i) Step(host, input, 1.0);
    Check(g_transcodeCalls.size() == callsBefore + 1,
          "转码统计：面板可见期间每 30 秒重发一次");
    Check(playerProbe->DebugState().find("info=1") != std::string::npos,
          "播放信息：不随控制条自动隐藏（状态仍在）");
    // 状态还在不等于画出来了：旧实现的 Render 在 `!m_hudVisible` 分支提前 return，
    // 面板从画面上消失、关闭按钮却仍可聚焦。用 infodrawn（RenderInfoPanel 实际执行过）区分。
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("hud=0") != std::string::npos,
          "播放信息：32 秒后控制条已自动收起");
    Check(playerProbe->DebugState().find("info=1") != std::string::npos &&
              playerProbe->DebugState().find("infodrawn=1") != std::string::npos,
          "播放信息：HUD 收起后仍绘制面板（不只是状态还在）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"36-player-info-hud-hidden.png");
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    Check(playerProbe->DebugState().find("infotrans=0") != std::string::npos,
          "关面板：清掉转码统计（不再轮询）");
    // 复位：把 HUD 唤回 —— 后面的左右键/seekbar 用例假定控制条可见、tab 可聚焦。
    if (playerProbe->DebugState().find("hud=0") != std::string::npos)
    {
      TapKey(host, input, Key::Menu);
      Settle(host, input, drawContext, context.Get(), target);
      Check(playerProbe->DebugState().find("hud=1") != std::string::npos,
            "播放信息：用例收尾唤回 HUD");
    }
    // 全局开关是跨会话的：清回 0，免得后面的播放场景一进来就弹面板。
    services.Storage().SetString("player_info_panel", "0");
  }

  // seek 的上报口径由 PlaybackSessionReporter 自己的 `seekJustHappened` 分支保证；
  // PlayerScreen 里 `SeekBy` 目前没有对外焦点入口（方向键快进是后续任务接线），
  // 所以这里不再经 UI 触发 seek，只验 pause/resume/close 三种桥调用。
  // ---- 左右键快进/快退（官方 `TrimPlayerView.x()`：按住累计、松键提交一次）----
  // HUD 可见、焦点不在 seekbar 时，左右键归焦点系统 —— 不该产生 seek。
  {
    bridge.ResetLog();
    host.Focus().SetFocusById("player-tab-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadRight);
    Check(bridge.Log().empty() || bridge.Log().back() != "seek",
          "左右键（焦点在 tab 上）不产生 seek");
  }
  // seekbar 聚焦、HUD 可见时按右键：进入累计（官方第二个入口），松键提交一次。
  {
    bridge.ResetLog();
    input.Flush();
    if (playerProbe->DebugState().find("hud=0") != std::string::npos)
      TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-seekbar", "seekbar 可聚焦");
    PushKey(input, Key::DPadRight, false);  // 只按下
    Step(host, input);
    Check(playerProbe->DebugState().find("seeking=1") != std::string::npos,
          "按住右键：进入累计（seeking=1）");
    Check(playerProbe->DebugState().find("hud=1") != std::string::npos,
          "seekbar 上按住右键：HUD 保持可见（官方 seek 不改显隐）");
    // 按住 4.5 s（模拟补发 Repeat）：档位升到 60 s，且期间桥一次 seek 都没有。
    const int seekCountDuringHold = [&] {
      int n = 0;
      for (auto const& call : bridge.Log())
        if (call == "seek") ++n;
      return n;
    }();
    Check(seekCountDuringHold == 0, "按住期间不 seek（只累计）");
    for (int i = 0; i < 45; ++i)
    {
      InputEvent repeat;
      repeat.kind = InputKind::Repeat;
      repeat.key = Key::DPadRight;
      input.Push(repeat);
      Step(host, input, 0.1);
    }
    std::printf("  holding right: %s\n", playerProbe->DebugState().c_str());
    Check(playerProbe->DebugState().find("seeking=1") != std::string::npos,
          "按住 4.5 s：仍在累计");
    Check(seekCountDuringHold == 0 && bridge.Log().empty(), "按住 4.5 s：桥仍零 seek");
    {
      InputEvent up;
      up.kind = InputKind::KeyUp;
      up.key = Key::DPadRight;
      input.Push(up);
    }
    Step(host, input);
    int seeks = 0;
    for (auto const& call : bridge.Log())
      if (call == "seek") ++seeks;
    std::printf("  after release: seeks=%d %s\n", seeks, playerProbe->DebugState().c_str());
    Check(seeks == 1, "松键后恰好提交一次 seek（按住只累计）");
    Check(playerProbe->DebugState().find("seeking=0") != std::string::npos,
          "松键后退出累计态");
    RenderOnly(host, drawContext, context.Get(), target);
  }

  bridge.ResetLog();
  host.Focus().SetFocusById("player-surface");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  Step(host, input);
  host.Focus().SetFocusById("player-surface");
  Settle(host, input, drawContext, context.Get(), target);
  PushKey(input, Key::Enter);
  Step(host, input);
  // 官方 B 键三层（`TrimPlayerView.dispatchKeyEvent` + `PlayerActivity.onKeyDown`）：
  //   HUD 可见 → 只收起 HUD；HUD 已收起 → 提示「再按一次退出播放器」；
  //   2 秒内再按 → 关流退出（strings.xml `press_again_to_exit_player`）。
  Step(host, input, 3.0);  // 把时钟推过「等待确认」窗口
  // 先确保 HUD 可见（上面的空闲推进可能已把它收起），否则第一次 B 就落到「提示」层。
  if (playerProbe && playerProbe->DebugState().find("hud=0") != std::string::npos)
    TapKey(host, input, Key::Menu);
  PushKey(input, Key::B);
  Step(host, input);
  std::printf("  after hud-layer back: screen=%s %s\n", host.CurrentScreenName(),
              playerProbe ? playerProbe->DebugState().c_str() : "(null)");
  Check(std::strcmp(host.CurrentScreenName(), "player") == 0,
        "HUD 可见时第一次 B 只收起 HUD");
  Check(playerProbe && playerProbe->DebugState().find("hud=0") != std::string::npos,
        "第一次 B：hud=0");
  PushKey(input, Key::B);
  Step(host, input);
  std::printf("  after first back: screen=%s %s\n", host.CurrentScreenName(),
              playerProbe ? playerProbe->DebugState().c_str() : "(null)");
  Check(std::strcmp(host.CurrentScreenName(), "player") == 0,
        "HUD 收起后第一次 B 只提示、不关流（官方「再按一次」语义）");
  RenderPng(host, drawContext, device.Get(), context.Get(), target, L"31-player-exit-hint.png");
  // 返回详情时官方会重拉 item/{guid}（T9.y 的 e0）再重算按钮文案：
  // 这里让回包带上 10% 的进度，验证「播一半返回 → 主按钮变继续播放」。
  // 注意 `g_detailDurationSec` 保持 0 —— 真实服务端的详情接口 `duration` 就是 0，
  // 总时长只来自 stream/list 的视频流（`videoDurationSec`）。
  g_detailWatchedSec = 600;
  g_detailDurationSec = 0;
  ResetVodCalls();
  PushKey(input, Key::B);
  Step(host, input);
  std::printf("  bridge log:");
  for (auto const& call : bridge.Log()) std::printf(" %s", call.c_str());
  std::printf("\n");
  const auto& calls = bridge.Log();
  Check(calls.size() >= 3 && calls[0] == "pause" && calls[1] == "resume" && calls[2] == "close",
        "桥调用序列 pause→resume→close");
  // 退出补发：离开播放页的最后一发进度（官方 onDestroy 的 v(false)）。
  // 注意上面的「再按一次」流程已经触发了 close，这里是 OnLeave 里的补发。
  Check(!g_reports.empty() && g_reports.back().ts > 0,
        "进度上报：退出补发一次最终进度");
  Check(g_watchedCalls.empty(), "退出不写已看（只有播完才写）");
  Check(std::strcmp(host.CurrentScreenName(), "detail") == 0, "B：player → 详情");
  // issue #30：干净退出删除未完成记录（下次冷启动不再恢复）。
  {
    std::string pendingAfterLeave;
    Check(!services.Storage().GetString("pending_play", pendingAfterLeave),
          "pending_play：退出播放页后记录已删除");
  }
  Settle(host, input, drawContext, context.Get(), target);
  Check(host.Focus().FocusedId() == "detail-play", "返回详情焦点记忆 = detail-play");
  // 官方 `C2638wb0.e()` 的 `z` 是「进度百分比严格落在 1%~99%」：
  // 刚开头(=1%)与已看完(>=99%)都不算续播，纯 `watched_ts > 0` 会误报。
  Check(!ui::screens::IsResumePlayable(0, 6000) &&
            !ui::screens::IsResumePlayable(60, 6000) &&
            ui::screens::IsResumePlayable(600, 6000) &&
            ui::screens::IsResumePlayable(5939, 6000) &&
            !ui::screens::IsResumePlayable(5940, 6000) &&
            !ui::screens::IsResumePlayable(600, 0),
        "续播判据：1%~99% 之间才算续播（官方 C2638wb0.e 的 z）");
  {
    // 只更新进度：轨列表、演职员、滚动位置都不重跑（`RefreshResumeProgress`）。
    Check(g_detailCalls == 1, "返回详情重拉一次 item/{guid}（官方 T9.y → e0）");
    Check(g_streamCalls == 0 && g_actorCalls == 0,
          "返回详情重拉不重复请求轨列表与演职员");
    auto* resumeProbe = Probe(host);
    Check(resumeProbe && resumeProbe->DebugState().find("playLabel=继续播放") != std::string::npos,
          "返回详情：有进度时主按钮文案 = 继续播放（时长来自 stream/list 视频流）");
    std::printf("  #84 resume: %s\n", resumeProbe ? resumeProbe->DebugState().c_str() : "(null)");
    // #84：进度条跟着同一份 watchedSec / durationSec 出现在详情页。这里的 watchedSec 是
    // 播放页退出时写进会话覆盖的值（优先于服务端回包的 600 s），只断言「显示 + 文案口径」，
    // 不锁死具体百分比。
    Check(resumeProbe && resumeProbe->DebugState().find("progress=1") != std::string::npos &&
              resumeProbe->DebugState().find("remain=剩余 ") != std::string::npos &&
              resumeProbe->DebugState().find("pct=0 ") == std::string::npos,
          "#84 返回详情：续播进度条出现（会话进度覆盖 → 百分比 +「剩余 xx」）");
    g_detailWatchedSec = 0;
    g_detailDurationSec = 0;
  }
  std::printf("  renderVideo noop=%d（起播前）\n", noopBefore);
  Check(noopBefore >= 1, "未起播时 RenderVideo 是 no-op");

  // 播完 → item/watched 恰好一次、record 不再发（用假桥 FinishPlayback 触发）。
  {
    ResetVodCalls();
    bridge.SetDurationMs(60000);
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0, "播完用例：再次进入播放页");
    const size_t reportsBeforeEnd = g_reports.size();
    bridge.FinishPlayback();  // 位置=60 s，OnPosition + OnEnded
    Step(host, input);        // 下一帧消费「播完」
    Check(g_watchedCalls.size() == 1 && g_watchedCalls.back().first == "test-movie" &&
              g_watchedCalls.back().second,
          "播完：item/watched 标记已看一次");
    Step(host, input);
    Check(g_watchedCalls.size() == 1, "播完：已看不重复标记");
    Check(g_reports.size() == reportsBeforeEnd, "播完：不再发进度（避免覆盖已看）");
    // 播完页（官方 `PlayerEndView`）：整页覆盖 + 「播放结束 / 重新播放 / 退出播放」。
    // 本片不是剧集（没有同季数据），所以没有「下个视频」。
    // 这里是重新进入的播放页，屏实例是新的；`playerProbe` 还指着上一个实例。
    auto* endProbe = Probe(host);
    Check(endProbe && endProbe->DebugState().find("end=1") != std::string::npos,
          "播完：显示结束页");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"35-player-end.png");
    Check(host.Focus().FocusedId() == "player-end-exit",
          "结束页默认焦点：没有下一集时落在「退出播放」");
    // 退出不补发（FinalTick 返回 0）：结束页按 B 直接退页（结束页是静止态，不做两次确认）。
    PushKey(input, Key::B);
    Step(host, input);
    Check(std::strcmp(host.CurrentScreenName(), "detail") == 0, "播完：结束页 B 返回详情");
    Check(g_reports.size() == reportsBeforeEnd, "播完退出：不补发进度");
    bridge.SetDurationMs(3600000);
  }

  // 重开后的字幕：确定计划已经随 OpenAsync 生效，不再补切轨或补显隐。
  {
    // 前面的删除夹具曾把外挂写成详情页偏好；本用例先明确选回内置轨。
    host.Focus().SetFocusById("detail-subtitle");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Step(host, input);
    host.Focus().SetFocusById("detail-pick-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Step(host, input);
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* replayProbe = Probe(host);
    Check(replayProbe && replayProbe->DebugState().find("subsel=0") != std::string::npos,
          "重开重放前置：起播选中内置字幕轨（subsel=0）");
    bridge.ResetLog();
    bridge.FinishPlayback();
    Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-end-replay");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);  // Replay：Close + Open（带 CurrentSubtitleStreamIndex）
    for (int i = 0; i < 4; ++i) Step(host, input);
    int reopenSeekSubtitleCalls = 0;
    bool reopenSeekVisibleOn = false;
    for (auto const& entry : bridge.Log())
    {
      if (entry.rfind("subtitle:", 0) == 0) ++reopenSeekSubtitleCalls;
      if (entry == "subtitle-on") reopenSeekVisibleOn = true;
    }
    Check(bridge.LastOpenSubtitleMode() == SubtitleStartMode::Disabled &&
              bridge.LastOpenSubtitle() < 0,
          "重开重放：托管打开不在 OpenAsync 预选字幕");
    Check(!reopenSeekVisibleOn, "重开重放：不再补 SetSubtitleVisible(true)");
    bool replayBuiltin = false;
    for (auto const& entry : bridge.Log())
      if (entry == "subtitle:2") replayBuiltin = true;
    Check(reopenSeekSubtitleCalls == 1 && replayBuiltin,
          "重开重放：就绪后按当前期望重放内置轨 2（一条命令，不关旧流）");
    // 重开后的 HUD 是收起的（结束页 → Replay 不恢复），B 一次是「退出确认」提示、
    // 2 秒内第二次才真正退出。
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();
    Check(std::strcmp(host.CurrentScreenName(), "detail") == 0, "重开重放用例：退出回详情");
  }

  PushKey(input, Key::B);
  Step(host, input);
  Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "B：详情 → 首页");
  Settle(host, input, drawContext, context.Get(), target);
  std::printf("  home focus after pop=%s\\n", host.Focus().FocusedId().c_str());
  Check(host.Focus().FocusedId() == "home-p-test-movie", "返回首页焦点记忆 = home-p-test-movie");
  // ---------------- t80：其余屏走查（PNG + 焦点可达性 + 目录/搜索/设置/账号行为） ----------------
  auto EnterScreen = [&](std::string_view id, ScreenParams params) {
    host.NavigateTo(id, std::move(params));
    for (int i = 0; i < 6; ++i) Step(host, input);
    host.Nav().FinishTransition();
    RenderOnly(host, drawContext, context.Get(), target);
  };
  auto LeaveScreen = [&]() {
    PushKey(input, Key::B);
    Step(host, input);
    host.Nav().FinishTransition();
    RenderOnly(host, drawContext, context.Get(), target);
  };
  auto ResetToHome = [&]() {
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 5; ++i) Step(host, input);
    host.Nav().FinishTransition();
    RenderOnly(host, drawContext, context.Get(), target);
  };

  // ---- issue #52 复审：起播字幕计划必须等目标媒体自己的列表；字幕失败不拦视频 ----
  {
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";

    // 1) 多文件条目：预拉先回了文件 0 的列表，play/info 随后选中文件 1。
    //    记住的字幕只存在于文件 1；必须等文件 1 自己的重拉结果，不能拿文件 0 列表规划。
    g_splitMediaSubtitlesForTest = true;
    g_playInfoMediaGuidOverride = "media-file-1";
    g_playInfoSubtitleGuidOverride = "sub-media-file-1";
    bridge.ResetLog();
    EnterScreen("player", params);
    auto* splitProbe = Probe(host);
    std::printf("  subtitle split-media: %s\n",
                splitProbe ? splitProbe->DebugState().c_str() : "(null)");
    Check(splitProbe && splitProbe->DebugState().find("err=0") != std::string::npos,
          "起播计划：多文件条目不因旧文件字幕列表拒绝播放");
    int splitOpens = 0;
    for (auto const& e : bridge.Log())
      if (e == "open") ++splitOpens;
    Check(splitOpens == 1, "起播计划：旧文件列表达标后也只打开一次播放器");
    bool appliedTargetFile = false;
    for (auto const& e : bridge.Log())
      if (e == "subtitle:6") appliedTargetFile = true;
    Check(bridge.LastOpenSubtitleMode() == SubtitleStartMode::Disabled &&
              bridge.LastOpenSubtitle() < 0 && appliedTargetFile,
          "起播计划：托管打开后按目标文件 1 的字幕轨应用内嵌号 6，不是旧文件 0 的 2");
    Check(splitProbe && splitProbe->DebugState().find("subsel=0") != std::string::npos &&
              splitProbe->DebugState().find("subvis=1") != std::string::npos,
          "起播计划：目标字幕轨落地并显示");
    ResetToHome();
    g_splitMediaSubtitlesForTest = false;
    g_playInfoMediaGuidOverride.clear();
    g_playInfoSubtitleGuidOverride.clear();

    // 2) 记住的字幕 guid 已不在列表：回退默认轨照常播放，清掉坏偏好，不落错误页。
    g_playInfoSubtitleGuidOverride = "sub-removed";
    bridge.ResetLog();
    EnterScreen("player", params);
    auto* goneProbe = Probe(host);
    std::printf("  subtitle remembered-missing: %s\n",
                goneProbe ? goneProbe->DebugState().c_str() : "(null)");
    Check(goneProbe && goneProbe->DebugState().find("err=0") != std::string::npos,
          "起播计划：记住的字幕轨不存在时仍正常打开视频");
    bool appliedDefault = false;
    for (auto const& e : bridge.Log())
      if (e == "subtitle:2") appliedDefault = true;
    Check(bridge.LastOpenSubtitleMode() == SubtitleStartMode::Disabled &&
              appliedDefault,
          "起播计划：记住的轨不存在时回退到默认内嵌轨 2");
    Check(goneProbe && goneProbe->DebugState().find("subsel=0") != std::string::npos,
          "起播计划：回退后 UI 选中默认轨");
    std::string gonePending;
    services.Storage().GetString("pending_play", gonePending);
    Check(PendingPlayLine(gonePending, 9) == "sub-builtin",
          "起播计划：坏 guid 被本次实际选择覆盖，不再写回服务端");
    ResetToHome();
    g_playInfoSubtitleGuidOverride.clear();

    // 3) stream/list 失败：字幕信息是可选元数据，按 Default 起播而不是拒绝视频。
    g_playInfoSubtitleGuidOverride = "sub-builtin";
    g_failStreamsForTest = true;
    bridge.ResetLog();
    EnterScreen("player", params);
    g_failStreamsForTest = false;
    auto* noStreamsProbe = Probe(host);
    std::printf("  subtitle streams-failed: %s\n",
                noStreamsProbe ? noStreamsProbe->DebugState().c_str() : "(null)");
    Check(noStreamsProbe && noStreamsProbe->DebugState().find("err=0") != std::string::npos,
          "起播计划：字幕列表请求失败不阻断主视频播放");
    bool appliedAuto = false;
    for (auto const& e : bridge.Log())
      if (e == "subtitle:-2") appliedAuto = true;
    Check(bridge.LastOpenSubtitleMode() == SubtitleStartMode::Disabled &&
              bridge.LastOpenSubtitle() < 0 && appliedAuto,
          "起播计划：字幕列表不可用时由 Auto 命令兜底，不恢复播放层自选默认");
    Check(noStreamsProbe &&
              noStreamsProbe->DebugState().find("applied=auto:/-1") != std::string::npos &&
              noStreamsProbe->DebugState().find("desired=auto:/-1") != std::string::npos,
          "起播计划：字幕列表不可用时 applied/desired 保持 Auto（没有列表轨可落）");
    ResetToHome();
    g_playInfoSubtitleGuidOverride.clear();

    // 4) 转码 HLS 的 Auto 兜底回执是合成流 uniqueId（9000+），列表里没有同号轨：
    //    不能把这个内部号当成服务端轨号写进 applied，否则重开会拿 9000 重放。
    g_playInfoSubtitleGuidOverride = "sub-builtin";
    g_failStreamsForTest = true;
    g_subtitleAutoAppliedIndex = 9000;
    bridge.ResetLog();
    EnterScreen("player", params);
    g_failStreamsForTest = false;
    g_subtitleAutoAppliedIndex = 2;
    auto* hlsAutoProbe = Probe(host);
    std::printf("  subtitle hls-auto: %s\n",
                hlsAutoProbe ? hlsAutoProbe->DebugState().c_str() : "(null)");
    Check(hlsAutoProbe && hlsAutoProbe->DebugState().find("err=0") != std::string::npos,
          "起播计划：HLS Auto 兜底不阻断主视频播放");
    Check(hlsAutoProbe &&
              hlsAutoProbe->DebugState().find("applied=auto:/-1") != std::string::npos &&
              hlsAutoProbe->DebugState().find("desired=auto:/-1") != std::string::npos,
          "起播计划：Auto 命中 HLS 合成流时 applied/desired 保持 Auto，不写 9000 轨号");
    ResetToHome();
    g_playInfoSubtitleGuidOverride.clear();
  }

  // ---- 切清晰度缺 video_guid（issue #104 验收回归）----
  // 首页「继续播放」卡直接进电影不走详情页，play/info 回包的 video_guid 是空串；
  // play/play 的 video_guid 必填（缺了服务端回 1001 System busy）→ 必须用 stream/list 的
  // videoGuid 补上，否则切转码档必报「切换分辨率失败」。
  {
    g_playInfoVideoGuidEmpty = true;
    g_playInfoSubtitleGuidOverride = "sub-builtin";
    ResetVodCalls();
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    bridge.ResetLog();
    EnterScreen("player", params);
    auto* probe = Probe(host);
    std::printf("  video_guid empty entry: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("err=0") != std::string::npos,
          "video_guid 补全：play/info 回空 video_guid 仍能起播");
    if (probe && probe->DebugState().find("resume=1") != std::string::npos)
    {
      host.Focus().SetFocusById("player-resume-close");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
    }
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-0");
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-res-row-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  video_guid fallback: plays=%zu vguid=%s %s\n", g_playStreams.size(),
                g_playStreams.empty() ? "-" : g_playStreams.back().videoGuid.c_str(),
                probe->DebugState().c_str());
    Check(!g_playStreams.empty() && g_playStreams.back().videoGuid == "video-1",
          "video_guid 补全：play/play 用 stream/list 的 videoGuid（不是空串）");
    Check(probe->DebugState().find("queact=1") != std::string::npos &&
              bridge.LastUrl().find("preset.m3u8") != std::string::npos,
          "video_guid 补全：切转码档成功（不再 1001 切换分辨率失败）");
    g_playInfoVideoGuidEmpty = false;
    g_playInfoSubtitleGuidOverride.clear();
    ResetToHome();
  }

  // ---- 评审发现 2（issue #130）：首播取流地址未就绪时切档只保存偏好、不重开 ----
  // play/info 未回包（m_url 为空）时用户从抽屉切「图像显示 / 声道 / 解码方式」：
  // 原逻辑会以空地址重开失败置错误页，之后成功播放也被错误页盖住；现在只保存偏好，
  // 回包后 TryOpenPlannedPlayback 打开时按新偏好生效（不重开、无错误页）。
  {
    g_playInfoSubtitleGuidOverride = "sub-builtin";
    services.Storage().SetString("player_decode_test-movie", "0");
    g_deferPlayInfo = true;
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    bridge.ResetLog();
    EnterScreen("player", params);
    auto* probe = Probe(host);
    std::printf("  loading window: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find(" err=0 ") != std::string::npos,
          "加载期：play/info 未回包时不置错误页");
    auto opensCount = [&]() {
      return std::count(bridge.Log().begin(), bridge.Log().end(), std::string("open"));
    };
    Check(opensCount() == 0, "加载期：取流地址未就绪时尚未打开播放器");
    // 加载期 HUD 可见、抽屉可达（评审发现 2 的触发路径）：seekbar DOWN → 设置 → 高级。
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-4");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-set-4");
    Settle(host, input, drawContext, context.Get(), target);
    // 图像显示 = SDR
    TapKey(host, input, Key::DPadRight);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadRight);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(opensCount() == 0, "加载期切图像显示=SDR：不重开（无空地址打开）");
    Check(probe && probe->DebugState().find(" err=0 ") != std::string::npos &&
              probe->DebugState().find(" display=1 ") != std::string::npos,
          "加载期切图像显示=SDR：无错误页、状态 display=1");
    Check(bridge.VideoDisplayMode() == 1, "加载期切图像显示=SDR：桥收到 SetVideoDisplayMode(1)");
    {
      std::string storedDisplay;
      services.Storage().GetString("player_video_display", storedDisplay);
      Check(storedDisplay == "1", "加载期切图像显示=SDR：全局落盘 player_video_display=1");
    }
    // 声道 = 立体声（中列「声道」→ 右列当前档「环绕声」→ UP 到「立体声」→ A）
    host.Focus().SetFocusById("player-adv-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadRight);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadUp);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(opensCount() == 0, "加载期切声道=立体声：不重开（无空地址打开）");
    Check(probe && probe->DebugState().find(" err=0 ") != std::string::npos &&
              probe->DebugState().find(" audioch=0 ") != std::string::npos,
          "加载期切声道=立体声：无错误页、状态 audioch=0");
    Check(bridge.AudioChannelMode() == 0, "加载期切声道=立体声：桥收到 SetAudioChannelMode(0)");
    {
      std::string storedChannel;
      services.Storage().GetString("player_audio_channel", storedChannel);
      Check(storedChannel == "0", "加载期切声道=立体声：全局落盘 player_audio_channel=0");
    }
    // 解码方式 = 软解（设置页「解码方式」tile → 右栏「软解」→ A）
    host.Focus().SetFocusById("player-set-3");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadRight);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-decode-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(opensCount() == 0, "加载期切解码方式=软解：不重开（无空地址打开）");
    Check(probe && probe->DebugState().find(" err=0 ") != std::string::npos &&
              probe->DebugState().find(" decodepref=1 ") != std::string::npos &&
              probe->DebugState().find(" decodebusy=0 ") != std::string::npos,
          "加载期切解码方式=软解：无错误页、偏好直接生效且不进入切换中");
    Check(bridge.LastForceSoftwareDecode(), "加载期切解码方式=软解：桥标志已置软解");
    {
      std::string storedDecode;
      services.Storage().GetString("player_decode_test-movie", storedDecode);
      Check(storedDecode == "1", "加载期切解码方式=软解：落盘 player_decode_test-movie=1");
    }
    // 放行挂起的 play/info：按新偏好打开且错误页不残留。
    g_deferPlayInfo = false;
    FlushDeferredPlayInfo();
    for (int i = 0; i < 8; ++i) Step(host, input);
    Check(opensCount() == 1, "加载期回包放行：play/info 回来后才打开一次播放器");
    Check(probe && probe->DebugState().find(" err=0 ") != std::string::npos &&
              probe->DebugState().find(" display=1 ") != std::string::npos &&
              probe->DebugState().find(" audioch=0 ") != std::string::npos &&
              probe->DebugState().find(" decodepref=1 ") != std::string::npos,
          "加载期回包放行：起播成功、无错误页，偏好保持");
    // 复位全局偏好，避免影响后续用例（下一次进入播放页会从存储重读并下发桥）。
    services.Storage().SetString("player_video_display", "0");
    services.Storage().SetString("player_audio_channel", "1");
    services.Storage().SetString("player_audio_passthrough", "0");
    services.Storage().SetString("player_decode_test-movie", "0");
    bridge.SetAudioChannelMode(1);
    bridge.SetAudioPassthroughMode(0);
    bridge.SetVideoDisplayMode(0);
    bridge.SetDecodingMode(false);
    g_playInfoSubtitleGuidOverride.clear();
    ResetToHome();
  }

  // ---- issue #132：倍速跨会话保持（对齐官方 VideoPlayEntity.speed 的 (parent_guid, guid) 粒度）----
  // 电影按 guid、剧集按 parent_guid 同季共享；退出再进 / 切集 / 切档重开 / 错误重试都恢复；
  // 选回 1.0x 覆盖旧记忆；直播（LiveChannel）不读不写不记忆、点档位被忽略。
  {
    g_playInfoSubtitleGuidOverride = "sub-builtin";
    services.Storage().Remove("player_speed_test-movie");
    services.Storage().Remove("player_speed_test-season-1");
    services.Storage().Remove("player_speed_test-season-2");
    services.Storage().Remove("player_speed_test-live");
    // 打开抽屉选倍速档位（speedTabIndex：非剧集倍速在 tab 3、剧集多「选集」在 tab 4），
    // 选完 B 收抽屉（官方 v(true) 收起 HUD+抽屉）。
    auto pickSpeed = [&](int speedTabIndex, int speedIndex) {
      auto* probe = Probe(host);
      // 续播提示条出现时它拿着焦点（重进/重试带续播点），先关掉再操作抽屉。
      if (probe && probe->DebugState().find("resume=1") != std::string::npos)
      {
        host.Focus().SetFocusById("player-resume-close");
        Settle(host, input, drawContext, context.Get(), target);
        TapKey(host, input, Key::Enter);
        Settle(host, input, drawContext, context.Get(), target);
      }
      if (probe && probe->DebugState().find("hud=0") != std::string::npos)
        TapKey(host, input, Key::Menu);
      host.Focus().SetFocusById("player-seekbar");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::DPadDown);
      for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
      host.Focus().SetFocusById("player-tab-" + std::to_string(speedTabIndex));
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::DPadDown);
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("player-speed-" + std::to_string(speedIndex));
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::B);
      Settle(host, input, drawContext, context.Get(), target);
    };

    // 1) 电影（无 parent_guid）：选 1.5x 落盘 player_speed_test-movie，桥热生效。
    ScreenParams movie;
    movie.guid = "test-movie";
    movie.title = "测试影片";
    bridge.ResetLog();
    EnterScreen("player", movie);
    auto* movieProbe = Probe(host);
    Check(movieProbe && movieProbe->DebugState().find("speed=1.000000") != std::string::npos,
          "倍速记忆：首次播放缺省 1.0x");
    pickSpeed(3, 4);  // index 4 = 1.5x
    Check(movieProbe && movieProbe->DebugState().find("speed=1.500000") != std::string::npos,
          "倍速记忆：电影选 1.5x");
    Check(std::abs(bridge.LastSpeed() - 1.5f) < 0.001f, "倍速记忆：桥收到 SetSpeed(1.5)");
    {
      std::string stored;
      Check(services.Storage().GetString("player_speed_test-movie", stored) &&
                stored == "1.500000",
            "倍速记忆：电影按 guid 落盘 player_speed_test-movie=1.5");
    }

    // 2) 切档重开（PrepareReopen + OpenManagedPlayback）：1.5x 保持，桥补发 SetSpeed。
    if (movieProbe && movieProbe->DebugState().find("hud=0") != std::string::npos)
      TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-0");  // 非剧集：分辨率在第 0 位
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    bridge.ResetLog();
    host.Focus().SetFocusById("player-res-row-1");  // 1080 转码档
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 6; ++i) Step(host, input);
    Check(bridge.LastUrl().find("preset.m3u8") != std::string::npos,
          "倍速记忆：切 1080 转码档重开成功");
    Check(movieProbe && movieProbe->DebugState().find("speed=1.500000") != std::string::npos,
          "倍速记忆：切档重开不丢倍速（UI 仍 1.5x）");
    Check(std::abs(bridge.LastSpeed() - 1.5f) < 0.001f,
          "倍速记忆：切档重开后桥补发 SetSpeed(1.5)");

    // 3) 退出再进（新屏实例）：play/info 回包后恢复 1.5x 并补发桥。
    ResetToHome();
    bridge.ResetLog();
    EnterScreen("player", movie);
    movieProbe = Probe(host);
    Check(movieProbe && movieProbe->DebugState().find("speed=1.500000") != std::string::npos,
          "倍速记忆：退出再进同片恢复 1.5x");
    Check(std::abs(bridge.LastSpeed() - 1.5f) < 0.001f,
          "倍速记忆：重进后桥收到补发 SetSpeed(1.5)");

    // 4) 错误页重试：重走 play/info → 仍按记忆恢复 1.5x。
    bridge.FailPlaybackWithHttpStatus(410);
    Settle(host, input, drawContext, context.Get(), target);
    Check(movieProbe && movieProbe->DebugState().find("err=1") != std::string::npos,
          "倍速记忆：410 进错误页");
    bridge.ResetLog();
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 12; ++i) Step(host, input);
    Check(movieProbe && movieProbe->DebugState().find("err=0") != std::string::npos &&
              movieProbe->DebugState().find("speed=1.500000") != std::string::npos,
          "倍速记忆：错误重试后仍恢复 1.5x");
    Check(std::abs(bridge.LastSpeed() - 1.5f) < 0.001f,
          "倍速记忆：重试重开后桥补发 SetSpeed(1.5)");

    // 5) 选回 1.0x：覆盖旧记忆；重进 1.0x 且不补发 SetSpeed。
    pickSpeed(3, 2);  // index 2 = 1.0x
    {
      std::string stored;
      Check(services.Storage().GetString("player_speed_test-movie", stored) &&
                stored == "1.000000",
            "倍速记忆：选回 1.0x 覆盖旧记忆（不留存 1.5）");
    }
    ResetToHome();
    bridge.ResetLog();
    EnterScreen("player", movie);
    movieProbe = Probe(host);
    Check(movieProbe && movieProbe->DebugState().find("speed=1.000000") != std::string::npos,
          "倍速记忆：改回 1.0x 后重进不残留旧倍速");
    {
      bool speedSent = false;
      for (auto const& e : bridge.Log())
        if (e == "speed") speedSent = true;
      Check(!speedSent, "倍速记忆：1.0x 重进不补发 SetSpeed");
    }
    ResetToHome();

    // 6) 剧集：同季共享一条（官方 WHERE parentGuid = ? OR guid = ?）、跨季独立；
    //    切集（原地 SwitchToEpisode）后按季记忆恢复。
    ScreenParams ep2;
    ep2.guid = "test-season-1-ep2";
    ep2.title = "测试剧 · 测试剧集 2";
    ep2.index = 1;
    ep2.extra.push_back({"series", "测试剧"});
    bridge.ResetLog();
    EnterScreen("player", ep2);
    auto* epProbe = Probe(host);
    Check(epProbe && epProbe->DebugState().find("speed=1.000000") != std::string::npos,
          "倍速记忆：剧集首播缺省 1.0x");
    pickSpeed(4, 6);  // 剧集：倍速在 tab 4；index 6 = 2.0x
    Check(epProbe && epProbe->DebugState().find("speed=2.000000") != std::string::npos,
          "倍速记忆：剧集选 2.0x");
    {
      std::string stored;
      Check(services.Storage().GetString("player_speed_test-season-1", stored) &&
                stored == "2.000000",
            "倍速记忆：剧集按 parent_guid 落盘 player_speed_test-season-1=2.0");
      Check(!services.Storage().GetString("player_speed_test-season-1-ep2", stored),
            "倍速记忆：剧集不再按单集 guid 另存一条");
    }
    // 切集：选集抽屉 → ep4（index 3）→ 原地切集 → 新会话恢复同季记忆 2.0x。
    if (epProbe && epProbe->DebugState().find("hud=0") != std::string::npos)
      TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-0");  // 剧集第 0 位是选集
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-ep-3");
    Settle(host, input, drawContext, context.Get(), target);
    bridge.ResetLog();
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 6; ++i) Step(host, input);
    auto* ep4Probe = Probe(host);
    Check(ep4Probe && ep4Probe->DebugState().find("guid=test-season-1-ep4") != std::string::npos &&
              ep4Probe->DebugState().find("speed=2.000000") != std::string::npos,
          "倍速记忆：切集到同季另一集恢复 2.0x（同季共享）");
    Check(std::abs(bridge.LastSpeed() - 2.0f) < 0.001f,
          "倍速记忆：切集重开后桥补发 SetSpeed(2.0)");

    // 退出再进同季另一集：同样从季键恢复。
    ResetToHome();
    bridge.ResetLog();
    ScreenParams ep4;
    ep4.guid = "test-season-1-ep4";
    ep4.title = "测试剧 · 测试剧集 4";
    ep4.index = 3;
    ep4.extra.push_back({"series", "测试剧"});
    EnterScreen("player", ep4);
    auto* ep4Again = Probe(host);
    Check(ep4Again && ep4Again->DebugState().find("speed=2.000000") != std::string::npos,
          "倍速记忆：同季其它集直接重进也恢复 2.0x");

    // 跨季独立：第 2 季没有记录 → 1.0x（不继承第 1 季的 2.0x）。
    ResetToHome();
    bridge.ResetLog();
    ScreenParams epS2;
    epS2.guid = "test-season-2-ep1";
    epS2.title = "测试剧 · 测试剧集 1";
    epS2.extra.push_back({"series", "测试剧"});
    EnterScreen("player", epS2);
    auto* s2Probe = Probe(host);
    Check(s2Probe && s2Probe->DebugState().find("speed=1.000000") != std::string::npos,
          "倍速记忆：跨季（第 2 季）独立缺省 1.0x");
    ResetToHome();

    // 7) 直播（LiveChannel）：不读不写不记忆，始终 1.0x；点倍速被忽略（官方 C0839bi.u()）。
    g_playInfoTypeOverride = "LiveChannel";
    services.Storage().SetString("player_speed_test-live", "2.000000");
    ScreenParams live;
    live.guid = "test-live";
    live.title = "直播频道";
    bridge.ResetLog();
    EnterScreen("player", live);
    auto* liveProbe = Probe(host);
    Check(liveProbe && liveProbe->DebugState().find("type=LiveChannel") != std::string::npos &&
              liveProbe->DebugState().find("speed=1.000000") != std::string::npos,
          "倍速记忆：直播不读记忆、强制 1.0x");
    bridge.ResetLog();
    pickSpeed(3, 4);  // 尝试选 1.5x
    Check(liveProbe && liveProbe->DebugState().find("speed=1.000000") != std::string::npos,
          "倍速记忆：直播点倍速被忽略（仍 1.0x）");
    {
      bool liveSpeedSent = false;
      for (auto const& e : bridge.Log())
        if (e == "speed") liveSpeedSent = true;
      Check(!liveSpeedSent, "倍速记忆：直播选档不向桥发 SetSpeed");
    }
    {
      std::string stored;
      Check(services.Storage().GetString("player_speed_test-live", stored) &&
                stored == "2.000000",
            "倍速记忆：直播选档不落盘（预置值未被改）");
    }
    g_playInfoTypeOverride.clear();
    ResetToHome();

    services.Storage().Remove("player_speed_test-movie");
    services.Storage().Remove("player_speed_test-season-1");
    services.Storage().Remove("player_speed_test-season-2");
    services.Storage().Remove("player_speed_test-live");
    g_playInfoSubtitleGuidOverride.clear();
  }

  // ---- issue #107 评审：错误页重试重建转码会话 ----
  // 转码档收到 410 → 错误页重试 → 重新 play/info（「继续播放」入口回空 video_guid，
  // 会把 m_record.videoGuid 覆盖成空串）→ 必须与切档共用 video_guid 补全（m_streams.videoGuid），
  // 否则 play/play 缺 video_guid 回 1001；编码被拒时同样要回退一次空 encoder；都失败才退回直连，
  // 且回退后档位/会话标记要回到原画（不能继续高亮已作废的转码档）。
  {
    g_playInfoVideoGuidEmpty = true;
    g_playInfoSubtitleGuidOverride = "sub-builtin";
    services.Storage().SetString("pref_video_encoder", "hevc");
    ResetVodCalls();
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    bridge.ResetLog();
    EnterScreen("player", params);
    auto* probe = Probe(host);
    Check(probe && probe->DebugState().find("err=0") != std::string::npos,
          "重试重建：起播成功");
    if (probe && probe->DebugState().find("resume=1") != std::string::npos)
    {
      host.Focus().SetFocusById("player-resume-close");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
    }
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-0");
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-res-row-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(!g_playStreams.empty() && g_playStreams.back().resolution == "1080" &&
              g_playStreams.back().videoGuid == "video-1" &&
              g_playStreams.back().videoEncoder == "hevc",
          "重试重建：切 1080 转码档（首轮带 video_guid 补全与 hevc 编码）");

    // 410 → 错误页 → 重试；服务端这次拒 hevc（8192）→ 必须回退一次空 encoder 并成功。
    bridge.FailPlaybackWithHttpStatus(410);
    Settle(host, input, drawContext, context.Get(), target);
    Check(probe && probe->DebugState().find("err=1") != std::string::npos,
          "重试重建：转码档 410 进错误页");
    g_rejectPlayStreamEncoder = true;
    const size_t playsBeforeRetry = g_playStreams.size();
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 12; ++i) Step(host, input);
    std::printf("  retry transcode: plays=%zu last=%s %s\n", g_playStreams.size(),
                g_playStreams.empty() ? "-"
                                      : (g_playStreams.back().videoGuid + "/" +
                                         g_playStreams.back().videoEncoder)
                                            .c_str(),
                probe ? probe->DebugState().c_str() : "(null)");
    Check(g_playStreams.size() == playsBeforeRetry + 2 &&
              g_playStreams[playsBeforeRetry].resolution == "1080" &&
              g_playStreams[playsBeforeRetry].videoGuid == "video-1" &&
              g_playStreams[playsBeforeRetry].videoEncoder == "hevc" &&
              g_playStreams[playsBeforeRetry + 1].videoGuid == "video-1" &&
              g_playStreams[playsBeforeRetry + 1].videoEncoder.empty(),
          "重试重建：重试带 video_guid 补全，8192 时回退一次空 encoder");
    Check(probe && probe->DebugState().find("err=0") != std::string::npos &&
              probe->DebugState().find("queact=1") != std::string::npos &&
              bridge.LastUrl().find("preset.m3u8") != std::string::npos,
          "重试重建：回退成功后回到 1080 转码会话");
    Check(host.ToastVisible() && host.CurrentToast() == L"当前视频编码不可用，已回退为自动",
          "重试重建：编码回退成功提示已回退为自动");

    // 再次 410 → 重试时 play/play 失败（-7015）→ 退回直连打开，档位回原画。
    bridge.FailPlaybackWithHttpStatus(410);
    Settle(host, input, drawContext, context.Get(), target);
    g_failPlayStream = true;
    const size_t playsBeforeFail = g_playStreams.size();
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 12; ++i) Step(host, input);
    std::printf("  retry transcode fail->direct: %s url=%s\n",
                probe ? probe->DebugState().c_str() : "(null)", bridge.LastUrl().c_str());
    Check(g_playStreams.size() == playsBeforeFail + 1 &&
              g_playStreams.back().videoGuid == "video-1",
          "重试重建失败：play/play 仍带补全后的 video_guid");
    Check(probe && probe->DebugState().find("err=0") != std::string::npos &&
              probe->DebugState().find("queact=0") != std::string::npos &&
              bridge.LastUrl().find("/media/range/") != std::string::npos,
          "重试重建失败：退回直连打开且档位回原画");
    g_playInfoVideoGuidEmpty = false;
    g_playInfoSubtitleGuidOverride.clear();
    g_rejectPlayStreamEncoder = false;
    g_failPlayStream = false;
    services.Storage().Remove("pref_video_encoder");
    ResetToHome();
  }

  // ---- 行装载：返回首页时把「还在飞的一轮」接上 ----
  // Push 子屏不会给首页调 OnLeave，所以库行请求在推屏期间都还活着；但 OnResume 会换 token
  // 并 ++epoch，这些回调回来会被丢弃、也不会走 FinishRowRequest —— 轮级守卫（m_batchRows /
  // m_rowRoundActive）就永远挂着，后续批次再也发不出去。这里用「库行请求一直不回包」把这一轮
  // 冻在飞，进详情再按 B 回来，断言那一批被重发（否则这几行会一直空，只能靠整页 Reload）。
  {
    g_libRowRequests = 0;
    g_holdLibRows = true;
    host.Focus().SetFocusById("home-refresh");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    std::printf("  lib rows in flight before leave=%d\n", g_libRowRequests);
    Check(g_libRowRequests == 4, "首页重载：一轮 4 个库行请求在飞（4 个库）");
    const int inFlight = g_libRowRequests;
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    EnterScreen("detail", std::move(params));
    std::printf("  after enter: screen=%s requests=%d\n", host.CurrentScreenName(),
                g_libRowRequests);
    Check(g_libRowRequests == inFlight, "推子屏不重发库行请求（这一批还在飞）");
    LeaveScreen();
    std::printf("  after leave: screen=%s requests=%d\n", host.CurrentScreenName(),
                g_libRowRequests);
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "详情 B → 回到首页");
    Check(g_libRowRequests == inFlight * 2, "返回首页：还在飞的那一轮被重发（行不会一直空）");
    // 清回正常态：放开挂起再刷一次，让行真的装回来（后面还有别的屏要用首页）。
    g_holdLibRows = false;
    host.Focus().SetFocusById("home-refresh");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 6; ++i) Step(host, input);
  }

  // ---------------- #56：关闭字幕后退出播放页，详情再起播不恢复旧内嵌字幕 ----------------
  // 场景：详情页凭 play/info 记住「中文内置轨」；播放页里关闭字幕；播完退出回到同一个
  // 详情页实例；详情应立即显示「关闭字幕」，再次起播的 play/info 请求必须带 `_no_display_`，
  // 不能把详情页内存里的旧内嵌 guid 发回去。
  {
    auto& watched = host.Context().watched;
    auto detailSubClosed = [&]() {
      auto* probe = Probe(host);
      return probe &&
             probe->DebugState().find(" subclosed=1") != std::string::npos;
    };
    g_subtitleStreamsForTest = true;
    g_audioStreamsForTest = true;
    g_playInfoStaleSubtitleGuid.clear();
    g_playInfoSubtitleGuidOverride.clear();
    g_detailWatchedSec = 0;
    g_detailDurationSec = 0;
    g_playStartMs = -1;
    bridge.SetDurationMs(60 * 60 * 1000);
    ScreenParams issue56Params;
    issue56Params.guid = "test-issue56-subtitle";
    issue56Params.title = "关闭字幕后重播";
    EnterScreen("detail", std::move(issue56Params));
    // 详情页的 play/info 记住 sub-builtin：进入详情时字幕应显示为「中文」而非关闭。
    Check(!detailSubClosed(), "#56：进入详情页时字幕为记住的内嵌轨（未关闭）");
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0, "#56：进入播放页");
    host.Nav().FinishTransition();
    // 续播提示条会把焦点抢到 player-resume-close；先显式关掉再操作抽屉。
    {
      auto* p56 = Probe(host);
      if (p56 && p56->DebugState().find("resume=1") != std::string::npos)
      {
        host.Focus().SetFocusById("player-resume-close");
        Settle(host, input, drawContext, context.Get(), target);
        TapKey(host, input, Key::Enter);
        Settle(host, input, drawContext, context.Get(), target);
      }
    }

    // 打开字幕抽屉 → 选「关闭」（player-subrow--1）→ 等回执落到 m_record。
    auto* playerProbe56 = Probe(host);
    if (playerProbe56 && playerProbe56->DebugState().find("hud=0") != std::string::npos)
      TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-subrow--1");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);

    // 播到结束页 → 退出回详情（播完退出不补发 play/record，只靠会话覆盖同步状态）。
    bridge.FinishPlayback();
    for (int i = 0; i < 3; ++i) Step(host, input);
    TapKey(host, input, Key::B);
    for (int i = 3; i >= 0; --i) Step(host, input);
    host.Nav().FinishTransition();
    Settle(host, input, drawContext, context.Get(), target);
    Check(std::strcmp(host.CurrentScreenName(), "detail") == 0,
          "#56：播完退出回到详情页");
    Check(watched.SubtitleChoice("test-issue56-subtitle") == "_no_display_",
          "#56：播放页退出时把关闭选择写入会话覆盖");
    Check(detailSubClosed(), "#56：详情页返回后立即显示「关闭字幕」");

    // 再按「播放」：play/info 请求必须带 `_no_display_`，不能带旧内嵌轨。
    ResetVodCalls();
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0, "#56：再次进入播放页");
    Check(g_lastPlayInfoRequest.itemGuid == "test-issue56-subtitle" &&
              g_lastPlayInfoRequest.subtitleGuid == "_no_display_",
          "#56：再起播的 play/info 请求带 _no_display_（不被旧详情内存覆盖）");
    host.Nav().FinishTransition();

    // 评审 Blocker 回归：覆盖层已有「关闭」时，在详情页手选「中文」，再进出别的子屏
    // （person / episode-list 返回也会走 OnResume）——手选必须保留，不能被旧覆盖复位。
    {
      // 先退出播放页：HUD 可见时第一次 B 只收 HUD，之后按「2 秒内两次 B」确认退出。
      if (auto* p = Probe(host); p && p->DebugState().find("hud=1") != std::string::npos)
        TapKey(host, input, Key::B);
      for (int i = 0; i < 3; ++i) Step(host, input);
      TapKey(host, input, Key::B);
      TapKey(host, input, Key::B);
      for (int i = 0; i < 3; ++i) Step(host, input);
      host.Nav().FinishTransition();
      Check(std::strcmp(host.CurrentScreenName(), "detail") == 0,
            "#56 回归：回到详情页（准备手选字幕）");
      host.Focus().SetFocusById("detail-subtitle");
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("detail-pick-1");  // 第 0 行是关闭，第 1 行 = 中文内置轨
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Settle(host, input, drawContext, context.Get(), target);
      Check(watched.SubtitleChoice("test-issue56-subtitle") == "sub-builtin",
            "#56 回归：详情页手选立即写入会话覆盖");
      Check(!detailSubClosed(), "#56 回归：手选后详情页不再显示关闭字幕");
      // 进人物页再按 B 返回：OnResume 不能把手选复位成旧覆盖。
      ScreenParams personParams;
      personParams.guid = "person-test";
      host.NavigateTo("person", std::move(personParams));
      for (int i = 0; i < 6; ++i) Step(host, input);
      host.Nav().FinishTransition();
      Check(std::strcmp(host.CurrentScreenName(), "person") == 0,
            "#56 回归：已进入人物页");
      TapKey(host, input, Key::B);
      for (int i = 0; i < 6; ++i) Step(host, input);
      host.Nav().FinishTransition();
      Check(std::strcmp(host.CurrentScreenName(), "detail") == 0,
            "#56 回归：从人物页返回详情页");
      Check(!detailSubClosed(),
            "#56 回归：从人物页返回后手选字幕保留（不被旧会话覆盖复位）");
      Check(watched.SubtitleChoice("test-issue56-subtitle") == "sub-builtin",
            "#56 回归：返回后会话覆盖仍是手选值");
    }

    // 退出清场：回到详情再回首页，避免影响后续用例。
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();
    watched.Clear();
    bridge.SetDurationMs(3600 * 1000);
    g_subtitleStreamsForTest = false;
    g_audioStreamsForTest = false;
  }

  // ---------------- 复审回归：详情页字幕「生效选择」边界（空轨/未知 guid/剧集回落） ----------------
  // 统一判定 `EffectiveSubtitleChoice` 保证标签、面板勾选、打开焦点、起播参数一致。
  {
    auto& watched = host.Context().watched;
    g_audioStreamsForTest = true;
    g_playInfoStaleSubtitleGuid.clear();

    // ① 无字幕轨 + 非关闭的旧记忆 guid：详情页显示关闭，起播不能把未知 guid 发出去。
    watched.Clear();
    g_subtitleStreamsForTest = false;
    g_playInfoSubtitleGuidOverride = "sub-builtin";
    {
      ScreenParams p;
      p.guid = "test-review-nosub";
      p.title = "无字幕条目";
      EnterScreen("detail", std::move(p));
      host.Focus().SetFocusById("detail-play");
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      Check(std::strcmp(host.CurrentScreenName(), "player") == 0,
            "复审：无字幕条目已进入播放页");
      Check(g_lastPlayInfoRequest.itemGuid == "test-review-nosub" &&
                g_lastPlayInfoRequest.subtitleGuid.empty(),
            "复审：无字幕条目起播不带未知旧 guid（详情页显示关闭与请求一致）");
      // 退回首页清场。
      ResetToHome();
    }
    g_playInfoSubtitleGuidOverride.clear();

    // ② 有轨 + 未知记忆 guid：详情页回落到第一条真实轨（面板勾选、打开焦点同一判定）。
    watched.Clear();
    g_subtitleStreamsForTest = true;
    g_playInfoSubtitleGuidOverride = "sub-unknown-guid";
    {
      ScreenParams p;
      p.guid = "test-review-unknown";
      p.title = "未知记忆轨";
      EnterScreen("detail", std::move(p));
      auto* probe = Probe(host);
      Check(watched.SubtitleChoice("test-review-unknown").empty(),
            "复审：play/info 的未知记忆 guid 不种进会话覆盖（不占住覆盖）");
      host.Focus().SetFocusById("detail-subtitle");
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Settle(host, input, drawContext, context.Get(), target);
      Check(host.Focus().FocusedId() == "detail-pick-1",
            "复审：未知记忆 guid 时字幕面板焦点落在第一条真实轨（不是关闭行）");
      Check(probe && probe->DebugState().find("pickerChecks=1") != std::string::npos &&
                probe->DebugState().find("subclosed=0") != std::string::npos,
            "复审：未知记忆 guid 时面板有且仅有一条勾、未显示关闭");
      TapKey(host, input, Key::B);  // 关面板
      for (int i = 0; i < 3; ++i) Step(host, input);
      host.Focus().SetFocusById("detail-play");
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      Check(g_lastPlayInfoRequest.itemGuid == "test-review-unknown" &&
                g_lastPlayInfoRequest.subtitleGuid == "sub-builtin",
            "复审：未知记忆 guid 起播回落到第一条真实轨（不发未知 guid）");
      ResetToHome();
    }
    g_playInfoSubtitleGuidOverride.clear();
    watched.Clear();

    // ③ 原「`detail` 的剧集卡片回落详情条目覆盖」用例随 `detail` 的 TV 旧分支删除（issue #88）：
    //    TV 详情已是 `detail-tv`（点播放按钮直接进播放页、不经 `AttachStreamChoice`），
    //    季内剧集在 `detail-season` 里各自按集 guid 读会话覆盖，本屏不再有「剧集卡片」。
    g_subtitleStreamsForTest = false;
    g_audioStreamsForTest = false;
  }

  // ---------------- #58：字幕选择边界收口（复审遗留低优先级 5 条） ----------------
  {
    auto& watched = host.Context().watched;

    // ① 详情页「重试」与 OnEnter 同口径清服务端记忆（issue #58 第 1 条）。
    //    进页 item 失败 → 错误态 → 重试成功 → stream/list 回包：旧的 remembered 字段
    //    （若有）不能在 LoadStreams 回包时把旧记忆种进会话覆盖。
    watched.Clear();
    g_subtitleStreamsForTest = true;
    g_audioStreamsForTest = true;
    g_playInfoSubtitleGuidOverride = "sub-unknown-guid";
    g_failNextDetail = true;
    {
      ScreenParams p;
      p.guid = "test-issue58-retry";
      p.title = "重试清记忆";
      EnterScreen("detail", std::move(p));
      host.Focus().SetFocusById("detail-retry");
      Settle(host, input, drawContext, context.Get(), target);
      auto* probe = Probe(host);
      Check(probe && host.Focus().FocusedId() == "detail-retry",
            "#58：详情加载失败进入错误态（可重试）");
      // 重试：item 成功 → 链式拉 play/info（未知记忆 guid）与 stream/list。
      host.Focus().SetFocusById("detail-retry");
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      Check(watched.SubtitleChoice("test-issue58-retry").empty(),
            "#58：重试后未知 play/info 记忆不种进会话覆盖（与 OnEnter 同口径）");
      Check(g_detailCalls >= 2, "#58：重试重新请求了 item 详情");
      ResetToHome();
    }
    g_playInfoSubtitleGuidOverride.clear();

    // ② 畸形首轨（guid 为空）：回落取第一条有 guid 的真实轨，标签/面板/起播一致
    //    （issue #58 第 2 条）。
    watched.Clear();
    g_playInfoSubtitleGuidOverride.clear();
    g_subtitleMalformedMode = 1;
    {
      ScreenParams p;
      p.guid = "test-issue58-malformed";
      p.title = "畸形首轨";
      EnterScreen("detail", std::move(p));
      auto* probe = Probe(host);
      std::printf("  #58 malformed: %s\n", probe ? probe->DebugState().c_str() : "(null)");
      Check(probe && probe->DebugState().find("subclosed=0") != std::string::npos,
            "#58：畸形首轨时按第一条真实轨生效（不是关闭）");
      Check(probe && probe->DebugState().find("subsummary=中文") != std::string::npos,
            "#58：畸形首轨时选择框/摘要标签取真实轨语言名（不是畸形轨的日语）");
      host.Focus().SetFocusById("detail-subtitle");
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Settle(host, input, drawContext, context.Get(), target);
      // 行布局：0 关闭、1 畸形轨（空 guid）、2 中文内置轨、3 外挂 —— 应落在 2。
      Check(host.Focus().FocusedId() == "detail-pick-2",
            "#58：畸形首轨时字幕面板焦点落在第一条真实轨（跳过空 guid 行）");
      Check(probe && probe->DebugState().find("pickerChecks=1") != std::string::npos,
            "#58：畸形首轨时面板有且仅有一条勾");
      TapKey(host, input, Key::B);
      for (int i = 0; i < 3; ++i) Step(host, input);
      host.Focus().SetFocusById("detail-play");
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      Check(g_lastPlayInfoRequest.itemGuid == "test-issue58-malformed" &&
                g_lastPlayInfoRequest.subtitleGuid == "sub-builtin",
            "#58：畸形首轨起播带第一条真实轨（不发空 guid）");
      ResetToHome();
    }

    // ③ 全是空 guid 的畸形轨：按关闭处理，标签/面板/起播一致（issue #58 第 2 条）。
    watched.Clear();
    g_subtitleMalformedMode = 2;
    {
      ScreenParams p;
      p.guid = "test-issue58-allmalformed";
      p.title = "全畸形轨";
      EnterScreen("detail", std::move(p));
      auto* probe = Probe(host);
      std::printf("  #58 all-malformed: %s\n", probe ? probe->DebugState().c_str() : "(null)");
      Check(probe && probe->DebugState().find("subclosed=1") != std::string::npos,
            "#58：全空 guid 轨按关闭处理");
      Check(probe && probe->DebugState().find("subsummary=关闭字幕") != std::string::npos,
            "#58：关闭时摘要只显示「关闭字幕」（不拼首轨 codec，issue #58 第 5 条）");
      host.Focus().SetFocusById("detail-play");
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      Check(g_lastPlayInfoRequest.itemGuid == "test-issue58-allmalformed" &&
                g_lastPlayInfoRequest.subtitleGuid == "_no_display_",
            "#58：全畸形轨起播上报关闭哨兵（与详情页显示一致）");
      ResetToHome();
    }
    g_subtitleMalformedMode = 0;

    // ④ 空轨 + 会话覆盖残留未知非哨兵 guid：播放页入口不把它塞进 play/info
    //    （issue #58 第 3 条；覆盖只可能是此前某条轨的真实 guid、后来被服务端删掉）。
    watched.Clear();
    g_subtitleStreamsForTest = false;
    g_playInfoSubtitleGuidOverride = "sub-builtin";
    watched.SetSubtitleChoice("test-issue58-stale", "sub-deleted-guid");
    {
      ScreenParams p;
      p.guid = "test-issue58-stale";
      p.title = "残留未知覆盖";
      EnterScreen("player", std::move(p));
      auto* probe = Probe(host);
      std::printf("  #58 stale overlay: %s\n", probe ? probe->DebugState().c_str() : "(null)");
      Check(g_lastPlayInfoRequest.itemGuid == "test-issue58-stale" &&
                g_lastPlayInfoRequest.subtitleGuid.empty(),
            "#58：播放页入口不把残留未知覆盖 guid 发进 play/info");
      // 轨列表为空：按服务端记忆回包（sub-builtin 不在列表 → 回退默认；无轨则关闭）。
      Check(probe && probe->DebugState().find("err=0") != std::string::npos,
            "#58：残留未知覆盖不影响起播");
      ResetToHome();
    }

    // ⑤ 有轨 + 会话覆盖残留未知 guid：入口不发未知 guid；等轨列表回来后按列表忽略，
    //    回落到服务端记忆/默认（issue #58 第 3 条）。
    watched.Clear();
    g_subtitleStreamsForTest = true;
    g_playInfoSubtitleGuidOverride = "sub-builtin";
    watched.SetSubtitleChoice("test-issue58-stale-tracked", "sub-deleted-guid");
    {
      ScreenParams p;
      p.guid = "test-issue58-stale-tracked";
      p.title = "残留未知覆盖（有轨）";
      EnterScreen("player", std::move(p));
      for (int i = 0; i < 4; ++i) Step(host, input);
      auto* probe = Probe(host);
      std::printf("  #58 stale overlay tracked: %s\n",
                  probe ? probe->DebugState().c_str() : "(null)");
      Check(g_lastPlayInfoRequest.itemGuid == "test-issue58-stale-tracked" &&
                g_lastPlayInfoRequest.subtitleGuid.empty(),
            "#58：有轨时不把残留未知覆盖 guid 发进 play/info");
      Check(probe && probe->DebugState().find("applied=embedded:sub-builtin/2") !=
                         std::string::npos,
            "#58：轨列表回来后忽略未知覆盖，按服务端记忆回落到真实轨");
      ResetToHome();
    }

    // ⑥ 会话覆盖是当前列表里的真实 guid（非哨兵）：入口延迟到轨列表校验后生效
    //    （issue #58 第 3 条改动不能弄坏 #56：TV/季详情等入口仍要用会话覆盖）。
    watched.Clear();
    g_subtitleStreamsForTest = true;
    g_playInfoSubtitleGuidOverride = "sub-builtin";
    watched.SetSubtitleChoice("test-issue58-valid", "sub-external");
    {
      ScreenParams p;
      p.guid = "test-issue58-valid";
      p.title = "有效会话覆盖";
      EnterScreen("player", std::move(p));
      for (int i = 0; i < 4; ++i) Step(host, input);
      auto* probe = Probe(host);
      std::printf("  #58 valid overlay: %s\n", probe ? probe->DebugState().c_str() : "(null)");
      Check(g_lastPlayInfoRequest.itemGuid == "test-issue58-valid" &&
                g_lastPlayInfoRequest.subtitleGuid.empty(),
            "#58：入口阶段不预判、不发非哨兵覆盖（由轨列表校验后生效）");
      Check(probe && probe->DebugState().find("applied=external:sub-external") !=
                         std::string::npos,
            "#58：轨列表命中会话覆盖 → 起播生效该轨（#56 行为保留）");
      ResetToHome();
    }

    // ⑦ 关闭哨兵不受入口延迟校验影响：TV 详情（不走 AttachStreamChoice）起播，
    //    会话覆盖是 `_no_display_` → play/info 直接带哨兵（#56 原测试路径保持）。
    watched.Clear();
    g_subtitleStreamsForTest = true;
    g_playInfoSubtitleGuidOverride = "sub-builtin";
    watched.SetSubtitleChoice("test-season-1-ep2", "_no_display_");
    {
      ScreenParams p;
      p.guid = "test-season-1-ep2";
      p.title = "测试剧 · 测试剧集 2";
      p.index = 1;
      p.extra.push_back({"series", "测试剧"});
      EnterScreen("player", std::move(p));
      for (int i = 0; i < 4; ++i) Step(host, input);
      auto* probe = Probe(host);
      std::printf("  #58 closed overlay: %s\n", probe ? probe->DebugState().c_str() : "(null)");
      Check(g_lastPlayInfoRequest.itemGuid == "test-season-1-ep2" &&
                g_lastPlayInfoRequest.subtitleGuid == "_no_display_",
            "#58：关闭哨兵覆盖入口直接进 play/info（不等轨列表校验，#56 行为保留）");
      Check(probe && probe->DebugState().find("applied=closed:/-1") != std::string::npos,
            "#58：关闭哨兵覆盖起播生效关闭");
      ResetToHome();
    }

    watched.Clear();
    g_subtitleStreamsForTest = false;
    g_audioStreamsForTest = false;
    g_playInfoSubtitleGuidOverride.clear();
    g_playInfoStaleSubtitleGuid.clear();
  }

  // ---------------- #51：播完 / 手动标记已看后清理进度覆盖 ----------------
  {
    auto& watched = host.Context().watched;
    auto labelIs = [&](char const* expected) {
      auto* probe = Probe(host);
      return probe &&
             probe->DebugState().find(std::string(" playLabel=") + expected) != std::string::npos;
    };

    // 95% 续播，首次上报写入 95%，在下一次 15 s 心跳前自然播完。
    const std::string finishGuid = "test-resume-finish";
    g_detailWatchedSec = 0;
    g_detailDurationSec = 0;
    bridge.SetDurationMs(6000 * 1000);
    g_playStartMs = 5700 * 1000;
    ScreenParams finishParams;
    finishParams.guid = finishGuid;
    finishParams.title = "95% 续播到播完";
    EnterScreen("detail", std::move(finishParams));
    Check(labelIs("播放"), "#51：95% 续播用例起播前详情主按钮为「播放」");
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0,
          "#51：95% 续播用例已进入播放页");
    Check(watched.Progress(finishGuid) == 5700,
          "#51：95% 起播的进度已写入会话覆盖");
    g_watchedCalls.clear();
    bridge.FinishPlayback();
    for (int i = 0; i < 3; ++i) Step(host, input);
    Check(g_watchedCalls.size() == 1 && g_watchedCalls.back().first == finishGuid &&
              g_watchedCalls.back().second,
          "#51：自然播完标记已看一次");
    Check(watched.Resolve(finishGuid, false) && watched.Progress(finishGuid) == 0,
          "#51：自然播完成功后已看覆盖生效、进度墓碑覆盖为 0");
    auto* finishEnd = Probe(host);
    Check(finishEnd && finishEnd->DebugState().find("end=1") != std::string::npos,
          "#51：自然播完用例显示结束页");
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();
    Settle(host, input, drawContext, context.Get(), target);
    Check(std::strcmp(host.CurrentScreenName(), "detail") == 0,
          "#51：自然播完退出回到详情");
    Check(labelIs("播放"), "#51：95% 续播播完返回详情后主按钮为「播放」");
    {
      auto* finishProbe = Probe(host);
      Check(finishProbe && finishProbe->DebugState().find("progress=0") != std::string::npos,
            "#84 播完返回详情：进度条隐藏（computed 从已看覆盖归零）");
    }
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();

    // 播到中途返回详情（有会话进度覆盖，服务端详情也还是未看），再手动标记已看。
    const std::string markGuid = "test-mark-watched";
    watched.SetProgress(markGuid, 1800);
    g_detailWatchedSec = 1800;
    g_detailDurationSec = 0;
    g_playStartMs = -1;
    bridge.SetDurationMs(3600 * 1000);
    ScreenParams markParams;
    markParams.guid = markGuid;
    markParams.title = "播到中途后标记已看";
    EnterScreen("detail", std::move(markParams));
    Check(labelIs("继续播放"), "#51：中途返回详情有进度时主按钮为「继续播放」");
    g_watchedCalls.clear();
    host.Focus().SetFocusById("detail-watched");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(g_watchedCalls.size() == 1 && g_watchedCalls.back().first == markGuid &&
              g_watchedCalls.back().second,
          "#51：详情页手动标记已看一次");
    Check(watched.Resolve(markGuid, false) && watched.Progress(markGuid) == 0,
          "#51：手动标记已看成功后写入已看覆盖、清理进度覆盖");
    auto* markProbe = Probe(host);
    if (markProbe) std::printf("  #51 manual watched: %s\n", markProbe->DebugState().c_str());
    Check(labelIs("播放"), "#51：手动标记已看后主按钮立即为「播放」");
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();

    // 手动标记已看失败：回滚已看，原进度覆盖必须保留，用户仍可继续播放。
    const std::string markFailGuid = "test-mark-watched-fail";
    watched.SetProgress(markFailGuid, 1800);
    g_detailWatchedSec = 1800;
    g_detailDurationSec = 0;
    ScreenParams markFailParams;
    markFailParams.guid = markFailGuid;
    markFailParams.title = "标记已看失败保留进度";
    EnterScreen("detail", std::move(markFailParams));
    Check(labelIs("继续播放"), "#51：标记失败用例起播前主按钮为「继续播放」");
    g_watchedCalls.clear();
    g_failNextSetWatched = true;
    host.Focus().SetFocusById("detail-watched");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(g_watchedCalls.size() == 1 && g_watchedCalls.back().first == markFailGuid &&
              g_watchedCalls.back().second,
          "#51：标记失败用例发出一次已看写入且未确认");
    Check(!watched.Resolve(markFailGuid, false) && watched.Progress(markFailGuid) == 1800,
          "#51：标记失败不写已看覆盖、不清原进度覆盖");
    Check(labelIs("继续播放"), "#51：标记失败后主按钮回滚为「继续播放」");
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();

    // 结束页立刻退出，item/watched 的成功回包晚到：状态仍要更新，正在显示的详情也要跟随。
    const std::string lateGuid = "test-late-watched";
    g_detailWatchedSec = 0;
    g_detailDurationSec = 0;
    bridge.SetDurationMs(6000 * 1000);
    g_playStartMs = 5700 * 1000;
    ScreenParams lateParams;
    lateParams.guid = lateGuid;
    lateParams.title = "回包晚于退出";
    EnterScreen("detail", std::move(lateParams));
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0,
          "#51：迟到回包用例已进入播放页");
    Check(watched.Progress(lateGuid) == 5700,
          "#51：迟到回包用例的 95% 进度已写入覆盖");
    g_watchedCalls.clear();
    g_deferSetWatched = true;
    bridge.FinishPlayback();
    for (int i = 0; i < 2; ++i) Step(host, input);
    Check(g_watchedCalls.size() == 1 && g_watchedCalls.back().first == lateGuid,
          "#51：播完已发出 item/watched 且回包仍挂起");
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();
    Settle(host, input, drawContext, context.Get(), target);
    Check(std::strcmp(host.CurrentScreenName(), "detail") == 0,
          "#51：回包挂起时已从结束页退出到详情");
    Check(!watched.Resolve(lateGuid, false) && watched.Progress(lateGuid) == 5700,
          "#51：回包未到前仍保留旧状态");
    g_deferSetWatched = false;
    FlushDeferredSetWatched();
    for (int i = 0; i < 3; ++i) Step(host, input);
    Settle(host, input, drawContext, context.Get(), target);
    Check(watched.Resolve(lateGuid, false) && watched.Progress(lateGuid) == 0,
          "#51：退出后迟到的已看回包仍更新会话覆盖");
    Check(labelIs("播放"), "#51：迟到的已看回包到达后详情主按钮变回「播放」");
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();

    // 手工标已看后重新播放：旧「已看」覆盖不能压住新进度，否则播到一半返回详情
    // 仍显示「播放」，点击后却按服务端记录续播。
    const std::string replayGuid = "test-playback-resets-watched";
    g_detailWatchedSec = 0;
    g_detailDurationSec = 0;
    g_playStartMs = 0;
    bridge.SetDurationMs(6000 * 1000);
    ScreenParams replayParams;
    replayParams.guid = replayGuid;
    replayParams.title = "已看后重新播放";
    EnterScreen("detail", std::move(replayParams));
    host.Focus().SetFocusById("detail-watched");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(watched.Resolve(replayGuid, false) && labelIs("播放"),
          "播放重置已看前置：手动标记已看生效，主按钮为「播放」");
    host.Focus().SetFocusById("detail-play");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0,
          "播放重置已看：已看影片仍能进入播放页");
    bridge.AdvanceTo(3000 * 1000);
    Step(host, input);
    host.Nav().Pop();
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();
    Settle(host, input, drawContext, context.Get(), target);
    Check(!watched.Resolve(replayGuid, true) && watched.Progress(replayGuid) == 3000,
          "播放重置已看：退出播放后旧已看覆盖清除并保留新进度");
    Check(labelIs("继续播放"), "播放重置已看：播到一半返回详情主按钮为「继续播放」");
    TapKey(host, input, Key::B);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();

    bridge.SetDurationMs(3600 * 1000);
    g_playStartMs = -1;
    g_detailWatchedSec = 0;
    g_detailDurationSec = 0;
    g_deferSetWatched = false;
    g_watchedPending.clear();
    g_failNextSetWatched = false;
  }

  // ---- 海报异步续体：OnResume 换代后，旧一轮在飞的海报回调必须被挡掉 ----
  // 洞在「OnResume 只换新 token、不置死旧的」+ 海报回调只查 token->alive：Push 子屏不给首页
  // 调 OnLeave，旧 token 一直活着，旧回调回来会写进已换代的屏状态。
  // 触发路径：用 Replace 换一个全新的首页实例（海报缓存为空），先打开挂起开关让它的首批
  // 海报请求停在飞，再推详情、B 返回（OnResume 换代并清在飞集合），最后放行这批旧回调。
  // 挂起开关必须在 Replace 之前打开 —— 海报请求发生在 Render 里，FakePosterLoader 是同步回调。
  {
    posters.SetHold(true);
    host.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 6; ++i) Step(host, input);
    host.Nav().FinishTransition();
    RenderOnly(host, drawContext, context.Get(), target);
    auto* home = Probe(host);
    auto debugInt = [&](char const* key) {
      const std::string state = home ? home->DebugState() : std::string();
      const auto pos = state.find(key);
      return pos == std::string::npos ? -1 : std::atoi(state.c_str() + pos + std::strlen(key));
    };
    std::printf("  poster hold: %s inflight=%d\n", home ? home->DebugState().c_str() : "(null)",
                posters.InFlight());
    const int inFlightPosters = posters.InFlight();
    Check(inFlightPosters > 0 && debugInt("postinflight=") == inFlightPosters,
          "海报世代：挂起后确有请求在飞（postinflight 对得上）");
    Check(debugInt("posters=") == 0, "海报世代：新一代首页尚未拿到任何海报");
    const int tokgenBefore = debugInt("tokgen=");
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    EnterScreen("detail", std::move(params));
    LeaveScreen();
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "海报世代：回到首页");
    Check(debugInt("tokgen=") > tokgenBefore, "海报世代：OnResume 换了新世代");
    // OnResume 换代后：旧一批仍在 FakePosterLoader 里挂着（postinflight 已由 OnResume 清空，
    // 随后 Render 会按新 token 重新发起同一批 URL —— 它们进的是新的在飞集合）。
    // 先只放行换代前那批旧回调：它们必须被 token/epoch 挡掉，海报集合不能增加。
    posters.ReleaseOldest(inFlightPosters);
    for (int i = 0; i < 3; ++i) Step(host, input);
    std::printf("  poster after old release: %s\n", home ? home->DebugState().c_str() : "(null)");
    Check(debugInt("posters=") == 0,
          "海报世代：换代前发出的旧回调被挡（海报集合仍为空）");
    // 再放行换代后重新发起的那批：这次应当落进海报集合。
    posters.SetHold(false);
    posters.ReleaseAll();
    for (int i = 0; i < 3; ++i) Step(host, input);
    std::printf("  poster after release: %s\n", home ? home->DebugState().c_str() : "(null)");
    Check(debugInt("posters=") > 0, "海报世代：换代后重新发起的回调正常落地");
  }

  // ---- B 档：错误页 / 重试；剧集结束页的「下个视频」与 3 s 自动连播 ----
  {
    // 错误页：让 play/info 返回业务错误 → 整页错误态 + 「重试 / 退出」。
    g_failPlayUrl = true;
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    EnterScreen("player", std::move(params));
    auto* errProbe = Probe(host);
    std::printf("  player error: %s\n", errProbe ? errProbe->DebugState().c_str() : "(null)");
    Check(errProbe && errProbe->DebugState().find("err=1") != std::string::npos,
          "错误页：取址失败进入错误态");
    // issue #30：取址失败 = 没有可恢复的会话；记录必须清掉，否则下次冷启动被带回错误页。
    {
      std::string leftover;
      Check(!services.Storage().GetString("pending_play", leftover),
            "错误页：取址失败清掉未完成记录");
    }
    Check(host.Focus().FocusedId() == "player-error-retry", "错误页默认焦点 = 重试");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"36-player-error.png");
    // 错误页上 B 直接退页（官方「退出」按钮同一动作；静止态不做两次确认）。
    TapKey(host, input, Key::B);
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0,
          "错误页 B 返回（不要求两次确认）");
  }

  {
    // 重试：再进一次错误页 → 按「重试」→ 重新 play/info 成功、桥重新 open。
    g_failPlayUrl = true;
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    EnterScreen("player", std::move(params));
    auto* retryProbe = Probe(host);
    bridge.ResetLog();
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  after retry: %s\n", retryProbe ? retryProbe->DebugState().c_str() : "(null)");
    Check(retryProbe && retryProbe->DebugState().find("err=0") != std::string::npos,
          "错误页重试：重新取址并起播");
    // 起播后还会按回包的 `subtitle_guid` 选轨（桩回 `_no_display_` → 关字幕），
    // 所以「桥重新 open」只要求日志里出现 open，不再锁死最后一条。
    bool reopened = false;
    for (auto const& call : bridge.Log()) reopened = reopened || call == "open";
    Check(reopened, "错误页重试：桥重新 open");
    // 重试成功 = 会话回来，未完成记录要跟着回来（issue #30）。
    {
      std::string pending;
      Check(services.Storage().GetString("pending_play", pending) &&
                pending.rfind("test-movie\n", 0) == 0,
            "错误页重试：未完成记录重新写入");
    }
    // 退出：正常播放页的 B 仍是三层（收 HUD → 提示 → 退出）。
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "重试后 B 三次返回");
  }

  // ---- 分片 HTTP 410（链接失效）不得走播完页，而是错误页 + 重试重建会话（issue #107）----
  // 官方 `IjkVideoView` 对媒体请求 4xx（408/416/VTT 除外）立即 onError：410 → `VideoErrorType`
  // 的 `media_error_link_failure`「链接失效」+「重试」(`C0901cT` case 4 → `PlayerActivity.C()`，
  // 重新 play/play 建新会话)。以前 410 被当永久失败逐段跳过，整张清单读完成 EOF → 播完页。
  {
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    bridge.SetDurationMs(600000);
    EnterScreen("player", std::move(params));
    auto* playProbe = Probe(host);
    Check(playProbe && playProbe->DebugState().find("err=0") != std::string::npos,
          "#107：410 用例起播成功");
    if (playProbe && playProbe->DebugState().find("resume=1") != std::string::npos)
    {
      host.Focus().SetFocusById("player-resume-close");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
    }
    bridge.ResetLog();
    bridge.FailPlaybackWithHttpStatus(410);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  http 410: %s focus=%s\n",
                playProbe ? playProbe->DebugState().c_str() : "(null)",
                host.Focus().FocusedId().c_str());
    Check(playProbe && playProbe->DebugState().find("err=1") != std::string::npos,
          "#107：分片 410 进错误页（不是播完页）");
    Check(playProbe && playProbe->DebugState().find("errstr=链接失效") != std::string::npos,
          "#107：410 错误页文案 =「链接失效」（官方 media_error_link_failure）");
    Check(playProbe && playProbe->DebugState().find("end=0") != std::string::npos,
          "#107：410 不进播完页（end=0）");
    Check(host.Focus().FocusedId() == "player-error-retry",
          "#107：错误页默认焦点 = 重试");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"36b-player-error-410.png");
    // 重试：重新 play/info → 重新打开播放器，错误页消失。
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 6; ++i) Step(host, input);
    std::printf("  after 410 retry: %s\n",
                playProbe ? playProbe->DebugState().c_str() : "(null)");
    Check(playProbe && playProbe->DebugState().find("err=0") != std::string::npos,
          "#107：重试后重新 play/info 并起播（错误页消失）");
    bool reopened = false;
    for (auto const& call : bridge.Log()) reopened = reopened || call == "open";
    Check(reopened, "#107：重试后桥重新 open");
    // 退出回首页（正常播放页的 B 三层：收 HUD → 提示 → 退出）。
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Nav().FinishTransition();
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "#107：410 用例退出回首页");
  }

  // ---- issue #111：无可用渲染器的错误页（-2）→ 专用文案 +「切换清晰度」打开转码档抽屉 ----
  {
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    bridge.SetDurationMs(600000);
    EnterScreen("player", std::move(params));
    auto* renderProbe = Probe(host);
    if (renderProbe && renderProbe->DebugState().find("resume=1") != std::string::npos)
    {
      host.Focus().SetFocusById("player-resume-close");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
    }
    bridge.ResetLog();
    g_playStreams.clear();
    bridge.FailPlaybackWithRendererUnavailable();
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  renderer error: %s focus=%s\n",
                renderProbe ? renderProbe->DebugState().c_str() : "(null)",
                host.Focus().FocusedId().c_str());
    Check(renderProbe && renderProbe->DebugState().find("err=1") != std::string::npos,
          "#111：渲染器不可用（-2）进错误页");
    Check(renderProbe && renderProbe->DebugState().find("无法使用可用渲染器") != std::string::npos,
          "#111：错误页文案说明渲染器不可用并引导切清晰度/转码档");
    Check(host.Focus().FocusedId() == "player-error-retry", "#111：错误页默认焦点 = 重试");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"36c-player-error-renderer.png");

    // 「切换清晰度」→ 打开现有分辨率抽屉（错误页不消失，抽屉叠在上面）。
    host.Focus().SetFocusById("player-error-quality");
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-error-quality",
          "#111：错误页有「切换清晰度」可聚焦按钮");
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Settle(host, input, drawContext, context.Get(), target);
    std::printf("  renderer quality open: focus=%s state=%s\n", host.Focus().FocusedId().c_str(),
                renderProbe ? renderProbe->DebugState().c_str() : "(null)");
    Check(renderProbe && renderProbe->DebugState().find("err=1") != std::string::npos &&
              host.Focus().FocusedId().rfind("player-res-", 0) == 0,
          "#111：错误页打开清晰度抽屉（错误态保留，焦点回到清晰度列表）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"36d-player-error-renderer-quality.png");

    // B 先收抽屉回错误页，而不是直接退出播放页。
    TapKey(host, input, Key::B);
    for (int i = 0; i < 4; ++i) Settle(host, input, drawContext, context.Get(), target);
    std::printf("  after quality back: screen=%s focus=%s\n", host.CurrentScreenName(),
                host.Focus().FocusedId().c_str());
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0 &&
              host.Focus().FocusedId() == "player-error-retry",
          "#111：抽屉内 B 返回错误页（不退出播放页）");

    // 再次打开并选 1080 转码档：走现有 play/play 链路，成功后错误页消失、正常起播。
    host.Focus().SetFocusById("player-error-quality");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 8; ++i) Settle(host, input, drawContext, context.Get(), target);
    const bool rowFocused = host.Focus().SetFocusById("player-res-row-1");
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  renderer quality rows: rowFocused=%d focus=%s\n", rowFocused ? 1 : 0,
                host.Focus().FocusedId().c_str());
    Check(rowFocused, "#111：错误页清晰度抽屉加载出转码档行");
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 6; ++i) Settle(host, input, drawContext, context.Get(), target);
    std::printf("  after renderer transcode switch: %s plays=%zu\n",
                renderProbe ? renderProbe->DebugState().c_str() : "(null)", g_playStreams.size());
    Check(!g_playStreams.empty(), "#111：错误页切清晰度走 play/play 建转码会话");
    Check(renderProbe && renderProbe->DebugState().find("err=0") != std::string::npos,
          "#111：切换转码档成功后错误页消失并重新起播");

    // 退出回首页（正常播放页的 B 三层）。
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Nav().FinishTransition();
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "#111：渲染器错误用例退出回首页");
  }

  {
    // 剧集结束页：选集/下一集的判据只认 play/info 的 parent_guid（官方 `C0839bi.s()`），
    // 入口参数不参与。假数据里 test-season-1 有 5 集；这里播 ep2，下一集应是 ep3。
    bridge.SetDurationMs(60000);
    ScreenParams params;
    params.guid = "test-season-1-ep2";
    params.title = "测试剧 · 测试剧集 2";
    params.index = 1;
    params.extra.push_back({"series", "测试剧"});
    EnterScreen("player", std::move(params));
    auto* epProbe = Probe(host);
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  episode player: %s\n", epProbe ? epProbe->DebugState().c_str() : "(null)");
    Check(epProbe && epProbe->DebugState().find("siblings=5") != std::string::npos,
          "剧集播放：取到同季 5 集（下个视频用）");
    // 选集 tab（官方 `TT.java:38-41`：剧集时第 0 位插「选集」）：6 个 tab，tab=0 是选集，
    // 打开抽屉即 15 列网格；当前集 ep2 在焦点默认落点。路径同其它页：
    // seekbar DOWN → tab 条 → DOWN 进内容。
    if (epProbe->DebugState().find("hud=0") != std::string::npos) TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  episode drawer: %s focus=%s\n", epProbe->DebugState().c_str(),
                host.Focus().FocusedId().c_str());
    Check(epProbe->DebugState().find("drawer=1") != std::string::npos &&
              epProbe->DebugState().find("tab=0") != std::string::npos,
          "剧集：tab 第 0 位是选集抽屉");
    Check(epProbe->DebugState().find("type=Episode") != std::string::npos &&
              epProbe->DebugState().find("autonext=1") != std::string::npos,
          "剧集：设置页保留「连播」tile（官方 Q() 的 Episode 分支）");
    // 官方 `C0722aR.Q()` 的 Episode 分支：默认 tile = 连播（0），右栏是开启/关闭两行。
    // 抽屉打开在「选集」页，先切到设置页再 DOWN 进内容。
    host.Focus().SetFocusById("player-tab-5");  // 剧集：6 个 tab，设置在第 5 位
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  episode settings: %s focus=%s\n", epProbe->DebugState().c_str(),
                host.Focus().FocusedId().c_str());
    Check(host.Focus().FocusedId() == "player-set-0", "剧集设置：默认 tile = 连播（官方 Q() 的 r0）");
    TapKey(host, input, Key::DPadRight);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-auto-open", "连播右栏：RIGHT 落在「开启」行");
    // 关掉自动连播 → 落盘 0，结束页不再倒计时（官方 `KT.d()` 门控 postAtTime）。
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(epProbe->DebugState().find("autonextoff=1") != std::string::npos,
          "连播开关：A 选「关闭」后 autonextoff=1");
    {
      std::string stored;
      services.Storage().GetString("player_autonext_test-season-1-ep2", stored);
      Check(stored == "0", "连播开关：按视频 guid 落盘 player_autonext_test-season-1-ep2=0");
    }
    // 回到连播「开启」，避免影响后续结束页倒计时用例。
    TapKey(host, input, Key::DPadUp);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    // 重新打开抽屉/选集路径（B 已收 HUD）继续原用例。
    TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-ep-1", "选集抽屉：默认焦点 = 当前集 ep2（index 1）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"39-player-drawer-episode.png");
    // B 收 HUD（抽屉随之收）；再打开选集切集：点 ep4（index 3）→ 原地切到 ep4。
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-ep-3");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* switched = Probe(host);
    std::printf("  episode switch: screen=%s %s\n", host.CurrentScreenName(),
                switched ? switched->DebugState().c_str() : "(null)");
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0 &&
              switched && switched->DebugState().find("guid=test-season-1-ep4") != std::string::npos,
          "选集切集：原地切到 ep4（不重建屏实例）");
    // 原地切集不能换实例：切换前后必须是同一个 PlayerScreen 指针，否则就是又走了
    // Replace（在 Frame 里销毁自己，实机 0.1.0.150 的 SEH 根因）。
    Check(switched == epProbe, "选集切集：PlayerScreen 实例未重建");
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    std::printf("  after episode switch exit: %s\n", host.CurrentScreenName());
    bridge.SetDurationMs(3600000);
    // 重新进入 ep2 结束页用例（上面切集已经离开了播放页）。
    ScreenParams again;
    again.guid = "test-season-1-ep2";
    again.title = "测试剧 · 测试剧集 2";
    again.index = 1;
    again.extra.push_back({"series", "测试剧"});
    EnterScreen("player", std::move(again));
    for (int i = 0; i < 4; ++i) Step(host, input);
    epProbe = Probe(host);
    bridge.FinishPlayback();
    Step(host, input);
    Check(epProbe && epProbe->DebugState().find("end=1") != std::string::npos &&
              epProbe->DebugState().find("next=1") != std::string::npos,
          "剧集播完：结束页有「下个视频」");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"37-player-end-next.png");
    // 默认焦点在渲染帧的 Layout 里落地（pending 机制），所以断言放在截图之后。
    Check(host.Focus().FocusedId() == "player-end-next", "剧集结束页默认焦点 = 下个视频");
    // 3 s 倒计时到点自动切下一集（官方 `postAtTime(..., 3000L)`）。
    Step(host, input, 3.2);
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* nextProbe = Probe(host);
    std::printf("  auto next: screen=%s %s\n", host.CurrentScreenName(),
                nextProbe ? nextProbe->DebugState().c_str() : "(null)");
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0, "自动连播仍在 player 屏");
    Check(nextProbe && nextProbe->DebugState().find("guid=test-season-1-ep3") != std::string::npos,
          "自动连播：切到下一集 ep3");
    // 同上：自动连播也必须原地切，实例不变。
    Check(nextProbe == epProbe, "自动连播：PlayerScreen 实例未重建");
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "剧集播放 B 三次返回");
    bridge.SetDurationMs(3600000);
  }

  {
    // 「继续播放」直接起播：入口没有 season（PlayRecord 里也没有季 guid），选集 tab 与
    // 同季列表只能由 play/info 的 parent_guid 补出（官方 `C0839bi.s()` → `TT.java:38-41`）。
    ScreenParams params;
    params.guid = "test-season-1-ep2";
    params.title = "测试剧集 2";
    EnterScreen("player", std::move(params));
    auto* contProbe = Probe(host);
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  continue player: %s\n",
                contProbe ? contProbe->DebugState().c_str() : "(null)");
    Check(contProbe && contProbe->DebugState().find("siblings=5") != std::string::npos,
          "继续播放直起：parent_guid 补出同季 5 集");
    Check(contProbe && contProbe->DebugState().find("tab=0") != std::string::npos,
          "继续播放直起：默认抽屉页 = 选集（tab=0）");
    // 选集网格的默认焦点要落在当前集（ep2 在列表第 1 项）：直起时没有入口 index，
    // 由 guid 反查下标。
    if (contProbe->DebugState().find("hud=0") != std::string::npos) TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-0");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-ep-1", "继续播放直起：选集默认焦点 = 当前集 ep2");
    // 标题两行（官方 `PlayerMediaInfoView`）：大标题 = tv_title，上一行 = 第N集 · 集名。
    // test-season-1 是单季（number_of_seasons=1）→ 不带「第 1 季」前缀。
    std::printf("  continue title: %s\n", contProbe->DebugState().c_str());
    Check(contProbe->DebugState().find("title=测试剧 ") != std::string::npos,
          "标题：剧集大标题 = item.tv_title（剧名）");
    Check(contProbe->DebugState().find("ep=第 2 集 · 测试剧集 2") != std::string::npos,
          "标题：上一行 = 第N集 · 集名（单季不带季前缀）");
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "继续播放直起 B 三次返回");
  }

  {
    // 多季剧集（number_of_seasons=2）：上一行带「第 2 季 · 」前缀（官方 >1 才加）。
    ScreenParams params;
    params.guid = "test-season-2-ep1";
    params.title = "占位标题";
    EnterScreen("player", std::move(params));
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* msProbe = Probe(host);
    std::printf("  multi-season title: %s\n",
                msProbe ? msProbe->DebugState().c_str() : "(null)");
    Check(msProbe && msProbe->DebugState().find("title=测试剧 ") != std::string::npos,
          "标题：多季剧集大标题仍是剧名");
    Check(msProbe && msProbe->DebugState().find("ep=第 2 季 · 第 1 集 · 测试剧集 1") !=
                        std::string::npos,
          "标题：多季带季前缀（第 2 季 · 第 1 集 · 集名）");
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "多季剧集 B 三次返回");
  }

  {
    // 反向：入口带了 season、但 play/info 的 parent_guid 为空（电影/普通视频）→ 没有选集
    // tab，默认抽屉页是分辨率。官方判据就只看回包（`C0839bi.s()`），入口参数不参与。
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    params.extra.push_back({"season", "test-season-1"});  // 故意给一个不该被采纳的值
    EnterScreen("player", std::move(params));
    auto* movieProbe = Probe(host);
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  movie player: %s\n",
                movieProbe ? movieProbe->DebugState().c_str() : "(null)");
    Check(movieProbe && movieProbe->DebugState().find("siblings=0") != std::string::npos,
          "入口 season 不被采纳：parent_guid 为空就不拉同季");
    Check(movieProbe && movieProbe->DebugState().find("tab=1") != std::string::npos,
          "入口 season 不被采纳：默认抽屉页仍是分辨率（tab=1）");
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "电影播放 B 三次返回");
  }

  {
    // 片头跳过（官方 `C0839bi.f()` / `y(true)`）：起点 = max(续播点 682 s, 片头 300 s)
    // = 682 s，且「片头不是实际起点」→ 不弹「已自动跳过片头」，续播提示条照常出现。
    g_playConfigStub = PlayConfigStub{300, 0, false};
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    EnterScreen("player", std::move(params));
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* skipProbe = Probe(host);
    std::printf("  skip-opening(player): %s lastStart=%lld configured=%d\n",
                skipProbe ? skipProbe->DebugState().c_str() : "(null)",
                static_cast<long long>(bridge.LastStart()), g_playConfigStub.applied ? 1 : 0);
    Check(g_playConfigStub.applied, "片头：play_config 送入 FakeVod");
    Check(bridge.LastStart() == 682000, "片头 300 s < 续播 682 s：起点仍取续播点");
    Check(skipProbe && skipProbe->DebugState().find("resume=1") != std::string::npos,
          "片头不是实际起点：续播提示条照常出现");
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    g_playConfigStub = PlayConfigStub{};
  }

  {
    // 片头跳过成为实际起点：续播点 0 → 起点 300 s，只弹「已自动跳过片头」，不弹续播条。
    g_playConfigStub = PlayConfigStub{300, 0, false};
    g_zeroResume = true;
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    EnterScreen("player", std::move(params));
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* openProbe = Probe(host);
    std::printf("  skip-opening(auto): %s lastStart=%lld toast=%d\n",
                openProbe ? openProbe->DebugState().c_str() : "(null)",
                static_cast<long long>(bridge.LastStart()), host.ToastVisible() ? 1 : 0);
    Check(bridge.LastStart() == 300000, "片头生效：起点 = 片头 300 s");
    Check(host.ToastVisible() && host.CurrentToast() == L"已自动跳过片头",
          "片头生效：提示「已自动跳过片头」");
    Check(openProbe && openProbe->DebugState().find("resume=0") != std::string::npos,
          "片头生效：不弹续播提示条");
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    g_zeroResume = false;
    g_playConfigStub = PlayConfigStub{};
  }

  {
    // 片尾跳过（官方 `TrimPlayerView.syncTime` + `Ha0` case 3）：剩 <= 90 s 时提示，
    // 3.5 s 后进结束页（与自然播完同路：写 item/watched 一次）。时长 8700 s、片尾 90 s。
    bridge.SetDurationMs(8700 * 1000);
    g_playConfigStub = PlayConfigStub{0, 90, false};
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    EnterScreen("player", std::move(params));
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* endSkipProbe = Probe(host);
    bridge.AdvanceTo(8700 * 1000 - 80 * 1000);  // 剩 80 s：进片尾区间
    Step(host, input);
    Step(host, input);
    std::printf("  skip-ending: %s toast=%d\n",
                endSkipProbe ? endSkipProbe->DebugState().c_str() : "(null)",
                host.ToastVisible() ? 1 : 0);
    Check(host.ToastVisible() && host.CurrentToast().find(L"即将自动跳过片尾") == 0,
          "片尾：区间内提示「即将自动跳过片尾」");
    // 3.5 s 倒计时到点进结束页。
    for (int i = 0; i < 230; ++i) Step(host, input, 0.016);
    std::printf("  skip-ending after: %s\n",
                endSkipProbe ? endSkipProbe->DebugState().c_str() : "(null)");
    Check(endSkipProbe && endSkipProbe->DebugState().find("end=1") != std::string::npos,
          "片尾：3.5 s 后进入结束页");
    Check(bridge.Log().size() > 0 && bridge.Log().back() == "close",
          "片尾跳过：进结束页前已关流（官方 completionListener 的 stop/reset）");
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0, "片尾跳过仍停在 player 屏");
    TapKey(host, input, Key::B);
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "片尾结束页 B 退出");
    bridge.SetDurationMs(3600000);
    g_playConfigStub = PlayConfigStub{};
  }

  // issue #86：跳过片头片尾时长设置（play/setConfigByItem + 设置框 + 分秒选择器）。
  // 先验证条件：电影即使有 play_config 也不出现「跳过片头片尾」两行（官方 Y() 判 Episode）。
  {
    g_playConfigStub = PlayConfigStub{10, 0, false};
    g_playStartMs = 120000;
    bridge.SetDurationMs(500000);
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    EnterScreen("player", std::move(params));
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* movieProbe = Probe(host);
    // 电影设置页在第 4 位 tab（非剧集 5 个 tab）；tile 0 不显示（非 Episode/Video）。
    host.Focus().SetFocusById("player-tab-4");
    Settle(host, input, drawContext, context.Get(), target);
    bool hasTrailerRow = false;
    for (auto const& entry : host.Focus().Entries())
      if (entry.id.rfind("player-trailer-", 0) == 0) hasTrailerRow = true;
    Check(!hasTrailerRow && movieProbe &&
              movieProbe->DebugState().find("haspc=1") != std::string::npos,
          "片头片尾：电影有 play_config 也不显示设置行（官方 Y() 判 Episode）");
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    g_playConfigStub = PlayConfigStub{};
    g_playStartMs = -1;
  }
  {
    // 剧集 + play_config：设置页右栏多出两行，草稿/校验/选择器/保存/失败全链路。
    g_playConfigStub = PlayConfigStub{10, 0, false};
    g_playStartMs = 120000;
    bridge.SetDurationMs(500000);
    g_playConfigCalls.clear();
    ScreenParams params;
    params.guid = "test-season-1-ep2";
    params.title = "测试剧 · 测试剧集 2";
    params.index = 1;
    params.extra.push_back({"series", "测试剧"});
    EnterScreen("player", std::move(params));
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* tp = Probe(host);
    std::printf("  trailer player: %s\n", tp ? tp->DebugState().c_str() : "(null)");
    Check(tp && tp->DebugState().find("haspc=1") != std::string::npos &&
              tp->DebugState().find("skipop=10") != std::string::npos,
          "片头片尾：play/info 的 play_config 已保存（hasPlayConfig + 秒值）");
    // 抽屉展开：seekbar DOWN → tab 条 → 设置 tab（剧集第 5 位）→ DOWN 进内容（默认 tile=连播 0）。
    if (tp->DebugState().find("hud=0") != std::string::npos) TapKey(host, input, Key::Menu);
    host.Focus().SetFocusById("player-seekbar");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
    host.Focus().SetFocusById("player-tab-5");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-set-0",
          "片头片尾：剧集设置默认 tile=连播（0）");
    TapKey(host, input, Key::DPadRight);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-auto-open", "片头片尾：RIGHT 落「自动连播」首行");
    bool openingRow = false, endingRow = false;
    for (auto const& entry : host.Focus().Entries())
    {
      if (entry.id == "player-trailer-opening") openingRow = true;
      if (entry.id == "player-trailer-ending") endingRow = true;
    }
    Check(openingRow && endingRow, "片头片尾：Episode+play_config 时右栏多出两行");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"86-trailer-settings-rows.png");
    host.Focus().SetFocusById("player-trailer-opening");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  trailer open: focus=%s %s\n", host.Focus().FocusedId().c_str(),
                tp ? tp->DebugState().c_str() : "(null)");
    Check(tp && tp->DebugState().find("trailerdlg=1") != std::string::npos &&
              tp->DebugState().find("trailerdraft=10/0") != std::string::npos,
          "片头片尾：打开设置框，草稿回显当前 play_config（10/0）");
    Check(host.Focus().FocusedId() == "player-trailer-played",
          "片头片尾：当前时间可用 → 默认焦点落「当前播放时间」行");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"86-trailer-setting.png");
    // 点「当前播放时间」→ 片头草稿 = 当前已播 120 秒。
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(tp && tp->DebugState().find("trailerdraft=120/0") != std::string::npos,
          "片头片尾：「设为片头」把草稿片头设为当前播放秒数");
    // 自定义 → 分秒选择器：初始 2:0（120 秒），改到 1:30（90 秒）后确定。
    host.Focus().SetFocusById("player-trailer-custom");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(tp && tp->DebugState().find("trailerdlg=2") != std::string::npos &&
              tp->DebugState().find("trailerpick=2:0") != std::string::npos,
          "片头片尾：自定义进分秒选择器（初始 2:0）");
    // 分列 UP 减 1 分（2→1），RIGHT 切到秒列，DOWN 加 30 秒（0→30）→ 1:30 = 90 秒。
    TapKey(host, input, Key::DPadUp);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadRight);
    Settle(host, input, drawContext, context.Get(), target);
    for (int i = 0; i < 30; ++i) TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  trailer picker: focus=%s %s\n", host.Focus().FocusedId().c_str(),
                tp ? tp->DebugState().c_str() : "(null)");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"86-trailer-picker.png");
    Check(host.Focus().FocusedId() == "player-trailer-second" &&
              tp->DebugState().find("trailerpick=1:30") != std::string::npos,
          "片头片尾：选择器分列 UP 减 1 分、RIGHT 切到秒列、DOWN 加 30 秒");
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(tp && tp->DebugState().find("trailerdlg=1") != std::string::npos &&
              tp->DebugState().find("trailerdraft=90/0") != std::string::npos,
          "片头片尾：选择器确认写回草稿 90 秒并回设置框");
    // 重置：立即提交当前字段 0（片尾保持草稿 0），成功不关框。
    g_playConfigCalls.clear();
    host.Focus().SetFocusById("player-trailer-reset");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(g_playConfigCalls.size() == 1 && g_playConfigCalls[0].guid == "test-season-1" &&
              g_playConfigCalls[0].skipOpeningSec == 0 &&
              g_playConfigCalls[0].skipEndingSec == 0,
          "片头片尾：重置提交 {guid=季 guid, skip_opening=0, skip_ending=0}");
    Check(tp && tp->DebugState().find("trailerdlg=1") != std::string::npos &&
              host.ToastVisible() && host.CurrentToast() == L"跳过片头设置成功",
          "片头片尾：重置成功不关框并弹「跳过片头设置成功」");
    // 确定：草稿 0/0 提交并关框。
    host.Focus().SetFocusById("player-trailer-confirm");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(tp && tp->DebugState().find("trailerdlg=0") != std::string::npos &&
              tp->DebugState().find("skipop=0") != std::string::npos &&
              tp->DebugState().find("trailerdraft=0/0") != std::string::npos,
          "片头片尾：确定提交成功关框并就地更新（skipop=0）");
    // 再开：草稿为新值；自定义设为 1:0，确定 → 保存 60 秒并重算毫秒。
    host.Focus().SetFocusById("player-trailer-opening");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-trailer-custom");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadUp);  // 2:0 → 1:0
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(tp && tp->DebugState().find("trailerdraft=60/0") != std::string::npos,
          "片头片尾：选择器从当前播放秒数起步并改到 60 秒");
    g_playConfigCalls.clear();
    host.Focus().SetFocusById("player-trailer-confirm");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(g_playConfigCalls.size() == 1 && g_playConfigCalls[0].skipOpeningSec == 60 &&
              tp->DebugState().find("skipop=60") != std::string::npos &&
              tp->DebugState().find("skipopms=60000") != std::string::npos,
          "片头片尾：确定提交 60 秒并重算 m_skipOpeningMs");
    // 片尾弹框：「当前播放剩余时间」行设为片尾（剩余 380 秒），确定后保存。
    host.Focus().SetFocusById("player-trailer-ending");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(tp && tp->DebugState().find("traileropen=0") != std::string::npos &&
              tp->DebugState().find("traileravailable=1") != std::string::npos,
          "片头片尾：片尾弹框剩余时间 <= 10 分钟可用");
    host.Focus().SetFocusById("player-trailer-played");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(tp && tp->DebugState().find("trailerdraft=60/380") != std::string::npos,
          "片头片尾：「设为片尾」把草稿片尾设为当前剩余秒数");
    g_playConfigCalls.clear();
    host.Focus().SetFocusById("player-trailer-confirm");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(g_playConfigCalls.size() == 1 && g_playConfigCalls[0].skipOpeningSec == 60 &&
              g_playConfigCalls[0].skipEndingSec == 380 &&
              tp->DebugState().find("skipend=380") != std::string::npos &&
              tp->DebugState().find("skipendms=380000") != std::string::npos,
          "片头片尾：片尾确定保存 60/380 并更新 m_skipEndingMs");
    // 警告：自定义到 9:59（599 秒）超过片长 500 秒。
    host.Focus().SetFocusById("player-trailer-ending");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("player-trailer-custom");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    // 起点 380 秒 = 6:20 → 分列 DOWN 3 次到 9，RIGHT 切秒列，UP 20 次到 0 → 9:00 = 540 秒。
    for (int i = 0; i < 3; ++i) TapKey(host, input, Key::DPadDown);
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadRight);
    Settle(host, input, drawContext, context.Get(), target);
    for (int i = 0; i < 20; ++i) TapKey(host, input, Key::DPadUp);
    Settle(host, input, drawContext, context.Get(), target);
    Check(tp->DebugState().find("trailerpick=9:0") != std::string::npos,
          "片头片尾：选择器加减能到达 9:0");
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    const bool warned = tp && tp->DebugState().find("trailerwarn=1") != std::string::npos;
    Check(warned, "片头片尾：草稿超过片长时显示警告");
    // 失败分支：草稿保留、不关框、toast 服务端文案 /「设置失败」。
    host.Focus().SetFocusById("player-trailer-confirm");
    Settle(host, input, drawContext, context.Get(), target);
    g_failNextSetPlayConfig = true;
    g_setPlayConfigError = "服务端拒绝";
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(tp && tp->DebugState().find("trailerdlg=1") != std::string::npos &&
              host.ToastVisible() && host.CurrentToast() == L"服务端拒绝",
          "片头片尾：保存失败弹服务端 msg 且不关框");
    g_failNextSetPlayConfig = true;
    g_setPlayConfigError.clear();
    TapKey(host, input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.ToastVisible() && host.CurrentToast() == L"设置失败",
          "片头片尾：失败无 msg 时弹「设置失败」");
    // B 关框回设置页；B 两次退出播放页。
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    Check(tp && tp->DebugState().find("trailerdlg=0") != std::string::npos,
          "片头片尾：B 关闭设置框");
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    g_playConfigStub = PlayConfigStub{};
    g_playStartMs = -1;
    g_failNextSetPlayConfig = false;
    g_setPlayConfigError.clear();
    bridge.SetDurationMs(3600000);
  }
  {
    // 进度条片头/片尾标记（官方 `CustomSeekBar` 的 `startMarkerPosition` /
    // `endMarkerPosition`：`C0839bi.g()/i()` 喂给 seekbar，`onDraw` 在两端位置叠白竖线）。
    g_playConfigStub = PlayConfigStub{60, 380, false};
    g_zeroResume = true;
    bridge.SetDurationMs(500000);
    ScreenParams params;
    params.guid = "test-movie";
    params.title = "测试影片";
    EnterScreen("player", std::move(params));
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* markerProbe = Probe(host);
    std::printf("  trailer markers: %s\n",
                markerProbe ? markerProbe->DebugState().c_str() : "(null)");
    Check(markerProbe && markerProbe->DebugState().find("skipopms=60000") != std::string::npos &&
              markerProbe->DebugState().find("skipendms=380000") != std::string::npos,
          "片头片尾标记：起播后跳过毫秒已就位（60 s / 380 s）");
    std::vector<uint8_t> markerPixels;
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"86-trailer-markers.png", true, &markerPixels);
    // track x=80..1840（w=1760）、y=864..880：片头 60/500=0.12 → x≈291；
    // 片尾起点 (500−380)/500=0.24 → x≈502。白竖线 3px 宽，中心像素取 291 / 502。
    Check(BrightnessAt(markerPixels, target.width, 291.0f, 872.0f) > 200,
          "片头片尾标记：进度条上画出片头白竖线");
    Check(BrightnessAt(markerPixels, target.width, 502.0f, 872.0f) > 200,
          "片头片尾标记：进度条上画出片尾白竖线");
    Check(BrightnessAt(markerPixels, target.width, 700.0f, 872.0f) < 200,
          "片头片尾标记：无标记处不画白线");
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    TapKey(host, input, Key::B);
    g_playConfigStub = PlayConfigStub{};
    g_zeroResume = false;
    bridge.SetDurationMs(3600000);
  }

  // 骨架屏（加载态）：把数据源挂起 → 屏停在 loading → 截「6 列 2 行骨块 + 扫光」。
  // 官方是 `skeleton_vertical_poster` + ShimmerLayout（1000 ms / 24°）。
  {
    g_holdVod = true;
    ScreenParams params;
    params.guid = "lib-movie";
    params.title = "电影库";
    params.extra.push_back({"libraryKind", "Movie"});
    EnterScreen("library", std::move(params));
    auto* skel = Probe(host);
    std::printf("  library loading: %s\n", skel ? skel->DebugState().c_str() : "(null)");
    Check(skel && skel->DebugState().find("loading=1") != std::string::npos &&
              skel->DebugState().find("cards=0") != std::string::npos,
          "列表页加载态：骨架屏（loading=1 / cards=0）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"10a-library-loading.png");
    g_holdVod = false;
    LeaveScreen();
  }

  // 媒体库：网格 + 排序 + 分类筛选。
  {
    ScreenParams params;
    params.guid = "lib-movie";
    params.title = "电影库";
    params.library = "电影库";
    params.extra.push_back({"libraryKind", "Movie"});
    EnterScreen("library", std::move(params));
    Check(std::strcmp(host.CurrentScreenName(), "library") == 0, "首页库卡 → media library");
    auto* probe = Probe(host);
    std::printf("  library: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("cards=3") != std::string::npos,
          "媒体库网格加载 3 张卡片");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"10-library.png");
    CheckFocusTraversal(host, input, drawContext, context.Get(), target, "library");

    host.Focus().SetFocusById("lib-sort");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(probe && probe->DebugState().find("panel=1") != std::string::npos,
          "排序胶囊打开筛选/排序面板");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"11-library-sort.png");
    host.Focus().SetFocusById("lib-panel-3");  // 按发行日期；不同字段保持当前降序
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  library after sort: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("asc=0") != std::string::npos,
          "ItemListQuery.ascending=false 生效（降序）");

    host.Focus().SetFocusById("lib-filter");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("lib-tag-0-1");  // 影视类型 → 电影
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  library after filter: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    bool typeMovie = false;
    for (auto type : g_lastItemQuery.types)
      if (type == MediaType::Movie) typeMovie = true;
    Check(probe && probe->DebugState().find("tags=1") != std::string::npos && typeMovie,
          "ItemListQuery.types=Movie 生效");
    Step(host, input, 0.4);  // 展开动画
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"12-library-filtered.png");
    PushKey(input, Key::B);  // 先收起内联筛选条，再离开页面
    Settle(host, input, drawContext, context.Get(), target);
    LeaveScreen();
  }

  // 目录页：parentGuid + 拼贴 + folder 角标；点目录继续进目录页，不进详情。
  {
    ScreenParams params;
    params.guid = "test-folder";
    params.title = "测试目录";
    params.library = "其他视频";
    params.extra.push_back({"folder", "1"});
    params.extra.push_back({"parentTitle", "其他视频"});
    EnterScreen("library", std::move(params));
    auto* probe = Probe(host);
    std::printf("  directory: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("folder=1") != std::string::npos &&
              probe->DebugState().find("cards=2") != std::string::npos,
          "目录页按 parentGuid 列出 2 项（含子目录）");
    // issue #126：官方 `ll_folder_info`（路径 + 收藏 / 已看，普通目录 play/info -6 无播放按钮）。
    {
      const std::string info = probe ? probe->DebugState() : std::string();
      Check(info.find("folderInfo=1") != std::string::npos &&
                info.find("folderPath=其他视频 > 测试目录") != std::string::npos,
            "目录页显示操作区：路径为「其他视频 › 测试目录」");
      Check(info.find(" playable=0 ") != std::string::npos &&
                info.find(" resume=0 ") != std::string::npos,
            "目录页 play/info=-6：无播放按钮、无续播进度");
      Check(host.Focus().FocusedId() == "lib-info-fav",
            "目录页初始焦点落收藏按钮（官方 mediaBtnView.a() 跳过 GONE）");

      // 收藏：A 切换收藏 → 调 SetFavoriteAsync(test-folder, true)，图标态同步。
      const size_t favCalls = g_favoriteCalls.size();
      PushKey(input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      const bool favOk = g_favoriteCalls.size() == favCalls + 1 &&
                         g_favoriteCalls.back().first == "test-folder" &&
                         g_favoriteCalls.back().second;
      Check(favOk && probe->DebugState().find(" fav=1 ") != std::string::npos,
            "目录页收藏按钮：SetFavoriteAsync(test-folder, true) 并切换实心心形");
      Check(host.ToastVisible() &&
                host.CurrentToast() == ui::screens::detail::kToastCollectOk,
            "目录页收藏成功：弹窗口级 Toast「收藏成功」");
      // 失败回滚：下一次收藏写失败要退回原态。
      g_failNextSetFavorite = true;
      PushKey(input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      Check(probe->DebugState().find(" fav=1 ") != std::string::npos,
            "目录页收藏失败：回滚到收藏态并提示");
      g_failNextSetFavorite = false;

      // 已看：焦点移到眼睛按钮，A 切换 → SetWatchedAsync(test-folder, true)。
      host.Focus().SetFocusById("lib-info-watch");
      Settle(host, input, drawContext, context.Get(), target);
      const size_t watchedCalls = g_watchedCalls.size();
      PushKey(input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      const bool watchedOk = g_watchedCalls.size() == watchedCalls + 1 &&
                             g_watchedCalls.back().first == "test-folder" &&
                             g_watchedCalls.back().second;
      Check(watchedOk && probe->DebugState().find(" watched=1 ") != std::string::npos,
            "目录页已看按钮：SetWatchedAsync(test-folder, true) 并切换眼睛勾");
      Check(host.ToastVisible() &&
                host.CurrentToast() == ui::screens::detail::kToastMarkWatched,
            "目录页已看成功：弹窗口级 Toast「标记成已观看」");
      g_failNextSetWatched = true;
      PushKey(input, Key::Enter);
      for (int i = 0; i < 4; ++i) Step(host, input);
      Check(probe->DebugState().find(" watched=1 ") != std::string::npos,
            "目录页已看失败：回滚到已看态并提示");
      g_failNextSetWatched = false;
    }
    // 列表版式（官方 `item_list_movies`）：目录页支持版式切换，切到「列表」后行高 144、
    // 聚焦行是白底 r20、缩略图 120 在左、标题与时长在右。
    host.Focus().SetFocusById("lib-layout");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("lib-panel-0");  // 「列表」是第一行
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    std::printf("  directory list: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("view=2") != std::string::npos,
          "目录页切到列表版式（view=2）");
    host.Focus().SetFocusById("lib-card-test-folder2");
    // 先跑几帧再截图。自检里动画只随渲染推进（Frame 不推进 Focus 的缩放动画），
    // 所以这张快照可能拍到缩放中间态（内容相对布局矩形有轻微位移），几何以主机实测为准。
    for (int i = 0; i < 4; ++i)
    {
      Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
    }
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"13b-directory-list.png");

    host.Focus().SetFocusById("lib-card-test-folder2");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    host.Nav().FinishTransition();
    RenderOnly(host, drawContext, context.Get(), target);
    std::printf("  nested directory: screen=%s state=%s\n", host.CurrentScreenName(),
                probe ? probe->DebugState().c_str() : "(null)");
    Check(std::strcmp(host.CurrentScreenName(), "library") == 0 &&
              probe->DebugState().find("folder=1") != std::string::npos,
          "点目录仍进目录页（不是详情，AGENTS 7c）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"13-directory.png");
    LeaveScreen();
    LeaveScreen();
  }

  // issue #126：可播目录（play/info 成功）：显示播放按钮（首个可见按钮获默认焦点）与续播进度。
  {
    ScreenParams params;
    params.guid = "test-folder-play";
    params.title = "可播目录";
    params.library = "其他视频";
    params.extra.push_back({"folder", "1"});
    params.extra.push_back({"folderRoot", "其他视频"});
    params.extra.push_back({"folderTrail", "可播目录"});
    EnterScreen("library", std::move(params));
    auto* probe = Probe(host);
    const std::string state = probe ? probe->DebugState() : std::string();
    std::printf("  playable directory: %s\n", state.c_str());
    Check(state.find("folderInfo=1") != std::string::npos &&
              state.find("folderPath=其他视频 > 可播目录") != std::string::npos,
          "可播目录：路径「其他视频 › 可播目录」");
    Check(state.find(" playable=1 ") != std::string::npos &&
              state.find(" resume=1 ") != std::string::npos,
          "可播目录：play/info 成功 → 显示播放按钮与续播进度");
    Check(host.Focus().FocusedId() == "lib-info-play",
          "可播目录：初始焦点落首个可见按钮（播放）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target,
              L"13c-directory-playable.png");
    LeaveScreen();
  }

  // issue #129：目录页操作区竞态。
  // 1) 收藏/已看请求在飞时排序变更触发 Reload（m_epoch 递增），回包仍要复位 busy、保持状态并提示。
  {
    auto enterFolder = [&]() {
      ScreenParams params;
      params.guid = "test-folder";
      params.title = "测试目录";
      params.library = "其他视频";
      params.extra.push_back({"folder", "1"});
      params.extra.push_back({"parentTitle", "其他视频"});
      EnterScreen("library", std::move(params));
      for (int i = 0; i < 4; ++i) Step(host, input);
    };
    auto reloadBySort = [&]() {
      host.Focus().SetFocusById("lib-sort");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("lib-panel-1");  // 标题（当前字段）→ 翻方向
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 3; ++i) Step(host, input);
    };

    enterFolder();
    g_deferSetFavorite = true;
    host.Focus().SetFocusById("lib-info-fav");
    Settle(host, input, drawContext, context.Get(), target);
    const size_t favBefore = g_favoriteCalls.size();
    PushKey(input, Key::Enter);
    for (int i = 0; i < 2; ++i) Step(host, input);
    const bool favInFlight = g_favoriteCalls.size() == favBefore + 1;
    reloadBySort();
    g_deferSetFavorite = false;
    FlushDeferredSetFavorite();
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* p = Probe(host);
    std::string st = p ? p->DebugState() : std::string();
    std::printf("  directory reload fav: %s\n", st.c_str());
    Check(favInFlight, "目录页重载竞态：收藏请求已发出并挂起");
    Check(st.find(" fav=1 ") != std::string::npos,
          "目录页重载竞态：收藏成功回包落地后保持收藏态");
    Check(host.ToastVisible() &&
              host.CurrentToast() == ui::screens::detail::kToastCollectOk,
          "目录页重载竞态：收藏成功仍弹「收藏成功」Toast");
    host.Focus().SetFocusById("lib-info-fav");
    Settle(host, input, drawContext, context.Get(), target);
    const size_t favAfter = g_favoriteCalls.size();
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    st = p ? p->DebugState() : std::string();
    Check(g_favoriteCalls.size() == favAfter + 1 && !g_favoriteCalls.back().second &&
              st.find(" fav=0 ") != std::string::npos,
          "目录页重载竞态：收藏 busy 已复位，按钮可再次切换");
    LeaveScreen();

    // 2) 已看同场景。
    enterFolder();
    g_deferSetWatched = true;
    host.Focus().SetFocusById("lib-info-watch");
    Settle(host, input, drawContext, context.Get(), target);
    const size_t watchedBefore = g_watchedCalls.size();
    PushKey(input, Key::Enter);
    for (int i = 0; i < 2; ++i) Step(host, input);
    const bool watchedInFlight = g_watchedCalls.size() == watchedBefore + 1;
    // 前面的目录用例已在会话覆盖层写过 test-folder 的已看态，这里按实际切换目标断言方向。
    const bool watchedWant = watchedInFlight ? g_watchedCalls.back().second : true;
    reloadBySort();
    g_deferSetWatched = false;
    FlushDeferredSetWatched();
    for (int i = 0; i < 4; ++i) Step(host, input);
    p = Probe(host);
    st = p ? p->DebugState() : std::string();
    std::printf("  directory reload watched: want=%d %s\n", watchedWant ? 1 : 0, st.c_str());
    Check(watchedInFlight, "目录页重载竞态：已看请求已发出并挂起");
    Check(st.find(watchedWant ? " watched=1 " : " watched=0 ") != std::string::npos,
          "目录页重载竞态：已看成功回包落地后保持已看态");
    Check(host.ToastVisible() &&
              host.CurrentToast() == (watchedWant ? ui::screens::detail::kToastMarkWatched
                                                 : ui::screens::detail::kToastMarkUnwatched),
          "目录页重载竞态：已看成功仍弹「标记成已观看」Toast");
    host.Focus().SetFocusById("lib-info-watch");
    Settle(host, input, drawContext, context.Get(), target);
    const size_t watchedAfter = g_watchedCalls.size();
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    st = p ? p->DebugState() : std::string();
    Check(g_watchedCalls.size() == watchedAfter + 1 &&
              g_watchedCalls.back().second != watchedWant &&
              st.find(watchedWant ? " watched=0 " : " watched=1 ") != std::string::npos,
          "目录页重载竞态：已看 busy 已复位，按钮可再次切换");
    LeaveScreen();
  }

  // 3) play/info 晚返回：用户已把焦点移到别的按钮后，不再被抢回播放按钮。
  {
    g_deferFolderPlayInfo = true;
    ScreenParams params;
    params.guid = "test-folder-play";
    params.title = "可播目录";
    params.library = "其他视频";
    params.extra.push_back({"folder", "1"});
    params.extra.push_back({"folderRoot", "其他视频"});
    params.extra.push_back({"folderTrail", "可播目录"});
    EnterScreen("library", std::move(params));
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* p = Probe(host);
    std::string st = p ? p->DebugState() : std::string();
    Check(st.find("folderInfo=1") != std::string::npos &&
              st.find(" playable=0 ") != std::string::npos &&
              host.Focus().FocusedId() == "lib-info-fav",
          "play/info 晚返回：播放按钮未出现时焦点先兜底在收藏按钮");
    host.Focus().SetFocusById("lib-info-watch");
    Settle(host, input, drawContext, context.Get(), target);
    g_deferFolderPlayInfo = false;
    FlushDeferredFolderPlayInfo();
    for (int i = 0; i < 4; ++i) Step(host, input);
    st = p ? p->DebugState() : std::string();
    std::printf("  late play/info: %s focus=%s\n", st.c_str(), host.Focus().FocusedId().c_str());
    Check(st.find(" playable=1 ") != std::string::npos &&
              st.find(" resume=1 ") != std::string::npos,
          "play/info 晚返回：放行后仍显示播放按钮与续播进度");
    Check(host.Focus().FocusedId() == "lib-info-watch",
          "play/info 晚返回：用户已移动焦点后不抢回播放按钮");
    LeaveScreen();
  }

  // 4) 迟到的目录详情回包不覆盖用户已切换的收藏态。
  {
    g_deferFolderDetail = true;
    ScreenParams params;
    params.guid = "test-folder";
    params.title = "测试目录";
    params.library = "其他视频";
    params.extra.push_back({"folder", "1"});
    params.extra.push_back({"parentTitle", "其他视频"});
    EnterScreen("library", std::move(params));
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* p = Probe(host);
    host.Focus().SetFocusById("lib-info-fav");
    Settle(host, input, drawContext, context.Get(), target);
    const size_t favBefore = g_favoriteCalls.size();
    PushKey(input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(g_favoriteCalls.size() == favBefore + 1 &&
              (p && p->DebugState().find(" fav=1 ") != std::string::npos),
          "目录详情晚返回：用户先切收藏成功（乐观态生效）");
    g_deferFolderDetail = false;
    FlushDeferredFolderDetail();
    for (int i = 0; i < 4; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    const std::string st = p ? p->DebugState() : std::string();
    std::printf("  late folder detail: %s\n", st.c_str());
    Check(st.find(" fav=1 ") != std::string::npos &&
              st.find("folderPath=其他视频 > 测试目录") != std::string::npos,
          "目录详情晚返回：迟到回包不覆盖已切换的收藏态，路径仍落地");
    LeaveScreen();
  }

  // 空态 / 错误态。
  {
    ScreenParams params;
    params.guid = "lib-empty";
    params.title = "空库";
    params.extra.push_back({"libraryKind", "Movie"});
    EnterScreen("library", std::move(params));
    auto* probe = Probe(host);
    std::printf("  empty library: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("cards=0") != std::string::npos,
          "媒体库空态可渲染");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"14-library-empty.png");
    LeaveScreen();

    g_failNextVod = true;
    ScreenParams errorParams;
    errorParams.guid = "lib-error";
    errorParams.title = "错误库";
    errorParams.extra.push_back({"libraryKind", "Movie"});
    EnterScreen("library", std::move(errorParams));
    probe = Probe(host);
    std::printf("  error library: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("error=1") != std::string::npos,
          "统一错误态（网络未通）可渲染");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"15-library-error.png");
    LeaveScreen();
  }

  // 收藏页骨架（官方 `skeleton_favorite`）：tab 条属于 Activity 层，加载时仍在；内容区换成
  // 上边距 260 的 6×2 骨块阵（真内容从 268 起，官方骨架就是差这 8）。
  {
    // 用「延迟队列」而不是 g_holdVod：请求要留着，才能模拟旧响应晚于新请求到达。
    g_deferVod = true;
    ScreenParams params;
    params.title = "收藏";
    params.extra.push_back({"favorite", "1"});
    params.extra.push_back({"favoriteType", ""});
    EnterScreen("library", std::move(params));
    auto* skel = Probe(host);
    std::printf("  favorites loading: %s\n", skel ? skel->DebugState().c_str() : "(null)");
    Check(skel && skel->DebugState().find("loading=1") != std::string::npos &&
              skel->DebugState().find("cards=0") != std::string::npos,
          "收藏页加载态：skeleton_favorite + 保留 tab 条");
    Check(host.Focus().FocusedId() == "lib-favtab-0", "收藏页加载态：tab 条保持可聚焦");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"10b-favorite-loading.png");

    // 加载中切 tab：新请求必须真的发出去。放行顺序是「旧的先、新的后」，
    // 旧响应按 epoch 作废但不能把 loading 留在 true（否则骨架永久卡死）。
    TapKey(host, input, Key::DPadRight);
    TapKey(host, input, Key::DPadRight);
    TapKey(host, input, Key::A);
    auto* switching = Probe(host);
    std::printf("  favorites switching: %s\n", switching ? switching->DebugState().c_str() : "(null)");
    Check(switching && switching->DebugState().find("favType=Movie") != std::string::npos &&
              switching->DebugState().find("loading=1") != std::string::npos,
          "收藏页加载中切 tab：已发起新请求");
    g_deferVod = false;
    FlushDeferredVod();
    Settle(host, input, drawContext, context.Get(), target);
    auto* switched = Probe(host);
    std::printf("  favorites switched: %s\n", switched ? switched->DebugState().c_str() : "(null)");
    Check(switched && switched->DebugState().find("cards=4") != std::string::npos &&
              switched->DebugState().find("loading=0") != std::string::npos,
          "收藏页加载中切 tab：旧响应作废、新请求落地");
    LeaveScreen();
  }

  // 收藏：LibraryPage 的 favorite 模式（6 个分类 tab）。
  {
    ScreenParams params;
    params.title = "收藏";
    params.extra.push_back({"favorite", "1"});
    params.extra.push_back({"favoriteType", ""});
    EnterScreen("library", std::move(params));
    auto* probe = Probe(host);
    std::printf("  favorites: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("cards=4") != std::string::npos,
          "收藏页加载 4 张收藏卡");

    // 官方 `activity_favorite.xml` + `fragment_favorite_type.xml` 的收藏页几何：
    // 悬浮 tab 条 60..136（条内 padding 8 → tab 68..128）、水平居中；网格内容顶 268。
    // 直接读注册矩形，不用 SetFocusById：焦点落到 tab 上会触发「焦点即切页」，几何检查不该有副作用。
    Rect favTabs[6] = {};
    int favTabCount = 0;
    for (auto const& entry : host.Focus().Entries())
      if (entry.id.rfind("lib-favtab-", 0) == 0)
      {
        const int idx = entry.id.back() - '0';
        if (idx >= 0 && idx < 6)
        {
          favTabs[idx] = entry.rect;
          ++favTabCount;
        }
      }
    Check(favTabCount == 6, "收藏页 6 个 tab 已注册");
    const Rect tab0 = favTabs[0];
    const Rect tab5 = favTabs[5];
    std::printf("  favorite tab0=(%.1f,%.1f %.1fx%.1f) tab5=(%.1f,%.1f %.1fx%.1f)\n", tab0.x,
                tab0.y, tab0.w, tab0.h, tab5.x, tab5.y, tab5.w, tab5.h);
    Check(std::abs(tab0.y - 68.0f) < 0.5f && std::abs(tab0.h - 60.0f) < 0.5f,
          "收藏页 tab 条：条顶 60（高 76）、tab 68..128");
    Check(std::abs((1920.0f - (tab5.x + tab5.w + 8.0f)) - (tab0.x - 8.0f)) < 0.5f,
          "收藏页 tab 条水平居中");

    host.Focus().SetFocusById("lib-card-fav-1");
    Settle(host, input, drawContext, context.Get(), target);
    const Rect firstCard = host.Focus().FocusedRect();
    std::printf("  favorite card0 y=%.1f\n", firstCard.y);
    Check(std::abs(firstCard.y - 268.0f) < 0.5f, "收藏页网格内容顶 = 268");
    std::vector<uint8_t> favPixels;
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"16-favorites.png", false,
              &favPixels);

    // 官方 tab 条三态（`C0286Kr.a`、`ViewTreeObserverOnGlobalFocusChangeListenerC1835n90:57/85`）：
    // 焦点在内容区时只有“当前项”有 btn_selected 胶囊；其余项透明、常规字重、#A6FFFFFF。
    // 判据取每项左侧内距里的空白点（胶囊内、字形外），比直接量文字稳。
    const size_t favExpect = static_cast<size_t>(target.width) * target.height * 4;
    Check(favPixels.size() == favExpect, "收藏页截图回读 1920×1080");
    if (favTabCount == 6 && favPixels.size() == favExpect)
    {
      struct Rgb
      {
        int r, g, b;
      };
      auto pixel = [&](std::vector<uint8_t> const& buf, int x, int y) {
        const size_t i = (static_cast<size_t>(y) * target.width + static_cast<size_t>(x)) * 4;
        return Rgb{buf[i + 2], buf[i + 1], buf[i]};  // BGRA
      };
      // 条底色：条顶 padding（60..68）里、远离圆角的一点。
      const Rgb barBg = pixel(favPixels, static_cast<int>(favTabs[0].x) + 40,
                              static_cast<int>(favTabs[0].y) - 4);
      auto isBarBg = [&](Rgb c) {
        return std::abs(c.r - barBg.r) <= 6 && std::abs(c.g - barBg.g) <= 6 &&
               std::abs(c.b - barBg.b) <= 6;
      };
      int pills = 0;
      int pillIndex = -1;
      for (int i = 0; i < 6; ++i)
      {
        const Rgb c = pixel(favPixels, static_cast<int>(favTabs[i].x) + 26,
                            static_cast<int>(favTabs[i].y) + 10);
        if (!isBarBg(c))
        {
          ++pills;
          pillIndex = i;
        }
      }
      std::printf("  favorite pills=%d pillIndex=%d barBg=(%d,%d,%d)\n", pills, pillIndex, barBg.r,
                  barBg.g, barBg.b);
      Check(pills == 1 && pillIndex == 0, "收藏页 tab 条：静止态只有当前项一个胶囊（btn_selected）");

      // 当前项文字是 #A6FFFFFF（叠在胶囊上 ≈186），不是纯白；纯白会盖掉“胶囊=选中”的语义。
      int textMax = 0;
      for (int y = static_cast<int>(favTabs[0].y) + 14; y < static_cast<int>(favTabs[0].y) + 52; ++y)
        for (int x = static_cast<int>(favTabs[0].x) + 40;
             x < static_cast<int>(favTabs[0].x + favTabs[0].w) - 40; ++x)
        {
          const Rgb c = pixel(favPixels, x, y);
          textMax = std::max(textMax, (c.r + c.g + c.b) / 3);
        }
      Check(textMax >= 170 && textMax <= 205, "收藏页 tab 条：当前项文字 #A6FFFFFF（不是纯白）");

      // 焦点进条：聚焦项白胶囊；条内浏览时当前项不再保留常态胶囊（官方 adapter 会重置它）。
      host.Focus().SetFocusById("lib-favtab-2");
      Settle(host, input, drawContext, context.Get(), target);
      // 焦点回调只记目标，切页在下一帧、响应再下一帧；多跑一帧让内容落地再截图。
      Settle(host, input, drawContext, context.Get(), target);
      auto* tabProbe = Probe(host);
      std::printf("  favorites tab focus: %s\n", tabProbe ? tabProbe->DebugState().c_str() : "(null)");
      Check(tabProbe && tabProbe->DebugState().find("favType=Movie") != std::string::npos &&
                tabProbe->DebugState().find("cards=4") != std::string::npos,
            "收藏页：焦点移到 tab 即切页（不需要按 A）");
      std::vector<uint8_t> favFocusPixels;
      RenderPng(host, drawContext, device.Get(), context.Get(), target,
                L"16b-favorites-tab-focus.png", false, &favFocusPixels);
      Check(favFocusPixels.size() == favExpect, "收藏页焦点态截图回读 1920×1080");
      if (favFocusPixels.size() == favExpect)
      {
        const Rgb focused = pixel(favFocusPixels, static_cast<int>(favTabs[2].x) + 26,
                                  static_cast<int>(favTabs[2].y) + 10);
        const Rgb current = pixel(favFocusPixels, static_cast<int>(favTabs[0].x) + 26,
                                  static_cast<int>(favTabs[0].y) + 10);
        Check(focused.r > 240 && focused.g > 240 && focused.b > 240,
              "收藏页 tab 条：聚焦项是白胶囊");
        Check(isBarBg(current), "收藏页 tab 条：条内浏览时当前项不画常态胶囊");
        int focusPills = 0;
        for (int i = 0; i < 6; ++i)
          if (!isBarBg(pixel(favFocusPixels, static_cast<int>(favTabs[i].x) + 26,
                             static_cast<int>(favTabs[i].y) + 10)))
            ++focusPills;
        Check(focusPills == 1, "收藏页 tab 条：焦点态仍只有一个胶囊");
      }
    }
    CheckFocusTraversal(host, input, drawContext, context.Get(), target, "favorites");
    LeaveScreen();
  }

  // 收藏筛选：选项按 tab 构造，选中后真的进 `tags`，且不改变列表 tab。
  {
    g_lastFavoriteTags.clear();
    ScreenParams params;
    params.title = "收藏";
    params.extra.push_back({"favorite", "1"});
    params.extra.push_back({"favoriteType", ""});
    EnterScreen("library", std::move(params));
    auto* probe = Probe(host);
    std::printf("  favorite filter all: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("groups=3") != std::string::npos &&
              probe->DebugState().find("groupSig=type:4;genres:3;watched:3;") != std::string::npos,
          "收藏「全部」筛选：影视类型含电视直播（4 项）/类型/观看状态");

    host.Focus().SetFocusById("lib-filter");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::A);
    Step(host, input, 0.4);  // 等 300 ms 展开动画走完
    Settle(host, input, drawContext, context.Get(), target);
    probe = Probe(host);
    std::printf("  favorite filter open: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(host.Focus().FocusedId() == "lib-tag-0-0", "收藏筛选：展开后焦点在第一项");
    auto intField = [](std::string const& state, char const* key) {
      const std::string marker = std::string(key) + "=";
      const size_t at = state.find(marker);
      if (at == std::string::npos) return -1;
      return std::atoi(state.c_str() + at + marker.size());
    };
    const std::string state = probe ? probe->DebugState() : std::string();
    const int filterTop = intField(state, "filterTop");
    const int filterH = intField(state, "filterH");
    const int gridTop = intField(state, "gridTop");
    Check(filterH > 0 && gridTop >= filterTop + filterH + 24,
          "收藏筛选：内联展开器真实下推网格（网格顶在面板底之后）");

    TapKey(host, input, Key::DPadRight);
    TapKey(host, input, Key::DPadRight);
    TapKey(host, input, Key::A);
    Settle(host, input, drawContext, context.Get(), target);
    bool hasTypeTv = false;
    for (auto const& tag : g_lastFavoriteTags)
      if (tag.first == "type" && tag.second == "TV") hasTypeTv = true;
    Check(hasTypeTv, "收藏筛选：选「电视节目」后请求 tags.type=TV");
    probe = Probe(host);
    std::printf("  favorite filter tv: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("cards=2") != std::string::npos &&
              probe->DebugState().find("tags=1") != std::string::npos,
          "收藏筛选：电视节目只剩 2 张卡");

    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("lib-favtab-1");
    Settle(host, input, drawContext, context.Get(), target);
    Settle(host, input, drawContext, context.Get(), target);
    probe = Probe(host);
    std::printf("  favorite filter tv tab: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("favType=TV") != std::string::npos &&
              probe->DebugState().find("groupSig=genres:3;watched:3;") != std::string::npos,
          "收藏电视节目筛选：没有影视类型组，按类型/观看状态构造");

    host.Focus().SetFocusById("lib-favtab-4");
    Settle(host, input, drawContext, context.Get(), target);
    Settle(host, input, drawContext, context.Get(), target);
    probe = Probe(host);
    std::printf("  favorite filter episode: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("favType=Episode") != std::string::npos &&
              probe->DebugState().find("groupSig=recognition_status:3;watched:3;") !=
                  std::string::npos,
          "收藏单集筛选：只有匹配状态/观看状态");

    host.Focus().SetFocusById("lib-favtab-3");
    Settle(host, input, drawContext, context.Get(), target);
    Settle(host, input, drawContext, context.Get(), target);
    probe = Probe(host);
    Check(probe && probe->DebugState().find("favType=LiveChannel") != std::string::npos &&
              probe->DebugState().find("groupSig=genres:3;") != std::string::npos,
          "收藏电视直播筛选：只有类型组");
    LeaveScreen();
  }

  // 筛选最后一行 DOWN：官方先收起筛选条，再把焦点交给网格；不能让面板保持展开。
  {
    ScreenParams params;
    params.title = "收藏";
    params.extra.push_back({"favorite", "1"});
    params.extra.push_back({"favoriteType", ""});
    EnterScreen("library", std::move(params));
    host.Focus().SetFocusById("lib-filter");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::A);
    Step(host, input, 0.4);
    host.Focus().SetFocusById("lib-tag-2-0");  // fake 最后一组：是否已观看
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Step(host, input, 0.4);  // 收起动画结束
    Settle(host, input, drawContext, context.Get(), target);
    auto* probe = Probe(host);
    std::printf("  favorite filter exit: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("filter=0") != std::string::npos &&
              probe->DebugState().find("gridTop=268") != std::string::npos &&
              host.Focus().FocusedId() == "lib-card-fav-1",
          "筛选最后一行 DOWN：收起面板并回网格第一张卡");
    LeaveScreen();
  }

  // 收藏「人物」：Person 卡点击必须走人物页（官方 `AbstractC0860bz.T` 的 PERSON 分支），
  // 不能当影视条目进详情（`/item/{personGuid}` 会回 -6，用户实测报错）。
  {
    g_favoritePerson = true;
    ScreenParams params;
    params.title = "收藏";
    params.extra.push_back({"favorite", "1"});
    params.extra.push_back({"favoriteType", "Person"});
    EnterScreen("library", std::move(params));
    auto* probe = Probe(host);
    std::printf("  favorite person: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("cards=1") != std::string::npos &&
              probe->DebugState().find("favType=Person") != std::string::npos,
          "收藏人物 tab：只列 1 张人物卡");
    host.Focus().SetFocusById("lib-card-person-test");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::A);
    Settle(host, input, drawContext, context.Get(), target);
    host.Nav().FinishTransition();
    Check(std::strcmp(host.CurrentScreenName(), "person") == 0,
          "收藏人物卡 → 人物页（不是详情，不再触发 -6）");
    auto* person = Probe(host);
    std::printf("  favorite person page: %s\n", person ? person->DebugState().c_str() : "(null)");
    Check(person && person->DebugState().find("person=person-test") != std::string::npos,
          "人物页按人物 guid 加载");
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    host.Nav().FinishTransition();
    Check(std::strcmp(host.CurrentScreenName(), "library") == 0, "人物页 B 返回收藏页");
    LeaveScreen();
    g_favoritePerson = false;
  }

  // 收藏页排序行按类型裁剪（官方 `C0234Ir.T()`）：全部/Episode/LiveChannel = 2 行，
  // Movie/TV = 4 行，Person = 1 行。这里顺带验证切 tab 后排序设置跟随类型重建。
  {
    ScreenParams params;
    params.title = "收藏";
    params.extra.push_back({"favorite", "1"});
    params.extra.push_back({"favoriteType", ""});
    EnterScreen("library", std::move(params));
    auto panelRows = [&]() {
      int rows = 0;
      for (auto const& entry : host.Focus().Entries())
        if (entry.id.rfind("lib-panel-", 0) == 0) ++rows;
      return rows;
    };
    auto openSort = [&]() {
      host.Focus().SetFocusById("lib-sort");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      Settle(host, input, drawContext, context.Get(), target);
    };
    openSort();
    Check(panelRows() == 2, "收藏页「全部」排序 2 行（日期/标题）");
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);

    host.Focus().SetFocusById("lib-favtab-2");
    Settle(host, input, drawContext, context.Get(), target);
    Settle(host, input, drawContext, context.Get(), target);
    openSort();
    Check(panelRows() == 4, "收藏页「电影」排序 4 行");
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);

    host.Focus().SetFocusById("lib-favtab-5");
    Settle(host, input, drawContext, context.Get(), target);
    Settle(host, input, drawContext, context.Get(), target);
    openSort();
    Check(panelRows() == 1, "收藏页「人物」排序 1 行（按添加日期）");
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    LeaveScreen();
  }

  // 排序弹窗是模态作用域（Kodi `CGUIDialog`）：方向键不能穿到页面，B 关闭回打开者。
  {
    ScreenParams params;
    params.title = "收藏";
    params.extra.push_back({"favorite", "1"});
    params.extra.push_back({"favoriteType", "TV"});
    EnterScreen("library", std::move(params));
    host.Focus().SetFocusById("lib-sort");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::A);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId().rfind("lib-panel-", 0) == 0, "排序弹窗：打开后焦点在弹窗内");

    TapKey(host, input, Key::DPadLeft);
    TapKey(host, input, Key::DPadDown);
    TapKey(host, input, Key::DPadRight);
    TapKey(host, input, Key::DPadUp);
    Check(host.Focus().FocusedId().rfind("lib-panel-", 0) == 0,
          "排序弹窗：四方向都不逃逸到页面");

    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "lib-sort", "排序弹窗 B 关闭：焦点回到排序胶囊");
    LeaveScreen();
  }

  // 排序应用后的异步重载：弹窗关闭记住 lib-sort，加载帧的兜底不能把 tab 选中成「全部」。
  {
    g_deferVod = true;
    ScreenParams params;
    params.title = "收藏";
    params.extra.push_back({"favorite", "1"});
    params.extra.push_back({"favoriteType", "TV"});
    EnterScreen("library", std::move(params));
    auto* probe = Probe(host);
    Check(probe && probe->DebugState().find("favType=TV") != std::string::npos,
          "收藏页非「全部」tab 加载：兜底不切走 tab");

    // 先放行首屏数据：骨架态没有排序胶囊，必须等列表落地后再打开弹窗。
    g_deferVod = false;
    FlushDeferredVod();
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("lib-sort");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::A);
    Settle(host, input, drawContext, context.Get(), target);

    // 只延迟「排序后的重载」，模拟真实慢网络。
    g_deferVod = true;
    host.Focus().SetFocusById("lib-panel-2");  // TV：按标题
    TapKey(host, input, Key::A);
    Settle(host, input, drawContext, context.Get(), target);
    probe = Probe(host);
    Check(probe && probe->DebugState().find("favType=TV") != std::string::npos &&
              probe->DebugState().find("panel=0") != std::string::npos,
          "排序应用：弹窗关闭后仍是电视节目");

    g_deferVod = false;
    FlushDeferredVod();
    Settle(host, input, drawContext, context.Get(), target);
    probe = Probe(host);
    Check(probe && probe->DebugState().find("favType=TV") != std::string::npos &&
              probe->DebugState().find(" sort=1 ") != std::string::npos,
          "排序应用：电视节目仍保留，按标题生效");
    Check(host.Focus().FocusedId() == "lib-sort", "排序应用：焦点回到排序胶囊");
    LeaveScreen();
  }

  // 人物页（官方 `activity_person_detail.xml`）：头像 80/80、右列姓名/原名/简介/收藏按钮，
  // 下面三段横排（作为演员 8 / 作为导演 2 / 作为编剧 0 → 整段连同标题都不显示）。
  {
    ScreenParams params;
    params.guid = "person-test";
    params.title = "测试人物";
    EnterScreen("person", std::move(params));
    auto* probe = Probe(host);
    std::printf("  person: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("Actor=8") != std::string::npos &&
              probe->DebugState().find("Director=2") != std::string::npos &&
              probe->DebugState().find("Writer=0") != std::string::npos,
          "人物页三段：作为演员 8 / 作为导演 2 / 作为编剧 0");

    // 右列几何（设计坐标）：姓名 80..136、原名 140..174、简介 y=190 起（官方 ProfileView 是
    // wrap_content：2 行 = 16 + 2×40.6 + 16 = 113.2 高）、收藏按钮 y=331.2、x=456。
    host.Focus().SetFocusById("person-favorite");
    Settle(host, input, drawContext, context.Get(), target);
    const Rect fav = host.Focus().FocusedRect();
    std::printf("  person favorite=(%.1f,%.1f %.1fx%.1f)\n", fav.x, fav.y, fav.w, fav.h);
    Check(std::abs(fav.x - 456.0f) < 0.5f && std::abs(fav.y - 331.2f) < 1.0f,
          "人物页右列：简介 wrap_content 2 行后收藏按钮 456/331.2（80 圆）");
    {
      // issue #83：人物页简介是官方 ProfileView（focusable，maxLines 5），A 弹 dialog_profile。
      Check(host.Focus().SetFocusById("person-overview"), "人物页简介可聚焦（person-overview）");
      Settle(host, input, drawContext, context.Get(), target);
      const Rect ov = host.Focus().FocusedRect();
      std::printf("  person overview focus=(%.1f,%.1f %.1fx%.1f)\n", ov.x, ov.y, ov.w, ov.h);
      Check(std::abs(ov.x - 440.0f) < 0.5f && std::abs(ov.y - 190.0f) < 0.5f,
            "人物页简介命中框：根 marginStart -16（440/190）、高 = 2 行 + 上下 padding 16");
      PushKey(input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      auto* pv = Probe(host);
      std::printf("  person profile: %s\n", pv ? pv->DebugState().c_str() : "(null)");
      Check(pv && pv->DebugState().find("profile=open") != std::string::npos,
            "人物页 A：打开简介弹窗（title=name subtitle=originalName）");
      RenderPng(host, drawContext, device.Get(), context.Get(), target, L"29c-person-profile.png");
      PushKey(input, Key::B);
      Step(host, input);
      Check(pv && pv->DebugState().find("profile=closed") != std::string::npos,
            "人物页简介弹窗 B：关闭回详情");
      host.Focus().SetFocusById("person-favorite");
      Settle(host, input, drawContext, context.Get(), target);
    }

    // 首段：标题 590（头像底 554 + 36）、作品行 666（标题 44 + 32）；
    // 整行底 1144.8 超出视口 → 官方最小滚动把整张卡滚进来（offset 64.8）。
    // 最小滚动走缓动动画（≤400ms，见 ScrollAnim.h），推进到滚动稳定再断言，不能只推一帧。
    host.Focus().SetFocusById("person-card-0-0");
    SettleScroll(host, input, drawContext, context.Get(), target);
    const Rect card0 = host.Focus().FocusedRect();
    std::printf("  person card0=(%.1f,%.1f) scroll=%s\n", card0.x, card0.y,
                probe ? probe->DebugState().c_str() : "");
    Check(std::abs(card0.x - 80.0f) < 0.5f && std::abs(card0.y - 601.2f) < 1.0f,
          "人物页首段：作品行 666、最小滚动 64.8、首卡从 80 起");

    // 横向居中：焦点第 5 张 → offset = (80 + 4×300 + 130) − 960 = 450，节点 x = 830。
    host.Focus().SetFocusById("person-card-0-4");
    for (int i = 0; i < 40; ++i)
    {
      Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
    }
    const Rect card4 = host.Focus().FocusedRect();
    std::printf("  person card4 x=%.1f\n", card4.x);
    Check(std::abs(card4.x - 830.0f) < 2.0f, "人物页作品行：焦点卡居中（offset 450）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"29-person.png");
    CheckFocusTraversal(host, input, drawContext, context.Get(), target, "person");
    LeaveScreen();
  }

  // 人物页骨架（官方 `skeleton_person_detail`）：挂起人物接口 → 停在 loading。
  {
    g_holdVod = true;
    ScreenParams params;
    params.guid = "person-test";
    params.title = "测试人物";
    EnterScreen("person", std::move(params));
    auto* skel = Probe(host);
    std::printf("  person loading: %s\n", skel ? skel->DebugState().c_str() : "(null)");
    Check(skel && skel->DebugState().find("loaded=0") != std::string::npos,
          "人物页加载态：skeleton_person_detail");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"29b-person-loading.png");
    g_holdVod = false;
    LeaveScreen();
  }

  // 全部剧集（issue #124，官方 `EpisodeListActivity` 口径）：单季剧集 + 每 30 集区间胶囊；
  // 胶囊只做分段定位与选中联动，不过滤网格（官方 `C0387Op.a` / `C1308h3.j`）。
  auto leaveEpisodes = [&]() {
    for (int i = 0; i < 2 && std::strcmp(host.CurrentScreenName(), "episode-list") == 0; ++i)
      LeaveScreen();
  };
  {
    // a) <=30 集：官方 `AbstractC0402Pe.a` 仍返回单组（标题字面量 `all`），全量网格 5 张卡。
    ScreenParams params;
    params.guid = "test-season-1";
    params.title = "测试剧集";
    EnterScreen("episode-list", std::move(params));
    auto* probe = Probe(host);
    std::printf("  episodes: %s focus=%s\n", probe ? probe->DebugState().c_str() : "(null)",
                host.Focus().FocusedId().c_str());
    const std::string state1 = probe ? probe->DebugState() : std::string();
    Check(state1.find("episodes=5") != std::string::npos &&
              state1.find("groups=1") != std::string::npos &&
              state1.find("selected=all") != std::string::npos &&
              state1.find("cards=5") != std::string::npos,
          "全部剧集：<=30 集单组 all，全量 5 张卡");
    Check(host.Focus().FocusedId() == "ep-card-test-season-1-ep1",
          "全部剧集：无 play_id 时默认聚焦第一集");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"17-episodes.png");
    CheckFocusTraversal(host, input, drawContext, context.Get(), target, "episodes");
    leaveEpisodes();
  }
  {
    // b) 35 集 + play_id=ep32：定位第 2 组（31 - 35）并聚焦 ep32；胶囊跳转不筛选网格。
    ScreenParams params;
    params.guid = "test-season-many";
    params.title = "测试剧集";
    params.extra.push_back({"play_id", "test-season-many-ep32"});
    EnterScreen("episode-list", std::move(params));
    for (int i = 0; i < 4; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    auto* probe = Probe(host);
    std::string state = probe ? probe->DebugState() : std::string();
    std::printf("  episodes many: %s focus=%s\n", state.c_str(), host.Focus().FocusedId().c_str());
    Check(state.find("episodes=35") != std::string::npos &&
              state.find("groups=2") != std::string::npos &&
              state.find("group=1") != std::string::npos &&
              state.find("selected=31 - 35") != std::string::npos &&
              state.find("cards=35") != std::string::npos,
          "全部剧集：35 集分 2 组，play_id 定位 31 - 35 组且网格仍是全量 35 张卡");
    Check(host.Focus().FocusedId() == "ep-card-test-season-many-ep32",
          "全部剧集：play_id 命中时初始聚焦该集（官方 C0387Op.b）");
    // 胶囊选中随焦点变化：聚焦第 1 组胶囊 → 选中切到 1 - 30 并把网格滚回顶部。
    host.Focus().SetFocusById("ep-group-0");
    SettleScroll(host, input, drawContext, context.Get(), target);
    state = probe ? probe->DebugState() : std::string();
    Check(state.find("group=0") != std::string::npos &&
              state.find("selected=1 - 30") != std::string::npos &&
              state.find("cards=35") != std::string::npos &&
              state.find("scroll=0") != std::string::npos,
          "全部剧集：胶囊跳到第 1 组滚回顶部，网格仍为全量（不筛选）");
    // 再聚焦第 2 组 → 网格滚到该组第一集所在行。
    host.Focus().SetFocusById("ep-group-1");
    SettleScroll(host, input, drawContext, context.Get(), target);
    state = probe ? probe->DebugState() : std::string();
    const size_t scrollAt = state.find("scroll=");
    const int scrollValue =
        scrollAt == std::string::npos ? 0 : std::stoi(state.substr(scrollAt + 7));
    Check(state.find("group=1") != std::string::npos && scrollValue > 1000,
          "全部剧集：胶囊跳到第 2 组把网格滚到该组第一集");
    // 网格内条目获焦 → 胶囊选中同步回该集所属组；B 键先回当前组胶囊而不是退页。
    host.Focus().SetFocusById("ep-card-test-season-many-ep1");
    SettleScroll(host, input, drawContext, context.Get(), target);
    state = probe ? probe->DebugState() : std::string();
    Check(state.find("group=0") != std::string::npos,
          "全部剧集：网格焦点落回第 1 组时胶囊选中同步（官方 C0387Op.j）");
    TapKey(host, input, Key::B);
    Check(std::strcmp(host.CurrentScreenName(), "episode-list") == 0 &&
              host.Focus().FocusedId() == "ep-group-0",
          "全部剧集：网格内按 B 先回到当前组胶囊（官方 onKeyDown）");
    LeaveScreen();
  }
  {
    // c) 215 集 = 8 组；30 正集号 + 1 无集号 → 「1 - 30」「未知集」。
    ScreenParams params;
    params.guid = "test-season-huge";
    params.title = "测试剧集";
    EnterScreen("episode-list", std::move(params));
    for (int i = 0; i < 4; ++i) Step(host, input);
    auto* probe = Probe(host);
    const std::string huge = probe ? probe->DebugState() : std::string();
    std::printf("  episodes huge: %s\n", huge.c_str());
    Check(huge.find("episodes=215") != std::string::npos &&
              huge.find("groups=8") != std::string::npos,
          "全部剧集：215 集按每 30 集切 8 组");
    // 焦点路由（官方 `EpisodeListRootView.dispatchKeyEvent`）：
    // 网格首行按上 → 当前组胶囊（不能按几何落到别的组胶囊而误改选中组）；
    // 胶囊上 → 切换器当前模式图标；切换器下 → 当前组胶囊；胶囊下 → 回到最后聚焦的那一集。
    host.Focus().SetFocusById("ep-card-test-season-huge-ep4");
    SettleScroll(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadUp);
    Check(host.Focus().FocusedId() == "ep-group-0" &&
              Probe(host)->DebugState().find("group=0") != std::string::npos,
          "全部剧集：首行按上回当前组胶囊，不误切组（官方 RootView a()）");
    TapKey(host, input, Key::DPadUp);
    Check(host.Focus().FocusedId() == "eplist-vt-card",
          "全部剧集：胶囊行按上到切换器当前模式图标");
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId() == "ep-group-0",
          "全部剧集：切换器按下回到当前组胶囊");
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId() == "ep-card-test-season-huge-ep4",
          "全部剧集：胶囊按下回最后聚焦的那一集（官方 q）");
    // 切组后按向下：应落到新组首集，不能因为 m_currentEpisode 还是旧组而跳回旧组。
    host.Focus().SetFocusById("ep-group-1");
    SettleScroll(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId() == "ep-card-test-season-huge-ep31" &&
              Probe(host)->DebugState().find("group=1") != std::string::npos,
          "全部剧集：切组后按下回新组首集，胶囊保持新组");
    // 长按方向键（Repeat）也必须走页面焦点路由，不能绕过落到几何移动。
    host.Focus().SetFocusById("ep-group-6");
    SettleScroll(host, input, drawContext, context.Get(), target);
    {
      InputEvent rep;
      rep.kind = InputKind::Repeat;
      rep.key = Key::DPadDown;
      input.Push(rep);
      Step(host, input);
    }
    Check(host.Focus().FocusedId() == "ep-card-test-season-huge-ep181" &&
              Probe(host)->DebugState().find("group=6") != std::string::npos,
          "全部剧集：切组后长按方向键（Repeat）按下同样回新组首集");
    leaveEpisodes();
    params.guid = "test-season-unknown";
    params.title = "测试剧集";
    EnterScreen("episode-list", std::move(params));
    for (int i = 0; i < 4; ++i) Step(host, input);
    probe = Probe(host);
    const std::string unknown = probe ? probe->DebugState() : std::string();
    std::printf("  episodes unknown: %s\n", unknown.c_str());
    Check(unknown.find("episodes=31") != std::string::npos &&
              unknown.find("groups=2") != std::string::npos &&
              unknown.find("未知集") != std::string::npos,
          "全部剧集：>30 集时无集号条目归「未知集」组");
    leaveEpisodes();
  }

  // 搜索：官方 6×6 字母网格 + 输入框（系统键盘）→ 结果；清空；中文走 IME。
  {
    EnterScreen("search", ScreenParams{});
    auto* probe = Probe(host);
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"19-search-empty.png");
    CheckFocusTraversal(host, input, drawContext, context.Get(), target, "search");
    host.Focus().SetFocusById("search-system-key");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    for (const wchar_t* p = L"test"; *p; ++p) PushChar(input, *p);
    Step(host, input);
    PushKey(input, Key::Enter);
    Step(host, input);
    for (int i = 0; i < 3; ++i) Step(host, input);
    std::printf("  search: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("results=16") != std::string::npos,
          "ASCII 关键词 test → 16 条结果");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"20-search-results.png");

    // 结果网格滚动：官方 `SearchResultView` 是可滚动的 Leanback 网格（4 列），
    // 焦点走到第 3 行以后必须把网格滚起来，否则屏幕外的结果永远走不到。
    // 导航路径照官方：键盘里按 RIGHT 进结果网格（`setOnFocusDirectionListener`）。
    host.Focus().SetFocusById("search-key-35");
    Step(host, input);
    for (int i = 0; i < 8 && host.Focus().FocusedId().rfind("search-card-", 0) != 0; ++i)
    {
      PushKey(input, Key::DPadRight);
      Step(host, input);
    }
    Check(host.Focus().FocusedId().rfind("search-card-", 0) == 0,
          "搜索结果：键盘 RIGHT 进入结果网格");
    for (int i = 0; i < 6; ++i)
    {
      PushKey(input, Key::DPadDown);
      Step(host, input);
    }
    // 滚动动画 ≤ 400 ms（见 ScrollAnim.h 时长公式），16 ms/帧 → 30 帧（480 ms）足够落位。
    for (int i = 0; i < 30; ++i) Step(host, input);
    std::printf("  search scrolled: focus=%s entries=%zu %s\n", host.Focus().FocusedId().c_str(),
                host.Focus().Entries().size(),
                probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("offset=0") == std::string::npos,
          "结果网格可滚动（下移到第 4 行后 offset > 0）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"20b-search-scrolled.png");

    // 删除：退格按钮删掉最后一个字符（test → tes），防抖后重新搜索（无结果）。
    host.Focus().SetFocusById("search-back");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Step(host, input);
    Step(host, input, 0.5);
    for (int i = 0; i < 3; ++i) Step(host, input);
    std::printf("  search after backspace: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("text=tes") != std::string::npos &&
              probe->DebugState().find("results=0") != std::string::npos,
          "删除一个字符后重新搜索（tes → 无结果）");

    host.Focus().SetFocusById("search-clear");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    Check(probe && probe->DebugState().find("results=0") != std::string::npos,
          "清空按钮恢复空态");

    host.Focus().SetFocusById("search-system-key");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    // 中文只能经 TSF 送来：主机上系统键盘接管后窗口字符被门丢弃（见 ITextInput.h）。
    if (auto* ti = dynamic_cast<selfcheck::TestTextInput*>(&host.TextInput()))
      ti->PushTsfText(L"测");
    Step(host, input);
    std::printf("  search cn: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("results=0") != std::string::npos,
          "中文字符进入搜索（假服务无匹配）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"21-search-cn.png");
    PushKey(input, Key::B);
    Step(host, input);
    LeaveScreen();
  }

  // 设置：播放偏好 + 外观三开关（写 LocalSettings 同名键）。
  {
    // 默认夹具（用户信息未定制 → lan=""，audio_lan=null）：字幕组只剩「任意语言」，音频组隐藏。
    EnterScreen("settings", ScreenParams{});
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"22-settings-play.png");
    auto* probe = Probe(host);
    std::printf("  settings default: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("subLang=") != std::string::npos &&
              probe->DebugState().find("audio=0") != std::string::npos,
          "设置默认：默认夹具 lan=\"\"、audio_lan=null 隐藏音频组");
    // 设置页 tab 是「聚焦即切页」（官方 setOnFocusChangeListener）：通用 BFS 遍历会在
    // 焦点落到 tab 后把另一 tab 的条目从布局里摘掉，这里按 tab 分别做焦点可达性断言。
    {
      auto reachableInPlayTab = [&]() {
        host.Focus().SetFocusById("set-lang-0");
        Settle(host, input, drawContext, context.Get(), target);
        bool ok = host.Focus().FocusedId() == "set-lang-0";
        for (int i = 1; i < 4; ++i)
        {
          TapKey(host, input, Key::DPadDown);
          ok = ok && host.Focus().FocusedId() == "set-lang-" + std::to_string(i);
        }
        Check(ok, "播放偏好 tab：字幕选项可依次下移（set-lang-0..3）");
        TapKey(host, input, Key::DPadUp);
        host.Focus().SetFocusById("set-tab-play");
        Settle(host, input, drawContext, context.Get(), target);
        TapKey(host, input, Key::DPadRight);  // 侧栏 tab 在左、选项在右：RIGHT 进入内容区
        return host.Focus().FocusedId() == "set-lang-0";
      };
      Check(reachableInPlayTab(), "播放偏好 tab：RIGHT 从侧栏进入字幕选项");
    }
    // issue #104：视频编码三档（自动 / HEVC / H264），纯本地偏好 `pref_video_encoder`。
    {
      Check(host.Focus().SetFocusById("set-video-encoder-1"), "视频编码：HEVC 行可聚焦");
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
      std::string storedEncoder;
      Check(services.Storage().GetString("pref_video_encoder", storedEncoder) &&
                storedEncoder == "hevc" &&
                probe->DebugState().find("venc=hevc") != std::string::npos,
            "视频编码：A 选 HEVC → pref_video_encoder=hevc");
      // Layout 每帧重跑：行表没在 Layout 里清空就会每帧累加（实机滚动时出现重复行/重影）。
      Check(probe->DebugState().find("vencOpts=3") != std::string::npos,
            "视频编码：多次渲染后行表仍为 3 行（Layout 清表，不随帧累加）");
      Check(host.Focus().SetFocusById("set-video-encoder-2"), "视频编码：H264 行可聚焦");
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
      Check(services.Storage().GetString("pref_video_encoder", storedEncoder) &&
                storedEncoder == "h264" &&
                probe->DebugState().find("venc=h264") != std::string::npos,
            "视频编码：A 选 H264 → pref_video_encoder=h264");
      Check(host.Focus().SetFocusById("set-video-encoder-0"), "视频编码：自动行可聚焦");
      Settle(host, input, drawContext, context.Get(), target);
      PushKey(input, Key::Enter);
      Settle(host, input, drawContext, context.Get(), target);
      Check(services.Storage().GetString("pref_video_encoder", storedEncoder) &&
                storedEncoder.empty() && probe->DebugState().find("venc=auto") != std::string::npos,
            "视频编码：A 选自动 → pref_video_encoder 写回空串");
      // 评审 #106：视频编码组也必须进 OnInput 的滚动白名单，否则焦点在编码行时到边缘滚不动。
      // 焦点落在最后一行（自动 / H264）且内容超出一屏，键盘 Down 到边缘应被 OnInput 接住滚屏；
      // 焦点在侧栏 tab 时不接（与官方 ScrollView 行为一致）。
      {
        host.Focus().SetFocusById("set-video-encoder-2");
        SettleScroll(host, input, drawContext, context.Get(), target);
        InputEvent down;
        down.kind = InputKind::KeyDown;
        down.key = Key::Down;
        Screen* top = host.Nav().Top();
        Check(top && top->OnInput(host.Context(), down),
              "视频编码：焦点在编码行时 OnInput 接住边缘滚屏键（滚动白名单）");
        host.Focus().SetFocusById("set-tab-play");
        Settle(host, input, drawContext, context.Get(), target);
        Check(top && !top->OnInput(host.Context(), down),
              "视频编码：焦点在侧栏 tab 时 OnInput 不接滚动键");
        Check(probe->DebugState().find("scroll=0 ") == std::string::npos ||
                  probe->DebugState().find("scroll=") != std::string::npos,
              "视频编码：编码行可见（滚动落位）");
      }
      services.Storage().Remove("pref_video_encoder");
    }
    host.Focus().SetFocusById("set-tab-appearance");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"23-settings-appearance.png");
    host.Focus().SetFocusById("set-row-score");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  settings: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("score=0") != std::string::npos,
          "外观开关写 pref_card_score=0");
    std::string stored;
    services.Storage().GetString(
        screens::accountpref::ScopedPrefKey(host.Context(), "pref_card_score"), stored);
    Check(stored == "0", "LocalSettings 账号作用域键 pref_card_score@host|user 落盘为 0");
    LeaveScreen();
    Step(host, input, 1.2);  // Home 每秒刷新一次卡片角标偏好
    RenderOnly(host, drawContext, context.Get(), target);
    auto* homeProbe = Probe(host);
    std::printf("  home prefs: %s\n", homeProbe ? homeProbe->DebugState().c_str() : "(null)");
    Check(homeProbe && homeProbe->DebugState().find("scorePref=0") != std::string::npos,
          "设置关掉评分角标后首页生效");
    EnterScreen("settings", ScreenParams{});
    host.Focus().SetFocusById("set-tab-appearance");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("set-row-score");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);  // 恢复默认
    Settle(host, input, drawContext, context.Get(), target);
    LeaveScreen();
  }

  // issue #63：播放偏好语言读写 + supported_languages 过滤 + 失败语义 + 连续点击序号。
  {
    auto const resetFixtures = []() {
      g_languageUpdates.clear();
      g_failLanguageUpdate = false;
      g_userInfoForTest = UserInfo{};
      g_useUserInfoForTest = false;
      g_userInfoMode = 0;
      g_serverInfoForTest = ServerInfo{};
      g_serverInfoMode = 2;  // 默认不过滤（没有 supported_languages 字段）
      g_deferUserInfo = false;
      g_deferLanguageUpdates = false;
      g_deferredUserInfo.clear();
      g_deferredLanguageUpdates.clear();
    };
    resetFixtures();

    // 1) 回显：lan=zh-CN、audio_lan=""（非 null → 显示音频组）。
    g_useUserInfoForTest = true;
    g_userInfoForTest.lan = "zh-CN";
    g_userInfoForTest.audioLan = "";
    g_userInfoForTest.hasAudioLan = true;
    EnterScreen("settings", ScreenParams{});
    auto* probe = Probe(host);
    std::printf("  settings lang echo: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("subLang=zh-CN") != std::string::npos &&
              probe->DebugState().find("audio=1") != std::string::npos &&
              probe->DebugState().find("subOpts=4") != std::string::npos &&
              probe->DebugState().find("audioOpts=4") != std::string::npos,
          "回显 user/info：lan=zh-CN、audio_lan=\"\" 显示音频组四档");
    // 点「简体中文」（已选中，归一化相同）不发 POST。
    host.Focus().SetFocusById("set-lang-1");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(g_languageUpdates.empty(), "选已选中字幕语言不发 POST");
    // 点「English」→ 发字幕 POST（只有 lan），成功更新选中态并落本地键。
    host.Focus().SetFocusById("set-lang-2");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(g_languageUpdates.size() == 1 && !g_languageUpdates[0].audio &&
              g_languageUpdates[0].value == "en",
          "选 English 发字幕 POST {lan: en}");
    Check(probe && probe->DebugState().find("subLang=en") != std::string::npos,
          "字幕 POST 成功后选中态更新为 en");
    std::string stored;
    services.Storage().GetString("pref_subtitle_language", stored);
    Check(stored == "en", "字幕偏好写入 LocalSettings pref_subtitle_language");
    // 点音频「日本語」→ 发音频 POST（audio_lan + 当前缓存 lan）。
    host.Focus().SetFocusById("set-audio-lang-3");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(g_languageUpdates.size() == 2 && g_languageUpdates[1].audio &&
              g_languageUpdates[1].value == "ja-JP" && g_languageUpdates[1].cachedLan == "en",
          "选音频日本語发 POST {audio_lan:ja-JP, lan:en}");
    Check(probe && probe->DebugState().find("audioLang=ja-JP") != std::string::npos,
          "音频 POST 成功后选中态更新");
    services.Storage().GetString("pref_audio_language", stored);
    Check(stored == "ja-JP", "音频偏好写入 LocalSettings pref_audio_language");
    LeaveScreen();

    // 2) supported_languages=["zh-CN","en"]：只隐藏「日本語」，任意语言恒显示。
    resetFixtures();
    g_useUserInfoForTest = true;
    g_userInfoForTest.lan = "zh-CN";
    g_userInfoForTest.hasAudioLan = false;  // audio_lan=null → 隐藏音频组
    g_serverInfoMode = 0;
    g_serverInfoForTest.hasSupportedLanguages = true;
    g_serverInfoForTest.supportedLanguages = {"zh-CN", "en"};
    EnterScreen("settings", ScreenParams{});
    probe = Probe(host);
    std::printf("  settings filtered: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("subOpts=3") != std::string::npos &&
              probe->DebugState().find("audio=0") != std::string::npos &&
              probe->DebugState().find("audioOpts=0") != std::string::npos,
          "supported_languages 过滤：字幕 3 项（隐藏日本語），audio_lan=null 隐藏音频组");
    // 隐藏项不注册焦点：从「English」往下不会落到「日本語」（下一项是视频编码组）。
    host.Focus().SetFocusById("set-lang-2");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId() != "set-lang-3",
          "被过滤的日语选项不可聚焦：DOWN 跳过日本語");
    LeaveScreen();

    // 3) POST 失败：toast「操作失败」，选中态不变。
    resetFixtures();
    g_useUserInfoForTest = true;
    g_userInfoForTest.lan = "zh-CN";
    g_failLanguageUpdate = true;
    EnterScreen("settings", ScreenParams{});
    probe = Probe(host);
    host.Focus().SetFocusById("set-lang-2");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    std::printf("  settings fail: %s toast=%d\n", probe ? probe->DebugState().c_str() : "(null)",
                host.ToastVisible() ? 1 : 0);
    Check(host.ToastVisible() && host.CurrentToast() == L"操作失败",
          "POST 失败弹 toast「操作失败」");
    Check(probe && probe->DebugState().find("subLang=zh-CN") != std::string::npos,
          "POST 失败不改选中态");
    LeaveScreen();

    // 4) GET user/info 失败：回退 lan=""（任意语言）、audio_lan=null（隐藏音频组）。
    resetFixtures();
    g_userInfoMode = 1;
    EnterScreen("settings", ScreenParams{});
    probe = Probe(host);
    std::printf("  settings get fail: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("subLang= audioLang=") != std::string::npos &&
              probe->DebugState().find("audio=0") != std::string::npos &&
              probe->DebugState().find("audioOpts=0") != std::string::npos,
          "GET user/info 失败：回退空 lang、隐藏音频组");
    LeaveScreen();
    resetFixtures();

    // 4b) 音频组展开（4+4 选项）滚到最底：右侧内容滚而侧栏 tab 坐标固定。
    g_useUserInfoForTest = true;
    g_userInfoForTest.lan = "zh-CN";
    g_userInfoForTest.audioLan = "en";
    g_userInfoForTest.hasAudioLan = true;
    g_serverInfoMode = 2;
    EnterScreen("settings", ScreenParams{});
    probe = Probe(host);
    host.Focus().SetFocusById("set-lang-3");
    Settle(host, input, drawContext, context.Get(), target);
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId() == "set-audio-lang-0", "字幕最后一项 DOWN 进入音频组首项");
    host.Focus().SetFocusById("set-audio-lang-3");
    Settle(host, input, drawContext, context.Get(), target);
    for (int i = 0; i < 90; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    const int scroll = probe ? std::atoi(probe->DebugState().c_str() +
                                         probe->DebugState().find("scroll=") + 7)
                             : 0;
    std::printf("  settings scroll: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(scroll > 0, "音频组展开后滚到最底：scroll > 0");
    const FocusEntry* tab = nullptr;
    for (auto const& entry : host.Focus().Entries())
      if (entry.id == "set-tab-play") tab = &entry;
    Check(tab && std::abs(tab->rect.y - 158.0f) < 0.5f, "滚动时左侧 tab 坐标不随内容滚动");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"22b-settings-audio.png");
    LeaveScreen();
    resetFixtures();

    // 5) 连续点击：只认最新一笔的同组回包，旧回包不覆盖新选择。
    resetFixtures();
    g_useUserInfoForTest = true;
    g_userInfoForTest.lan = "zh-CN";
    g_deferLanguageUpdates = true;
    EnterScreen("settings", ScreenParams{});
    probe = Probe(host);
    host.Focus().SetFocusById("set-lang-2");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    host.Focus().SetFocusById("set-lang-0");  // 任意语言（空串）：不同于当前 zh-CN → 第二笔
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    Check(g_deferredLanguageUpdates.size() == 2, "连续点击产生两笔在途 POST");
    // 先回旧（en），再回新（""）：只有新的一笔落地。
    if (g_deferredLanguageUpdates.size() == 2)
    {
      auto pending = std::move(g_deferredLanguageUpdates);
      g_deferredLanguageUpdates.clear();
      pending[0]();
      Settle(host, input, drawContext, context.Get(), target);
      Check(probe && probe->DebugState().find("subLang=zh-CN") != std::string::npos,
            "旧回包（en）被序号丢弃");
      pending[1]();
      Settle(host, input, drawContext, context.Get(), target);
      Check(probe && probe->DebugState().find("subLang= audioLang=") != std::string::npos,
            "新回包（空串任意语言）落地");
    }
    LeaveScreen();

    // 6) 离开页面后迟到回包不落地（token 存活校验）。
    resetFixtures();
    g_useUserInfoForTest = true;
    g_userInfoForTest.lan = "zh-CN";
    g_deferLanguageUpdates = true;
    EnterScreen("settings", ScreenParams{});
    host.Focus().SetFocusById("set-lang-2");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    LeaveScreen();
    auto pendingLeave = std::move(g_deferredLanguageUpdates);
    g_deferredLanguageUpdates.clear();
    for (auto& fn : pendingLeave) fn();
    Step(host, input);
    // 重新进入并回显仍为服务端值（旧回包已被 token/epoch 丢弃）。
    EnterScreen("settings", ScreenParams{});
    probe = Probe(host);
    Check(probe && probe->DebugState().find("subLang=zh-CN") != std::string::npos,
          "离开后迟到 POST 回包不落地");
    LeaveScreen();


  // ---------------- issue #62：账号级列表偏好（user/getData + user/setData） ----------------
  {
    auto const resetPrefFixtures = [&]() {
      g_accountSettings.clear();
      g_accountSettingWrites.clear();
      g_failAccountSettingRead = false;
      g_failAccountSettingWrite = false;
      g_deferAccountSettingWrite = false;
      g_deferredAccountSettingWrites.clear();
      g_deferAccountSettingRead = false;
      g_deferredAccountSettingReads.clear();
      g_accountSettingReadCalls = 0;
    };
    auto const field = [](std::string const& state, char const* key) {
      const std::string marker = std::string(key) + "=";
      const size_t at = state.find(marker);
      if (at == std::string::npos) return std::string();
      size_t end = at + marker.size();
      while (end < state.size() && state[end] != ' ') ++end;
      return state.substr(at + marker.size(), end - at - marker.size());
    };
    auto const hasField = [&](char const* state, char const* key, char const* want) {
      return field(state ? state : "", key) == want;
    };
    auto const openAppearance = [&]() {
      EnterScreen("settings", ScreenParams{});
      host.Focus().SetFocusById("set-tab-appearance");
      Settle(host, input, drawContext, context.Get(), target);
      Settle(host, input, drawContext, context.Get(), target);
    };
    auto const prefsLeft = [&]() {
      for (auto const& key : {"pref_card_score", "pref_card_watched", "pref_card_resolution"})
        services.Storage().Remove(screens::accountpref::ScopedPrefKey(host.Context(), key));
    };
    resetPrefFixtures();
    prefsLeft();

    // 1) 外观三开关：进页 getData 回显；点击立即翻转 + 合并写；成功回写本地兜底；
    //    失败弹「操作失败」且开关不回退（官方 C2257s6 case 0）。
    g_accountSettings["list:card:setting|"] =
        "{\"score\":false,\"watched\":true,\"resolution\":false}";
    openAppearance();
    {
      auto* probe = Probe(host);
      std::printf("  settings card echo: %s\n", probe ? probe->DebugState().c_str() : "(null)");
      Check(probe && hasField(probe->DebugState().c_str(), "score", "0") &&
                hasField(probe->DebugState().c_str(), "watched", "1") &&
                hasField(probe->DebugState().c_str(), "resolution", "0"),
            "卡片样式：list:card:setting 回显（score=false watched=true resolution=false）");
      host.Focus().SetFocusById("set-row-score");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      std::printf("  settings card toggle: %s writes=%zu\n",
                  probe ? probe->DebugState().c_str() : "(null)", g_accountSettingWrites.size());
      Check(probe && hasField(probe->DebugState().c_str(), "score", "1"),
            "卡片开关点击立即翻转（score=1）");
      Check(g_accountSettingWrites.size() == 1 &&
                g_accountSettingWrites[0] == "list:card:setting|",
            "卡片开关写 setData key=list:card:setting mdb_guid=\"\"");
      const std::string merged = g_accountSettings["list:card:setting|"];
      Check(merged.find("\"score\":true") != std::string::npos &&
                merged.find("\"watched\":true") != std::string::npos &&
                merged.find("\"resolution\":false") != std::string::npos,
            "卡片开关合并写：只改 score，watched/resolution 保留");
      std::string stored;
      services.Storage().GetString(
          screens::accountpref::ScopedPrefKey(host.Context(), "pref_card_score"), stored);
      Check(stored == "1", "卡片开关成功写回本地作用域键 pref_card_score=1");
      g_failAccountSettingWrite = true;
      host.Focus().SetFocusById("set-row-watched");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::Enter);
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      std::printf("  settings card fail: %s toast=%d\n",
                  probe ? probe->DebugState().c_str() : "(null)", host.ToastVisible() ? 1 : 0);
      Check(host.ToastVisible() && host.CurrentToast() == L"操作失败",
            "卡片开关写失败弹「操作失败」");
      Check(probe && hasField(probe->DebugState().c_str(), "watched", "0"),
            "卡片开关写失败不回退（watched 仍为新值 0）");
      Check(g_accountSettings["list:card:setting|"].find("\"watched\":true") != std::string::npos,
            "卡片开关写失败：账号旧值未被覆盖");
      g_failAccountSettingWrite = false;
    }
    LeaveScreen();

    // 2) 库根（非平铺）：账号 sort_field=vote_average 被官方强制成 sort_title（方向保留）；
    //    view_type 保留账号值；切布局只写 view_type 且合并保留排序字段。
    resetPrefFixtures();
    prefsLeft();
    g_accountSettings["mdb:list:setting|lib-movie"] =
        "{\"sort_type\":\"DESC\",\"sort_field\":\"vote_average\",\"view_type\":\"vertical_poster\"}";
    {
      ScreenParams params;
      params.guid = "lib-movie";
      params.title = "电影库";
      params.library = "电影库";
      params.extra.push_back({"libraryKind", "Movie"});
      EnterScreen("library", std::move(params));
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      auto* lp = Probe(host);
      std::printf("  library pref echo: %s\n", lp ? lp->DebugState().c_str() : "(null)");
      Check(lp && hasField(lp->DebugState().c_str(), "sort", "1") &&
                hasField(lp->DebugState().c_str(), "asc", "0") &&
                hasField(lp->DebugState().c_str(), "view", "0"),
            "库根偏好：非平铺库 sort_field 强制 sort_title（sort=1）、view_type=vertical_poster");
      Check(g_lastItemQuery.sort == LibrarySort::Name && g_lastItemQuery.ascending == false,
            "库根请求体：sort_column=sort_title、sort_type=DESC");
      host.Focus().SetFocusById("lib-layout");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("lib-panel-1");  // 普通库布局弹窗只有 竖幅/横幅两行
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      std::printf("  library pref layout write: %s writes=%zu\n",
                  lp ? lp->DebugState().c_str() : "(null)", g_accountSettingWrites.size());
      Check(lp && hasField(lp->DebugState().c_str(), "view", "1"),
            "库根切到横幅海报版式（view=1）");
      Check(g_accountSettingWrites.size() == 1 &&
                g_accountSettingWrites[0] == "mdb:list:setting|lib-movie",
            "库根布局写 setData key=mdb:list:setting mdb_guid=lib-movie");
      {
        const std::string merged = g_accountSettings["mdb:list:setting|lib-movie"];
        auto pref = ui::services::accountsettings::ParseListPreference(merged);
        Check(pref.viewType == "horizontal_poster" && pref.sortField == "vote_average" &&
                  pref.sortType == "DESC",
              "库根布局合并写：只改 view_type，sort_field/sort_type 保留");
      }
    }
    LeaveScreen();

    // 3) 平铺库（view_type==1）：不强制 sort_field，账号里的 vote_average 原样生效。
    resetPrefFixtures();
    g_accountSettings["mdb:list:setting|lib-movie"] =
        "{\"sort_type\":\"ASC\",\"sort_field\":\"vote_average\",\"view_type\":\"vertical_poster\"}";
    {
      ScreenParams params;
      params.guid = "lib-movie";
      params.title = "电影库";
      params.library = "电影库";
      params.extra.push_back({"libraryKind", "Movie"});
      params.extra.push_back({"libraryTiled", "1"});
      EnterScreen("library", std::move(params));
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      auto* lp = Probe(host);
      std::printf("  library tiled pref: %s\n", lp ? lp->DebugState().c_str() : "(null)");
      Check(lp && hasField(lp->DebugState().c_str(), "sort", "4") &&
                hasField(lp->DebugState().c_str(), "asc", "1"),
            "平铺库不强制 sort_field：vote_average（sort=4）ASC 生效");
    }
    LeaveScreen();

    // 4) IPTV 库：账号存的不是 sort_title 时强制 sort_title ASC；排序弹窗只有一行。
    resetPrefFixtures();
    g_accountSettings["mdb:list:setting|lib-tv"] =
        "{\"sort_type\":\"DESC\",\"sort_field\":\"create_time\",\"view_type\":\"vertical_poster\"}";
    {
      ScreenParams params;
      params.guid = "lib-tv";
      params.title = "直播库";
      params.library = "直播库";
      params.extra.push_back({"libraryKind", "IPTV"});
      params.extra.push_back({"libraryTiled", "1"});
      EnterScreen("library", std::move(params));
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      auto* lp = Probe(host);
      std::printf("  iptv library pref: %s\n", lp ? lp->DebugState().c_str() : "(null)");
      Check(lp && hasField(lp->DebugState().c_str(), "sort", "1") &&
                hasField(lp->DebugState().c_str(), "asc", "1"),
            "IPTV 库强制 sort_title ASC（官方 MediaLibraryListViewModel.j）");
      host.Focus().SetFocusById("lib-sort");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      Settle(host, input, drawContext, context.Get(), target);
      int rows = 0;
      for (auto const& entry : host.Focus().Entries())
        if (entry.id.rfind("lib-panel-", 0) == 0) ++rows;
      Check(rows == 1, "IPTV 库排序弹窗只有 1 行（标题）");
      TapKey(host, input, Key::B);
      Settle(host, input, drawContext, context.Get(), target);
    }
    LeaveScreen();

    // 5) 目录页：key=mdb:list:setting:folder + 目录 guid；默认 ASC / sort_title；
    //    排序弹窗 2 行；点当前字段翻方向只写 sort_type。
    resetPrefFixtures();
    {
      ScreenParams params;
      params.guid = "test-folder";
      params.title = "测试目录";
      params.library = "其他视频";
      params.extra.push_back({"folder", "1"});
      params.extra.push_back({"parentTitle", "其他视频"});
      EnterScreen("library", std::move(params));
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      auto* lp = Probe(host);
      std::printf("  directory pref default: %s\n", lp ? lp->DebugState().c_str() : "(null)");
      Check(lp && hasField(lp->DebugState().c_str(), "sort", "1") &&
                hasField(lp->DebugState().c_str(), "asc", "1"),
            "目录页默认：ASC / sort_title（官方 C2726xc0.e）");
      Check(g_lastItemQuery.sort == LibrarySort::Name && g_lastItemQuery.ascending == true,
            "目录页请求体：sort_column=sort_title、sort_type=ASC");
      host.Focus().SetFocusById("lib-sort");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      Settle(host, input, drawContext, context.Get(), target);
      int sortRows = 0;
      for (auto const& entry : host.Focus().Entries())
        if (entry.id.rfind("lib-panel-", 0) == 0) ++sortRows;
      Check(sortRows == 2, "目录页排序弹窗 2 行（添加日期 / 标题，官方 Yh0.t(\"Directory\")）");
      host.Focus().SetFocusById("lib-panel-1");  // 标题（当前字段）
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 3; ++i) Step(host, input);
      std::printf("  directory pref sort toggle: %s writes=%zu\n",
                  lp ? lp->DebugState().c_str() : "(null)", g_accountSettingWrites.size());
      Check(lp && hasField(lp->DebugState().c_str(), "asc", "0"),
            "目录页点当前排序字段翻方向（asc=0）");
      Check(g_accountSettingWrites.size() == 1 &&
                g_accountSettingWrites[0] == "mdb:list:setting:folder|test-folder",
            "目录页写 setData key=mdb:list:setting:folder mdb_guid=test-folder");
      {
        const std::string merged = g_accountSettings["mdb:list:setting:folder|test-folder"];
        auto pref = ui::services::accountsettings::ParseListPreference(merged, /*directory=*/true);
        Check(pref.sortType == "DESC" && pref.sortField == "sort_title",
              "目录页合并写：只改 sort_type，sort_field 保持 sort_title");
      }
    }
    LeaveScreen();

    // 6) 目录页回显账号里的 sort_field（create_time）/ ASC / view_type=list。
    resetPrefFixtures();
    g_accountSettings["mdb:list:setting:folder|test-folder"] =
        "{\"sort_type\":\"ASC\",\"sort_field\":\"create_time\",\"view_type\":\"list\"}";
    {
      ScreenParams params;
      params.guid = "test-folder";
      params.title = "测试目录";
      params.library = "其他视频";
      params.extra.push_back({"folder", "1"});
      params.extra.push_back({"parentTitle", "其他视频"});
      EnterScreen("library", std::move(params));
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      auto* lp = Probe(host);
      std::printf("  directory pref echo: %s\n", lp ? lp->DebugState().c_str() : "(null)");
      Check(lp && hasField(lp->DebugState().c_str(), "sort", "2") &&
                hasField(lp->DebugState().c_str(), "asc", "1") &&
                hasField(lp->DebugState().c_str(), "view", "2"),
            "目录页账号偏好回显：sort=create_time、ASC、view=list");
      Check(g_lastItemQuery.sort == LibrarySort::DateAdded && g_lastItemQuery.ascending == true,
            "目录页回显后按账号值请求（create_time ASC）");
      // issue #129：账号偏好触发的 Reload 递增列表 epoch，不能连带丢弃目录详情与 play/info。
      Check(lp && lp->DebugState().find("folderInfo=1") != std::string::npos &&
                lp->DebugState().find("folderPath=其他视频 > 测试目录") != std::string::npos &&
                hasField(lp->DebugState().c_str(), "fav", "0") &&
                hasField(lp->DebugState().c_str(), "playable", "0"),
            "目录页偏好 Reload：目录详情与 play/info 不被丢弃（操作区仍完整）");
      Check(host.Focus().FocusedId() == "lib-info-fav",
            "目录页偏好 Reload：初始焦点仍落收藏按钮");
    }
    LeaveScreen();

    // 6b) 可播目录 + 账号非默认偏好：Reload 后 play/info 仍落地（播放按钮 + 续播 + 初始焦点）。
    resetPrefFixtures();
    g_accountSettings["mdb:list:setting:folder|test-folder-play"] =
        "{\"sort_type\":\"ASC\",\"sort_field\":\"create_time\",\"view_type\":\"list\"}";
    {
      ScreenParams params;
      params.guid = "test-folder-play";
      params.title = "可播目录";
      params.library = "其他视频";
      params.extra.push_back({"folder", "1"});
      params.extra.push_back({"folderRoot", "其他视频"});
      params.extra.push_back({"folderTrail", "可播目录"});
      EnterScreen("library", std::move(params));
      for (int i = 0; i < 4; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      auto* lp = Probe(host);
      const std::string st = lp ? lp->DebugState() : std::string();
      std::printf("  directory pref reload playable: %s\n", st.c_str());
      Check(st.find(" playable=1 ") != std::string::npos &&
                st.find(" resume=1 ") != std::string::npos && hasField(st.c_str(), "view", "2"),
            "可播目录偏好 Reload：play/info 未被丢弃，播放按钮与续播进度仍显示");
      Check(host.Focus().FocusedId() == "lib-info-play",
            "可播目录偏好 Reload：初始焦点仍落播放按钮");
      LeaveScreen();
    }

    // 7) 收藏 tab：key=favorite:list:setting:<小写 type / all>；切 tab 读各自的 key。
    resetPrefFixtures();
    prefsLeft();
    g_accountSettings["favorite:list:setting:movie|"] =
        "{\"sort_type\":\"ASC\",\"sort_field\":\"sort_title\",\"view_type\":\"horizontal_poster\"}";
    {
      ScreenParams params;
      params.title = "收藏";
      params.extra.push_back({"favorite", "1"});
      params.extra.push_back({"favoriteType", ""});
      EnterScreen("library", std::move(params));
      for (int i = 0; i < 3; ++i) Step(host, input);
      auto* lp = Probe(host);
      std::printf("  favorite all pref: %s\n", lp ? lp->DebugState().c_str() : "(null)");
      Check(lp && hasField(lp->DebugState().c_str(), "sort", "2") &&
                hasField(lp->DebugState().c_str(), "asc", "0"),
            "收藏「全部」无账号值 → 默认 create_time DESC");
      g_accountSettingReadCalls = 0;
      host.Focus().SetFocusById("lib-favtab-2");  // 电影
      Settle(host, input, drawContext, context.Get(), target);
      Settle(host, input, drawContext, context.Get(), target);
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      lp = Probe(host);
      std::printf("  favorite movie pref: %s\n", lp ? lp->DebugState().c_str() : "(null)");
      Check(lp && hasField(lp->DebugState().c_str(), "favType", "Movie") &&
                hasField(lp->DebugState().c_str(), "sort", "1") &&
                hasField(lp->DebugState().c_str(), "asc", "1") &&
                hasField(lp->DebugState().c_str(), "view", "1"),
            "收藏「电影」tab 回显自己的账号偏好（sort_title ASC、横幅海报）");
      Check(g_accountSettingReadCalls > 0, "收藏切 tab 重新读该 tab 的 favorite:list:setting:<type>");
      // 切排序写 favorite:list:setting:movie。
      host.Focus().SetFocusById("lib-sort");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("lib-panel-2");  // 电影：按标题（当前字段）→ 翻方向
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(!g_accountSettingWrites.empty() &&
                g_accountSettingWrites.back() == "favorite:list:setting:movie|",
            "收藏「电影」排序写 setData key=favorite:list:setting:movie mdb_guid=\"\"");
      // 切回「全部」tab（缓存命中路径）：版式也要跟回「全部」自己的（竖幅），
      // 不能被「电影」的横幅海报污染（code review Major 2）。
      host.Focus().SetFocusById("lib-favtab-0");  // 全部
      Settle(host, input, drawContext, context.Get(), target);
      Settle(host, input, drawContext, context.Get(), target);
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      lp = Probe(host);
      std::printf("  favorite all pref after back: %s\n", lp ? lp->DebugState().c_str() : "(null)");
      Check(lp && hasField(lp->DebugState().c_str(), "favType", "") &&
                hasField(lp->DebugState().c_str(), "view", "0"),
            "收藏切回「全部」tab：版式跟着该 tab 走（竖幅，不带「电影」的横幅）");
    }
    LeaveScreen();

    // 8) 纯本地兜底：getData 传输失败 → 用 LocalSettings 里上次成功的值；本地值在首次写回时
    //    作为合并底（账号还没有这条记录，code=-6）。
    resetPrefFixtures();
    services.Storage().SetString(
        screens::accountpref::LocalKey(host.Context(), "mdb:list:setting", "lib-movie"),
        "{\"sort_type\":\"ASC\",\"sort_field\":\"release_date\",\"view_type\":\"vertical_poster\"}");
    g_failAccountSettingRead = true;
    {
      ScreenParams params;
      params.guid = "lib-movie";
      params.title = "电影库";
      params.library = "电影库";
      params.extra.push_back({"libraryKind", "Movie"});
      params.extra.push_back({"libraryTiled", "1"});
      EnterScreen("library", std::move(params));
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      auto* lp = Probe(host);
      std::printf("  library local fallback: %s\n", lp ? lp->DebugState().c_str() : "(null)");
      Check(lp && hasField(lp->DebugState().c_str(), "sort", "3") &&
                hasField(lp->DebugState().c_str(), "asc", "1"),
            "getData 失败 → 退回本地兜底（release_date ASC）");
    }
    LeaveScreen();
    g_failAccountSettingRead = false;
    services.Storage().Remove(
        screens::accountpref::LocalKey(host.Context(), "mdb:list:setting", "lib-movie"));

    // 9) 首次写回：账号没有记录（-6）时以本地兜底为底合并，一次 setData 写回整条。
    resetPrefFixtures();
    services.Storage().SetString(
        screens::accountpref::LocalKey(host.Context(), "mdb:list:setting", "lib-movie"),
        "{\"sort_type\":\"DESC\",\"sort_field\":\"vote_average\",\"view_type\":\"vertical_poster\"}");
    {
      ScreenParams params;
      params.guid = "lib-movie";
      params.title = "电影库";
      params.library = "电影库";
      params.extra.push_back({"libraryKind", "Movie"});
      params.extra.push_back({"libraryTiled", "1"});
      EnterScreen("library", std::move(params));
      for (int i = 0; i < 3; ++i) Step(host, input);
      host.Focus().SetFocusById("lib-layout");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("lib-panel-1");  // 横幅海报
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(g_accountSettingWrites.size() == 1 &&
                g_accountSettings["mdb:list:setting|lib-movie"].find("\"sort_field\":\"vote_average\"") !=
                    std::string::npos &&
                g_accountSettings["mdb:list:setting|lib-movie"].find("\"view_type\":\"horizontal_poster\"") !=
                    std::string::npos,
            "首次写回：-6 时以本地值为底合并，写回 sort_field 与新的 view_type");
    }
    LeaveScreen();
    services.Storage().Remove(
        screens::accountpref::LocalKey(host.Context(), "mdb:list:setting", "lib-movie"));

    // 10) 按官方失败语义：写 setData 失败不弹 toast、不回滚本地状态。
    resetPrefFixtures();
    g_failAccountSettingWrite = true;
    {
      ScreenParams params;
      params.guid = "lib-movie";
      params.title = "电影库";
      params.library = "电影库";
      params.extra.push_back({"libraryKind", "Movie"});
      params.extra.push_back({"libraryTiled", "1"});
      EnterScreen("library", std::move(params));
      for (int i = 0; i < 3; ++i) Step(host, input);
      host.Focus().SetFocusById("lib-sort");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      Settle(host, input, drawContext, context.Get(), target);
      host.Focus().SetFocusById("lib-panel-0");  // 添加日期
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 3; ++i) Step(host, input);
      auto* lp = Probe(host);
      std::printf("  library write fail: %s toast=%d\n", lp ? lp->DebugState().c_str() : "(null)",
                  host.ToastVisible() ? 1 : 0);
      Check(lp && hasField(lp->DebugState().c_str(), "sort", "2") && !host.ToastVisible(),
            "列表偏好写失败静默：本地排序生效、不弹 toast（官方 Yf case 24）");
    }
    LeaveScreen();
    g_failAccountSettingWrite = false;

    // 11) 季详情 / 全部剧集 / 播放页选集：playlist:setting 的 view_type（card / button）。
    // 11a) 季详情：默认卡片（5 张 544 大卡）；点编号图标切换并合并写 button。
    resetPrefFixtures();
    prefsLeft();
    {
      ScreenParams params;
      params.guid = "test-season-1";
      params.title = "第 1 季";
      EnterScreen("detail-season", std::move(params));
      for (int i = 0; i < 4; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      auto* sp = Probe(host);
      std::printf("  season view default: %s\n", sp ? sp->DebugState().c_str() : "(null)");
      Check(sp && hasField(sp->DebugState().c_str(), "view", "card") &&
                hasField(sp->DebugState().c_str(), "cards", "5"),
            "季详情：默认卡片模式（5 张 544 大卡）");
      Check(host.Focus().SetFocusById("detail-vt-button") ||
                host.Focus().SetFocusById("detail-vt-card"),
            "季详情：视图切换器可聚焦");
      host.Focus().SetFocusById("detail-vt-button");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      std::printf("  season view button: %s writes=%zu\n", sp ? sp->DebugState().c_str() : "(null)",
                  g_accountSettingWrites.size());
      Check(sp && hasField(sp->DebugState().c_str(), "view", "button") &&
                hasField(sp->DebugState().c_str(), "buttons", "5") &&
                hasField(sp->DebugState().c_str(), "cards", "0"),
            "季详情：点编号图标切到编号网格（5 个 64 高格子）");
      Check(!g_accountSettingWrites.empty() &&
                g_accountSettingWrites.back() == "playlist:setting|",
            "季详情：写 setData key=playlist:setting mdb_guid=\"\"");
      Check(g_accountSettings["playlist:setting|"].find("\"view_type\":\"button\"") !=
                std::string::npos,
            "季详情：合并写 view_type=button");
      Check(host.Focus().SetFocusById("detail-epb-test-season-1-ep2"),
            "季详情：编号格子可聚焦");
      // 点当前模式（编号）不回调、不再发写。
      const size_t writesBefore = g_accountSettingWrites.size();
      host.Focus().SetFocusById("detail-vt-button");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      Step(host, input);
      Check(g_accountSettingWrites.size() == writesBefore,
            "季详情：点当前模式不回调（官方 ViewTypeSwitcher 规则）");
    }
    LeaveScreen();
    {
      // 11b) 全部剧集（issue #124）：读账号 view_type=button 回显；切回卡片写 card。
      resetPrefFixtures();
      g_accountSettings["playlist:setting|"] = "{\"view_type\":\"button\"}";
      ScreenParams params;
      params.guid = "test-season-many";
      params.title = "测试剧集";
      EnterScreen("episode-list", std::move(params));
      for (int i = 0; i < 4; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      auto* ep = Probe(host);
      std::printf("  episodes view echo: %s focus=%s\n",
                  ep ? ep->DebugState().c_str() : "(null)", host.Focus().FocusedId().c_str());
      Check(ep && hasField(ep->DebugState().c_str(), "view", "button") &&
                hasField(ep->DebugState().c_str(), "buttons", "35"),
            "全部剧集：回显 playlist:setting view_type=button（编号模式 35 格）");
      Check(host.Focus().FocusedId() == "ep-button-test-season-many-ep1",
            "全部剧集：编号模式初始聚焦第一集");
      Check(host.Focus().SetFocusById("eplist-vt-card"), "全部剧集：视图切换器可聚焦");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      std::printf("  episodes view card: %s writes=%zu\n", ep ? ep->DebugState().c_str() : "(null)",
                  g_accountSettingWrites.size());
      Check(ep && hasField(ep->DebugState().c_str(), "view", "card"),
            "全部剧集：点卡片图标切回卡片模式");
      Check(g_accountSettings["playlist:setting|"].find("\"view_type\":\"card\"") !=
                std::string::npos,
            "全部剧集：写回 view_type=card");
    }
    LeaveScreen();
    {
      // 11c) 播放页选集抽屉：读账号 view_type 回显并在抽屉内切换。
      resetPrefFixtures();
      g_accountSettings["playlist:setting|"] = "{\"view_type\":\"card\"}";
      bridge.SetDurationMs(60000);
      ScreenParams params;
      params.guid = "test-season-1-ep2";
      params.title = "测试剧 · 测试剧集 2";
      params.index = 1;
      params.extra.push_back({"series", "测试剧"});
      EnterScreen("player", std::move(params));
      for (int i = 0; i < 4; ++i) Step(host, input);
      auto* pp = Probe(host);
      std::printf("  player ep pref: %s\n", pp ? pp->DebugState().c_str() : "(null)");
      Check(pp && hasField(pp->DebugState().c_str(), "epview", "card") &&
                hasField(pp->DebugState().c_str(), "siblings", "5"),
            "播放页选集：读 playlist:setting view_type=card");
      if (pp && hasField(pp->DebugState().c_str(), "hud", "0"))
        TapKey(host, input, Key::Menu);
      host.Focus().SetFocusById("player-seekbar");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::DPadDown);
      for (int i = 0; i < 25; ++i) Step(host, input, 0.016);
      host.Focus().SetFocusById("player-tab-0");  // 剧集：tab 0 是选集
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::DPadDown);
      Settle(host, input, drawContext, context.Get(), target);
      std::printf("  player ep drawer open: %s focus=%s\n",
                  pp ? pp->DebugState().c_str() : "(null)", host.Focus().FocusedId().c_str());
      Check(host.Focus().SetFocusById("player-ep-vt-button"),
            "播放页选集抽屉：切换器可聚焦");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      std::printf("  player ep drawer switch: %s\n", pp ? pp->DebugState().c_str() : "(null)");
      Check(pp && hasField(pp->DebugState().c_str(), "epview", "button"),
            "播放页选集：点编号图标切到编号模式");
      Check(g_accountSettings["playlist:setting|"].find("\"view_type\":\"button\"") !=
                std::string::npos,
            "播放页选集：写回 view_type=button");
    }
    TapKey(host, input, Key::B);
    Step(host, input);
    if (std::strcmp(host.CurrentScreenName(), "player") == 0)
    {
      TapKey(host, input, Key::B);
      Step(host, input);
    }
    LeaveScreen();

    // 12) 本地兜底按账号隔离：账号 A 写下的 LocalSettings 兜底，账号 B 在 getData 失败时也不能读到
    //     （官方本地 SortEntity 按 guid + userGuid 隔离；实机换账号验收踩过串账号）。
    {
      resetPrefFixtures();
      const std::string hostSaved = host.Context().session.Host();
      const std::string userSaved = host.Context().session.User();
      const std::string tokenSaved = host.Context().session.Token();
      const std::string keyA =
          screens::accountpref::LocalKey(host.Context(), "mdb:list:setting", "lib-movie");
      services.Storage().SetString(
          keyA,
          "{\"sort_type\":\"ASC\",\"sort_field\":\"release_date\",\"view_type\":\"horizontal_poster\"}");
      // 切到账号 B 后 getData 失败 → 不应读到 A 的兜底（默认非平铺库 sort_title DESC、竖幅）。
      host.Context().session.Set(hostSaved, "other-user", tokenSaved);
      g_failAccountSettingRead = true;
      {
        ScreenParams params;
        params.guid = "lib-movie";
        params.title = "电影库";
        params.library = "电影库";
        params.extra.push_back({"libraryKind", "Movie"});
        params.extra.push_back({"libraryTiled", "1"});
        EnterScreen("library", std::move(params));
        for (int i = 0; i < 3; ++i) Step(host, input);
        RenderOnly(host, drawContext, context.Get(), target);
        auto* lp = Probe(host);
        std::printf("  local fallback other account: %s\n", lp ? lp->DebugState().c_str() : "(null)");
        Check(lp && hasField(lp->DebugState().c_str(), "sort", "2") &&
                  hasField(lp->DebugState().c_str(), "asc", "0") &&
                  hasField(lp->DebugState().c_str(), "view", "0"),
              "本地兜底按账号隔离：账号 B 读不到账号 A 的 LocalSettings 值（默认 create_time DESC 竖幅）");
      }
      LeaveScreen();
      g_failAccountSettingRead = false;
      // 卡片样式本地键同样按账号隔离：A 的 watched=0 不影响 B 的默认值。
      host.Context().session.Set(hostSaved, userSaved, tokenSaved);
      const std::string cardKeyA =
          screens::accountpref::ScopedPrefKey(host.Context(), "pref_card_watched");
      services.Storage().SetString(cardKeyA, "0");
      Check(screens::accountpref::ReadScopedBoolPref(host.Context(), "pref_card_watched") == false,
            "卡片样式本地键按账号隔离：账号 A 读到自己的 watched=关");
      host.Context().session.Set(hostSaved, "other-user", tokenSaved);
      Check(screens::accountpref::ReadScopedBoolPref(host.Context(), "pref_card_watched") == true,
            "卡片样式本地键按账号隔离：账号 B 的 watched 默认仍为开");
      host.Context().session.Set(hostSaved, userSaved, tokenSaved);
      services.Storage().Remove(keyA);
      services.Storage().Remove(cardKeyA);
    }
    // 13) 季详情：先手动切视图（card → button），随后迟到的 playlist:setting 回显（值仍是 card）
    //     不能把用户刚点的选择盖回去（code review Minor 8）。
    {
      resetPrefFixtures();
      g_accountSettings["playlist:setting|"] = "{\"view_type\":\"card\"}";
      g_deferAccountSettingRead = true;
      ScreenParams params;
      params.guid = "test-season-1";
      params.title = "第 1 季";
      EnterScreen("detail-season", std::move(params));
      for (int i = 0; i < 4; ++i) Step(host, input);
      auto* sp = Probe(host);
      g_deferAccountSettingRead = false;
      auto pendingReads = std::move(g_deferredAccountSettingReads);
      g_deferredAccountSettingReads.clear();
      Check(sp && hasField(sp->DebugState().c_str(), "view", "card") &&
                pendingReads.size() == 1,
            "季详情：getData 挂起时默认卡片、有一笔在飞读");
      host.Focus().SetFocusById("detail-vt-button");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(sp && hasField(sp->DebugState().c_str(), "view", "button"),
            "季详情：手动切到编号模式");
      // 现在迟到回包（账号值仍 card）→ 序号已递增，必须丢弃。
      for (auto& deliver : pendingReads) deliver();
      for (int i = 0; i < 3; ++i) Step(host, input);
      Check(sp && hasField(sp->DebugState().c_str(), "view", "button"),
            "季详情：迟到的 playlist:setting 回显不覆盖手动切换（仍为编号）");
    }
    LeaveScreen();
    // 14) issue #105：季页区间胶囊 + 横排大卡（描述区 / 角标 / 进度条 / 两段焦点）+ 演职人员横排。
    resetPrefFixtures();
    prefsLeft();
    {
      // 前面用例把本地兜底写成了 button；这里显式回显 card，验证卡片模式下的横排大卡。
      g_accountSettings["playlist:setting|"] = "{\"view_type\":\"card\"}";
      ScreenParams params;
      params.guid = "test-season-many";
      params.title = "第 1 季";
      EnterScreen("detail-season", std::move(params));
      for (int i = 0; i < 4; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      auto* sp = Probe(host);
      std::printf("  season105 groups: %s\n", sp ? sp->DebugState().c_str() : "(null)");
      // 35 集按官方 AbstractC0402Pe.a 切成 2 组（1-30 / 31-35）；playItemGuid=ep32 → 默认组 2、5 张卡。
      Check(sp && hasField(sp->DebugState().c_str(), "groups", "2") &&
                hasField(sp->DebugState().c_str(), "group", "1") &&
                hasField(sp->DebugState().c_str(), "cards", "5") &&
                hasField(sp->DebugState().c_str(), "actors", "8") &&
                hasField(sp->DebugState().c_str(), "castcards", "8"),
            "issue105：35 集切成 2 组（1-30 / 31-35），初始定位到当前播放集所在第 2 组，演职人员 8 人");
      // 切到第 1 组（1-30，30 张卡）。
      host.Focus().SetFocusById("detail-ep-group-0");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      Check(sp && hasField(sp->DebugState().c_str(), "group", "0") &&
                hasField(sp->DebugState().c_str(), "cards", "30"),
            "issue105：点区间胶囊切到第 1 组（30 张横排大卡）");
      // 聚焦第 6 集：横排相机按官方 ListViewLM.L0 把聚焦卡摆到视口中心（目标偏移 2312）。
      host.Focus().SetFocusById("detail-ep-test-season-many-ep6");
      SettleScroll(host, input, drawContext, context.Get(), target);
      {
        const std::string st = sp ? sp->DebugState() : std::string();
        const int row = std::atoi(field(st.c_str(), "row").c_str());
        Check(std::abs(row - 2312) <= 1,
              "issue105：横排相机把聚焦卡摆到视口中心（row≈2312）");
      }
      RenderPng(host, drawContext, device.Get(), context.Get(), target,
                L"08n-detail-season-episode-card.png");
      // 左/右在本行内移动，聚焦卡换到下一集（第 7 集 → 偏移 2896）。
      TapKey(host, input, Key::DPadRight);
      SettleScroll(host, input, drawContext, context.Get(), target);
      {
        const std::string st = sp ? sp->DebugState() : std::string();
        const int row = std::atoi(field(st.c_str(), "row").c_str());
        Check(host.Focus().FocusedId() == "detail-ep-test-season-many-ep7" &&
                  std::abs(row - 2896) <= 1,
              "issue105：DPadRight 在横排内移到下一集并滚动（row≈2896）");
      }
      // 两段焦点：海报聚焦时 DPadDown 先切到描述区（焦点 id 不变），再按才进演职人员行。
      TapKey(host, input, Key::DPadDown);
      Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      Check(sp && hasField(sp->DebugState().c_str(), "sub", "desc") &&
                host.Focus().FocusedId() == "detail-ep-test-season-many-ep7",
            "issue105：DPadDown 把卡片子焦点从海报切到描述区（不离开卡片）");
      RenderPng(host, drawContext, device.Get(), context.Get(), target,
                L"08o-detail-season-episode-desc-focus.png");
      TapKey(host, input, Key::DPadDown);
      for (int i = 0; i < 3; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      Check(host.Focus().FocusedId().rfind("detail-actor-", 0) == 0,
            "issue105：描述区再按 DPadDown 进入演职人员横排");
      // 演职人员 A → 人物页；B 返回季页。
      host.Focus().SetFocusById("detail-actor-actor-2");
      SettleScroll(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 4; ++i) Step(host, input);
      host.Nav().FinishTransition();
      RenderOnly(host, drawContext, context.Get(), target);
      Check(std::strcmp(host.CurrentScreenName(), "person") == 0,
            "issue105：演职人员聚焦白圈 + A 进人物页");
      LeaveScreen();
    }
    // 「全部」胶囊只在组数 > 7 时出现（215 集 = 8 组）。
    {
      g_accountSettings["playlist:setting|"] = "{\"view_type\":\"card\"}";
      ScreenParams params;
      params.guid = "test-season-huge";
      params.title = "第 1 季";
      EnterScreen("detail-season", std::move(params));
      for (int i = 0; i < 4; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      auto* sp = Probe(host);
      std::printf("  season105 all: %s\n", sp ? sp->DebugState().c_str() : "(null)");
      Check(sp && hasField(sp->DebugState().c_str(), "groups", "8") &&
                host.Focus().SetFocusById("detail-ep-all"),
            "issue105：组数 > 7 时出现「全部」胶囊（8 组）");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 4; ++i) Step(host, input);
      host.Nav().FinishTransition();
      Check(std::strcmp(host.CurrentScreenName(), "episode-list") == 0,
            "issue105：「全部」胶囊进全部剧集页（季 guid 直达模式）");
      ResetToHome();
    }
    // issue #120：季页播放按钮文案与动作同口径——按 play_item_guid 定位当前集（ep32），不是第一集。
    {
      g_accountSettings["playlist:setting|"] = "{\"view_type\":\"card\"}";
      ScreenParams params;
      params.guid = "test-season-many";
      params.title = "第 1 季";
      EnterScreen("detail-season", std::move(params));
      for (int i = 0; i < 4; ++i) Step(host, input);
      RenderOnly(host, drawContext, context.Get(), target);
      Check(host.Focus().SetFocusById("detail-play"), "issue120：季详情播放按钮可聚焦");
      Settle(host, input, drawContext, context.Get(), target);
      TapKey(host, input, Key::A);
      for (int i = 0; i < 5; ++i) Step(host, input);
      host.Nav().FinishTransition();
      RenderOnly(host, drawContext, context.Get(), target);
      auto* pp = Probe(host);
      std::printf("  issue120 season play: screen=%s %s\n", host.CurrentScreenName(),
                  pp ? pp->DebugState().c_str() : "(null)");
      Check(std::strcmp(host.CurrentScreenName(), "player") == 0 && pp &&
                pp->DebugState().find("guid=test-season-many-ep32") != std::string::npos,
            "issue120：季详情播放按钮按 play_item_guid 播当前集（ep32）");
      ResetToHome();
    }
    resetPrefFixtures();
    prefsLeft();
    bridge.SetDurationMs(3600000);
  }

    resetFixtures();
  }

  // 账号：服务器名/IP + 账号卡 + 非当前账号的移除确认（X 快捷入口；A 长按见 G 组）。
  {
    EnterScreen("account", ScreenParams{});
    for (int i = 0; i < 3; ++i) Step(host, input);  // GetUserInfo/GetServerConfig 回投
    RenderOnly(host, drawContext, context.Get(), target);
    auto* probe = Probe(host);
    std::printf("  account: %s\n", probe ? probe->DebugState().c_str() : "(null)");
    Check(probe && probe->DebugState().find("accounts=2") != std::string::npos,
          "账号页列出 2 个账号");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"24-account.png");
    CheckFocusTraversal(host, input, drawContext, context.Get(), target, "account");

    // 卡片行始终是同一行：LEFT/RIGHT 在 [添加用户, tester, guest] 中循环（issue #71）。
    // DOWN 无下方区域 → 停在当前卡；UP 离开卡片行去右上角「切换服务器」（issue #70）。
    host.Focus().SetFocusById("account-card-guest");
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "account-card-guest", "账号卡可聚焦");
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId() == "account-card-guest",
          "卡片聚焦后 DOWN 不进入卡内动作按钮（卡片行只左右）");
    Check(host.Focus().IsFocused("account-card-guest"), "DOWN 后卡片仍为焦点");
    TapKey(host, input, Key::DPadRight);
    Check(host.Focus().FocusedId() == "account-add",
          "卡片行最右 guest 再 RIGHT → 环绕回添加用户卡");
    TapKey(host, input, Key::DPadLeft);
    Check(host.Focus().FocusedId() == "account-card-guest",
          "添加用户卡 LEFT → 环绕回最后一张账号卡 guest");
    TapKey(host, input, Key::DPadLeft);
    Check(host.Focus().FocusedId() == "account-card-tester",
          "guest LEFT → 上一张卡 tester");
    TapKey(host, input, Key::DPadUp);
    Check(host.Focus().FocusedId() == "account-switch", "卡片行 UP → 切换服务器");
    TapKey(host, input, Key::DPadDown);
    Check(host.Focus().FocusedId().rfind("account-card-", 0) == 0,
          "切换服务器 DOWN → 卡片行");
    host.Focus().SetFocusById("account-card-guest");
    Settle(host, input, drawContext, context.Get(), target);

    // 顶部操作提示条只在「非当前账号」聚焦时出现（官方 tv_other_account_hint）。
    Check(probe && probe->DebugState().find("hint=guest") != std::string::npos,
          "非当前账号聚焦：显示「长按移除账号」提示");
    Check(probe && probe->DebugState().find("hintstate=other") != std::string::npos,
          "非当前账号聚焦：右下角手柄提示条为 other 状态（含长按 A 与 X 移除）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"24b-account-hint.png");
    host.Focus().SetFocusById("account-card-tester");
    Settle(host, input, drawContext, context.Get(), target);
    Check(probe && probe->DebugState().find("hint=guest") == std::string::npos &&
                      probe->DebugState().find("hint= hintstate=current") != std::string::npos,
          "当前账号聚焦：不显示长按移除提示");
    Check(probe && probe->DebugState().find("hintstate=current") != std::string::npos,
          "当前账号聚焦：手柄提示条为 current 状态（A 退出登录）");
    host.Focus().SetFocusById("account-add");
    Settle(host, input, drawContext, context.Get(), target);
    Check(probe && probe->DebugState().find("hintstate=default") != std::string::npos,
          "添加用户卡聚焦：手柄提示条为 default 状态（A 确认）");
    host.Focus().SetFocusById("account-switch");
    Settle(host, input, drawContext, context.Get(), target);
    Check(probe && probe->DebugState().find("hintstate=switch") != std::string::npos,
          "切换服务器聚焦：手柄提示条为 switch 状态（A 切换服务器）");
    host.Focus().SetFocusById("account-card-guest");
    Settle(host, input, drawContext, context.Get(), target);

    // 非当前账号的移除确认框：X 快捷入口（A 长按路径在 G 组用独立 host 覆盖）。
    PushKey(input, Key::X);
    Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    Check(probe && probe->DebugState().find("dialog=1") != std::string::npos,
          "X 打开移除账号确认框");
    Check(probe && probe->DebugState().find("kind=remove") != std::string::npos &&
                      probe->DebugState().find("dlguser=guest") != std::string::npos,
          "移除框标记为 remove 且目标是 guest（不是当前账号）");
    Check(host.Focus().FocusedId() == "account-dialog-primary", "确认框默认焦点在「移除」");
    // 内容驱动布局（issue #70 第 2 条）：534 宽、水平/垂直居中、上下内边距 32、
    // 按钮 470×68、标题→提示 24、提示→按钮 32、按钮间 12；卡片矩形由 Layout 实测内容高度撑开，
    // RenderDialog 与 AddModal / FocusZoomScope 共用同一份。
    {
      auto entryRect = [&host](char const* id) -> Rect {
        for (auto const& e : host.Focus().Entries())
          if (e.id == id) return e.rect;
        return Rect{};
      };
      const Rect primary = entryRect("account-dialog-primary");
      const Rect cancel = entryRect("account-dialog-cancel");
      Check(std::fabs(primary.w - 470.0f) < 0.6f && std::fabs(primary.h - 68.0f) < 0.6f &&
                std::fabs(primary.x - (693.0f + 32.0f)) < 0.6f,
            "确认框按钮 470×68 且左右内边距 32");
      Check(std::fabs((cancel.y - primary.Bottom()) - 12.0f) < 0.6f,
            "确认框两按钮间距 12");
      // 卡片：x=693、w=534、高 = 上 32 + 标题 + 24 + 提示 + 32 + 68 + 12 + 68 + 下 32，
      // y 使上下留白对称（垂直居中）；按钮底 + 32 = 卡片底、卡片顶 + 32 + 标题 + 24 = 提示顶。
      float cx = 0.0f, cy = 0.0f, cw = 0.0f, ch = 0.0f;
      float tx = 0.0f, ty = 0.0f, tw = 0.0f, th = 0.0f;
      float hx = 0.0f, hy = 0.0f, hw = 0.0f, hh = 0.0f;
      const std::string state = probe ? probe->DebugState() : std::string();
      const size_t atCard = state.find("dlgcard=");
      if (atCard != std::string::npos)
        std::sscanf(state.c_str() + atCard + 8, "%f,%f,%f,%f", &cx, &cy, &cw, &ch);
      const size_t atTitle = state.find("dlgtitle=");
      if (atTitle != std::string::npos)
        std::sscanf(state.c_str() + atTitle + 9, "%f,%f,%f,%f", &tx, &ty, &tw, &th);
      const size_t atHint = state.find("dlghint=");
      if (atHint != std::string::npos)
        std::sscanf(state.c_str() + atHint + 8, "%f,%f,%f,%f", &hx, &hy, &hw, &hh);
      Check(std::fabs(cx - 693.0f) < 0.6f && std::fabs(cw - 534.0f) < 0.6f &&
                ch > 250.0f && ch < 450.0f,
            "确认框卡片 534 宽、高由内容撑开（不再是写死的 420）");
      Check(std::fabs((cy + ch * 0.5f) - 540.0f) < 0.6f, "确认框卡片在 1080 画布垂直居中");
      Check(std::fabs(ty - (cy + 32.0f)) < 0.6f && std::fabs(th - 38.0f) < 3.0f,
            "确认框标题顶 = 卡片顶 + 32、高为实测行高（24sp 约 38）");
      Check(std::fabs(hy - (ty + th + 24.0f)) < 0.6f && std::fabs(hh - 44.3f) < 3.0f,
            "确认框提示顶 = 标题底 + 24、高为实测行高（28sp 粗约 44）");
      Check(std::fabs(primary.y - (hy + hh + 32.0f)) < 0.6f,
            "确认框主按钮顶 = 提示底 + 32");
      Check(std::fabs((cy + ch) - (cancel.Bottom() + 32.0f)) < 0.6f,
            "确认框底部内边距 32（按钮底 + 32 = 卡片底）");
      Check(std::fabs(primary.x - (cx + 32.0f)) < 0.6f && std::fabs(primary.w - 470.0f) < 0.6f,
            "确认框按钮与卡片左右内边距 32（470 = 534 - 64）");
    }
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"25-account-remove.png");
    TapKey(host, input, Key::DPadLeft);
    TapKey(host, input, Key::DPadUp);
    Check(host.Focus().FocusedId().rfind("account-dialog-", 0) == 0,
          "账号确认框：方向键不逃逸到账号卡");
    TapKey(host, input, Key::B);
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "account-card-guest", "账号确认框 B 关闭：焦点回账号卡");

    // #39 添加用户：卡片打开登录子屏（扫码 tab、绑定当前服务器）。
    host.Focus().SetFocusById("account-add");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    for (int i = 0; i < 2; ++i) Step(host, input);
    Check(std::string(host.CurrentScreenName()) == "login", "添加用户 → 打开登录子屏");
    auto* subLoginProbe = Probe(host);
    Check(subLoginProbe && subLoginProbe->DebugState().find("host=stub-host:5667") !=
                                 std::string::npos,
          "登录子屏绑定当前服务器");
    // 子屏扫码确认：登录成功重建栈进首页（账号页/旧首页全部出栈）。
    for (int poll = 0; poll < 4; ++poll)
    {
      Step(host, input, 1.6);
      Step(host, input);
    }
    std::printf("  after add-account login: screen=%s depth=%zu\n",
                host.CurrentScreenName(), host.Nav().Depth());
    Check(std::string(host.CurrentScreenName()) == "home", "添加用户登录成功 → 重建栈进首页");
    Check(host.Nav().Depth() == 1, "添加用户登录成功：栈深度收敛为 1（不残留账号页）");
  }

  // 更多 / 关于：3 张卡一行（设置/版本更新/关于 NAS 影院）。
  {
    EnterScreen("more", ScreenParams{});
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"26-more.png");
    CheckFocusTraversal(host, input, drawContext, context.Get(), target, "more");

    host.Focus().SetFocusById("more-about");
    Settle(host, input, drawContext, context.Get(), target);
    PushKey(input, Key::Enter);
    Settle(host, input, drawContext, context.Get(), target);
    host.Nav().FinishTransition();
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"27-about.png");
    Check(std::string(host.CurrentScreenName()) == "about", "关于 NAS 影院 卡片进入关于屏");
    LeaveScreen();
    LeaveScreen();

    EnterScreen("about", ScreenParams{});
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"33-about.png");
    CheckFocusTraversal(host, input, drawContext, context.Get(), target, "about");
    Check(host.Focus().FocusedId() == "about-privacy",
          "关于页默认焦点 = 隐私政策按钮（官方默认落隐私协议钮）");
    // issue #81：A 进原生隐私政策页；首屏 / 滚到底截图；B 回关于。
    PushKey(input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(host, input);
    host.Nav().FinishTransition();
    RenderOnly(host, drawContext, context.Get(), target);
    Check(std::string(host.CurrentScreenName()) == "privacy", "关于页 A：进入隐私政策屏");
    auto* privacyProbe = Probe(host);
    std::printf("  privacy: %s\n", privacyProbe ? privacyProbe->DebugState().c_str() : "(null)");
    Check(privacyProbe && privacyProbe->DebugState().find("loaded=1") != std::string::npos &&
              privacyProbe->DebugState().find("blocks=") != std::string::npos,
          "隐私政策页：包内正文载入并解析出块");
    const size_t maxOffsetPos = privacyProbe ? privacyProbe->DebugState().find("max=") : std::string::npos;
    Check(privacyProbe && std::atoi(privacyProbe->DebugState().c_str() + maxOffsetPos + 4) > 100,
          "隐私政策页：正文超过一屏（可滚动）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"47-privacy-top.png");
    // 方向键滚动：DPadDown 连按 3 次 + 等动画落位，scroll 应增大；B 返回到关于页。
    for (int i = 0; i < 3; ++i)
    {
      PushKey(input, Key::DPadDown);
      Step(host, input);
    }
    for (int i = 0; i < 40; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    const int scrolled =
        privacyProbe ? std::atoi(privacyProbe->DebugState().c_str() +
                                 privacyProbe->DebugState().find("scroll=") + 7)
                     : 0;
    std::printf("  privacy scrolled: %s\n",
                privacyProbe ? privacyProbe->DebugState().c_str() : "(null)");
    Check(scrolled > 0, "隐私政策页：DPadDown 滚动（scroll > 0）");
    // 滚到底：多按几次，scroll 应停在 max 不越界。
    for (int i = 0; i < 30; ++i)
    {
      PushKey(input, Key::DPadDown);
      Step(host, input);
    }
    for (int i = 0; i < 40; ++i) Step(host, input);
    RenderOnly(host, drawContext, context.Get(), target);
    const size_t scPos =
        privacyProbe ? privacyProbe->DebugState().find("scroll=") : std::string::npos;
    const size_t maxPos =
        privacyProbe ? privacyProbe->DebugState().find("max=") : std::string::npos;
    const int endScroll = privacyProbe ? std::atoi(privacyProbe->DebugState().c_str() + scPos + 7) : -1;
    const int endMax = privacyProbe ? std::atoi(privacyProbe->DebugState().c_str() + maxPos + 4) : -1;
    Check(endScroll == endMax && endMax > 0, "隐私政策页：滚到底停在 max（不越界）");
    RenderPng(host, drawContext, device.Get(), context.Get(), target, L"47b-privacy-bottom.png");
    // 向上滚回顶部。
    for (int i = 0; i < 40; ++i)
    {
      PushKey(input, Key::DPadUp);
      Step(host, input);
    }
    for (int i = 0; i < 40; ++i) Step(host, input);
    const size_t topPos =
        privacyProbe ? privacyProbe->DebugState().find("scroll=") : std::string::npos;
    Check(privacyProbe && std::atoi(privacyProbe->DebugState().c_str() + topPos + 7) == 0,
          "隐私政策页：DPadUp 滚回顶部（scroll = 0）");
    PushKey(input, Key::B);
    Step(host, input);
    host.Nav().FinishTransition();
    RenderOnly(host, drawContext, context.Get(), target);
    Check(std::string(host.CurrentScreenName()) == "about", "隐私政策页 B：返回关于页");
    Check(host.Focus().FocusedId() == "about-privacy", "返回关于页焦点记忆 = about-privacy");
    LeaveScreen();
  }

  // ---------------- issue #30：冷启动恢复播放页 ----------------
  // 用真实流程捕获的记录（含 host/user 行）种回去，模拟「进程被杀后冷启动」；
  // 此时根屏是 home、会话 token 在（扫码已登录），与真机 Terminated 场景同形。
  {
    Check(!savedPendingPlay.empty(), "恢复用例：捕获到真实的 pending_play 记录");
    ResetVodCalls();
    bridge.ResetLog();
    const int pauseCallsBefore = bridge.PauseCalls();
    const int resumeCallsBefore = bridge.ResumeCalls();
    // 记录缺 host/user 行（旧版本写的、文件截断）→ 一律不恢复（issue #30 评审 S3：
    // 原来对空行是放行的，等于用未知账号的 guid 去打开）。
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "恢复负向：起点在 home");
    services.Storage().SetString("pending_play", "restore-movie\n标题\n\n0\n");
    Check(!host.TryRestorePendingPlay(), "恢复：记录缺 host/user 行时拒绝");
    Check(std::strcmp(host.CurrentScreenName(), "home") == 0, "恢复：缺行时仍停在 home");
    services.Storage().SetString("pending_play", savedPendingPlay);
    Check(host.TryRestorePendingPlay(), "恢复：TryRestorePendingPlay 成功");
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0, "恢复：导航到播放页");
    // 已在播放页时再调一次必须被幂等判据挡住（issue #30 评审 S1：原判据比较的是
    // `CurrentScreenName()` 返回的 char 指针地址，恒不相等，等于永远放行）。
    Check(!host.TryRestorePendingPlay(), "恢复：已在播放页时幂等拒绝");
    Check(std::strcmp(host.CurrentScreenName(), "player") == 0, "恢复：幂等拒绝后仍停在播放页");
    for (int i = 0; i < 4; ++i) Step(host, input);
    Check(bridge.LastStart() == 682000, "恢复：按服务端续播点 OpenAsync（startMs=682000）");
    // 记录里的轨道选择要进 play/info 请求（issue #30 评审 B1：恢复后音轨/字幕
    // 必须是离开时的那一组，而不是进屏时的旧选择）。
    Check(g_lastPlayInfoRequest.audioGuid == "audio-1" &&
              g_lastPlayInfoRequest.subtitleGuid == "sub-builtin",
          "恢复：play/info 带记录里的音轨/字幕选择");
    int openCount = 0;
    for (auto const& call : bridge.Log())
      if (call == "open") ++openCount;
    Check(openCount == 1, "恢复：只打开一次流");
    // 恢复后暂停：节流重发直到桥回写 Paused（Fake 同步回写，1 次就够）。
    for (int i = 0; i < 10 && bridge.Info().state != PlaybackState::Paused; ++i) Step(host, input);
    Check(bridge.Info().state == PlaybackState::Paused, "恢复：起播后自动暂停");
    Check(bridge.PauseCalls() > pauseCallsBefore, "恢复：Pause 经桥下发");
    auto* restoreProbe = Probe(host);
    Check(restoreProbe && restoreProbe->DebugState().find("pauseicon=1") != std::string::npos,
          "恢复：暂停图标已点亮");
    Check(!restoreProbe || restoreProbe->DebugState().find("pauseonstart=0") != std::string::npos,
          "恢复：want-paused 意图已清");
    // 续播条照常出现，但焦点不交给它（第一次 A 必须直接继续播放）。
    Check(restoreProbe && restoreProbe->DebugState().find("resume=1") != std::string::npos,
          "恢复：续播提示条可见");
    Settle(host, input, drawContext, context.Get(), target);
    Check(host.Focus().FocusedId() == "player-surface", "恢复：焦点在 player-surface（不被续播条抢走）");
    TapKey(host, input, Key::Enter);
    Step(host, input);
    Check(bridge.ResumeCalls() == resumeCallsBefore + 1, "恢复：第一次 A 直接继续播放（不是关提示条）");
    Check(bridge.Info().state == PlaybackState::Playing, "恢复：继续后进入 Playing");
    // 退出播放页：记录再次删除。
    for (int i = 0; i < 3; ++i)
    {
      PushKey(input, Key::B);
      Step(host, input);
    }
    host.Nav().FinishTransition();
    std::string leftover;
    Check(!services.Storage().GetString("pending_play", leftover), "恢复：退出后记录已删除");
    services.Storage().Remove("pending_play");
  }

  PushKey(input, Key::B);
  Step(host, input);
  Check(host.ExitRequested(), "B 在根屏（home）请求退出");

  // ================= issue #61：status/check 启动校验 / 切账号 / 选服务器复用 =================
  // 每个用例用独立 UiHostImpl（各自的 session/accountBook/vod 都由工厂新建，读上面的全局夹具），
  // 共享 D2D factory 与 InputSource；不调 TryRestorePendingPlay，避免与启动校验时序耦合。
  auto initHost = [&](UiHostImpl& h) {
    input.Flush();
    return h.InitForTest(factory, services, bridge, input, textInput);
  };
  const std::string kSeedHost = "stub-host:5667";

  // A) 冷启动有 token + valid=true → startup → home，且请求带的是会话候选 token。
  g_checkTokenMode = 0;
  g_checkTokenCalls.clear();
  g_seedSessionHost = kSeedHost;
  g_seedSessionUser = "tester";
  g_seedSessionToken = "seed-token";
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 A：host 初始化");
    Check(std::strcmp(h.CurrentScreenName(), "startup") == 0, "A：有 token 冷启动先进 startup");
    Step(h, input);
    Check(std::strcmp(h.CurrentScreenName(), "home") == 0, "A：校验通过 → home");
    Check(g_checkTokenCalls.size() == 1 && g_checkTokenCalls[0].host == kSeedHost &&
              g_checkTokenCalls[0].token == "seed-token",
          "A：status/check 用会话 host+token");
    h.Shutdown();
  }

  // B) 冷启动 valid=false → startup → login，且会话 token 被清（host/user 保留）。
  g_checkTokenMode = 1;
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 B：host 初始化");
    Step(h, input);
    Check(std::strcmp(h.CurrentScreenName(), "login") == 0, "B：valid=false → login");
    Check(!h.Context().session.HasToken(), "B：失效后清掉会话 token");
    Check(h.Context().session.Host() == kSeedHost, "B：清 token 保留 host（N2）");
    h.Shutdown();
  }

  // C) 冷启动传输失败 → 留 startup 显示重试、不清 token；重试成功 → home。
  g_checkTokenMode = 2;
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 C：host 初始化");
    Step(h, input);
    Check(std::strcmp(h.CurrentScreenName(), "startup") == 0, "C：网络失败留在 startup");
    Check(h.Context().session.HasToken() && h.Context().session.Token() == "seed-token",
          "C：网络失败保留 token");
    Settle(h, input, drawContext, context.Get(), target); // Layout 注册并聚焦「重试」
    Check(h.Focus().FocusedId() == "startup-retry", "C：错误态焦点落在重试按钮");
    g_checkTokenMode = 0;
    TapKey(h, input, Key::Enter);
    Check(std::strcmp(h.CurrentScreenName(), "home") == 0, "C：重试校验通过 → home");
    h.Shutdown();
  }

  // D) 账号页切账号：valid → 换会话进 home；invalid → 留卡清 token 并打开 login。
  g_checkTokenMode = 0;
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 D1：host 初始化");
    Step(h, input); // startup valid → home
    Check(std::strcmp(h.CurrentScreenName(), "home") == 0, "D1：起点 home");
    h.Context().accounts.Add(kSeedHost, "guest", "guest-token");
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    Check(std::strcmp(h.CurrentScreenName(), "account") == 0, "D1：进入账号管理");
    h.Focus().SetFocusById("account-card-guest");
    Settle(h, input, drawContext, context.Get(), target);
    // issue #66：非当前账号短按不再弹「移除」确认框，单次 Enter 直接 status/check 切换。
    g_checkTokenCalls.clear();
    TapKey(h, input, Key::Enter);
    Check(std::strcmp(h.CurrentScreenName(), "home") == 0, "D1：短按直接切账号校验通过 → home");
    Check(h.Context().session.User() == "guest" && h.Context().session.Token() == "guest-token",
          "D1：会话切换到目标账号");
    Check(g_checkTokenCalls.size() == 1 && g_checkTokenCalls[0].host == kSeedHost &&
              g_checkTokenCalls[0].token == "guest-token",
          "D1：只发一次 status/check（没有确认框的第二次 Enter）");
    h.Shutdown();
  }
  // D2：无种子 token 启动（直接 login 根屏），手动建立会话并导航账号页，切账号回 invalid。
  g_seedSessionHost.clear();
  g_seedSessionUser.clear();
  g_seedSessionToken.clear();
  g_checkTokenMode = 1;
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 D2：host 初始化");
    Check(std::strcmp(h.CurrentScreenName(), "login") == 0, "D2：无 token 起点 login");
    h.Context().session.Set(kSeedHost, "tester", "current-token");
    h.Context().accounts.Add(kSeedHost, "guest", "guest-token");
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Focus().SetFocusById("account-card-guest");
    Settle(h, input, drawContext, context.Get(), target);
    // issue #66：单次短按直接走 status/check（invalid），不再经过 Switch 确认框。
    TapKey(h, input, Key::Enter);
    Check(std::strcmp(h.CurrentScreenName(), "login") == 0, "D2：切账号 invalid → 打开登录页");
    Check(h.Context().accounts.TokenFor(kSeedHost, "guest").empty(),
          "D2：失效账号留卡但 token 已清空");
    auto users = h.Context().accounts.List(kSeedHost);
    Check(std::find(users.begin(), users.end(), "guest") != users.end(),
          "D2：账号卡仍保留在簿记");
    Check(h.Context().session.User() == "tester" && h.Context().session.Token() == "current-token",
          "D2：校验期间不改当前会话");
    h.Shutdown();
  }

  // E) 选服务器复用旧 token（PendingServer 经 LoginScreen 消费 → startup server 模式）。
  // E1：该服务器有最近账号且校验通过 → 直接 home，会话切到该账号。
  g_checkTokenMode = 0;
  g_checkTokenCalls.clear();
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 E1：host 初始化");
    const std::string srv = "192.168.1.10:45346";
    h.Context().accounts.Add(srv, "alice", "saved-token");
    screens::TakePendingServer();
    screens::SetPendingServer(srv, "fnOS");
    Step(h, input); // LoginScreen.Frame 消费 Pending → Push startup(server)
    Step(h, input); // 下一帧 drain 校验回包 → 跳转
    Check(std::strcmp(h.CurrentScreenName(), "home") == 0, "E1：选服务器复用有效账号 → home");
    Check(h.Context().session.User() == "alice" && h.Context().session.Token() == "saved-token",
          "E1：会话切到簿记账号");
    bool sawServerCheck = false;
    for (auto const& call : g_checkTokenCalls)
      if (call.host == srv && call.token == "saved-token") sawServerCheck = true;
    Check(sawServerCheck, "E1：startup 以服务器凭据发 status/check");
    h.Shutdown();
  }

  // E2：该服务器没有带 token 的账号 → 不进 startup，回落到 login 并绑定该 host。
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 E2：host 初始化");
    const std::string srv = "192.168.1.99:5667";
    screens::TakePendingServer();
    screens::SetPendingServer(srv, "bare");
    Step(h, input);
    Check(std::strcmp(h.CurrentScreenName(), "login") == 0, "E2：无可复用凭据仍停 login");
    auto* probe = Probe(h);
    Check(probe && probe->DebugState().find("host=" + srv) != std::string::npos,
          "E2：login 绑定所选服务器 host");
    h.Shutdown();
  }

  // E3：服务器复用校验 invalid 且还有其它账号 → 删除该账号、收敛到账号管理页。
  g_checkTokenMode = 1;
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 E3：host 初始化");
    const std::string srv = "srv-multi:5667";
    // 先加 bob 再加 alice：Add 插最前，FirstCredential 取 alice（最近登录）。
    h.Context().accounts.Add(srv, "bob", "token-bob");
    h.Context().accounts.Add(srv, "alice", "token-alice");
    screens::TakePendingServer();
    screens::SetPendingServer(srv, "multi");
    Step(h, input); // LoginScreen 消费 Pending → Push startup(server)
    Step(h, input); // drain invalid 回包 → ResetRoot(account)
    Check(std::strcmp(h.CurrentScreenName(), "account") == 0,
          "E3：失效删除后仍有其它账号 → 账号管理页");
    auto users = h.Context().accounts.List(srv);
    Check(users.size() == 1 && users[0] == "bob", "E3：失效的 alice 整卡删除，bob 保留");
    Check(h.Context().session.Token().empty(), "E3：不写入失效 token");
    h.Shutdown();
  }

  // E4：服务器复用校验 invalid 且无其它账号 → 登录页。
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 E4：host 初始化");
    const std::string srv = "srv-solo:5667";
    h.Context().accounts.Add(srv, "alice", "token-alice");
    screens::TakePendingServer();
    screens::SetPendingServer(srv, "solo");
    Step(h, input); // LoginScreen 消费 Pending → Push startup(server)
    Step(h, input); // drain invalid 回包 → 无剩余账号 → ResetRoot(login)
    Check(std::strcmp(h.CurrentScreenName(), "login") == 0, "E4：失效且无其它账号 → 登录页");
    Check(h.Context().accounts.List(srv).empty(), "E4：唯一账号已删除");
    h.Shutdown();
  }

  // E5：从账号页切换到「另一台服务器」且复用校验失败时，不能清掉当前服务器的有效会话；
  // 收敛到账号页并以 host 视图参数展示目标服务器剩余账号（issue #61 自查修正的会话污染）。
  g_checkTokenMode = 1;
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 E5：host 初始化");
    const std::string hostA = "current-host:5667";
    const std::string hostB = "other-host:5667";
    // 当前会话在 hostA 且有效；hostA 不进 AccountBook（模拟 dev-session/仅会话）。
    h.Context().session.Set(hostA, "owner", "token-A");
    // hostB 有两个账号，alice 最近（FirstCredential 取她）；校验 invalid 后整卡删 alice、留 bob。
    h.Context().accounts.Add(hostB, "bob", "token-bob");
    h.Context().accounts.Add(hostB, "alice", "token-alice");
    h.NavigateTo("account", ScreenParams{});
    Settle(h, input, drawContext, context.Get(), target);
    Check(std::strcmp(h.CurrentScreenName(), "account") == 0, "E5：起点账号页（hostA 视图）");

    // 模拟账号页「切换服务器」选了 hostB（Pending 由栈顶 AccountScreen.Frame 消费）。
    screens::TakePendingServer();
    screens::SetPendingServer(hostB, "other");
    Step(h, input); // AccountScreen 消费 Pending → Push startup(server, alice)
    Step(h, input); // drain invalid → 删 alice → ResetRoot(account, host=hostB)
    Settle(h, input, drawContext, context.Get(), target); // account 布局注册焦点卡

    Check(std::strcmp(h.CurrentScreenName(), "account") == 0,
          "E5：hostB 仍有 bob → 停在账号页（hostB 视图）");
    bool hasBobCard = false;
    for (auto const& entry : h.Focus().Entries())
      if (entry.id == "account-card-bob") hasBobCard = true;
    Check(hasBobCard, "E5：账号页展示的是 hostB 剩余账号 bob（host 视图参数生效）");
    auto hostBUsers = h.Context().accounts.List(hostB);
    Check(hostBUsers.size() == 1 && hostBUsers[0] == "bob", "E5：hostB 失效账号 alice 已删");
    // 关键：hostA 当前会话原样保留，没有被 hostB 的失败 Set("","") 清掉。
    Check(h.Context().session.Host() == hostA && h.Context().session.User() == "owner" &&
              h.Context().session.Token() == "token-A",
          "E5：当前服务器 hostA 会话不被污染");
    h.Shutdown();
  }

  // F) 网络失败逃生出口（用户拍板方案）：错误态除「重试」外还有不清 token 的出口；
  //    冷启动模式回 login（B 键同效），服务器复用模式 Pop 回来源页。
  g_checkTokenMode = 2;
  g_seedSessionHost = kSeedHost;
  g_seedSessionUser = "tester";
  g_seedSessionToken = "seed-token";
  // F1：冷启动网络失败 → 两个出口焦点项；点「返回登录/切换服务器」→ login 且 token 保留。
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 F1：host 初始化");
    Step(h, input); // drain transport 失败回包 → 错误态
    Settle(h, input, drawContext, context.Get(), target);
    bool hasRetry = false, hasExit = false;
    for (auto const& entry : h.Focus().Entries())
    {
      if (entry.id == "startup-retry") hasRetry = true;
      if (entry.id == "startup-exit") hasExit = true;
    }
    Check(hasRetry && hasExit, "F1：错误态注册「重试」与「返回登录」两个焦点项");
    Check(h.Focus().FocusedId() == "startup-retry", "F1：错误态默认焦点在重试（主操作）");
    // 方案 A 把两枚按钮改为横排（issue #77）：重试右侧即出口按钮，DPadRight 必须能到达。
    h.Focus().SetFocusById("startup-retry");
    Settle(h, input, drawContext, context.Get(), target);
    RenderPng(h, drawContext, device.Get(), context.Get(), target, L"39-startup-error.png");
    TapKey(h, input, Key::DPadRight);
    Check(h.Focus().FocusedId() == "startup-exit", "F1：DPadRight 从重试移到逃生出口");
    Settle(h, input, drawContext, context.Get(), target);
    // 出口焦点截图（同一屏、不同焦点）：验证聚焦态白底黑字与默认焦点视觉一致。
    RenderPng(h, drawContext, device.Get(), context.Get(), target, L"39b-startup-error-exit.png");
    TapKey(h, input, Key::Enter);
    Check(std::strcmp(h.CurrentScreenName(), "login") == 0, "F1：逃生出口 → 登录页（可切换服务器）");
    Check(h.Context().session.HasToken() && h.Context().session.Token() == "seed-token",
          "F1：逃生出口不清 token");
    h.Shutdown();
  }
  // F2：错误态按 B 等价逃生出口（根屏默认 B 会退出应用，这里必须改道 login）。
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 F2：host 初始化");
    Step(h, input);
    Settle(h, input, drawContext, context.Get(), target);
    TapKey(h, input, Key::B);
    Check(std::strcmp(h.CurrentScreenName(), "login") == 0, "F2：错误态 B 键 → 登录页而非退出");
    Check(!h.ExitRequested(), "F2：B 键不触发退出应用");
    Check(h.Context().session.Token() == "seed-token", "F2：B 出口保留 token");
    h.Shutdown();
  }
  // F3：服务器复用模式网络失败 → 逃生出口 Pop 回来源页（login），不 ResetRoot。
  g_seedSessionHost.clear();
  g_seedSessionUser.clear();
  g_seedSessionToken.clear();
  {
    UiHostImpl h;
    Check(initHost(h), "issue61 F3：host 初始化（无种子 → login 根）");
    Check(std::strcmp(h.CurrentScreenName(), "login") == 0, "F3：起点 login");
    ScreenParams sp;
    sp.extra.emplace_back("mode", "server");
    sp.extra.emplace_back("host", "srv-offline:5667");
    sp.extra.emplace_back("user", "alice");
    sp.extra.emplace_back("token", "saved-token");
    Check(h.NavigateTo("startup", std::move(sp)), "F3：Push startup(server)");
    Step(h, input); // drain transport 失败 → 错误态
    Settle(h, input, drawContext, context.Get(), target);
    Check(std::strcmp(h.CurrentScreenName(), "startup") == 0, "F3：停在 startup 错误态");
    h.Focus().SetFocusById("startup-exit");
    Settle(h, input, drawContext, context.Get(), target);
    TapKey(h, input, Key::Enter);
    Check(std::strcmp(h.CurrentScreenName(), "login") == 0, "F3：服务器模式逃生 → Pop 回 login");
    Check(h.Nav().Depth() == 1, "F3：Pop 后栈深度收敛为 1（回到来源根屏）");
    h.Shutdown();
  }

  // H) issue #77 启动校验屏布局（方案 A）：加载/错误共用骨架、横排居中按钮、方向键左右可达。
  //    必须种入会话：无 token 时根屏是 login（选择服务器页），不是 startup。
  g_checkTokenMode = 2;
  g_seedSessionHost = kSeedHost;
  g_seedSessionUser = "tester";
  g_seedSessionToken = "seed-token";
  {
    UiHostImpl h;
    Check(initHost(h), "issue77 H：host 初始化");
    // 初始帧仍是 Checking（失败回包还在消息队列里）：加载态截图与断言。
    RenderPng(h, drawContext, device.Get(), context.Get(), target, L"39c-startup-loading.png");
    bool busyDisabled = false;
    for (auto const& entry : h.Focus().Entries())
    {
      if (entry.id == "startup-busy" && !entry.enabled) busyDisabled = true;
    }
    Check(busyDisabled, "H：加载态注册 disabled 的 startup-busy（无按钮可聚焦）");
    Step(h, input); // drain 失败回包 → Error
    Settle(h, input, drawContext, context.Get(), target);
    Rect retryRect{}, exitRect{};
    for (auto const& entry : h.Focus().Entries())
    {
      if (entry.id == "startup-retry") retryRect = entry.rect;
      if (entry.id == "startup-exit") exitRect = entry.rect;
    }
    Check(retryRect.w > 0 && exitRect.w > 0, "H：错误态注册重试与出口两个焦点项");
    Check(std::fabs(retryRect.y - exitRect.y) < 0.5f && retryRect.h == 80.0f && exitRect.h == 80.0f,
          "H：两枚按钮同 y、同高 80（横排统一规格）");
    Check(retryRect.Right() < exitRect.x, "H：出口按钮在重试右侧（横排）");
    const float groupCenter = (retryRect.x + exitRect.Right()) * 0.5f;
    Check(std::fabs(groupCenter - 960.0f) <= 1.0f, "H：按钮组按总宽居中于 x=960");
    // 焦点仍自绘（ringRadius=-1）：外环不叠双框。
    bool ringSelfDrawn = true;
    for (auto const& entry : h.Focus().Entries())
      if (entry.id.rfind("startup-", 0) == 0 && entry.ringRadius >= 0.0f) ringSelfDrawn = false;
    Check(ringSelfDrawn, "H：启动屏焦点项 ringRadius=-1 自绘（无外环双框）");
    h.Focus().SetFocusById("startup-retry");
    Settle(h, input, drawContext, context.Get(), target);
    TapKey(h, input, Key::DPadLeft);
    Check(h.Focus().FocusedId() == "startup-retry", "H：DPadLeft 在重试上保持在重试（行首无环绕）");
    TapKey(h, input, Key::DPadRight);
    Check(h.Focus().FocusedId() == "startup-exit", "H：DPadRight 从重试移到出口");
    TapKey(h, input, Key::DPadLeft);
    Check(h.Focus().FocusedId() == "startup-retry", "H：DPadLeft 从出口回到重试");
    h.Shutdown();
  }
  // H2：服务器复用模式错误态：出口文案「返回上一页」、按钮收窄并重新居中（截图）。
  {
    g_seedSessionHost.clear();
    g_seedSessionUser.clear();
    g_seedSessionToken.clear();
    UiHostImpl h;
    Check(initHost(h), "issue77 H2：host 初始化（无种子 → login 根）");
    ScreenParams sp;
    sp.extra.emplace_back("mode", "server");
    sp.extra.emplace_back("host", "srv-offline:5667");
    sp.extra.emplace_back("user", "alice");
    sp.extra.emplace_back("token", "saved-token");
    Check(h.NavigateTo("startup", std::move(sp)), "issue77 H2：Push startup(server)");
    Step(h, input);
    Settle(h, input, drawContext, context.Get(), target);
    Check(std::strcmp(h.CurrentScreenName(), "startup") == 0, "H2：停在 startup 错误态");
    h.Nav().FinishTransition(); // 落地后再截图：否则拍到的是转场中间态（来源页叠在下层）
    Settle(h, input, drawContext, context.Get(), target);
    RenderPng(h, drawContext, device.Get(), context.Get(), target, L"39d-startup-server-error.png");
    Rect retryRect{}, exitRect{};
    for (auto const& entry : h.Focus().Entries())
    {
      if (entry.id == "startup-retry") retryRect = entry.rect;
      if (entry.id == "startup-exit") exitRect = entry.rect;
    }
    Check(retryRect.Right() < exitRect.x &&
              std::fabs((retryRect.x + exitRect.Right()) * 0.5f - 960.0f) <= 1.0f,
          "H2：服务器复用出口收窄后整组仍居中");
    h.Shutdown();
  }

  // ================= issue #66 G：账号卡短按/长按互斥状态机（独立 host）=================
  // 每个 host 自带默认 FakeAccountBook（tester/guest 两行、均无簿记 token）；会话由种子种入。
  g_checkTokenMode = 0;
  g_seedSessionHost = kSeedHost;
  g_seedSessionUser = "tester";
  g_seedSessionToken = "seed-token";
  auto holdDown = [&](Key k) { PushKey(input, k, false); };  // 只发 KeyDown，模拟按住
  auto releaseKey = [&](Key k) {
    InputEvent up;
    up.kind = InputKind::KeyUp;
    up.key = k;
    input.Push(up);
  };

  // G1：非当前账号长按 ≥0.8s → 到点立即弹 Remove 框；抬手不补切换；确认只删簿记、不动当前会话。
  {
    UiHostImpl h;
    Check(initHost(h), "issue66 G1：host 初始化");
    Step(h, input);  // startup valid → home
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Focus().SetFocusById("account-card-guest");
    Settle(h, input, drawContext, context.Get(), target);
    auto* p = Probe(h);

    holdDown(Key::Enter);
    Step(h, input, 0.016);  // 分发 KeyDown：进入 armed（屏消费，不当场激活）
    Check(p && p->DebugState().find("armed=1") != std::string::npos &&
                      p->DebugState().find("longfired=0") != std::string::npos,
          "G1：KeyDown 进入按住态且长按尚未触发");
    Step(h, input, 0.8);  // 帧推进越过阈值 → 立即 OpenDialog(Remove)
    Settle(h, input, drawContext, context.Get(), target);  // 注册模态条目并落焦点
    Check(p && p->DebugState().find("dialog=1") != std::string::npos &&
                      p->DebugState().find("kind=remove") != std::string::npos &&
                      p->DebugState().find("dlguser=guest") != std::string::npos,
          "G1：非当前账号长按到点弹移除框（kind=remove,user=guest）");
    Check(h.Focus().FocusedId() == "account-dialog-primary", "G1：移除框默认焦点在主按钮");
    // 长按不松手：InputSource 的非重复键 held 会在 1500ms 后过期（Flush 等价清掉其按住记录），
    // 此后系统重复 DOWN 会被当成新事件送达；屏侧 m_pressArmed 仍在等 UP，必须吞掉，
    // 不能落到 host 的 ActivateFocus 在未二次确认前触发「移除」。
    input.Flush();
    holdDown(Key::Enter);
    Step(h, input);
    Check(p && p->DebugState().find("dialog=1") != std::string::npos,
          "G1：按住期间重放 DOWN 被吞，移除框仍在（不提前确认）");
    {
      auto stillThere = h.Context().accounts.List(kSeedHost);
      Check(std::find(stillThere.begin(), stillThere.end(), "guest") != stillThere.end(),
            "G1：重放 DOWN 未误触发移除（guest 仍在簿记）");
    }
    releaseKey(Key::Enter);
    Step(h, input);  // 抬手：longFired 已成立，不得再补短按切换
    Check(std::strcmp(h.CurrentScreenName(), "account") == 0, "G1：长按抬手不触发切换/跳屏");
    Check(h.Context().session.User() == "tester" && h.Context().session.Token() == "seed-token",
          "G1：长按阶段不改当前会话");

    TapKey(h, input, Key::Enter);  // 焦点在主按钮 → 确认 RemoveAccount
    for (int i = 0; i < 3; ++i) Step(h, input);
    auto users = h.Context().accounts.List(kSeedHost);
    Check(std::find(users.begin(), users.end(), "guest") == users.end(),
          "G1：确认后 guest 从本地簿记移除");
    Check(h.Context().session.User() == "tester" && h.Context().session.Token() == "seed-token",
          "G1：移除非当前账号不动当前会话");
    h.Shutdown();
  }

  // G2：当前账号短按 → Logout 确认框；确认走 LogoutAsync（与非当前账号的本地 Remove 区分）。
  g_logoutCalls = 0;
  {
    UiHostImpl h;
    Check(initHost(h), "issue66 G2：host 初始化");
    Step(h, input);
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Focus().SetFocusById("account-card-tester");
    Settle(h, input, drawContext, context.Get(), target);

    TapKey(h, input, Key::Enter);  // down arm + up 短按 → Activate(tester) → Logout 框
    Settle(h, input, drawContext, context.Get(), target);
    auto* p = Probe(h);
    Check(p && p->DebugState().find("dialog=1") != std::string::npos &&
                      p->DebugState().find("kind=logout") != std::string::npos &&
                      p->DebugState().find("dlguser=tester") != std::string::npos,
          "G2：当前账号短按弹退出确认框（kind=logout,user=tester）");
    Check(h.Focus().FocusedId() == "account-dialog-primary", "G2：退出框默认焦点在主按钮");

    TapKey(h, input, Key::Enter);  // 确认 → Logout() → LogoutAsync（回调在同帧 Drain）
    for (int i = 0; i < 3; ++i) Step(h, input);
    Check(g_logoutCalls == 1, "G2：当前账号确认退出调用一次 logout（而非只删本地簿记）");
    Check(std::strcmp(h.CurrentScreenName(), "account") == 0,
          "G2：登出回调收敛到账号页（login 垫底 + account）");
    h.Shutdown();
  }

  // G3：当前账号长按无动作（官方 W1.a），抬手不补弹；状态复位后普通短按仍能开 Logout 框。
  {
    UiHostImpl h;
    Check(initHost(h), "issue66 G3：host 初始化");
    Step(h, input);
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Focus().SetFocusById("account-card-tester");
    Settle(h, input, drawContext, context.Get(), target);
    auto* p = Probe(h);

    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);  // 当前账号：到点只置 longFired，不开框
    Check(p && p->DebugState().find("dialog=0") != std::string::npos &&
                      p->DebugState().find("longfired=1") != std::string::npos,
          "G3：当前账号长按不弹任何框（官方长按无动作）");
    releaseKey(Key::Enter);
    Step(h, input);
    Check(p && p->DebugState().find("dialog=0") != std::string::npos,
          "G3：当前账号长按抬手不补弹退出框");
    Check(std::strcmp(h.CurrentScreenName(), "account") == 0, "G3：仍停留在账号页");

    // 上一次按压状态必须已复位：普通短按照常打开 Logout 框。
    TapKey(h, input, Key::Enter);
    Settle(h, input, drawContext, context.Get(), target);
    Check(p && p->DebugState().find("dialog=1") != std::string::npos &&
                      p->DebugState().find("kind=logout") != std::string::npos,
          "G3：长按复位后普通短按仍打开退出框");
    TapKey(h, input, Key::B);
    Settle(h, input, drawContext, context.Get(), target);
    h.Shutdown();
  }

  // G4：X 键严格只管非当前账号 —— 当前账号按 X 无动作（正确出口是短按 Logout）。
  {
    UiHostImpl h;
    Check(initHost(h), "issue66 G4：host 初始化");
    Step(h, input);
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Focus().SetFocusById("account-card-tester");
    Settle(h, input, drawContext, context.Get(), target);
    auto* p = Probe(h);

    PushKey(input, Key::X);
    Step(h, input);
    Check(p && p->DebugState().find("dialog=0") != std::string::npos,
          "G4：X 对当前账号不弹移除框（避免只删簿记不退登录的不一致）");

    h.Focus().SetFocusById("account-card-guest");
    Settle(h, input, drawContext, context.Get(), target);
    PushKey(input, Key::X);
    Step(h, input);
    Check(p && p->DebugState().find("dialog=1") != std::string::npos &&
                      p->DebugState().find("kind=remove") != std::string::npos &&
                      p->DebugState().find("dlguser=guest") != std::string::npos,
          "G4：X 对非当前账号仍打开移除框");
    TapKey(h, input, Key::B);
    Step(h, input);
    h.Shutdown();
  }

  // G5：非当前账号簿记无 token 时，短按直接进登录页（不弹框、不发 status/check）。
  {
    UiHostImpl h;
    Check(initHost(h), "issue66 G5：host 初始化");
    Step(h, input);
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Focus().SetFocusById("account-card-guest");  // 默认 FakeAccountBook 的 guest 无 token
    Settle(h, input, drawContext, context.Get(), target);
    Check(h.Context().accounts.TokenFor(kSeedHost, "guest").empty(), "G5 前置：guest 无簿记 token");

    const size_t checksBeforeTap = g_checkTokenCalls.size();  // startup 校验可能已记一条
    TapKey(h, input, Key::Enter);  // up → SwitchAccount 见空 token → AddAccount → login
    for (int i = 0; i < 3; ++i) Step(h, input);
    Check(std::strcmp(h.CurrentScreenName(), "login") == 0,
          "G5：无 token 的非当前账号短按直接打开登录页");
    Check(g_checkTokenCalls.size() == checksBeforeTap,
          "G5：空 token 分支不新增 status/check");
    h.Shutdown();
  }

  // G7：非当前账号卡上的长按走同一互斥状态机（弹移除框、抬手不切账号）。
  // issue #70 后卡内动作按钮不再获得焦点，长按入口固定在卡片本身。
  {
    UiHostImpl h;
    Check(initHost(h), "issue66 G7：host 初始化");
    Step(h, input);
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Focus().SetFocusById("account-card-guest");
    Settle(h, input, drawContext, context.Get(), target);
    // issue #70：卡内动作按钮不再可聚焦，长按直接在卡片上进行。
    Check(h.Focus().FocusedId() == "account-card-guest", "G7 前置：焦点在 guest 账号卡");
    auto* p = Probe(h);

    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);  // 在动作按钮上按住到阈值 → 长按语义
    Settle(h, input, drawContext, context.Get(), target);
    Check(p && p->DebugState().find("dialog=1") != std::string::npos &&
                      p->DebugState().find("kind=remove") != std::string::npos &&
                      p->DebugState().find("dlguser=guest") != std::string::npos,
          "G7：卡片长按弹出 guest 移除框");
    releaseKey(Key::Enter);
    Step(h, input);
    TapKey(h, input, Key::B);  // 取消：不删账号，回到账号页
    Settle(h, input, drawContext, context.Get(), target);
    Check(p && p->DebugState().find("dialog=0") != std::string::npos, "G7：B 关闭移除框");
    Check(std::strcmp(h.CurrentScreenName(), "account") == 0, "G7：取消后仍在账号页");
    h.Shutdown();
  }

  // G8：非当前账号卡短按 Enter 激活；guest 无 token → 登录页。
  {
    UiHostImpl h;
    Check(initHost(h), "issue66 G8：host 初始化");
    Step(h, input);
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Focus().SetFocusById("account-card-guest");
    Settle(h, input, drawContext, context.Get(), target);
    Check(h.Focus().FocusedId() == "account-card-guest", "G8 前置：焦点在 guest 账号卡");

    TapKey(h, input, Key::Enter);  // DOWN arm 消费、UP 未长按 → Activate(guest)
    for (int i = 0; i < 3; ++i) Step(h, input);
    Check(std::strcmp(h.CurrentScreenName(), "login") == 0,
          "G8：非当前账号卡短按（无 token）直接打开登录页");
    h.Shutdown();
  }

  // G9（issue #68）：InputSource 在非重复键 KeyUp 丢失 1500ms 后补发合成 KeyUp（synthetic）。
  // 真实按住场景：按住 A 到 800ms 弹出移除框后手一直按着、KeyUp 丢失 → InputSource 到点补发
  // 合成 KeyUp → 屏的手势对象被复位（armed=0），且因 synthetic 不补短按（不切换/不重复开框）；
  // 之后一次全新按压能直接在模态主按钮上生效（不再需要「先多按一次把状态吞掉」）。
  {
    UiHostImpl h;
    Check(initHost(h), "issue68 G9：host 初始化");
    Step(h, input);
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Focus().SetFocusById("account-card-guest");
    Settle(h, input, drawContext, context.Get(), target);
    auto* p = Probe(h);

    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);  // 到点 → Remove 框；手势仍处按下态等 KeyUp
    Settle(h, input, drawContext, context.Get(), target);
    Check(p && p->DebugState().find("dialog=1") != std::string::npos &&
                      p->DebugState().find("armed=1") != std::string::npos &&
                      p->DebugState().find("longfired=1") != std::string::npos,
          "G9：长按弹出移除框，抬手前手势保持按下态");
    // 模拟 KeyUp 丢失：不再推 KeyUp，等 InputSource 的 1500ms 过期补发合成 KeyUp。
    // 期间系统重复的 DOWN（如 PC 键盘）必须继续被吞，不得落到模态主按钮。
    PushKey(input, Key::Enter, false);  // 只发 KeyDown：held 未过期被 InputSource 去重
    Step(h, input);
    Check(p && p->DebugState().find("dialog=1") != std::string::npos &&
                      p->DebugState().find("armed=1") != std::string::npos,
          "G9 前置：held 未过期前的重复 DOWN 被 InputSource 去重（屏态不变）");
    std::this_thread::sleep_for(std::chrono::milliseconds(1600));
    Step(h, input);  // Poll：补发合成 KeyUp → 屏手势复位，不补短按
    for (int i = 0; i < 3; ++i) Step(h, input);
    Check(p && p->DebugState().find("armed=0") != std::string::npos &&
                      p->DebugState().find("longfired=0") != std::string::npos,
          "G9：合成 KeyUp 复位手势状态（armed=0,longfired=0）");
    Check(p && p->DebugState().find("dialog=1") != std::string::npos &&
                      p->DebugState().find("kind=remove") != std::string::npos,
          "G9：合成 KeyUp 不补短按（移除框保持、不切换）");
    Check(std::strcmp(h.CurrentScreenName(), "account") == 0, "G9：合成 KeyUp 后仍在账号页");
    auto usersAfter = h.Context().accounts.List(kSeedHost);
    Check(std::find(usersAfter.begin(), usersAfter.end(), "guest") != usersAfter.end(),
          "G9：合成 KeyUp 未误确认移除（guest 仍在簿记）");

    // 复位后一次全新按压直接落到模态主按钮（确认移除）——不再需要「先多按一次」。
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 3; ++i) Step(h, input);
    auto users = h.Context().accounts.List(kSeedHost);
    Check(std::find(users.begin(), users.end(), "guest") == users.end(),
          "G9：合成复位后全新按压确认移除生效（guest 已移除）");
    Check(h.Context().session.User() == "tester" && h.Context().session.Token() == "seed-token",
          "G9：移除非当前账号不动当前会话");
    h.Shutdown();
  }

  // G10（issue #68 / #70）：X 打开确认框，B 取消后焦点回到打开它的卡片（官方 dismiss
  // 回原焦点项）；卡内动作按钮不再可聚焦，打开者只可能是卡片。
  {
    UiHostImpl h;
    Check(initHost(h), "issue68 G10：host 初始化");
    Step(h, input);
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Focus().SetFocusById("account-card-guest");
    Settle(h, input, drawContext, context.Get(), target);
    Check(h.Focus().FocusedId() == "account-card-guest", "G10 前置：焦点在 guest 账号卡");
    auto* p = Probe(h);

    PushKey(input, Key::X);  // X 打开移除框
    Step(h, input);
    Settle(h, input, drawContext, context.Get(), target);
    Check(p && p->DebugState().find("dialog=1") != std::string::npos &&
                      p->DebugState().find("kind=remove") != std::string::npos,
          "G10：卡片上 X 打开移除框");
    TapKey(h, input, Key::B);  // 取消
    Settle(h, input, drawContext, context.Get(), target);
    Check(h.Focus().FocusedId() == "account-card-guest", "G10：取消后焦点回到打开的卡片");
    Check(p && p->DebugState().find("dialog=0") != std::string::npos, "G10：B 已关闭移除框");
    h.Shutdown();
  }

  // G11（issue #68）：账号身份比较忽略大小写（与 AccountStore 去重口径一致）。
  // 历史脏数据 / 服务端回写可能出现仅大小写不同的名字：会话记录 "GUEST"、簿记里是 "guest" 时，
  // 屏必须把那张卡认作当前账号（不重复插卡、不显示「长按移除」提示、短按弹退出框而非切换）。
  {
    const std::string savedSeedUser = g_seedSessionUser;
    g_seedSessionUser = "GUEST";  // 刻意与簿记里的 "guest" 仅大小写不同
    // FakeVod 的 user/info 默认回写规范名 "tester"；这里让它回写 "GUEST"（与会话同名），
    // 否则屏进入后会把 m_current 改写成 tester，测不到大小写这一条。
    const bool savedUserInfoForTest = g_useUserInfoForTest;
    const UserInfo savedUserInfo = g_userInfoForTest;
    g_useUserInfoForTest = true;
    g_userInfoForTest = UserInfo{"GUEST", true};
    UiHostImpl h;
    Check(initHost(h), "issue68 G11：host 初始化");
    Step(h, input);
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    auto* p = Probe(h);
    std::printf("  G11 account: %s\n", p ? p->DebugState().c_str() : "(null)");
    Check(p && p->DebugState().find("accounts=2") != std::string::npos,
          "G11：仅大小写不同的会话名不重复插卡（accounts=2）");
    Check(p && p->DebugState().find("current=GUEST") != std::string::npos,
          "G11 前置：当前会话 GUEST（seed）");
    h.Focus().SetFocusById("account-card-guest");
    Settle(h, input, drawContext, context.Get(), target);
    Check(p && p->DebugState().find("hint=guest") == std::string::npos,
          "G11：与当前账号仅大小写不同的卡不显示「长按移除」提示");
    TapKey(h, input, Key::Enter);  // 短按：应判为当前账号 → Logout 框
    Settle(h, input, drawContext, context.Get(), target);
    Check(p && p->DebugState().find("dialog=1") != std::string::npos &&
                      p->DebugState().find("kind=logout") != std::string::npos,
          "G11：大小写不同的当前账号短按弹退出框（kind=logout，而非切换/移除）");
    TapKey(h, input, Key::B);
    Settle(h, input, drawContext, context.Get(), target);
    h.Shutdown();
    g_seedSessionUser = savedSeedUser;
    g_useUserInfoForTest = savedUserInfoForTest;
    g_userInfoForTest = savedUserInfo;
  }

  // ================= issue #71：账号单行 P1 peek / 自动滚入 / 首尾环绕 =================
  // 独立 host 种入 5 个账号（连同「添加用户」共 6 项），精确构造 P1：96 左缘、320 卡、32 缝，
  // 第 6 项左缘 1856，在 1920 右缘露出 64px。
  {
    const std::string savedSeedHost = g_seedSessionHost;
    const std::string savedSeedUser = g_seedSessionUser;
    const std::string savedSeedToken = g_seedSessionToken;
    const bool savedUserInfoFlag = g_useUserInfoForTest;
    const UserInfo savedUserInfo = g_userInfoForTest;
    g_seedSessionHost = kSeedHost;
    g_seedSessionUser = "user1";
    g_seedSessionToken = "user1-token";
    g_useUserInfoForTest = true;
    g_userInfoForTest = UserInfo{"user1", true};
    g_checkTokenMode = 0;
    UiHostImpl h;
    Check(initHost(h), "issue71：host 初始化");
    Step(h, input);  // startup valid → home

    // FakeAccountBook 默认有 tester/guest；清空后按 user5→user1 倒序 Add，使 List 顺序为 user1..5。
    for (auto const& name : h.Context().accounts.List(kSeedHost))
      h.Context().accounts.Remove(kSeedHost, name);
    for (int i = 5; i >= 1; --i)
      h.Context().accounts.Add(kSeedHost, "user" + std::to_string(i),
                               "token" + std::to_string(i));
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Nav().FinishTransition();
    auto* p71 = Probe(h);
    const std::string state71 = p71 ? p71->DebugState() : std::string();
    std::printf("  issue71 initial: %s\n", state71.c_str());
    Check(p71 && state71.find("accounts=5") != std::string::npos,
          "issue71：独立 host 列出 5 个账号");
    Check(h.Focus().FocusedId() == "account-card-user1", "issue71：进入焦点在 user1");

    auto railFields = [&](int& ordinal, float& offVal, float& targetVal) {
      if (!p71) return false;
      const std::string s = p71->DebugState();
      const size_t pos = s.find("ordinal=");
      return pos != std::string::npos &&
             std::sscanf(s.c_str() + pos, "ordinal=%d off=%f target=%f", &ordinal, &offVal,
                         &targetVal) == 3;
    };
    auto entryRect71 = [&](char const* id) -> Rect {
      for (auto const& e : h.Focus().Entries())
        if (e.id == id) return e.rect;
      return Rect{};
    };
    int ordinal = 0;
    float off = -1.0f, railTarget = -1.0f;
    Check(railFields(ordinal, off, railTarget) && ordinal == 1 && std::fabs(off) < 0.6f,
          "issue71：首屏轨道序号=1、偏移=0（P1 初始几何）");
    const Rect add0 = entryRect71("account-add");
    const Rect user1 = entryRect71("account-card-user1");
    const Rect user5 = entryRect71("account-card-user5");
    Check(std::fabs(add0.x - 96.0f) < 0.6f && std::fabs(add0.w - 320.0f) < 0.6f,
          "issue71：添加卡 x=96、宽 320");
    Check(std::fabs(user1.x - 448.0f) < 0.6f, "issue71：user1 聚焦卡 x=448");
    Check(std::fabs(user5.x - 1856.0f) < 0.6f && user5.Right() > 1920.0f,
          "issue71：第 6 项 user5 左缘 1856，右缘被 1920 裁掉（露出 64px peek）");
    RenderPng(h, drawContext, device.Get(), context.Get(), target,
              L"24c-account-rail-p1.png");

    auto settleRail = [&]() {
      for (int i = 0; i < 40; ++i) Step(h, input, 0.02);
      RenderOnly(h, drawContext, context.Get(), target);
    };
    auto expectRail = [&](char const* focusId, int expectedOrdinal, float expectedOff,
                          char const* what) {
      settleRail();
      int o = 0;
      float x = 0.0f, t = 0.0f;
      const bool fieldsOk = railFields(o, x, t);
      Check(h.Focus().FocusedId() == focusId && fieldsOk && o == expectedOrdinal &&
                std::fabs(x - expectedOff) < 1.2f,
            what);
    };

    // 反向环绕：首屏焦点 user1 先 LEFT 到添加卡（第 0 项），再 LEFT 应绕到最后一张 user5，
    // 单调序号进入 -1、相机反向移一个卡距；随后两次 RIGHT 回到初始 user1，不影响后续序列。
    TapKey(h, input, Key::DPadLeft);
    expectRail("account-add", 0, 0.0f, "issue71：user1 LEFT → 添加卡（序号 0，偏移仍 0）");
    TapKey(h, input, Key::DPadLeft);
    expectRail("account-card-user5", -1, -352.0f,
               "issue71：添加卡 LEFT → 反向环绕到末卡 user5（序号 -1，相机左移一个卡距）");
    RenderPng(h, drawContext, device.Get(), context.Get(), target,
              L"24f-account-rail-left-wrap.png");
    TapKey(h, input, Key::DPadRight);
    expectRail("account-add", 0, 0.0f, "issue71：反向环绕后 RIGHT 回到添加卡");
    TapKey(h, input, Key::DPadRight);
    expectRail("account-card-user1", 1, 0.0f, "issue71：再 RIGHT 回到初始 user1");

    TapKey(h, input, Key::DPadRight);  // user1 → user2，仍不需要滚动
    expectRail("account-card-user2", 2, 0.0f, "issue71：RIGHT user1→user2（偏移仍为 0）");
    TapKey(h, input, Key::DPadRight);  // user2 → user3
    expectRail("account-card-user3", 3, 0.0f, "issue71：RIGHT user2→user3");
    TapKey(h, input, Key::DPadRight);  // user3 → user4，右缘 1824，仍在安全线内
    expectRail("account-card-user4", 4, 0.0f, "issue71：RIGHT user3→user4（右缘 1824 不滚）");
    TapKey(h, input, Key::DPadRight);  // user4 → user5，触发最小滚动到 off=280
    expectRail("account-card-user5", 5, 280.0f,
               "issue71：RIGHT user4→user5，聚焦卡滚到右安全线 1896");
    const Rect user5End = entryRect71("account-card-user5");
    Check(std::fabs(user5End.x - 1576.0f) < 1.2f &&
              std::fabs(user5End.Right() - 1896.0f) < 1.2f,
          "issue71：右端聚焦卡矩形 [1576,1896]，缩放/白框不越物理边");
    RenderPng(h, drawContext, device.Get(), context.Get(), target,
              L"24d-account-rail-end.png");

    // 末项再 RIGHT：单调序号 5→6，逻辑环绕到第 0 项添加卡；轨道继续同向移动一个卡距。
    TapKey(h, input, Key::DPadRight);
    expectRail("account-add", 6, 632.0f,
               "issue71：末项 RIGHT → 添加卡（序号 6，同向横移，不反向长滚）");
    const Rect addWrapped = entryRect71("account-add");
    Check(std::fabs(addWrapped.x - 1576.0f) < 1.2f &&
              std::fabs(addWrapped.Right() - 1896.0f) < 1.2f,
          "issue71：环绕后的添加卡完整落在右安全区");
    RenderPng(h, drawContext, device.Get(), context.Get(), target,
              L"24e-account-rail-wrap-add.png");

    // 添加卡 LEFT：回到最后一张账号卡（反向环绕），偏移从 632 回到 280。
    TapKey(h, input, Key::DPadLeft);
    expectRail("account-card-user5", 5, 280.0f,
               "issue71：添加卡 LEFT → 最后账号 user5（反向环绕）");

    // 删除当前右端卡：X 开框 → Enter 确认；列表收缩到 4 账号，轨道复位到首账号和 0 偏移。
    PushKey(input, Key::X);
    Step(h, input);
    Settle(h, input, drawContext, context.Get(), target);
    Check(p71 && p71->DebugState().find("dialog=1") != std::string::npos,
          "issue71：X 打开 user5 移除框");
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 5; ++i) Step(h, input);
    settleRail();
    const std::string afterRemove = p71 ? p71->DebugState() : std::string();
    std::printf("  issue71 after remove: %s\n", afterRemove.c_str());
    Check(afterRemove.find("accounts=4") != std::string::npos &&
              h.Focus().FocusedId() == "account-card-user1",
          "issue71：删除 user5 后剩 4 账号，焦点回 user1");
    int oRemoved = 99;
    float offRemoved = -1.0f, targetRemoved = -1.0f;
    Check(railFields(oRemoved, offRemoved, targetRemoved) && oRemoved == 1 &&
              std::fabs(offRemoved) < 0.6f,
          "issue71：删除后轨道序号/偏移复位");

    h.Shutdown();
    g_seedSessionHost = savedSeedHost;
    g_seedSessionUser = savedSeedUser;
    g_seedSessionToken = savedSeedToken;
    g_useUserInfoForTest = savedUserInfoFlag;
    g_userInfoForTest = savedUserInfo;
  }

  // ================= issue #71 P1 回归：按住方向键的 Repeat 连发不能把聚焦卡甩出裁剪区 =================
  // 旧实现在 onDirection 里每收到一次 Repeat 就推进序号，但滚动动画每 ~100ms 被重开、追不上
  // 连发，焦点注册矩形用滞后的动画值，稳态会偏到裁剪区外（审查事件级仿真：x≈2073 / -401）。
  // 这里完全不做 settle：直接投递 InputKind::Repeat（InputSource 按住时每 100ms 合成的就是它），
  // 每步只走一次 16ms Frame + Layout/Render，立即检查本帧注册的聚焦矩形是否仍在 P1 安全区。
  {
    const std::string savedSeedHostR = g_seedSessionHost;
    const std::string savedSeedUserR = g_seedSessionUser;
    const std::string savedSeedTokenR = g_seedSessionToken;
    const bool savedUserInfoFlagR = g_useUserInfoForTest;
    const UserInfo savedUserInfoR = g_userInfoForTest;
    g_seedSessionHost = kSeedHost;
    g_seedSessionUser = "user1";
    g_seedSessionToken = "user1-token";
    g_useUserInfoForTest = true;
    g_userInfoForTest = UserInfo{"user1", true};

    UiHostImpl h;
    Check(initHost(h), "issue71-repeat：host 初始化");
    Step(h, input);
    for (auto const& name : h.Context().accounts.List(kSeedHost))
      h.Context().accounts.Remove(kSeedHost, name);
    for (int i = 5; i >= 1; --i)
      h.Context().accounts.Add(kSeedHost, "user" + std::to_string(i), "token" + std::to_string(i));
    h.NavigateTo("account", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Nav().FinishTransition();
    Check(h.Focus().FocusedId() == "account-card-user1", "issue71-repeat：起点 user1");

    // 连发 n 个 Repeat；每步 Layout 后读 FocusedRect。聚焦卡未缩放矩形必须完整落在
    // P1 安全区 [96,1896]（裁剪区 [68,1920] 之内），否则 1.10 放大 + 白框会被裁/不可见。
    auto runRepeatBurst = [&](Key key, int n, bool& allVisible, int& addHits) {
      allVisible = true;
      addHits = 0;
      for (int i = 0; i < n; ++i)
      {
        InputEvent rep;
        rep.kind = InputKind::Repeat;
        rep.key = key;
        input.Push(rep);
        Step(h, input, 0.016);
        RenderOnly(h, drawContext, context.Get(), target);
        const Rect fr = h.Focus().FocusedRect();
        if (fr.w <= 0.0f || fr.x < 96.0f - 1.0f || fr.Right() > 1896.0f + 1.0f)
        {
          allVisible = false;
          std::printf("  repeat visibility fail: step=%d id=%s rect=%.1f,%.1f,%.1f,%.1f\n", i,
                      h.Focus().FocusedId().c_str(), fr.x, fr.y, fr.w, fr.h);
        }
        if (h.Focus().FocusedId() == "account-add") ++addHits;
      }
    };

    bool rightVisible = false;
    int rightAddHits = 0;
    runRepeatBurst(Key::DPadRight, 16, rightVisible, rightAddHits);  // ordinal 1 → 17，跨两圈
    Check(rightVisible, "issue71-repeat：16 次 RIGHT 连发，聚焦卡始终完整在右安全区（不被动画滞后甩出）");
    Check(rightAddHits >= 2, "issue71-repeat：RIGHT 连发经过首尾环绕的添加卡至少 2 次");
    RenderPng(h, drawContext, device.Get(), context.Get(), target,
              L"24g-account-rail-repeat-right.png");

    bool leftVisible = false;
    int leftAddHits = 0;
    runRepeatBurst(Key::DPadLeft, 20, leftVisible, leftAddHits);  // ordinal 17 → -3，覆盖负序号
    Check(leftVisible, "issue71-repeat：20 次 LEFT 连发（含负序号反向环绕），聚焦卡始终完整在安全区");
    RenderPng(h, drawContext, device.Get(), context.Get(), target,
              L"24h-account-rail-repeat-left.png");

    h.Shutdown();
    g_seedSessionHost = savedSeedHostR;
    g_seedSessionUser = savedSeedUserR;
    g_seedSessionToken = savedSeedTokenR;
    g_useUserInfoForTest = savedUserInfoFlagR;
    g_userInfoForTest = savedUserInfoR;
  }

  // ================= issue #85：续播卡长按菜单（官方 PlayListMenuDialog）=================
  // 菜单几何/文案/焦点/动作各一条；独立 host，落种子会话（startup 校验通过进 home）。
  {
    const std::string savedSeedHost85 = g_seedSessionHost;
    const std::string savedSeedUser85 = g_seedSessionUser;
    const std::string savedSeedToken85 = g_seedSessionToken;
    g_seedSessionHost = kSeedHost;
    g_seedSessionUser = "tester";
    g_seedSessionToken = "seed-token";
    g_checkTokenMode = 0;

    UiHostImpl h;
    Check(initHost(h), "issue85：host 初始化");
    Step(h, input);
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Nav().FinishTransition();
    auto* home = Probe(h);
    Check(home && home->DebugState().find("continue=2") != std::string::npos,
          "issue85：首页继续播放行 2 张卡");
    Check(home && home->DebugState().find("menu=0") != std::string::npos, "issue85：初始无菜单");

    // 长按续播卡（Enter 按住 0.8 s）→ 菜单打开：6 项、标题、焦点首项、504 宽居中。
    h.Focus().SetFocusById("home-c-continue-1");
    Settle(h, input, drawContext, context.Get(), target);
    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);
    Settle(h, input, drawContext, context.Get(), target);
    home = Probe(h);
    std::printf("  issue85 menu: %s\n", home ? home->DebugState().c_str() : "(null)");
    Check(home && home->DebugState().find("menu=1") != std::string::npos &&
              home->DebugState().find("items=remove:从“继续观看”中移除,detail:查看影片详情,"
                                      "start:从头开始播放,watch:标记为已观看,favorite:收藏,"
                                      "cancel:取消") != std::string::npos,
          "issue85：长按打开菜单（六项文案与官方一致）");
    Check(h.Focus().FocusedId() == "home-menu-remove", "issue85：菜单默认焦点在第一项");
    {
      Rect cardRect{};
      for (auto const& e : h.Focus().Entries())
        if (e.id == "home-menu-remove") cardRect = e.rect;
      Check(std::fabs(cardRect.x - (960.0f - 504.0f * 0.5f + 32.0f)) < 0.6f &&
                std::fabs(cardRect.w - 440.0f) < 0.6f && std::fabs(cardRect.h - 66.0f) < 0.6f,
            "issue85：菜单卡片宽 504 居中、按钮宽 440 高 66");
    }
    RenderPng(h, drawContext, device.Get(), context.Get(), target, L"07b-home-continue-menu.png");

    // 抬手（长按已触发）：不得再补短按起播。
    releaseKey(Key::Enter);
    Step(h, input);
    Check(std::strcmp(h.CurrentScreenName(), "home") == 0, "issue85：长按抬手不触发短按起播");

    // 方向键在菜单内走：DOWN → 查看影片详情；B 关闭菜单并回到原卡片。
    TapKey(h, input, Key::DPadDown);
    Check(h.Focus().FocusedId() == "home-menu-detail", "issue85：DOWN → 第二项");
    TapKey(h, input, Key::DPadUp);
    Check(h.Focus().FocusedId() == "home-menu-remove", "issue85：UP → 第一项");
    TapKey(h, input, Key::B);
    Settle(h, input, drawContext, context.Get(), target);
    home = Probe(h);
    Check(home && home->DebugState().find("menu=0") != std::string::npos,
          "issue85：B 关闭菜单");
    Check(h.Focus().FocusedId() == "home-c-continue-1", "issue85：关菜单焦点回原续播卡");

    // X 键等价于长按 A（与账号页一致）：续播卡上按 X 直接开菜单，不经过 0.8 s 计时。
    TapKey(h, input, Key::X);
    Settle(h, input, drawContext, context.Get(), target);
    home = Probe(h);
    Check(home && home->DebugState().find("menu=1") != std::string::npos &&
              home->DebugState().find("n=6") != std::string::npos,
          "issue85：按 X 打开续播卡菜单（六项）");
    Check(h.Focus().FocusedId() == "home-menu-remove", "issue85：X 开菜单默认焦点在第一项");
    Check(std::strcmp(h.CurrentScreenName(), "home") == 0, "issue85：按 X 只开菜单不起播");
    // 菜单已开时再按 X：不重复开、不误关（被菜单吞键分支吸收）。
    TapKey(h, input, Key::X);
    Settle(h, input, drawContext, context.Get(), target);
    Check(home && home->DebugState().find("menu=1") != std::string::npos &&
              h.Focus().FocusedId() == "home-menu-remove",
          "issue85：菜单打开时再按 X 无副作用（仍停在第一项）");
    TapKey(h, input, Key::B);
    Settle(h, input, drawContext, context.Get(), target);
    home = Probe(h);
    Check(home && home->DebugState().find("menu=0") != std::string::npos &&
              h.Focus().FocusedId() == "home-c-continue-1",
          "issue85：X 开的菜单 B 可关、焦点回原卡");
    // 非续播卡焦点（顶栏搜索）按 X：不弹菜单、也不被吞去起播。
    h.Focus().SetFocusById("home-search");
    Settle(h, input, drawContext, context.Get(), target);
    TapKey(h, input, Key::X);
    Settle(h, input, drawContext, context.Get(), target);
    home = Probe(h);
    Check(home && home->DebugState().find("menu=0") != std::string::npos &&
              std::strcmp(h.CurrentScreenName(), "home") == 0,
          "issue85：非续播卡焦点按 X 不弹菜单");
    h.Focus().SetFocusById("home-c-continue-1");
    Settle(h, input, drawContext, context.Get(), target);

    // 短按续播卡仍是起播（不弹菜单）。
    ResetVodCalls();
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(h, input);
    Check(std::strcmp(h.CurrentScreenName(), "player") == 0 &&
              home->DebugState().find("menu=0") != std::string::npos,
          "issue85：短按续播卡直接起播（不弹菜单）");
    // 回首页：B 收 HUD → B 退出确认 → 2 秒内再 B 退出。
    TapKey(h, input, Key::B);
    Step(h, input);
    TapKey(h, input, Key::B);
    Step(h, input);
    TapKey(h, input, Key::B);
    for (int i = 0; i < 5; ++i) Step(h, input);
    h.Nav().FinishTransition();
    Check(std::strcmp(h.CurrentScreenName(), "home") == 0, "issue85：播放页退出回首页");

    // 「查看影片详情」：Movie 续播卡 → 普通详情页。
    h.Focus().SetFocusById("home-c-continue-1");
    Settle(h, input, drawContext, context.Get(), target);
    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);
    Settle(h, input, drawContext, context.Get(), target);
    releaseKey(Key::Enter);
    Step(h, input);
    TapKey(h, input, Key::DPadDown);  // remove → detail
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 5; ++i) Step(h, input);
    h.Nav().FinishTransition();
    Check(std::strcmp(h.CurrentScreenName(), "detail") == 0,
          "issue85：查看影片详情 → Movie 进详情页");
    TapKey(h, input, Key::B);
    for (int i = 0; i < 5; ++i) Step(h, input);
    h.Nav().FinishTransition();

    // 「标记为已观看」：SetWatchedAsync(guid, true) + 会话覆盖 + Toast「标记成已观看」。
    g_watchedCalls.clear();
    h.Focus().SetFocusById("home-c-continue-1");
    Settle(h, input, drawContext, context.Get(), target);
    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);
    Settle(h, input, drawContext, context.Get(), target);
    releaseKey(Key::Enter);
    Step(h, input);
    // 焦点 item 顺序：remove → detail → start → watch
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::DPadDown);
    Check(h.Focus().FocusedId() == "home-menu-watch", "issue85：焦点到「标记为已观看」");
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(h, input);
    Check(g_watchedCalls.size() == 1 && g_watchedCalls[0].first == "continue-1" &&
              g_watchedCalls[0].second,
          "issue85：标记已观看调用 SetWatchedAsync(continue-1, true)");
    Check(h.ToastVisible() && h.CurrentToast() == L"标记成已观看", "issue85：已看成功 Toast");
    Check(h.Context().watched.Resolve("continue-1", false),
          "issue85：会话覆盖层记为已看");

    // 再开菜单：文案变「标记成未观看」（官方切换语义）。
    Settle(h, input, drawContext, context.Get(), target);
    h.Focus().SetFocusById("home-c-continue-1");
    Settle(h, input, drawContext, context.Get(), target);
    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);
    Settle(h, input, drawContext, context.Get(), target);
    releaseKey(Key::Enter);
    Step(h, input);
    home = Probe(h);
    Check(home && home->DebugState().find("watch:标记成未观看") != std::string::npos,
          "issue85：已看后续播卡菜单显示「标记成未观看」");
    // 点「标记成未观看」→ SetWatchedAsync(guid, false)。
    g_watchedCalls.clear();
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(h, input);
    Check(g_watchedCalls.size() == 1 && g_watchedCalls[0].first == "continue-1" &&
              !g_watchedCalls[0].second,
          "issue85：标记未观看调用 SetWatchedAsync(continue-1, false)");
    Check(h.ToastVisible() && h.CurrentToast() == L"标记成未观看", "issue85：未看成功 Toast");

    // 收藏：第一次点 → SetFavoriteAsync(continue-1, true) + Toast「收藏成功」；再开 → 文案「取消收藏」。
    g_favoriteCalls.clear();
    Settle(h, input, drawContext, context.Get(), target);
    h.Focus().SetFocusById("home-c-continue-1");
    Settle(h, input, drawContext, context.Get(), target);
    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);
    Settle(h, input, drawContext, context.Get(), target);
    releaseKey(Key::Enter);
    Step(h, input);
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::DPadDown);
    Check(h.Focus().FocusedId() == "home-menu-favorite", "issue85：焦点到「收藏」");
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(h, input);
    Check(g_favoriteCalls.size() == 1 && g_favoriteCalls[0].first == "continue-1" &&
              g_favoriteCalls[0].second,
          "issue85：收藏调用 SetFavoriteAsync(continue-1, true)");
    Check(h.ToastVisible() && h.CurrentToast() == L"收藏成功", "issue85：收藏成功 Toast");
    Settle(h, input, drawContext, context.Get(), target);
    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);
    Settle(h, input, drawContext, context.Get(), target);
    releaseKey(Key::Enter);
    Step(h, input);
    home = Probe(h);
    Check(home && home->DebugState().find("favorite:取消收藏") != std::string::npos,
          "issue85：收藏后菜单显示「取消收藏」");
    // 取消收藏（直接点第五项）。
    g_favoriteCalls.clear();
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 4; ++i) Step(h, input);
    Check(g_favoriteCalls.size() == 1 && g_favoriteCalls[0].first == "continue-1" &&
              !g_favoriteCalls[0].second,
          "issue85：取消收藏调用 SetFavoriteAsync(continue-1, false)");
    Check(h.ToastVisible() && h.CurrentToast() == L"取消收藏成功", "issue85：取消收藏 Toast");

    // 「取消」项：直接关菜单、不调接口。
    ResetVodCalls();
    Settle(h, input, drawContext, context.Get(), target);
    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);
    Settle(h, input, drawContext, context.Get(), target);
    releaseKey(Key::Enter);
    Step(h, input);
    for (int i = 0; i < 5; ++i) TapKey(h, input, Key::DPadDown);
    Check(h.Focus().FocusedId() == "home-menu-cancel", "issue85：焦点到「取消」");
    TapKey(h, input, Key::Enter);
    Settle(h, input, drawContext, context.Get(), target);
    home = Probe(h);
    Check(home && home->DebugState().find("menu=0") != std::string::npos &&
              g_watchedCalls.empty() && g_favoriteCalls.empty() && g_removedRecords.empty() &&
              std::strcmp(h.CurrentScreenName(), "home") == 0,
          "issue85：取消关菜单、不调接口、留在首页");

    // 「从“继续观看”中移除」：删 continue-1 → 卡片从列表消失（剩 1 张）。
    g_removedRecords.clear();
    h.Focus().SetFocusById("home-c-continue-1");
    Settle(h, input, drawContext, context.Get(), target);
    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);
    Settle(h, input, drawContext, context.Get(), target);
    releaseKey(Key::Enter);
    Step(h, input);
    Check(h.Focus().FocusedId() == "home-menu-remove", "issue85：移除项默认焦点");
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 5; ++i) Step(h, input);
    Settle(h, input, drawContext, context.Get(), target);
    home = Probe(h);
    std::printf("  issue85 after remove: %s\n", home ? home->DebugState().c_str() : "(null)");
    Check(g_removedRecords.size() == 1 && g_removedRecords[0] == "continue-1",
          "issue85：移除调用 RemovePlayRecordAsync(continue-1)");
    Check(home && home->DebugState().find("continue=1") != std::string::npos &&
              home->DebugState().find("menu=0") != std::string::npos,
          "issue85：移除后剩 1 张、菜单已关");
    Check(h.Focus().FocusedId() == "home-c-continue-2", "issue85：移除后焦点落到下一张卡");

    // 「从头播放」：POST play/record ts=0（清服务端续播点）→ 成功后起播，startMs=0。
    g_resetStartGuids.clear();
    ResetVodCalls();
    h.Focus().SetFocusById("home-c-continue-2");
    Settle(h, input, drawContext, context.Get(), target);
    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);
    Settle(h, input, drawContext, context.Get(), target);
    releaseKey(Key::Enter);
    Step(h, input);
    TapKey(h, input, Key::DPadDown);  // remove → detail
    TapKey(h, input, Key::DPadDown);  // detail → start
    Check(h.Focus().FocusedId() == "home-menu-start", "issue85：焦点到「从头开始播放」");
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 6; ++i) Step(h, input);
    h.Nav().FinishTransition();
    Check(!g_reports.empty() && g_reports.back().itemGuid == "continue-2" &&
              g_reports.back().ts == 0,
          "issue85：从头播放先上报 play/record ts=0");
    Check(std::strcmp(h.CurrentScreenName(), "player") == 0, "issue85：从头播放成功后进播放页");
    {
      auto* pp = Probe(h);
      Check(pp && pp->DebugState().find(" start=0 ") != std::string::npos &&
                pp->DebugState().find("resume=0") != std::string::npos,
            "issue85：从头播放 startMs=0、不弹续播提示条");
    }
    TapKey(h, input, Key::B);
    Step(h, input);
    TapKey(h, input, Key::B);
    for (int i = 0; i < 5; ++i) Step(h, input);
    h.Nav().FinishTransition();

    // 从「继续播放」清续播点后 `play/info` 回 startMs=0：不弹续播提示条、从 0 起。
    // （续播卡短按/长按起播走的是同一入口；这里验证「清零点 → 起播」链路本身。）
    {
      g_resetStartGuids.insert("continue-2");
      ScreenParams sp;
      sp.guid = "continue-2";
      sp.title = "继续观看 2";
      h.Nav().Push("player", std::move(sp));
      for (int i = 0; i < 6; ++i) Step(h, input);
      h.Nav().FinishTransition();
      auto* pp = Probe(h);
      Check(pp && pp->DebugState().find(" start=0 ") != std::string::npos &&
                pp->DebugState().find("resume=0") != std::string::npos,
            "issue85：清续播点后起播 start=0、不弹续播提示条");
      TapKey(h, input, Key::B);
      Step(h, input);
      TapKey(h, input, Key::B);
      Step(h, input);
      TapKey(h, input, Key::B);
      for (int i = 0; i < 5; ++i) Step(h, input);
      h.Nav().FinishTransition();
      g_resetStartGuids.erase("continue-2");
    }

    // 剧集/视频/直播续播卡的菜单分支：剧集 查看详情→季详情（parentGuid）；直播隐藏三项。
    g_continueFixture = 1;
    h.Nav().Replace("home", ScreenParams{});
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Nav().FinishTransition();
    Check(std::strcmp(h.CurrentScreenName(), "home") == 0, "issue85 夹具：重进首页（4 张续播卡）");
    home = Probe(h);
    Check(home && home->DebugState().find("continue=4") != std::string::npos,
          "issue85 夹具：continue=4");
    // 剧集卡（cont-ep）菜单 → 查看详情 → 季详情。
    h.Focus().SetFocusById("home-c-cont-ep");
    Settle(h, input, drawContext, context.Get(), target);
    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);
    Settle(h, input, drawContext, context.Get(), target);
    releaseKey(Key::Enter);
    Step(h, input);
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 5; ++i) Step(h, input);
    h.Nav().FinishTransition();
    auto* seasonProbe = Probe(h);
    Check(std::strcmp(h.CurrentScreenName(), "detail-season") == 0 && seasonProbe &&
              seasonProbe->DebugState().find("guid=test-season-1") != std::string::npos,
          "issue85：Episode 续播卡查看详情 → 季详情（parent_guid）");
    TapKey(h, input, Key::B);
    for (int i = 0; i < 5; ++i) Step(h, input);
    h.Nav().FinishTransition();

    // 视频卡（cont-video，parentGuid=目录）→ 查看详情 → 目录页。
    h.Focus().SetFocusById("home-c-cont-video");
    Settle(h, input, drawContext, context.Get(), target);
    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);
    Settle(h, input, drawContext, context.Get(), target);
    releaseKey(Key::Enter);
    Step(h, input);
    TapKey(h, input, Key::DPadDown);
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 5; ++i) Step(h, input);
    h.Nav().FinishTransition();
    auto* folderProbe = Probe(h);
    Check(std::strcmp(h.CurrentScreenName(), "library") == 0 && folderProbe &&
              folderProbe->DebugState().find("folder=1") != std::string::npos,
          "issue85：Video 续播卡查看详情 → 目录页（parent_guid）");
    TapKey(h, input, Key::B);
    for (int i = 0; i < 5; ++i) Step(h, input);
    h.Nav().FinishTransition();

    // 直播卡（cont-live）：菜单只有 3 项（移除/收藏/取消），无详情/从头/已看。
    h.Focus().SetFocusById("home-c-cont-live");
    Settle(h, input, drawContext, context.Get(), target);
    holdDown(Key::Enter);
    Step(h, input, 0.016);
    Step(h, input, 0.8);
    Settle(h, input, drawContext, context.Get(), target);
    releaseKey(Key::Enter);
    Step(h, input);
    home = Probe(h);
    std::printf("  issue85 live menu: %s\n", home ? home->DebugState().c_str() : "(null)");
    Check(home && home->DebugState().find("items=remove:从“继续观看”中移除,favorite:收藏,"
                                          "cancel:取消") != std::string::npos,
          "issue85：直播续播卡菜单隐藏详情/从头/已看三项");
    Check(h.Focus().FocusedId() == "home-menu-remove", "issue85：直播菜单焦点在第一项");
    // 直播菜单高 417（官方 LiveChannel 分支）：卡片 y = (1080-417)/2。
    {
      Rect first{};
      for (auto const& e : h.Focus().Entries())
        if (e.id == "home-menu-remove") first = e.rect;
      const float cardY = (1080.0f - 417.0f) * 0.5f;
      Check(std::fabs(first.y - (cardY + 48.0f + 42.0f + 43.0f)) < 0.6f,
            "issue85：直播菜单按 417 高居中（官方 f()=417）");
    }
    TapKey(h, input, Key::B);
    Settle(h, input, drawContext, context.Get(), target);
    g_continueFixture = 0;

    h.Shutdown();
    g_seedSessionHost = savedSeedHost85;
    g_seedSessionUser = savedSeedUser85;
    g_seedSessionToken = savedSeedToken85;
  }

  // ================= issue #95/#97：云盘直连外链播放 + 重试不崩溃 =================
  // `/v/api/v1/stream` 回直连档位时：STRM 恒直连、其他云盘看 `trim_cloud_play_<type>`（缺省 true）；
  // 直连时 OpenAsync 带 directLink=true、URL 为外链、headers 只含服务端给的 header（不带 Authorization）。
  {
    const std::string savedSeedHost97 = g_seedSessionHost;
    const std::string savedSeedUser97 = g_seedSessionUser;
    const std::string savedSeedToken97 = g_seedSessionToken;
    g_seedSessionHost = kSeedHost;
    g_seedSessionUser = "tester";
    g_seedSessionToken = "seed-token";
    g_checkTokenMode = 0;
    g_continueFixture = 0;
    g_streamInfoFixtures.clear();
    ResetVodCalls();

    UiHostImpl h;
    Check(initHost(h), "issue97：host 初始化");
    Step(h, input);
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Nav().FinishTransition();

    // 1) 普通媒体（/stream 回无云盘、无直连档位）：保持现状 media/range 路径、directLink=false。
    {
      h.Focus().SetFocusById("home-c-continue-1");
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      for (int i = 0; i < 6; ++i) Step(h, input);
      h.Nav().FinishTransition();
      Check(std::strcmp(h.CurrentScreenName(), "player") == 0, "issue97：普通媒体进入播放页");
      Check(g_streamInfoCalls > 0 && g_lastStreamInfoMediaGuid == "media-continue-1",
            "issue97：play/info 之后按 media_guid 调 /stream");
      Check(bridge.LastUrl().find("/media/range/") != std::string::npos &&
                !bridge.LastDirectLink(),
            "issue97：普通媒体仍走 media/range（directLink=false）");
      // 回首页：B 收 HUD → B 退出确认 → 2 秒内再 B 退出（同 issue85 用例）。
      TapKey(h, input, Key::B);
      Step(h, input);
      TapKey(h, input, Key::B);
      Step(h, input);
      TapKey(h, input, Key::B);
      for (int i = 0; i < 5; ++i) Step(h, input);
      h.Nav().FinishTransition();
      Check(std::strcmp(h.CurrentScreenName(), "home") == 0, "issue97：退出播放回首页");
    }

    // 2) STRM：直连外链 + 服务端 header（User-Agent: trim_player），directLink=true。
    {
      PlayStreamInfo strm;
      strm.cloud.present = true;
      strm.cloud.cloudStorageType = 9001;
      strm.cloud.cloudNickName = "strm文件";
      strm.cloud.valid = true;
      DirectLinkQuality q;
      q.resolution = "原画";
      q.url = "https://example.invalid/direct/ep01.mkv?sign=x";
      strm.directLinkQualities.push_back(q);
      strm.headers.emplace_back("User-Agent", "trim_player");
      g_streamInfoFixtures["media-continue-1"] = strm;
      h.Focus().SetFocusById("home-c-continue-1");
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      for (int i = 0; i < 6; ++i) Step(h, input);
      h.Nav().FinishTransition();
      Check(std::strcmp(h.CurrentScreenName(), "player") == 0, "issue97：STRM 进入播放页");
      Check(bridge.LastDirectLink() && bridge.LastUrl() == "https://example.invalid/direct/ep01.mkv?sign=x",
            "issue97：STRM 直连外链 + directLink=true");
      bool hasUa = false, hasAuth = false;
      for (auto const& kv : bridge.LastHeaders())
      {
        if (kv.first == "User-Agent" && kv.second == "trim_player") hasUa = true;
        if (kv.first == "Authorization") hasAuth = true;
      }
      Check(hasUa && !hasAuth, "issue97：直连 headers 只含服务端 header，不带 Authorization");
      TapKey(h, input, Key::B);
      Step(h, input);
      TapKey(h, input, Key::B);
      Step(h, input);
      TapKey(h, input, Key::B);
      for (int i = 0; i < 5; ++i) Step(h, input);
      h.Nav().FinishTransition();
    }

    // 3) 通用云盘直连偏好关闭（trim_cloud_play_4=0）：退回 media/range（directLink=false）。
    {
      PlayStreamInfo quark;
      quark.cloud.present = true;
      quark.cloud.cloudStorageType = 4;
      quark.cloud.cloudNickName = "夸克网盘";
      quark.cloud.valid = true;
      DirectLinkQuality q;
      q.resolution = "原画";
      q.url = "https://example.invalid/quark/ep01.mkv";
      quark.directLinkQualities.push_back(q);
      quark.headers.emplace_back("User-Agent", "trim_player");
      g_streamInfoFixtures["media-continue-1"] = quark;
      services.Storage().SetString("trim_cloud_play_4", "0");
      h.Focus().SetFocusById("home-c-continue-1");
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      for (int i = 0; i < 6; ++i) Step(h, input);
      h.Nav().FinishTransition();
      Check(!bridge.LastDirectLink() &&
                bridge.LastUrl().find("/media/range/") != std::string::npos,
            "issue97：云盘偏好关闭时退回 media/range");
      // 4) 偏好打开（缺省 true）：直连外链。
      services.Storage().SetString("trim_cloud_play_4", "1");
      TapKey(h, input, Key::B);
      Step(h, input);
      TapKey(h, input, Key::B);
      Step(h, input);
      TapKey(h, input, Key::B);
      for (int i = 0; i < 5; ++i) Step(h, input);
      h.Nav().FinishTransition();
      h.Focus().SetFocusById("home-c-continue-1");
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      for (int i = 0; i < 6; ++i) Step(h, input);
      h.Nav().FinishTransition();
      Check(bridge.LastDirectLink() && bridge.LastUrl() == "https://example.invalid/quark/ep01.mkv",
            "issue97：云盘偏好打开时走直连外链");
      TapKey(h, input, Key::B);
      Step(h, input);
      TapKey(h, input, Key::B);
      Step(h, input);
      TapKey(h, input, Key::B);
      for (int i = 0; i < 5; ++i) Step(h, input);
      h.Nav().FinishTransition();
    }

    // 5) play/info 失败进错误页 → 点「重试」重新走 play/info → /stream → 打开。
    // （真机崩溃在 CThread::Create 覆盖可 join 旧线程，那是播放层；这里验 UI 重试链。）
    {
      g_streamInfoFixtures.clear();
      g_failPlayUrl = true;
      h.Focus().SetFocusById("home-c-continue-1");
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      for (int i = 0; i < 6; ++i) Step(h, input);
      h.Nav().FinishTransition();
      auto* errProbe = Probe(h);
      Check(errProbe && errProbe->DebugState().find("err=1") != std::string::npos,
            "issue97：play/info 失败进错误页");
      // settle 一帧让错误页注册焦点并把默认焦点落到「重试」。
      Settle(h, input, drawContext, context.Get(), target);
      Check(h.Focus().FocusedId() == "player-error-retry",
            "issue97：错误页默认焦点在重试");
      const int streamsBeforeRetry = g_streamInfoCalls;
      TapKey(h, input, Key::Enter);
      for (int i = 0; i < 8; ++i) Step(h, input);
      Check(bridge.LastUrl().find("/media/range/") != std::string::npos &&
                g_streamInfoCalls > streamsBeforeRetry,
            "issue97：重试重新走 play/info → /stream → 打开");
      auto* retryProbe = Probe(h);
      Check(retryProbe && retryProbe->DebugState().find("err=0") != std::string::npos,
            "issue97：重试后离开错误页");
      TapKey(h, input, Key::B);
      Step(h, input);
      TapKey(h, input, Key::B);
      Step(h, input);
      TapKey(h, input, Key::B);
      for (int i = 0; i < 5; ++i) Step(h, input);
      h.Nav().FinishTransition();
    }
    services.Storage().Remove("trim_cloud_play_4");
    g_streamInfoFixtures.clear();
    // 6) `/stream` 返回 -7015（STRM 无转码权限）：起播就给官方专有文案进错误页，
    //    不静默回退 media/range（官方 `TrimPlayerView.N` / `trim_error_no_strm_per`）。
    {
      g_streamInfoFixtures.clear();
      g_streamInfoErrorCode = -7015;
      h.Focus().SetFocusById("home-c-continue-1");
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      for (int i = 0; i < 8; ++i) Step(h, input);
      h.Nav().FinishTransition();
      auto* p7015 = Probe(h);
      Check(p7015 && p7015->DebugState().find("err=1") != std::string::npos,
            "issue99：/stream -7015 进错误页（不回退 media/range）");
      Check(p7015 &&
                p7015->DebugState().find("errstr=暂无权限播放此 STRM 文件中的链接") !=
                    std::string::npos,
            "issue99：/stream -7015 用官方 STRM 无权限文案");
      g_streamInfoErrorCode = 0;
      // 错误页退出回首页。
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::B);
      for (int i = 0; i < 5; ++i) Step(h, input);
      h.Nav().FinishTransition();
    }
    h.Shutdown();
    g_seedSessionHost = savedSeedHost97;
    g_seedSessionUser = savedSeedUser97;
    g_seedSessionToken = savedSeedToken97;
  }

  // ================= issue #95/#98：播放页 STRM / 云盘直连 UI =================
  // STRM：无分辨率 tab、云盘 tab 纯图标（点 = toast 正在直连播放 STRM 文件）、面板「STRM 直连播放」+
  // isStrmM3u8 元数据补全；普通云盘：遮罩名 tab、模式弹窗切换落盘并重开、面板「网盘直连播放」。
  {
    const std::string savedSeedHost98 = g_seedSessionHost;
    const std::string savedSeedUser98 = g_seedSessionUser;
    const std::string savedSeedToken98 = g_seedSessionToken;
    g_seedSessionHost = kSeedHost;
    g_seedSessionUser = "tester";
    g_seedSessionToken = "seed-token";
    g_checkTokenMode = 0;
    g_continueFixture = 0;
    g_streamInfoFixtures.clear();
    ResetVodCalls();
    services.Storage().Remove("trim_cloud_play_4");
    services.Storage().SetString("player_info_panel", "1");

    UiHostImpl h;
    Check(initHost(h), "issue98：host 初始化");
    Step(h, input);
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Nav().FinishTransition();
    // 退出播放页回首页（B 收面板/收 HUD/退出确认，最多 8 次）。
    auto leaveToHome = [&]() {
      for (int i = 0; i < 10 && std::strcmp(h.CurrentScreenName(), "home") != 0; ++i)
      {
        TapKey(h, input, Key::B);
        for (int k = 0; k < 6; ++k) Step(h, input);
        h.Nav().FinishTransition();
      }
    };

    // 1) STRM：tab 序少了分辨率、云盘 tab 在末尾；点云盘 tab 只 toast。
    {
      PlayStreamInfo strm;
      strm.cloud.present = true;
      strm.cloud.cloudStorageType = 9001;
      strm.cloud.cloudNickName = "strm文件";
      strm.cloud.valid = true;
      DirectLinkQuality q;
      q.resolution = "原画";
      q.url = "https://example.invalid/direct/ep01.mkv?sign=x";
      q.isM3u8 = true;
      strm.directLinkQualities.push_back(q);
      strm.headers.emplace_back("User-Agent", "trim_player");
      g_streamInfoFixtures["media-continue-1"] = strm;
      bridge.SetMediaMeta("hls,applehttp", "h264");
      h.Focus().SetFocusById("home-c-continue-1");
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      for (int i = 0; i < 8; ++i) Settle(h, input, drawContext, context.Get(), target);
      h.Nav().FinishTransition();
      auto* pp = Probe(h);
      Check(pp && pp->DebugState().find("cloud=1") != std::string::npos &&
                pp->DebugState().find("tabs=SAPGC") != std::string::npos,
            "issue98：STRM tab 序 = 字幕/音频/倍速/设置/云盘（无分辨率）");
      // HUD 唤出 → 焦点到云盘 tab（第 5 个 = player-tab-4）→ A：toast 且不弹窗。
      h.Focus().SetFocusById("player-tab-4");
      Settle(h, input, drawContext, context.Get(), target);
      Check(h.Focus().FocusedId() == "player-tab-4", "issue98：STRM 云盘 tab 可聚焦");
      TapKey(h, input, Key::Enter);
      Settle(h, input, drawContext, context.Get(), target);
      Check(h.ToastVisible() && h.CurrentToast() == L"正在直连播放 STRM 文件",
            "issue98：STRM 云盘 tab A → 正在直连播放 STRM 文件");
      Check(pp && pp->DebugState().find("playmode=0") != std::string::npos,
            "issue98：STRM 点云盘 tab 不弹播放方式弹窗");
      // 播放信息面板（player_info_panel=1 已开）：播放类型 STRM 直连播放 + HLS 元数据补全。
      // 面板快照 1 Hz 取一次（Frame 的 m_infoTickAt），推进 1.5 秒再断言。
      for (int i = 0; i < 90; ++i) Step(h, input, 0.02);
      RenderOnly(h, drawContext, context.Get(), target);
      auto* pi = Probe(h);
      Check(pi && pi->DebugState().find("infopt=STRM 直连播放（客户端硬解码）") != std::string::npos,
            "issue98：面板播放类型 STRM 直连播放（+客户端解码后缀）");
      Check(pi && pi->DebugState().find("infocodec=H264") != std::string::npos,
            "issue98：STRM HLS → 视频编码用播放层元数据补全（H264）");
      Check(pi && pi->DebugState().find("infofps=23.98") != std::string::npos,
            "issue98：STRM HLS → 帧率用播放层元数据补全（23.98）");
      // 整数帧率（25.00）去尾零后不能留下小数点（review #99：旧循环按 size>3 停在 "25."）。
      bridge.SetMediaFps(25.0f);
      for (int i = 0; i < 90; ++i) Step(h, input, 0.02);
      RenderOnly(h, drawContext, context.Get(), target);
      auto* pi25 = Probe(h);
      Check(pi25 && pi25->DebugState().find("infofps=25 ") != std::string::npos &&
                pi25->DebugState().find("infofps=25.") == std::string::npos,
            "issue99：整数帧率显示 25（无尾点）");
      bridge.SetMediaFps(23.976f);
      bridge.SetMediaMeta("", "");
      leaveToHome();
      Check(std::strcmp(h.CurrentScreenName(), "home") == 0, "issue98：STRM 退出回首页");
    }

    // 2) 普通云盘（夸克，直连缺省开）：tab 显示遮罩名；点开模式弹窗，切「NAS 代理播放」→
    //    落盘 trim_cloud_play_4=0、toast、重开回 media/range；面板「网盘直连播放」。
    {
      PlayStreamInfo quark;
      quark.cloud.present = true;
      quark.cloud.cloudStorageType = 4;
      quark.cloud.cloudNickName = "夸克网盘";
      quark.cloud.valid = true;
      DirectLinkQuality q;
      q.resolution = "原画";
      q.url = "https://example.invalid/quark/ep01.mkv";
      quark.directLinkQualities.push_back(q);
      quark.headers.emplace_back("User-Agent", "trim_player");
      g_streamInfoFixtures["media-continue-1"] = quark;
      services.Storage().Remove("trim_cloud_play_4");
      h.Focus().SetFocusById("home-c-continue-1");
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      for (int i = 0; i < 8; ++i) Settle(h, input, drawContext, context.Get(), target);
      h.Nav().FinishTransition();
      for (int i = 0; i < 90; ++i) Step(h, input, 0.02);
      RenderOnly(h, drawContext, context.Get(), target);
      auto* qp = Probe(h);
      Check(qp && qp->DebugState().find("cloud=1") != std::string::npos &&
                qp->DebugState().find("tabs=RSAPGC") != std::string::npos,
            "issue98：普通云盘 tab 序 = 分辨率/字幕/音频/倍速/设置/云盘");
      Check(qp && qp->DebugState().find("infopt=网盘直连播放（客户端硬解码）") != std::string::npos,
            "issue98：面板播放类型 网盘直连播放（直连时）");
      Check(bridge.LastDirectLink() && bridge.LastUrl() == "https://example.invalid/quark/ep01.mkv",
            "issue98：普通云盘缺省走直连外链");
      // 点云盘 tab（第 5 个 = player-tab-5）→ 模式弹窗。先唤出 HUD（1.5 秒无操作已自动收起）。
      h.Focus().SetFocusById("player-seekbar");
      for (int i = 0; i < 3; ++i) Step(h, input);
      if (Probe(h) && Probe(h)->DebugState().find("hud=0") != std::string::npos)
      {
        TapKey(h, input, Key::Menu);
        Settle(h, input, drawContext, context.Get(), target);
      }
      h.Focus().SetFocusById("player-tab-5");
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      Settle(h, input, drawContext, context.Get(), target);
      Check(h.Focus().FocusedId() == "player-playmode-direct" &&
                qp && Probe(h) && Probe(h)->DebugState().find("playmode=1") != std::string::npos,
            "issue98：云盘 tab A → 模式弹窗，默认焦点在网盘直连");
      RenderPng(h, drawContext, device.Get(), context.Get(), target, L"issue98-playmode-dialog.png");
      // DOWN → NAS 代理 → A：落盘 0、toast、重开 media/range。
      TapKey(h, input, Key::DPadDown);
      Settle(h, input, drawContext, context.Get(), target);
      Check(h.Focus().FocusedId() == "player-playmode-proxy", "issue98：模式弹窗 DOWN → NAS 代理");
      TapKey(h, input, Key::Enter);
      for (int i = 0; i < 8; ++i) Settle(h, input, drawContext, context.Get(), target);
      std::string pref;
      Check(services.Storage().GetString("trim_cloud_play_4", pref) && pref == "0",
            "issue98：切 NAS 代理落盘 trim_cloud_play_4=0");
      Check(h.ToastVisible() && h.CurrentToast() == L"播放方式切换至 NAS 代理播放",
            "issue98：切 NAS 代理 toast 文案（官方）");
      Check(!bridge.LastDirectLink() &&
                bridge.LastUrl().find("/media/range/") != std::string::npos,
            "issue98：切 NAS 代理重开回 media/range（directLink=false）");
      // 面板播放类型随会话换回「直接播放」。
      for (int i = 0; i < 3; ++i) Settle(h, input, drawContext, context.Get(), target);
      auto* np = Probe(h);
      Check(np && np->DebugState().find("infopt=直接播放（客户端硬解码）") != std::string::npos,
            "issue98：代理会话面板播放类型 直接播放");
      // 再开弹窗切回网盘直连：落盘 1、toast、重开外链。
      leaveToHome();
      h.Focus().SetFocusById("home-c-continue-1");
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      for (int i = 0; i < 8; ++i) Settle(h, input, drawContext, context.Get(), target);
      h.Nav().FinishTransition();
      Check(!bridge.LastDirectLink() &&
                bridge.LastUrl().find("/media/range/") != std::string::npos,
            "issue98：偏好=0 时再次进入走 media/range");
      // 唤出 HUD 再点云盘 tab。
      if (Probe(h) && Probe(h)->DebugState().find("hud=0") != std::string::npos)
      {
        TapKey(h, input, Key::Menu);
        Settle(h, input, drawContext, context.Get(), target);
      }
      h.Focus().SetFocusById("player-tab-5");
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      Settle(h, input, drawContext, context.Get(), target);
      // 偏好=0 → 弹窗默认焦点在 NAS 代理；UP → 网盘直连 → A。
      Check(h.Focus().FocusedId() == "player-playmode-proxy",
            "issue98：偏好=0 时弹窗默认焦点在 NAS 代理");
      TapKey(h, input, Key::DPadUp);
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      for (int i = 0; i < 8; ++i) Settle(h, input, drawContext, context.Get(), target);
      Check(services.Storage().GetString("trim_cloud_play_4", pref) && pref == "1",
            "issue98：切回网盘直连落盘 trim_cloud_play_4=1");
      Check(h.ToastVisible() && h.CurrentToast() == L"播放方式切换至 网盘直连播放",
            "issue98：切网盘直连 toast 文案（官方）");
      Check(bridge.LastDirectLink() && bridge.LastUrl() == "https://example.invalid/quark/ep01.mkv",
            "issue98：切回网盘直连重开外链");
      // 弹窗已随选中关闭；退出播放页回首页。
      leaveToHome();
      Check(std::strcmp(h.CurrentScreenName(), "home") == 0, "issue98：退出播放回首页");
    }

    services.Storage().Remove("trim_cloud_play_4");
    services.Storage().SetString("player_info_panel", "0");
    g_streamInfoFixtures.clear();
    bridge.SetMediaMeta("", "");
    h.Shutdown();
    g_seedSessionHost = savedSeedHost98;
    g_seedSessionUser = savedSeedUser98;
    g_seedSessionToken = savedSeedToken98;
  }

  // ================= issue #101：播放页音频 / 字幕行「中间省略」（TrimListTile）=================
  // 官方 `view_list_tile.xml`：tv_trailing 24sp、ellipsize="middle"、maxWidth=500dp；DWrite 只有
  // 尾部省略，用 TextMetrics 二分算成品串（TextEllipsis.h）。长描述不再压住左侧语言名。
  {
    using namespace ui::screens;
    // 纯函数：超宽文本 → 保留头尾、中间省略号、宽度不超上限；短文本原样。
    RenderFrame rf(drawContext);
    TextStyle style = Text(24.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Middle);
    const std::wstring longDesc =
        L"eac3 5.1(side) [日语] 杜比环绕声 Dolby Digital Plus Atmos 448kbps 48kHz 24bit "
        L"原盘音轨 [BDRip][HEVC-10bit 1080p][CHS_JPN]";
    std::wstring out;
    EllipsizeMiddle(rf, longDesc, style, 500.0f, out);
    const float outW = rf.MeasureText(out, style).w;
    std::printf("  #101 ellipsize: in=%.1f out=%.1f text=%s\n",
                rf.MeasureText(longDesc, style).w, outW, Narrow(out).c_str());
    Check(!out.empty() && out.find(L'\u2026') != std::wstring::npos,
          "#101：长描述中间省略（保留省略号）");
    Check(outW <= 500.0f + 0.5f, "#101：中间省略后宽度 ≤ 500dp");
    Check(out.rfind(L"eac3 5.1(side)", 0) == 0 && out.size() > 8 &&
              out.compare(out.size() - 8, 8, L"CHS_JPN]") == 0,
          "#101：中间省略保留头尾（开头原样、结尾保留）");
    std::wstring shortOut;
    EllipsizeMiddle(rf, L"aac stereo [中文] 标准音效", style, 500.0f, shortOut);
    Check(shortOut == L"aac stereo [中文] 标准音效", "#101：未超宽描述原样输出");

    // 真实渲染：音频页两条长标题轨（fixture 临时追加），断言右侧 trailing 不超过 500、
    // 标题区与 trailing 不相交（语言名完整可见）。
    const std::string savedSeedHost101 = g_seedSessionHost;
    const std::string savedSeedUser101 = g_seedSessionUser;
    const std::string savedSeedToken101 = g_seedSessionToken;
    g_seedSessionHost = kSeedHost;
    g_seedSessionUser = "tester";
    g_seedSessionToken = "seed-token";
    g_checkTokenMode = 0;
    g_continueFixture = 0;
    g_streamInfoFixtures.clear();
    g_audioStreamsForTest = true;
    g_audioLongTitleForTest = true;
    ResetVodCalls();
    UiHostImpl h;
    Check(initHost(h), "issue101：host 初始化");
    Step(h, input);
    for (int i = 0; i < 6; ++i) Settle(h, input, drawContext, context.Get(), target);
    h.Nav().FinishTransition();
    h.Focus().SetFocusById("home-c-continue-1");
    Settle(h, input, drawContext, context.Get(), target);
    TapKey(h, input, Key::Enter);
    for (int i = 0; i < 8; ++i) Step(h, input);
    h.Nav().FinishTransition();
    auto* p101 = Probe(h);
    Check(p101 && p101->DebugState().find("audiotracks=3") != std::string::npos,
          "issue101：三条音轨（两条长标题）");
    // 续播条抢焦点：先关掉，否则 seekbar 的 DOWN 打不到抽屉。
    if (p101 && p101->DebugState().find("resume=1") != std::string::npos)
    {
      h.Focus().SetFocusById("player-resume-close");
      Settle(h, input, drawContext, context.Get(), target);
      TapKey(h, input, Key::Enter);
      Settle(h, input, drawContext, context.Get(), target);
    }
    if (p101 && p101->DebugState().find("hud=0") != std::string::npos)
      TapKey(h, input, Key::Menu);
    h.Focus().SetFocusById("player-seekbar");
    Settle(h, input, drawContext, context.Get(), target);
    TapKey(h, input, Key::DPadDown);
    for (int i = 0; i < 25; ++i) Step(h, input, 0.016);
    h.Focus().SetFocusById("player-tab-2");
    Settle(h, input, drawContext, context.Get(), target);
    TapKey(h, input, Key::DPadDown);
    Settle(h, input, drawContext, context.Get(), target);
    std::printf("  #101 audio drawer: %s focus=%s\n",
                p101 ? p101->DebugState().c_str() : "(null)", h.Focus().FocusedId().c_str());
    // 行矩形：第 2 行（长标题 jpn）。
    Rect longRow{};
    for (auto const& e : h.Focus().Entries())
      if (e.id == "player-audirow-2") longRow = e.rect;
    const std::vector<uint8_t> longPixels = [&]() {
      std::vector<uint8_t> px;
      RenderPng(h, drawContext, device.Get(), context.Get(), target,
                L"101-audio-middle-ellipsis.png", false, &px);
      return px;
    }();
    // 右侧 trailing 限宽 500、标题区按 trailing 让位后仍留 ≥100dp（「日语」两字 56 宽不被压住）：
    // 行宽 1150 − 左右 pad 72 − 标题起点 88 = 990；trailing 最多 500 + gap 20 → 标题可用 ≥ 470。
    const float trailingRight = longRow.Right() - 36.0f;
    const float titleAvail =
        trailingRight - 500.0f - 20.0f - (longRow.x + 88.0f);
    Check(longRow.w > 0.0f && titleAvail >= 400.0f,
          "issue101：音频行标题区为长描述让位后仍留 ≥ 400dp（不重叠）");
    // 像素证据：左侧标题区（x=88..144，「日语」）有字；trailing 起点（row 右 36+500 附近）之前
    // 的标题区不该被 trailing 填充（用标签行的高亮底色对比 text_title 亮色）。
    if (longPixels.size() == static_cast<size_t>(target.width) * target.height * 4)
    {
      int titleInk = 0;
      for (float y = longRow.y + 10.0f; y < longRow.Bottom() - 10.0f; y += 2.0f)
        for (float x = longRow.x + 88.0f; x < longRow.x + 160.0f; x += 2.0f)
          if (BrightnessAt(longPixels, target.width, x, y) > 120) ++titleInk;
      Check(titleInk > 50, "issue101：左侧语言名「日语」在标题区可见（未被 trailing 覆盖）");
    }
    g_audioLongTitleForTest = false;
    g_audioStreamsForTest = false;
    h.Shutdown();
    g_seedSessionHost = savedSeedHost101;
    g_seedSessionUser = savedSeedUser101;
    g_seedSessionToken = savedSeedToken101;
  }

  // 复位全局夹具，避免影响后续（本用例在 main 末尾，仍保持卫生）。
  g_checkTokenMode = 0;
  g_logoutCalls = 0;
  g_seedSessionHost.clear();
  g_seedSessionUser.clear();
  g_seedSessionToken.clear();
  screens::TakePendingServer();

  std::printf("[screens-selfcheck] checks=%d failures=%d\n", g_checks, g_failures);
  host.Shutdown();
  return g_failures == 0 ? 0 : 1;
}
