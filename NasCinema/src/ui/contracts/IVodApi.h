// SPDX-License-Identifier: AGPL-3.0-or-later
// 领域门面：屏幕层唯一可调的服务入口。
//
// IUiServices 只有 HTTP/JSON/存储这些原语。屏直接用原语就得自己拼 URL、算 Authx、
// 解释 `code=-2`，分层就破了。本文件对应 C# 版的 `FnApiClient` / `SessionStore` /
// `ServerStore` / `SearchHistory` / `AccountStore`，屏幕层只认这里（不 include
// services/ 实现，也不 include kodi/）。
//
// 线程：所有 *Async 回调都在工作线程触发。屏只把结果包成消息投回 UI 线程（framework 的
// MessageQueue），不得在回调里改屏状态或碰 UI 对象；屏切换时按序号丢弃过期应答
// （AGENTS 规则 11d）。例外：`QrMatrix Encode(...)`（IQrEncoder）与 `Info()/Current()`
// （播放桥）是同步纯函数，走 UI 线程。
//
// 能力边界：不提供音轨/字幕选择（已裁掉字幕；音频只有一条流），不要照 C# 版做音轨/字幕
// 菜单，没有对应接口，做了就是死按钮。分辨率切换（t109）已提供：`GetPlayQualitiesAsync` +
// `GetPlayStreamAsync`（见文件末尾）。
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <cctype>

namespace ui
{

class IUiServices; // 前向声明：工厂签名用，避免屏头文件拖进整个原语层

// ---------------- 通用结果 ----------------
// 对齐 C# 版 ApiResult 的三态语义（`.claude/rules/architecture.md`「请求链路 ③」）：
//   transportOk=false            → 网络/HTTP 层问题（可重试，不当业务错误）
//   transportOk=true && code!=0  → 服务端业务错误（按 code 解释，-2 = token 失效）
// t76：屏不要各自判 `code == -2`。token 失效统一经 `IVodApi::SetAuthFailedHandler` 上报
// （services 保证每个登录周期只处理一次）；`authExpired` 只用于本地判断本次请求是否因 token 失效失败。
struct ApiResult
{
  bool transportOk = false;
  int code = 0;
  std::string message;
  bool authExpired = false;  // = (transportOk && code == -2)
  // 仅对返回 boolean data 的写操作有意义（item/watched、item/favorite 等）。
  // 官方 VJ 只在 data==true 时弹成功提示并更新列表；false/缺失都按失败处理。
  bool dataTrue = false;
};

// status/check（官方 VB.l）的三态分类（issue #61）。调用方据此决定进首页 / 清登录态 / 留屏重试：
//   Valid       = transportOk && code==0 && data.valid==true（CheckTokenAsync 把 valid 放进 dataTrue）
//   Invalid     = transportOk && code==-2，或 code==0 但 valid!=true（含 data 为空 / 字段缺失）
//   Unavailable = transportOk==false，或 HTTP 非 2xx / 非 JSON 这类 code=-1 协议层失败
//                 —— 按「连不上服务器」处理，保留 token 给重试；服务端 5xx 不该清掉登录态。
enum class TokenCheck
{
  Valid,
  Invalid,
  Unavailable,
};

inline TokenCheck ClassifyTokenCheck(ApiResult const& result)
{
  if (!result.transportOk) return TokenCheck::Unavailable;
  if (result.code == -2) return TokenCheck::Invalid;
  if (result.code == 0)
    return result.dataTrue ? TokenCheck::Valid : TokenCheck::Invalid;
  return TokenCheck::Unavailable;
}

// host 的统一规范化/比较（屏层与服务层共用一套，避免三份实现各说各话）：
//   · Normalize：Trim + 去 http(s):// 前缀与尾斜杠，得到「host[:port]」（大小写保留原样用于展示）；
//   · Same：对两个规范串做大小写无关比较（DNS 名不区分大小写）。
// 存储层仍需调方（services）走 NormalizeHost；屏层只比较/展示时用这两个。
inline std::string NormalizeHostText(std::string_view input)
{
  size_t begin = 0;
  while (begin < input.size() && std::isspace(static_cast<unsigned char>(input[begin]))) ++begin;
  size_t end = input.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(input[end - 1]))) --end;
  std::string text(input.substr(begin, end - begin));
  const auto startsWithIgnoreCase = [&](std::string_view prefix) {
    if (text.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i)
      if (std::tolower(static_cast<unsigned char>(text[i])) !=
          std::tolower(static_cast<unsigned char>(prefix[i])))
        return false;
    return true;
  };
  if (text.rfind("http://", 0) == 0) text.erase(0, 7);
  else if (text.rfind("https://", 0) == 0) text.erase(0, 8);
  while (!text.empty() && (text.back() == '/' || text.back() == '\\')) text.pop_back();
  return text;
}

inline bool SameHost(std::string_view a, std::string_view b)
{
  const std::string left = NormalizeHostText(a);
  const std::string right = NormalizeHostText(b);
  if (left.size() != right.size()) return false;
  for (size_t i = 0; i < left.size(); ++i)
    if (std::tolower(static_cast<unsigned char>(left[i])) !=
        std::tolower(static_cast<unsigned char>(right[i])))
      return false;
  return true;
}

// host[:port] 拼接的唯一实现（屏层与 services 共用，避免各写一份分叉）：
// 先规范化去 scheme/尾斜杠；空 host 或 port=0 原样返回；host 已带数字端口时不重复拼
// （否则 ServerAdd 传来的 http://ip:port 会变成 ip:port:port）。
inline std::string JoinHostPortText(std::string_view host, uint16_t port)
{
  std::string out = NormalizeHostText(host);
  if (out.empty() || port == 0)
    return out;
  const size_t colon = out.rfind(':');
  if (colon != std::string::npos && colon + 1 < out.size())
  {
    bool digits = true;
    for (size_t i = colon + 1; i < out.size(); ++i)
    {
      if (!std::isdigit(static_cast<unsigned char>(out[i])))
      {
        digits = false;
        break;
      }
    }
    if (digits)
      return out;
  }
  out += ':';
  out += std::to_string(port);
  return out;
}

// ---------------- 条目查询的封闭类型 ----------------
// 值来自官方 `ItemTags.type` / `MediaAlbumModel.category`。查询侧用枚举，屏不用自己拼
// "TV"/"LiveChannel" 这类大小写敏感的字符串；服务端响应里的 `MediaItem.type` 仍是字符串
// （官方当它是可扩展值），只在构造查询时解析。
enum class GuidScope
{
  None = 0,  // 不限媒体库（分类整类列表）
  Ancestor,  // ancestor_guid：首页每库行 / 库根
  Parent,    // parent_guid：目录内容
};

enum class MediaType
{
  Directory = 0,
  Movie,
  Video,
  Tv,
  LiveChannel,
  Season,
  Episode,
  Person,  // 收藏页 tab；item/list 不会返回
  Unknown,
};

enum class LibraryKind
{
  Movie = 0,
  Tv,
  Mix,
  Others,
  Iptv,
  Unknown,
};

inline char const* MediaTypeName(MediaType type)
{
  switch (type)
  {
  case MediaType::Directory: return "Directory";
  case MediaType::Movie: return "Movie";
  case MediaType::Video: return "Video";
  case MediaType::Tv: return "TV";
  case MediaType::LiveChannel: return "LiveChannel";
  case MediaType::Season: return "Season";
  case MediaType::Episode: return "Episode";
  case MediaType::Person: return "Person";
  default: return "";
  }
}

inline MediaType ParseMediaType(std::string_view value)
{
  if (value == "Directory") return MediaType::Directory;
  if (value == "Movie") return MediaType::Movie;
  if (value == "Video") return MediaType::Video;
  if (value == "TV") return MediaType::Tv;
  if (value == "LiveChannel") return MediaType::LiveChannel;
  if (value == "Season") return MediaType::Season;
  if (value == "Episode") return MediaType::Episode;
  if (value == "Person") return MediaType::Person;
  return MediaType::Unknown;
}

inline char const* LibraryKindName(LibraryKind kind)
{
  switch (kind)
  {
  case LibraryKind::Movie: return "Movie";
  case LibraryKind::Tv: return "TV";
  case LibraryKind::Mix: return "Mix";
  case LibraryKind::Others: return "Others";
  case LibraryKind::Iptv: return "IPTV";
  default: return "";
  }
}

inline LibraryKind ParseLibraryKind(std::string_view value)
{
  if (value == "Movie") return LibraryKind::Movie;
  if (value == "TV") return LibraryKind::Tv;
  if (value == "Mix") return LibraryKind::Mix;
  if (value == "Others") return LibraryKind::Others;
  if (value == "IPTV") return LibraryKind::Iptv;
  return LibraryKind::Unknown;
}

// ---------------- 领域数据（只列屏需要的字段） ----------------
struct MediaCard            // 作品墙/列表卡片
{
  std::string guid;
  std::string title;
  std::string posterUrl;                 // 主海报（WebP，经 IImageDecoder）
  std::vector<std::string> posterList;   // 目录条目用：最多 4 张拼贴（AGENTS 规则 7c）
  bool isFolder = false;
  // 库卡设了自定义封面（`mediadb/list` 的 `poster_type == 1`）：官方只画 `posterUrl` 这一张、
  // 铺满内容区，其余两格与倒影全隐藏（UI.java:141-158）。自动拼贴时该字段为 false。
  bool customPoster = false;
  std::string badge;                     // 最高分辨率角标：`4K` / `1080P` / `720P`（CardBadges.cs:147-171）
  int durationSec = 0;
  // t81 追加（卡片角标/副标题所需，依据 CardBadges.cs:103-143、HomePage.xaml.cs:738-761）
  double rating = 0.0;                   // 评分角标（CardBadges.cs:120-143）
  bool watched = false;                  // 已看眼睛角标（CardBadges.cs:103-117）
  int year = 0;                          // 卡片副标题里的年份（HomePage.xaml.cs:738-761）
  // 续播进度（0-100，官方 `item_movies_play.xml` 卡片底部 6 高的进度条；非续播卡为 0）
  int progressPercent = 0;
  // ---- t101 追加（官方首页卡片 1:1 所需）----
  std::string type;                      // `Movie` / `TV` / `Episode` / `LiveChannel`（续播卡副标题按它分支）
  std::vector<std::string> resolutions;  // 清晰度角标（`media_stream.resolutions`，官方最多画 2 个）
  int seasonNumber = 0;                  // 续播卡副标题「第 N 季 · 第 N 集」
  int episodeNumber = 0;
  int numberOfEpisodes = 0;              // 续播卡副标题「共 N 集」（Season 类型）
  LibraryKind libraryKind = LibraryKind::Unknown;  // 库卡：mediadb/list 的 category
  // issue #62：库卡平铺标志（mediadb/list 的 view_type == 1，官方 `MediaAlbumModel.isTiled()`）。
  // 库根排序字段强制规则（非 IPTV 且非平铺 → sort_title）要用，从首页库卡传进列表页。
  bool tiled = false;
  // issue #85：续播卡长按菜单（官方 `PlayListMenuDialog` 读 `PlayListItemModel` 的这三个字段）。
  // `parentGuid`：Episode = 所属季（查看详情走季页）；Video = 所属目录 guid（非空走目录页）。
  // `favorite`：`is_favorite == 1`，决定菜单显示「收藏 / 取消收藏」。
  std::string parentGuid;
  bool favorite = false;
  std::string mediaGuid;  // `media_guid`：「从头播放」重置播放记录（play/record ts=0）带上
};

struct MediaSection          // 首页分区（推荐/最近/库）
{
  std::string title;
  std::vector<MediaCard> items;
};

struct MediaDetail
{
  std::string guid;
  std::string title;
  // `tv_title`：季/集条目上的剧名（官方 `ItemDetailModel.getTvTitle()`）。Season 详情的标题
  // 与简介弹窗标题取它（官方 `T9.X`：type == "Season" 用 tvTitle，其余用 title）。
  std::string tvTitle;
  std::string overview;
  std::string posterUrl;
  std::string backdropUrl;
  // `parentBackdrops` 的完整 URL（官方 `ItemDetailModel.getParentBackdrops()`）：季详情的页面
  // 背景（`C1989p00`）用的是父剧集的背景，不是季自己的 backdrop。
  std::string parentBackdropUrl;
  int year = 0;
  double rating = 0.0;
  std::vector<std::string> genres;
  bool isFolder = false;
  bool watched = false;
  bool favorite = false;
  // t81 追加（详情页信息行所需，依据 DetailPage.xaml.cs:350、:814-836）
  std::string type;                      // `TV` / `Movie` / `Episode` —— 决定是否去取季集（DetailPage.xaml.cs:350）
  int runtimeMinutes = 0;                // 时长（分钟，:814-818）
  std::string contentRating;             // 分级，如 PG-13（:820-821）
  std::vector<std::string> resolutions;  // 清晰度标签（4K/1080P/720P…，:823-836）
  // 只有 TV 详情页（官方 fragment_teleplay）用，电影详情页不用。
  std::string logoUrl;                   // logos
  std::string ancestorName;              // ancestor_name（「动漫」「纪录片」等库名）
  std::string originalTitle;             // original_title
  std::vector<std::string> countries;    // production_countries
  int numberOfSeasons = 0;               // number_of_seasons
  int localNumberOfSeasons = 0;          // local_number_of_seasons
  int localNumberOfEpisodes = 0;         // local_number_of_episodes
  int seasonNumber = -1;
  int episodeNumber = -1;
  // 已看进度（秒，`watched_ts`）与总时长（秒，`duration`）：详情页主按钮的
  // 「播放 / 继续播放」判据（官方 `C2638wb0.e()` 的 `z`，见 `BuildPlayLabel`）。
  int watchedSec = 0;
  int durationSec = 0;
  std::string playItemGuid;
  bool canPlay = false;
  std::string playError;
};

struct EpisodeItem
{
  std::string guid;
  std::string title;
  int index = 0;
  int durationSec = 0;
  bool watched = false;
  // t93 追加：选集卡海报（C# `EpisodeListPage` 的剧照/海报；为空时屏画占位）。
  // 完整 URL，交给 IPosterLoader 取图，不要当资源名传给 IAssetLoader。
  std::string posterUrl;
  // issue #105 追加：季页大卡的描述区与角标/进度条（官方 `EpisodeItemModel` 同字段）。
  std::string overview;               // `overview`（空则不画简介块）
  int watchedSec = 0;                 // `watched_ts`（秒）
  std::vector<std::string> resolutions; // `media_stream.resolutions[]`
};

struct PersonInfo
{
  std::string guid;
  std::string name;
  std::string avatarUrl;
  // 同一张人物图按 1920 宽取（官方 `C0997dS`：`bgCover.a(10, imageUrl)` 与简介弹窗背景都走
  // `Oh0.g(1920, url)`）。`avatarUrl` 是 400 宽的卡片尺寸，不能拿来当全屏背景源。
  std::string backdropUrl;
  std::string role;
  // 官方 `ActorDetailModel`：人物页顶部是「原名（24sp）」与「简介（`ProfileView`，28sp、5 行）」，
  // 右侧只有收藏一个按钮。服务端 `GET /v/api/v1/person/<guid>` 三个字段都给。
  std::string originalName;
  std::string biography;
  bool isFavorite = false;
};

// 详情页「字幕 / 音频」选择面板的一行（官方 `item_select_subtitle_stream.xml`：
// 勾选 32 + 12 间距 + 名称 26sp + 描述 24sp）。
struct StreamOption
{
  std::string label;   // 语言显示名或流标题
  std::string detail;  // 编码 / 声道 / 格式，面板里显示在第二行
  bool selected = false;
  // 选中后把 guid 带到播放页（官方 `ItemDetailModel.subtitleGUID` →
  // `PlayPlayReqParams.subtitle_guid`；音轨同理带 `audio_guid`）。
  // 空串 = 该行没有 guid（外挂字幕在详情页拿不到下载地址，只能到播放页再选）。
  std::string guid;
  // 内嵌轨道号（字幕/音轨切轨用；服务端 `index` 字段）。-1 = 服务端没给（外挂/未知）。
  int index = -1;
  // 服务端的 `title`（发布组/文件名，常是 "1" 这类），不是行标题 —— 行标题用 `label`
  // （语言名）。播放页把它拼在右侧说明里（官方 `CS.java:448-484`：format + " " + title）。
  std::string title;
  // 外挂 / 默认标记（官方 `is_external` / `is_default` == 1）。
  // 用独立布尔而不是往 `detail` 里拼后缀：`detail` 是纯格式名，播放页要拿它拼文件名。
  bool isExternal = false;
  bool isDefault = false;
  // 位图字幕（官方 `is_bitmap`）：与 `codecName=="hdmv_pgs_subtitle"` 一起推出 `isPgs()`。
  // 播放页要拿它区分图像轨与文本轨（调整页/偏移/长按删除的门控都用 `SubtitleTrack.isPgs`），
  // 少这一位屏内 `isPgs` 恒 false，门控全部失效。
  bool isBitmap = false;
  // ---- 详情页下拉的原始字段（官方 `VZ.java` 用它们拼行文本，别拿 `label`/`detail` 顶替）----
  std::string languageName;   // ISO639 码的原始 `language`（chi/vie/tur…），屏按语言表转中文名
  std::string codecName;      // 音频 `codec_name`（eac3/ac3…），官方副标题里大写显示
  std::string channelLayout;  // 音频 `channel_layout`（"5.1(side)"…），官方副标题里大写显示
  // ---- 播放信息面板的音频列（官方 `PlayerInfoView.setAudioInfo`：声道/码帧/采样率）----
  // 面板取的是**当前选中**音轨，不是默认轨，所以这三个字段要挂在每条 option 上。
  int channels = 0;        // `channels`（0 = 服务端没给，面板显示「-」）
  int sampleRate = 0;      // `sample_rate`（服务端是字符串 "48000"，解析时转 int）
  int bps = 0;             // `bps`（码帧；服务端是字符串，解析时转 int）
};

// 「查看全部」播放信息弹窗（官方 `MediaStreamDialog`）用的原始流条目：`stream/list` 三个数组
// 按服务端顺序原样保留，**不按媒体文件过滤** —— 官方 `VideoInfoView.dispatchKeyEvent` 直接列
// `MediaStreamInfoModel.getVideoStreams/getAudioStreams/getSubtitleStreams`。行文案由屏对照
// 官方 `C2175r8.c()` 拼，这里只存原始字段（hasXxx 区分「服务端给了」与「缺失/null」）。
struct MediaStreamVideo
{
  std::string resolutionType;     // resolution_type
  std::string codecName;          // codec_name
  std::string profile;            // profile
  std::string level;              // level
  std::string displayAspectRatio; // display_aspect_ratio
  std::string rFrameRate;         // r_frame_rate
  std::string colorRangeType;     // color_range_type
  std::string colorPrimaries;     // color_primaries
  std::string colorSpace;         // color_space
  std::string colorTransfer;      // color_transfer
  std::string pixFmt;             // pix_fmt
  int width = 0;
  int height = 0;
  int progressive = 0;            // 1 = 逐行（弹窗「隔行扫描」显示「否」）
  int64_t bps = 0;
  bool hasBps = false;
  int bitDepth = 0;
  bool hasBitDepth = false;
  int refs = 0;
  bool hasRefs = false;
};

struct MediaStreamAudio
{
  std::string language;    // 原始语言码（弹窗按语言表转中文名）
  std::string codecName;
  std::string profile;
  std::string channelLayout;
  std::string sampleRate;  // 服务端可能给字符串或数字，统一成文本
  std::string bps;         // 同上（弹窗显示 bps + " bit"）
  int channels = 0;
  bool hasChannels = false;
  bool isDefault = false;
};

struct MediaStreamSubtitle
{
  std::string language;    // 原始语言码
  std::string codecName;
  bool isDefault = false;
  bool isForced = false;
  bool isExternal = false;
};

// 详情页下半部分的数据（官方 `stream/list` 一次给四个数组）：
// 角标行、字幕/音频下拉、文件信息、播放信息卡都从这一份来。
struct MediaStreams
{
  std::string videoCodec;      // 视频 `codec_name`，如 hevc
  std::string resolutionType;  // 视频 `resolution_type`，如 4k
  std::string colorRangeType;  // 视频 `color_range_type`，如 HDR10 / SDR / DolbyVision
  int videoBps = 0;            // 视频码率（bps）
  int videoBitDepth = 0;       // 视频位深（10 = 10bit）
  // 视频流时长（秒，`video_streams[].duration`）。详情接口 `item/{guid}` 的 `duration` 是 0，
  // 官方详情页用这里覆盖它（`C2107qN.java:408`：`duration = selectVideo.getDuration()`），
  // 「继续播放」判据才拿得到总时长。
  int videoDurationSec = 0;
  // t108 追加：进度上报的 `resolution` 档位串（官方 `VideoDataController.getResolution()` 拿的是
  // `play/quality` 的档位，直连时就是原画档）。服务端档位是 `2160` / `1080` / `720`…，
  // 与上面的 `resolution_type`（`4k`）不是同一套词表，别混用。
  int videoHeight = 0;         // 视频 `height`（2160 / 1080 / 720…），档位串由它推导
  // 音频：默认音轨的显示名与规格
  std::string audioLanguage;  // ISO639-2，如 eng
  std::string audioCodec;     // 如 eac3
  std::string audioType;      // 如 DolbyAtmos
  int audioSampleRate = 0;
  // 字幕：默认字幕的显示名与格式
  std::string subtitleLanguage;  // 如 chi
  std::string subtitleCodec;     // 如 subrip
  int audioCount = 0;
  int subtitleCount = 0;
  // 面板要逐条列出来（官方 `dialog_select_audio_stream.xml` / `..._subtitle_stream.xml`）
  std::vector<StreamOption> audioOptions;
  std::vector<StreamOption> subtitleOptions;
  // 这些流所属的媒体文件 guid。一部片有多个媒体文件（TV 放送版 / 限制解除版）时，
  // `stream/list` 会把每个文件的音轨/字幕都返回；上面两个列表已按它过滤过（官方
  // `MediaStreamInfoModel.subtitleData/audioData` 同规则）。空串 = 服务端没给，未过滤。
  std::string mediaGuid;
  // 该媒体文件里首个视频流的 guid（官方详情页 `MoviesViewModel.A.getGuid()`，
  // 随 `play/info` 的 `video_guid` 上报，`Yh0.x`）。
  std::string videoGuid;
  // 文件信息（与 `mediaGuid` 匹配的那条；匹配不到退回 `files[0]`）
  std::string filePath;
  int64_t fileSize = 0;
  int64_t fileCreatedMs = 0;
  int64_t addedMs = 0;
  // ---- 播放信息面板的视频列 / 媒体源列（官方 `PlayerInfoView.setVideoInfo`）----
  // 与 `videoHeight` 分开记：`videoHeight` 是进度上报用的档位推导源，这里是面板要显示的原值。
  int videoWidth = 0;            // `width`
  std::string videoFrameRate;    // `avg_frame_rate`（字符串，官方原样大写显示）
  std::string videoPixFmt;       // `pix_fmt`（如 yuv420p10le，官方原样显示）
  std::string videoWrapper;      // `wrapper`（封装容器，官方转大写显示）
  // 「查看全部」弹窗的完整三组流（服务端原始顺序、未按媒体文件过滤；见 MediaStreamVideo 注释）。
  std::vector<MediaStreamVideo> videoStreams;
  std::vector<MediaStreamAudio> audioStreams;
  std::vector<MediaStreamSubtitle> subtitleStreams;
};

// `play/info` 的请求参数（官方 `PlayInfoRequest`，`com/trim/base/entity/media/PlayInfoRequest.java`）。
// 官方带 5 个 guid：客户端把用户在详情页选的音轨/字幕一并报上去，由服务端决定最终出流
// （`PlayerActivity.C()`，PlayerActivity.java:165-218 → `C2019pL` → `VB.p`）。
// 回包里的 `subtitle_guid` 才是权威值：服务端可以认可、也可以改写（如该轨不可用）。
// 空串 = 不指定，服务端用自己记的默认值 —— 这也是「记住用户上次选的字幕」的实现方式：
// 没有单独的偏好接口，靠 play/record 上报 + play/info 不带值来体现。
struct PlayInfoRequest
{
  std::string itemGuid;       // `item_guid`：要播的条目
  std::string mediaGuid;      // `media_guid`：媒体文件（详情页 `stream/list` 的 video_streams[].media_guid）
  std::string videoGuid;      // `video_guid`
  std::string audioGuid;      // `audio_guid`：详情页选的音轨
  std::string subtitleGuid;   // `subtitle_guid`：详情页选的字幕
};

struct PlayUrl
{
  std::string url;                              // 已带签名所需的路径；鉴权由 services 负责
  std::vector<std::pair<std::string, std::string>> headers;  // 交给播放层（ITInputStream 配置）
  // t81 追加：续播起点（C# `play/info` 的 `ts`，PlayerPage.xaml.cs:282-302）。
  // 0 = 从头播；「继续观看」必须把它传给 IPlaybackBridge::OpenAsync 的 startMs。
  int64_t startMs = 0;
  // ---- t108 追加（进度上报 play/record 的字段来源，全来自同一次 play/info） ----
  // 官方 `PlayingRecordParams` 的 item/media/video/audio/subtitle guid 与
  // `direct_link_audio_index` 就是 play/info 回包里的这几项（PlayInfoModel.java）。
  std::string mediaGuid;
  std::string videoGuid;
  std::string audioGuid;
  std::string subtitleGuid;
  int directLinkAudioIndex = -1;  // <0 = 服务端没给，上报时不带这个字段
  int durationSec = 0;            // `item.duration`（秒）：续播夹逼与「播完」判定都用它
  // `play/info` 的 `parent_guid`：非空 = 这个 guid 是某一季里的一集，值是季 guid。
  // 官方的「选集」tab 只认它（`C0839bi.s()` → `TT.java:38-41`），不看入口参数 ——
  // 从「继续播放」直接起播时没有任何入口参数可带（PlayRecord 里也没有季 guid）。
  std::string parentGuid;
  // ---- play/info 其余被官方消费的字段（`PlayInfoModel.java`）----
  // 顶层 `type`（Episode / Movie / Video / LiveChannel）。官方优先读它，回包没有时退回
  // `item.type`；services 里已经做完合并，屏拿到的就是最终值。
  std::string type;
  // `play_config.skip_opening` / `skip_ending`（秒）。0 = 没设置。语义见
  // `C0839bi.f()` / `h()`：片头 `>0` 且「片头+片尾 <= 时长-5」才生效；
  // 片尾另需 `>=3`。「继续观看」起点取 `max(ts, skip_opening)`（`C0839bi.y(firstPlay)`）。
  int skipOpeningSec = 0;
  int skipEndingSec = 0;
  // `play_config` 对象是否存在（官方 `playInfoModel.getPlayConfig() != null`）：
  // 设置页的「连播/片头片尾」只在 Episode 且对象存在时出现，两个 0 不能代替存在性（issue #86）。
  bool hasPlayConfig = false;
  // ---- `play/info` 的 `item`：播放页标题两行与结束页名字的唯一来源 ----
  // 官方 `PlayerMediaInfoView.setMediaInfo`（PlayerMediaInfoView.java:55-110）：
  //   剧集：大标题 = tvTitle（剧名），上一行 = [第N季 · ]第N集 · 集名（item.title）；
  //         季前缀只在 numberOfSeasons > 1 时出现；seasonNumber -1=未知季 / 0=特别篇；
  //         episodeNumber -1=未知集。
  //   非剧集：大标题 = item.title，无上一行。
  // 入口屏拼的 `ScreenParams.title` 只在回包到达前做占位。
  std::string itemTitle;   // `item.title`：集名 / 影片名
  std::string tvTitle;     // `item.tv_title`：剧名（剧集才有）
  int episodeNumber = -1;  // `item.episode_number`（-1 = 未知集）
  int seasonNumber = -1;   // `item.season_number`（-1 = 未知季，0 = 特别篇）
  int numberOfSeasons = 0; // `item.number_of_seasons`：>1 才在上一行加季前缀
  // issue #113：官方 `PlayInfoModel.item` 是可空对象、集号/季号是可空 `Integer`，要区分
  // 「字段缺失 / 没有 item」（null）与「明确的 -1（未知集/未知季）」。TV 详情页按钮文案
  // （`C0835be0.e()`）靠它决定 null →「播放」、-1 →「未知集」；播放页仍读上面的整型值。
  bool hasEpisodeNumber = false;
  bool hasSeasonNumber = false;
};

// t109 追加：清晰度档位（`POST /v/api/v1/play/quality` 的一行，官方 `PlayQualityModel` 的子集）。
// `resolution` 是服务端档位串（`2160` / `1080` / `720` / `480`，或带字母的 `4k`/`8k`），
// `bitrate` 是 bps。「原画」= 列表里 bitrate 最大的那档（官方 `C1264gb.e()` 的判据），
// 但原画默认走直连 `media/range`，不由 `play/play` 生成 —— 切到它等于回到 play/info 的地址。
struct PlayQuality
{
  std::string resolution;
  int64_t bitrate = 0;
  bool progressive = false;   // `progressive`：false 时档位串不带后缀（官方 `C2638wb0.f()`）
  bool isM3u8 = false;        // `is_m3u8`：该档是 HLS 转码流（云盘 STRM 场景）
  // issue #95/#97：云盘直连档位的外链地址（来自 `direct_link_qualities`）；`play/quality` 的
  // 服务端转码档位为空。直连模式切档直接换这个 URL 重开，不走 play/play。
  std::string url;
};

// t109 追加：`play/play` 的回包（官方 `PlayPlayModel` 中切清晰度要用的那几项）。
// `playLink` 是相对路径（如 `/v/media/<hash>/preset.m3u8`），由 services 拼成完整 URL；
// `noStrmPermission` = 服务端回 `-7015`（官方 `TRIM_ERROR_STRM_NO_PERMISSION`，云盘 STRM
// 无转码权限；官方 `JL` 对该码单独处理，不弹通用错误）。屏据此给专门文案。
struct PlayStream
{
  std::string url;       // 完整起播地址（`play_link` 已拼 base；原画档 = `media/range/<media_guid>`）
  std::string playLink;  // 原始 `play_link` 相对路径（进度上报用；原画为空）
  bool noStrmPermission = false;
};

// t110 追加：`media/p` + `req="media.resetQuality"` 的回包（官方 `ResetMediaModel` 里用到的两项）。
// `updateM3u8` 是官方唯一消费的字段：true = 服务端已重写清单，调用方要重读（`PlayerViewModel.B()`）。
struct QualityResetResult
{
  bool updateM3u8 = false;
  bool ok = false;  // 服务端 `result == "succ"`
};

// issue #95/#96：`POST /v/api/v1/stream`（官方 `VB.o`）回包里起播要用的三项。
// 官方 `StreamInfoModel` 的其余字段（video/audio/subtitle 流、qualities）播放页用不上：
// 轨道列表与转码档位另有来源（`stream/list`、`play/quality`）。
struct CloudStorageInfo
{
  bool present = false;        // 回包有 `cloud_storage_info` 对象（null/缺失 = 普通 NAS 媒体）
  int cloudStorageType = 0;    // `cloud_storage_type`：1 百度 / 2 阿里 / 3 115 / 4 夸克 / 5 123 / 9001 STRM
  std::string cloudNickName;   // `cloud_nick_name`（云盘昵称；STRM 常是「strm文件」）
  bool valid = false;
  bool disabled = false;
  bool isVip = false;
  bool isStrm() const { return present && cloudStorageType == 9001; }  // 官方 `CloudStorageType.STRM`
};

// `direct_link_qualities` 的一行（官方 `PlayQualityModel` 子集）：云盘直连外链，不进服务端转码。
struct DirectLinkQuality
{
  std::string resolution;
  int64_t bitrate = 0;
  bool progressive = false;
  bool isM3u8 = false;
  std::string url;  // 外链绝对地址（可能带签名查询串，禁止写日志）
};

struct PlayStreamInfo
{
  CloudStorageInfo cloud;  // `cloud_storage_info`
  std::vector<DirectLinkQuality> directLinkQualities;  // `direct_link_qualities`（非空即可直连，官方 `Oh0.G`）
  // 直连播放时要带给播放层的请求头（`header`：数组值按单个空格拼，官方 `Oh0.y`）。
  std::vector<std::pair<std::string, std::string>> headers;
};

// ---- 字幕 ----
// 官方 `SubtitleStream`（23 字段）里 UI 真正用到的子集。
// 不要在结构里放语言显示名：官方是异步查 `/tag/iso6392` 得到的（`SubtitleStream.languageName()`），
// services 缓存后填进 `languageName`，屏只读。
struct SubtitleTrack
{
  std::string guid;          // 选中/进度上报用的 id；关闭项是哨兵 `_no_display_`
  std::string language;      // ISO639-2，如 chi
  std::string languageName;  // 已解析的显示名（服务端没给时为空，屏自己回落「未知」）
  std::string title;         // 服务端给的标题（常是文件名/发布组）
  std::string format;        // srt / ass / sup…；可能为空（官方这里会打出 "null"，我们不还原该缺陷）
  std::string codecName;     // 如 hdmv_pgs_subtitle / subrip
  std::string trimId;        // 在线字幕的 trim_id（下载/删除用）
  std::string url;           // 外挂字幕下载地址
  int index = -1;            // 内嵌轨道号（切轨用）；-1 = 无
  int fileSize = 0;
  bool isExternal = false;   // is_external == 1
  bool isDefault = false;    // is_default == 1
  bool isForced = false;     // forced == 1
  bool isBitmap = false;     // is_bitmap == 1
  bool isExtraFile = false;  // extra_file == 1 && !isPgs()
  bool isPgs = false;        // codec_name == hdmv_pgs_subtitle || is_bitmap == 1
};

// 在线搜索到的一条字幕（官方 `PlayerSearchSubtitle`）。
struct SubtitleSearchResult
{
  std::string filename;
  std::string source;    // 字幕站名
  std::string sourceId;
  std::string trimId;    // 下载时回传
  std::string format;
  std::string type;      // "Episode" 等；决定要不要提示「为其他集下载相似字幕」
  int64_t downloadCount = 0;
  bool isExisting = false;  // isExitFile：已下载过（官方的拼写就是这么错的）
};

// 切字幕的回包（`media/p` + `req="media.resetSubtitle"`，官方 `ResetMediaModel`）。
struct SubtitleResetResult
{
  bool ok = false;          // `result == "succ"`
  bool updateM3u8 = false;  // true = 服务端重写了 HLS 清单，调用方要重读
};

// 转码统计（播放信息面板的列 B 与服务端覆盖项）。
// 官方 `TranscodeStatisModel`：只在**转码会话**里有意义 —— 原画/网盘直连播放时服务端
// 根本没有转码器在跑，官方连请求都不发。
// 字段语义都按官方原样保留，`-1` / 空串 = 服务端没给（官方用 `visibility=gone` 隐藏该行）。
struct TranscodeStatisVideo
{
  std::string encoder;         // 转码后的视频编码（`video.encoder`）
  std::string dynamicRange;    // `video.dynamicRange`（如 SDR / HDR10）
  std::string transcodingRate; // 转码帧率，字符串（如 "359 fps"）
  std::string selectedGpu;     // `video.selectedGpu`（"0"/"1"，按字符串原样显示）
  int droppedFrames = -1;      // `video.droppedFrames`
  int corruptedFrames = -1;    // `video.corruptedFrames`
  // 解码方式枚举：0 软解 / 1 QSV / 2 VAAPI / 3 NVDEC / 4 RKMPP / 5 Vulkan / 6 V4L2 M2M。
  // 契约只传枚举值，中文文案由屏映射（服务端不加新值就不会显示错）。
  int decodeMethod = -1;
  // 编码方式枚举：0 软编 / 1 QSV / 2 QSV 低电压 / 3 VAAPI / 4 NVENC / 5 RKMPP / 6 Vulkan /
  // 7 V4L2 M2M。同上，文案在屏里。
  int encodeMethod = -1;
};

struct TranscodeStatisAudio
{
  std::string encoder;  // `audio.encoder`
  int channels = 0;     // `audio.channels`
};

struct TranscodeStatis
{
  std::string result;  // `result`（"succ" 等）
  std::string reqid;   // `reqid`，排障用
  std::string resolution;  // 转码后的分辨率串，原样显示（与 `stream/list` 的 width×height 不同源）
  int64_t bitrate = 0;     // 转码后的码率（bps）
  bool transcoded = false; // true = 当前确实在转码（决定播放类型显示「转码播放」）
  // 转码原因码（1 根据质量降码率 / 2 字幕烧录 / 3 字幕转 vtt 切片 / 4 视频格式转换 /
  // 5 音频格式转换 / 6 色调映射）。多原因用「；」连接显示。
  std::vector<int> transcodingReason;
  TranscodeStatisVideo video;
  TranscodeStatisAudio audio;
};

// 字幕调整的持久化值。官方分两处存：
//   · 字号/位置是全局（`VideoGlobalEntity.subtitleFontScale/subtitleMargin`）；
//   · 偏移是按片（`VideoPlayEntity.subtitleOffset`）。
// 官方还有按片的 position/size 两列，但全工程只写不读，这里不提供。
struct SubtitleStyle
{
  int fontScale = 100;   // 90/100/125/150/200（官方 `FontScale` 枚举）
  int marginV = 30;      // 距底部像素（1080p 设计画布）
  int offsetMs = 0;      // 时间偏移，clamp 到 ±60000
};

// issue #86：`POST /v/api/v1/play/setConfigByItem` 的请求体（官方 `PlayConfig`，
// `com.trim.base.entity.play.PlayConfig`）：`guid` 传当前内容的 `parent_guid`（季 guid），
// `skip_opening` / `skip_ending` 单位秒。字段名在 JSON 里是 snake_case（跳过字段用 Gson
// 注解），`guid` 保持原样。
struct PlayConfig
{
  std::string guid;
  int skipOpeningSec = 0;
  int skipEndingSec = 0;
};

// t108 追加：一次进度上报（`POST /v/api/v1/play/record`，官方 `PlayingRecordParams` 的子集）。
// 刻意不提供 `watched` 字段：服务端约定「缺省 = 播放中」，写 0 会把已看状态清掉
// （C# `FnApiClient.PlayRecordAsync` 注释；官方心跳里该字段是 null，只有片尾走 item/watched）。
struct PlayRecordReport
{
  std::string itemGuid;
  std::string mediaGuid;
  std::string videoGuid;
  std::string audioGuid;
  std::string subtitleGuid;  // 无字幕时官方填 "_no_display_"（VideoDataController 常量）
  std::string resolution;    // 档位串 2160/1080/720…（stream/list 的 height 推导）；空 = 不带
  std::string playLink;      // 直连 = "/v/api/v1/media/range/<mediaGuid>"；空 = 不带
  int bitrate = 0;           // bps；0 = 不带
  int directLinkAudioIndex = -1;  // <0 = 不带
  int ts = 0;                // 当前播放位置（秒）
};

// t81 追加：账号信息（AccountPage 的 username / admin 标记）
// issue #63：补语言偏好（设置页「播放偏好」）。audio_lan 可能是 null（缺失/为 null）或空串：
// 前者隐藏「首选音频语言」组，后者是「任意语言」这个合法选项，必须用 hasAudioLan 区分。
struct UserInfo
{
  std::string username;
  bool admin = false;
  std::string lan;
  std::string audioLan;
  bool hasAudioLan = false;
};

// issue #63：GET /v/api/v1/server/info（官方 VB.b0）。设置页只用 supported_languages：
// 字段存在（含空数组）时参与语言选项过滤；缺失或为 null 时 hasSupportedLanguages=false，不过滤。
struct ServerInfo
{
  std::string guid;
  std::string name;
  std::string lan;
  bool hasSupportedLanguages = false;
  std::vector<std::string> supportedLanguages;
};

// issue #63：`POST /v/api/v1/user/info` 的请求内容（官方 DS.java）。
// audio=false：只写字幕偏好 {"lan": value}；
// audio=true：写音频偏好 {"audio_lan": value, "lan": cachedLan}，cachedLan 是当前字幕偏好，
// 没有时发空串。空串本身是「任意语言」的合法值，所以用 audio 标志区分，不能看字符串是否为空。
struct UserLanguageUpdate
{
  bool audio = false;
  std::string value;
  std::string cachedLan;
};

// ---------------- 账号级列表偏好（issue #62） ----------------
// 官方 `POST /v/api/v1/user/getData` / `user/setData`：按 key + mdb_guid 存取一条 JSON 字符串。
// 服务端只存不解析（value 是任意串），账号里没有这条时 getData 回 code=-6。
// 读失败的判定由调用方按 `ApiResult` 做：transportOk=false / code!=0 都算「账号里没有可用值」，
// 调用方退回默认；写失败才需要按官方语义处理（外观开关弹 toast，列表排序静默记日志）。
struct AccountSetting
{
  std::string key;
  std::string mdbGuid;
  std::string value;  // 拿到的原始 JSON 串；hasValue=false 时无意义
  bool hasValue = false;
};

// 写回一条账号偏好（先合并好的完整 value）。code=0 即成功；返回体不解析。
using AccountSettingCallback = std::function<void(ApiResult, AccountSetting setting)>;

// ---------------- 媒体库查询（筛选胶囊 + 排序） ----------------
// 对齐 C# 版 LibraryPage 的筛选/排序；`parentGuid` 为空表示「库根」。
enum class LibraryCategory
{
  All = 0,
  Movie,      // 电影
  TvShow,     // 剧集
  Other,      // C# 版「其他视频」（整层目录树，叶子才是 Video，AGENTS 规则 7c）
};

enum class LibrarySort
{
  Default = 0,   // 服务端默认
  Name,          // 标题
  DateAdded,     // 加入时间
  Year,          // 年份
  Rating,        // 评分
  LastPlayed,    // 最近播放
};

// 条目列表查询（Parameter Object + 轻量 Query Object）。
// 官方 body 的字段组合不是任意可拼的：首页/库根/分类/目录各有固定策略。调用方先用下面的
// Make* 工厂拿到完整 query，再只覆盖 page/sort/tags 这些用户选择。序列化集中在 services
// （`SerializeItemListBody`），屏不拼 `tags.type` / `exclude_grouped_video`。
struct ItemListQuery
{
  GuidScope scope = GuidScope::None;
  std::string guid;  // scope != None 时必填
  int page = 1;
  int pageSize = 50;
  LibrarySort sort = LibrarySort::DateAdded;  // 官方默认 create_time DESC
  bool ascending = false;
  std::vector<MediaType> types;  // 对应 tags.type；空 = 不加 type 过滤
  // 其余筛选标签；不要再放 "type"（type 只由 types 表达）。
  std::vector<std::pair<std::string, std::string>> tags;
  bool excludeGroupedVideo = false;
};

// 首页每库行：官方 `ItemReqParams`（home）——五类 + exclude + page_size 22。
inline ItemListQuery MakeHomeRowQuery(std::string guid)
{
  ItemListQuery query;
  query.scope = GuidScope::Ancestor;
  query.guid = std::move(guid);
  query.pageSize = 22;
  query.types = {MediaType::Directory, MediaType::Movie, MediaType::Video, MediaType::Tv,
                 MediaType::LiveChannel};
  query.excludeGroupedVideo = true;
  return query;
}

// 库根：官方 `MediaLibraryListActivity.H` 的 tags.type + `C1909o30` 默认 exclude=1。
inline ItemListQuery MakeLibraryRootQuery(std::string guid, LibraryKind kind)
{
  ItemListQuery query;
  query.scope = GuidScope::Ancestor;
  query.guid = std::move(guid);
  query.excludeGroupedVideo = true;
  switch (kind)
  {
  case LibraryKind::Others:
    query.types = {MediaType::Directory, MediaType::Video};
    break;
  case LibraryKind::Iptv:
    query.types = {MediaType::LiveChannel};
    break;
  default:
    query.types = {MediaType::Movie, MediaType::Tv, MediaType::Directory, MediaType::Video};
    break;
  }
  return query;
}

// 首页「分类」卡：官方 `CategoryListActivity` / `CategoryListViewModel` 的固定口径。
inline ItemListQuery MakeCategoryQuery(std::string_view classifyType)
{
  ItemListQuery query;
  query.scope = GuidScope::None;
  if (classifyType == "Movie")
  {
    query.types = {MediaType::Movie};
  }
  else if (classifyType == "TV")
  {
    query.types = {MediaType::Tv};
  }
  else if (classifyType == "LiveChannel")
  {
    query.types = {MediaType::LiveChannel};
    query.excludeGroupedVideo = true;
  }
  else if (classifyType == "Video")
  {
    query.types = {MediaType::Directory, MediaType::Video};
    query.excludeGroupedVideo = true;
  }
  else
  {
    query.types = {MediaType::Movie, MediaType::Tv, MediaType::Directory, MediaType::Video,
                   MediaType::LiveChannel};
    query.excludeGroupedVideo = true;
  }
  return query;
}

// 目录页：官方 `DirectoryListActivity` 移除 exclude，只用 parent_guid。
inline ItemListQuery MakeFolderQuery(std::string parentGuid)
{
  ItemListQuery query;
  query.scope = GuidScope::Parent;
  query.guid = std::move(parentGuid);
  return query;
}


// 追加（t97）：筛选标签分类。官方 `GET /v/api/v1/tag/list` 返回各分类的可用值，
// 名称映射来自 `GET /v/api/v1/tag/genres`（genres 是整数 id）。屏只画，不查。
struct FilterTagOption
{
  std::string key;    // 请求 `tags` 里用的值；空 = 「全部」（不放进 tags）
  std::string label;  // 显示文本
};

struct FilterGroup
{
  std::string key;    // type / genres / locate / decade / resolution / color_range / audio_type /
                      // recognition_status / watched
  std::string title;  // 影视类型 / 类型 / 国家和地区 / 发行年份 / 分辨率 / …
  std::vector<FilterTagOption> options;
};

// 筛选分组不是固定的表：官方 `C0235Is.e()` 按页面上下文（收藏 tab / 目录 / 分类 / IPTV）
// 决定哪些组存在、哪些组带「影视类型」。上下文显式传下去，服务端原始值才能按同一套规则
// 组包；别在屏或 services 里各自硬编码一份分组顺序。
struct FilterTagQuery
{
  std::string ancestorGuid;   // 媒体库根；收藏页为空
  std::string parentGuid;     // 目录页当前目录；收藏页为空
  bool favorite = false;
  std::string favoriteType;   // "" / Movie / TV / LiveChannel / Episode / Person
  bool folder = false;        // 目录页：官方 `str = "Video"`
  bool classify = false;      // 首页分类卡：不限定媒体库
  std::string classifyType;   // 分类卡的类型（Movie / TV / ...）
};

// ---------------- 扫码登录（两步：取 payload → 轮询状态） ----------------
struct QrTicket
{
  std::string ticketId;     // 后续轮询/取消用
  std::string qrText;       // 交给 IQrEncoder::Encode 的内容（不是图片）
  int expiresInSec = 120;   // 服务端给的过期时间；屏超时后必须停止轮询
};

enum class QrLoginStatus
{
  Pending = 0,   // 等待扫码
  Scanned,       // 已扫码，等待手机端确认
  // 已确认且登录成功：ISession 已写入。用户名已尽量取 `/user/info` 的服务端规范值，
  // 取不到（断网/服务端异常）时退回占位符 `(扫码)`，不阻断登录。
  Confirmed,
  Expired,       // 过期（屏应回到「重新生成二维码」）
  Cancelled,     // 本地取消
};

// ---------------- 会话与本地簿记 ----------------
class ISession
{
public:
  virtual ~ISession() = default;

  virtual std::string Host() const = 0;   // 不含 scheme
  virtual std::string User() const = 0;
  virtual bool HasToken() const = 0;
  // 当前会话 token 原值（启动校验要把它作为候选 token 显式传给 status/check）。
  virtual std::string Token() const = 0;
  virtual void Set(std::string host, std::string user, std::string token) = 0;
  // 对齐 C# 版：只删 token，保留 host/user（回归问题 N2）
  virtual void ClearToken() = 0;
  virtual void ClearAll() = 0;
};

struct ServerEntry
{
  std::string name;
  std::string host;
  uint16_t port = 0;
  std::string user;
  // 追加（issue #133）：手动添加（true）还是 mDNS 发现后保存（false）。
  // 对齐官方 VIDEO_SERVER_KEY.isFromLocal：选择服务器页只预填手动添加项，卡片角标也只给它们。
  bool fromLocal = true;
};

class IServerBook
{
public:
  virtual ~IServerBook() = default;
  virtual std::vector<ServerEntry> List() const = 0;      // 最多 8 条（对齐 C# 版）
  virtual void Add(ServerEntry const& entry) = 0;
  virtual void Remove(std::string const& host) = 0;
};

class IAccountBook
{
public:
  virtual ~IAccountBook() = default;

  // 一个已保存账号的登录凭据（选服务器复用旧 token 用，issue #61）。
  struct Credential
  {
    std::string user;
    std::string token;
  };

  virtual std::vector<std::string> List(std::string const& host) const = 0;
  virtual void Add(std::string const& host, std::string const& user) = 0;
  // t84 追加（additive）：带 token 的版本，切账号时把该账号 token 一并写入本地簿记。
  // 默认实现退回旧接口（丢弃 token），只用于兼容尚未接线的 mock；services 会保存 token。
  virtual void Add(std::string const& host, std::string const& user,
                   std::string const& token)
  {
    (void)token;
    Add(host, user);
  }
  // t100 追加（additive）：取该账号在簿记里的 token（账号页「切换到该账号」用）。
  // 返回空 = 簿记里没有可用 token（旧记录/未登录过），调用方应引导重新登录而不是硬切。
  virtual std::string TokenFor(std::string const& host, std::string const& user) const
  {
    (void)host;
    (void)user;
    return {};
  }
  // issue #61（additive）：该 host 下第一条带非空 token 的凭据。AccountStore 按「最近登录插最前」
  // 维护顺序，第一条即官方 ConnectDeviceActivity 取的 get(0)。默认实现遍历 List + TokenFor，
  // 旧 fake 不改也能编译（但拿不到 token，等价于无可复用凭据）。
  virtual Credential FirstCredential(std::string const& host) const
  {
    for (auto const& user : List(host))
    {
      std::string token = TokenFor(host, user);
      if (!token.empty()) return Credential{user, std::move(token)};
    }
    return {};
  }
  // issue #61（additive）：留卡清 token —— 账号卡保留在簿记里，只把 token 置空（切账号校验
  // 判定 token 失效时用，区别于选服务器路径的整卡 Remove）。默认实现无操作，旧 fake 可不实现；
  // services 与屏幕自测 fake 提供真实行为。
  virtual void ClearToken(std::string const& host, std::string const& user)
  {
    (void)host;
    (void)user;
  }
  virtual void Remove(std::string const& host, std::string const& user) = 0;
};

class ISearchHistory
{
public:
  virtual ~ISearchHistory() = default;
  virtual std::vector<std::string> List() const = 0;
  virtual void Add(std::string const& keyword) = 0;
  virtual void Clear() = 0;
};

// ---------------- 领域 API ----------------
class IVodApi
{
public:
  virtual ~IVodApi() = default;

  using ResultCallback = std::function<void(ApiResult)>;
  using SectionsCallback = std::function<void(ApiResult, std::vector<MediaSection>)>;
  using CardsCallback = std::function<void(ApiResult, std::vector<MediaCard>)>;
  // 列表页的「共 N 项」用服务端 total（官方 `tv_count` ← `plurals.movies_count_s`），
  // 翻页判据也要 `已加载 < total`（官方 `CW` mode 2 的语义），所以会分页的列表接口多回传一个 total。
  using PageCallback = std::function<void(ApiResult, std::vector<MediaCard> cards, int total)>;
  using DetailCallback = std::function<void(ApiResult, MediaDetail)>;
  using EpisodesCallback = std::function<void(ApiResult, std::vector<EpisodeItem>)>;
  using PersonsCallback = std::function<void(ApiResult, std::vector<PersonInfo>)>;
  using StreamsCallback = std::function<void(ApiResult, MediaStreams)>;
  using PlayUrlCallback = std::function<void(ApiResult, PlayUrl)>;
  using QrTicketCallback = std::function<void(ApiResult, QrTicket)>;
  using QrStatusCallback = std::function<void(QrLoginStatus)>;

  // token 失效统一出口：services 保证每个登录周期只处理一次（对齐 C# 版 AuthFailed + _authHandled）。
  // 屏收到后回登录屏即可，不要各自判 ApiResult::code。
  virtual void SetAuthFailedHandler(std::function<void()> handler) = 0;

  // 连接/会话
  // 成功后写入 ISession：token 先落盘，再补取 `/user/info` 的服务端规范用户名并写账号簿记；
  // 补名失败不阻断（保留调用方给的用户名）。
  virtual void LoginAsync(std::string const& host, std::string const& user,
                          std::string const& password, ResultCallback cb) = 0;   // 成功后写入 ISession
  // 扫码登录第 1 步：向服务端申请一个 QR ticket（屏拿到 qrText 交给 IQrEncoder 画码）
  virtual void BeginQrLoginAsync(std::string const& host, QrTicketCallback cb) = 0;
  // 扫码登录第 2 步：轮询状态（屏按 1.0 s 间隔轮询，直到 Confirmed/Expired/Cancelled；
  // 本地超时用 QrTicket::expiresInSec，超时后调 CancelQrLoginAsync 并停止轮询）
  virtual void PollQrLoginAsync(std::string const& host, std::string const& ticketId,
                                QrStatusCallback cb) = 0;
  virtual void CancelQrLoginAsync(std::string const& host, std::string const& ticketId) = 0;
  // 兼容入口：扫码已在手机端确认、拿到一次性 payload 后调用（不是轮询接口；新屏用上面两步）
  virtual void LoginByQrAsync(std::string const& host, std::string const& payload,
                              ResultCallback cb) = 0;
  virtual void GetServerVersionAsync(std::string const& host,
                                     std::function<void(ApiResult, std::string)> cb) = 0;
  virtual void LogoutAsync(ResultCallback cb) = 0;

  // issue #61：`POST /v/api/v1/user/status/check`（官方 VB.l），校验候选 token 是否仍有效。
  // host/token 显式给出：启动时是会话 token、切账号/选服务器时是簿记里别的账号的 token，
  // 不能依赖当前会话的 Authorization。无请求体；服务端回 {status,token,valid}，实现只把
  // `data.valid == true` 映射到 ApiResult::dataTrue（不消费返回的 token —— 该接口不续期）。
  // 内部按 suppressAuthFailed 发送：候选 token 撞上 -2 由调用方按三态处理，不触发全局
  // SetAuthFailedHandler（否则切别的账号时会先清掉当前会话）。回调仍在工作线程。
  virtual void CheckTokenAsync(std::string const& host, std::string const& token,
                               ResultCallback cb) = 0;

  // 浏览
  virtual void GetHomeSectionsAsync(SectionsCallback cb) = 0;
  // 媒体库列表（GET /mediadb/list）：只回库卡，不查条目。
  virtual void GetMediaLibrariesAsync(CardsCallback cb) = 0;
  // 条目列表：scope 决定 ancestor_guid / parent_guid / 不带 guid；type/exclude 由 Make* 工厂
  // 决定。目录页用 `MakeFolderQuery`（parent_guid，AGENTS 规则 7c）。
  virtual void GetItemsAsync(ItemListQuery const& query, PageCallback cb) = 0;
  // 详情：只对 `MediaCard::isFolder == false` 的条目调用；目录条目调它只会拿到空壳
  virtual void GetItemDetailAsync(std::string const& guid, DetailCallback cb) = 0;
  virtual void GetSeasonsAsync(std::string const& guid, CardsCallback cb) = 0;
  virtual void GetEpisodesAsync(std::string const& seasonGuid, EpisodesCallback cb) = 0;
  virtual void GetPersonAsync(std::string const& guid,
                              std::function<void(ApiResult, PersonInfo)> cb) = 0;
  // 人物页下面三段「作为演员 / 作为导演 / 作为编剧」：官方按 `person/item/list` 的 `job` 过滤
  // （`Actor`/`Director`/`Writer`，其它值等于不过滤）。空 job = 这个人的全部作品。
  virtual void GetPersonWorksAsync(std::string const& personGuid, std::string const& job, int page,
                                   int pageSize, CardsCallback cb) = 0;
  virtual void SearchAsync(std::string const& keyword,
                           std::function<void(ApiResult, std::vector<MediaCard>)> cb) = 0;

  // 播放与记录
  // `play/info` 带 5 个 guid（官方 `PlayInfoRequest`）：详情页选的音轨/字幕一并上报，
  // 由服务端决定出流；回包的 `subtitleGuid` 是权威值（见 `PlayInfoRequest` 的说明）。
  // 起播后不要再自己切一次轨：服务端不知道用户选了什么，下次打开又回到默认（官方不做这件事）。
  virtual void GetPlayUrlAsync(PlayInfoRequest const& request, PlayUrlCallback cb) = 0;
  virtual void SetWatchedAsync(std::string const& guid, bool watched, ResultCallback cb) = 0;
  virtual void SetFavoriteAsync(std::string const& guid, bool favorite, ResultCallback cb) = 0;
  // issue #86：按条目保存片头/片尾跳过时长（官方 `VB.x`）。成功时 `code==0`；失败按业务错误处理
  // （屏弹「设置失败」或服务端 msg）。实现方不负责改本地 `PlayUrl`，由调用屏保存成功后自行更新。
  virtual void SetPlayConfigAsync(PlayConfig const& config, ResultCallback cb) = 0;
  virtual void GetPlayListAsync(CardsCallback cb) = 0;   // 继续观看
  virtual void RemovePlayRecordAsync(std::string const& guid, ResultCallback cb) = 0;
  // t108 追加：播放进度上报（官方每 15 s + 起播/暂停/恢复/seek/退出各一次）。
  // 失败只记日志、不弹错（进度不是关键路径）。
  // 这条请求不得触发「token 失效 → 回登录屏」：实现内部按「抑制 authFailed」发送，
  // 否则心跳撞上过期 token 会把正在播的影片踢掉（C# `SuppressAuthFailed` 同思路）。
  virtual void ReportPlayRecordAsync(PlayRecordReport const& report, ResultCallback cb) = 0;

  // ---- t81 追加（append-only） ----
  // 服务器展示名：`GET /sys/config` 的 `server_name`（ServerAddPage.xaml.cs:305-321、LoginPage.xaml.cs:220-229）。
  // 不要用 GetServerVersionAsync 代替：那个是登录协议版本（FnApiClient.cs:275），两者语义不同。
  virtual void GetServerConfigAsync(std::string const& host,
                                    std::function<void(ApiResult, std::string serverName)> cb) = 0;
  // 收藏总数（首页收藏卡计数，FnApiClient.cs:535）
  virtual void GetFavoriteSumAsync(std::function<void(ApiResult, int count)> cb) = 0;
  // 收藏列表（FnApiClient.cs:521-533）：type 由调用方给（如 "Movie"/"TV"），分页/排序同目录列表。
  // 排序走 body 的 `sort_column`/`sort_type`（官方 `C1909o30.c` 的默认字段），可选值见
  // `C0234Ir.T()`：Movie/TV 全四种，LiveChannel/Episode/全部只有 create_time+title，Person 只有
  // create_time。`LibrarySort::Default` 时退回服务端默认（create_time/DESC）。
  // tags 走 body 的 `tags`（官方 `C1909o30.d`）：收藏页每个筛选标签选中后由
  // `C2794yN.a()` → `MoviesViewModel.o(tag, group)` 写进去，不传筛选界面就完全不生效。
  virtual void GetFavoriteListAsync(std::string const& type, int page, int pageSize,
                                    LibrarySort sort, bool ascending,
                                    std::vector<std::pair<std::string, std::string>> const& tags,
                                    PageCallback cb) = 0;
  // 当前账号信息（AccountPage 的 username/admin，FnApiClient.cs:319-329）
  virtual void GetUserInfoAsync(std::function<void(ApiResult, UserInfo info)> cb) = 0;
  // issue #63（append-only）：语言偏好写回（`POST /v/api/v1/user/info`）。返回体不解析，
  // code=0 即成功；失败语义（toast、不改选中态）由调用方处理。
  virtual void UpdateUserLanguageAsync(UserLanguageUpdate const& update, ResultCallback cb) = 0;
  // issue #63（append-only）：服务器信息（`GET /v/api/v1/server/info`，官方 VB.b0）。
  // 设置页按 supported_languages 过滤语言选项。
  using ServerInfoCallback = std::function<void(ApiResult, ServerInfo info)>;
  virtual void GetServerInfoAsync(ServerInfoCallback cb) = 0;
  // issue #62（append-only）：账号级列表偏好读（`POST /v/api/v1/user/getData`，官方 VB.Q）。
  // 服务端回 `{key, mdb_guid, value}`（value 是序列化的 JSON 字符串）；没有记录时 code=-6 Not Found，
  // 此时 setting.hasValue=false、result.code=-6，调用方按默认处理。回调在工作线程。
  virtual void GetAccountSettingAsync(std::string const& key, std::string const& mdbGuid,
                                      AccountSettingCallback cb) = 0;
  // issue #62（append-only）：账号级列表偏好写（`POST /v/api/v1/user/setData`，官方 VB.c0）。
  // body 是 `{key, mdb_guid, value}`（value 为整条 JSON 字符串，由调用方先合并旧值）。
  // 返回体不解析，code=0 即成功；官方失败语义：外观卡片开关弹「操作失败」、其余静默。
  virtual void SetAccountSettingAsync(AccountSetting const& setting, ResultCallback cb) = 0;
  // 详情页演职员（`POST /v/api/v1/person/list/{guid}`，FnApiClient.cs:631）
  virtual void GetActorListAsync(std::string const& guid, PersonsCallback cb) = 0;
  // 详情页下半部分（官方 `GET /v/api/v1/stream/list/<guid>`）：视频/音频/字幕 + 文件信息。
  virtual void GetMediaStreamsAsync(std::string const& guid, StreamsCallback cb) = 0;

  // 播放页专用：额外按媒体文件 guid 过滤（官方 `MediaStreamInfoModel.subtitleData(guid)` /
  // `audioData(guid)`，视频/文件按 `guid` 匹配）。同一部片有多个媒体文件时，`stream/list`
  // 会把每个文件的轨道都返回，不过滤就会出现重复字幕/音轨。
  // `mediaGuid` 空 = 按首个视频流的 `media_guid` 过滤（官方详情页 `MoviesViewModel.j` 的兜底）；
  // 播放页用它先预拉一次，`play/info` 回包选了别的文件时再用回包的 `media_guid` 重拉。
  // 默认实现忽略 `mediaGuid` 直接退回上面那条，旧实现者不改也能编译。
  virtual void GetMediaStreamsForMediaAsync(std::string const& guid, std::string const& mediaGuid,
                                            StreamsCallback cb)
  {
    (void)mediaGuid;
    GetMediaStreamsAsync(guid, std::move(cb));
  }

  // ISO639 语言码 → 中文显示名（官方 `SK.w` → `/v/api/v1/tag/iso6392` + `/tag/iso6391`，
  // 实测这台服务器 558 + 185 条，App 启动时拉全表并落盘 `iso_language_storage_zh-CN`）。
  // 返回 `{code → 中文名}`；实现方应缓存到 LocalState（`lang.json`），首次之后不再发请求。
  // 默认实现回空表，屏必须能容忍空表并退回内置兜底，旧实现者不改也能编译。
  using LanguageTableCallback =
      std::function<void(ApiResult, std::map<std::string, std::string> names)>;
  virtual void GetLanguageTableAsync(LanguageTableCallback cb)
  {
    if (cb) cb(ApiResult{true, 0, {}, false}, {});
  }

  // ---- t97 追加（append-only）----
  // 筛选标签分类：`GET /v/api/v1/tag/list?ancestor_guid=&parent_guid=&is_favorite=0&type=`，
  // 名称映射走 `GET /v/api/v1/tag/genres`（genres 是整数 id）。官方在媒体库/目录/收藏三种
  // 列表里都用它构造分组；收藏页的分组规则见 `C0235Is.e()`（类型/空组/观看状态都按 tab 变）。
  using FilterGroupsCallback = std::function<void(ApiResult, std::vector<FilterGroup>)>;
  virtual void GetFilterTagsAsync(FilterTagQuery const& query, FilterGroupsCallback cb) = 0;

  // ---- t101 追加（append-only）----
  // 分类计数：`GET /v/api/v1/mediadb/sum` → `{ total, movie, tv, live, video, favorite, <库 guid>: n }`。
  // 首页「分类」行的 6 张卡（收藏/全部/电影/电视节目/直播/其他）上的数字就是这张表；
  // 键名一律小写，屏用自己的枚举取值。
  using CategorySumCallback = std::function<void(ApiResult, std::map<std::string, int> sums)>;
  virtual void GetCategorySumAsync(CategorySumCallback cb) = 0;

  // ---- t109 追加（append-only）：分辨率切换 ----
  // 清晰度档位列表：`POST /v/api/v1/play/quality {"media_guid": ...}`（官方 `VB.M`）。
  // 返回按服务端顺序；空数组 = 没有转码档位（纯直连，分辨率页只显示「原画」）。
  // 请求体用 media_guid（不是 item guid）：`VideoDataController.getMediaGuid()`，即 play/info 的 media_guid。
  using QualitiesCallback = std::function<void(ApiResult, std::vector<PlayQuality>)>;
  virtual void GetPlayQualitiesAsync(std::string const& mediaGuid, QualitiesCallback cb) = 0;

  // 取/切清晰度流：`POST /v/api/v1/play/play`（官方 `VB.e`），回包是 HLS 转码的 `play_link`。
  // resolution 为空 = 原画：不发 play/play，直接回 `media/range/<mediaGuid>`（官方 `PlayPlayModel.getPlayUrl`
  // 的 original 分支），`startTimestamp` 交给播放层 seek（服务端的 HLS 不理 start_timestamp）。
  // 其余字段留空：起播沿用 play/info 的音轨/字幕默认值（官方 `C1856nU` 的取值），
  // 运行中换轨走 SelectAudio / SelectSubtitle，不重新建会话。
  virtual void GetPlayStreamAsync(std::string const& mediaGuid, std::string const& videoGuid,
                                  std::string const& audioGuid, std::string const& subtitleGuid,
                                  std::string const& resolution, int64_t bitrate,
                                  int64_t startTimestampMs, std::function<void(ApiResult, PlayStream)> cb) = 0;

  // issue #104 追加（additive）：带 `video_encoder` 的 9 参重载，默认忽略编码转发到上面的 8 参版本。
  // 只在新建转码会话（play/play）时生效；服务端只认蛇形 `video_encoder`，可选值 `hevc` / `h264`
  // （`h265` 等回 8192 `TRIM_ERROR_PARAM_ERROR`）。空串 = 不传字段（与官方 `C1856nU` 的 null 一致）。
  // 原地切档（media/p resetQuality）只有 resolution/bitrate，沿用会话已有编码。
  virtual void GetPlayStreamAsync(std::string const& mediaGuid, std::string const& videoGuid,
                                  std::string const& audioGuid, std::string const& subtitleGuid,
                                  std::string const& resolution, int64_t bitrate,
                                  int64_t startTimestampMs, std::string const& videoEncoder,
                                  std::function<void(ApiResult, PlayStream)> cb)
  {
    (void)videoEncoder;
    GetPlayStreamAsync(mediaGuid, videoGuid, audioGuid, subtitleGuid, resolution, bitrate,
                       startTimestampMs, std::move(cb));
  }

  // t110 追加：原地切清晰度（官方 `C1264gb.f` 的唯一路径）。
  // `POST /v/api/v1/media/p` + `req="media.resetQuality"`，body 是 `PlayQualityReqParams`：
  // `playLink`（play/play 返回的相对路径原样）+ `startTimestamp`（秒）+ `quality{resolution,bitrate}`
  // + `clearCache`。服务端在同一会话里重写 `preset.m3u8`，不新建转码会话。
  // 与 GetPlayStreamAsync 的区别：那条每次新建会话（新 hash），这条复用已有会话 ——
  // 「切档后黑屏 / 分片拉不到」的根因正是新会话在服务端要冷启动。
  using QualityResetCallback = std::function<void(ApiResult, QualityResetResult)>;
  virtual void ResetPlayQualityAsync(std::string const& playLink, int64_t startTimestampMs,
                                     std::string const& resolution, int64_t bitrate,
                                     QualityResetCallback cb) = 0;

  // issue #95/#96 追加：`POST /v/api/v1/stream`（官方 `VB.o` + `PlayerViewModel.q`）。
  // 请求体 `StreamInfoParams`：`media_guid` + `ip`（本机 device_uuid）+ 固定
  // `header: {"User-Agent":["trim_player"]}` + `level: 1`（实测 level=0 不回直连档位）。
  // 播放页在 `play/info` 之后调用：`direct_link_qualities` 非空 = 云盘直连（STRM 恒直连，
  // 其他云盘类型按偏好 `trim_cloud_play_<type>`）；否则维持 `media/range` 直连。
  // 失败（旧服务端 501、业务码 -7015 等）由调用方决定回退或提示，这里只透传 `ApiResult`。
  using PlayStreamInfoCallback = std::function<void(ApiResult, PlayStreamInfo)>;
  virtual void GetPlayStreamInfoAsync(std::string const& mediaGuid, PlayStreamInfoCallback cb) = 0;

  // ---- 字幕（append-only）----
  // 在线搜索：`POST /v/api/v1/subtitle/search {lan, media_guid}`（官方 `VB.c`）。
  // `lan` 只认 `zh-CN` / `en` 两个值（官方 `AbstractC2440uD.a`，搜索框的下拉就这两项）。
  using SubtitleSearchCallback =
      std::function<void(ApiResult, std::string lan, std::vector<SubtitleSearchResult>)>;
  virtual void SearchSubtitlesAsync(std::string const& mediaGuid, std::string const& lan,
                                    SubtitleSearchCallback cb) = 0;

  // 下载一条搜索结果：`POST /v/api/v1/subtitle/download {media_guid, trim_id, sync_download:0}`
  // （官方 `VB.A`）。回包是可直接播放的 `SubtitleStream`（含 guid/url/format）。
  using SubtitleDownloadCallback = std::function<void(ApiResult, SubtitleTrack)>;
  virtual void DownloadSubtitleAsync(std::string const& mediaGuid, std::string const& trimId,
                                     SubtitleDownloadCallback cb) = 0;

  // 剧集批量预下载：`POST /v/api/v1/subtitle/predownload {media_guid, subtitle_guid}`（官方 `VB.W`）。
  // 只在「为其他集下载相似字幕」时用；回包只有成功/失败。
  virtual void PreDownloadSubtitleAsync(std::string const& mediaGuid,
                                        std::string const& subtitleGuid, ResultCallback cb) = 0;

  // 把 NAS 上的字幕文件标记为该媒体的外挂字幕：`PUT /v/api/v1/subtitle/mark {media_guid, filepaths}`
  // （官方 `VB.e0`）。回包是标记后的 `SubtitleStream`。
  virtual void MarkNasSubtitleAsync(std::string const& mediaGuid, std::string const& filePath,
                                    SubtitleDownloadCallback cb) = 0;

  // 删除外挂字幕：`DELETE /v/api/v1/subtitle/del {subtitle_guid, label}`（官方 `VB.n`，带 body）。
  // `label` 官方传 `languageName`，只用于服务端提示文案。
  virtual void DeleteSubtitleAsync(std::string const& subtitleGuid, std::string const& label,
                                   ResultCallback cb) = 0;

  // 拉外挂字幕文件字节：`GET /v/api/v1/subtitle/dl/{guid}`（官方 `VB.I`，`@Streaming`）。
  // 返回原始字节，由调用方落盘成播放器能读的本地文件（官方路径 `filesDir/<trimId|guid>/<title>.<format>`）。
  using SubtitleFileCallback = std::function<void(ApiResult, std::vector<uint8_t>)>;
  virtual void FetchSubtitleFileAsync(std::string const& subtitleGuid,
                                      SubtitleFileCallback cb) = 0;

  // ---- NAS 目录浏览（播放页「添加 NAS 字幕文件」用）----
  // `POST /v/api/v1/server/path {path}`（官方 `VB.a` / `SubtitleListRequest`）。
  // 回包是该目录下的条目（目录带 files[]），官方 `AuthDirList` 的字段子集。
  // 空 path = 服务器根；条目里的 path 是绝对路径（可直接传给 MarkNasSubtitleAsync）。
  struct ServerDirEntry
  {
    std::string path;
    std::string filename;
    bool isDir = false;
  };
  using ServerPathCallback =
      std::function<void(ApiResult, std::vector<ServerDirEntry> entries)>;
  virtual void ListServerPathAsync(std::string const& path, ServerPathCallback cb) = 0;

  // 切字幕：`POST /v/api/v1/media/p` + `req="media.resetSubtitle"`（官方 `VB.S`）。
  // `subtitleIndex`：外挂/关闭/extra_file 传 -1，内置轨传 `SubtitleTrack.index`（null → 0）。
  // `startTimestampMs` 用当前播放位置；`playLink` 是 play/play 的 `play_link` 原样（空则调用方应报「切换字幕失败」）。
  using SubtitleResetCallback = std::function<void(ApiResult, SubtitleResetResult)>;
  virtual void ResetSubtitleAsync(std::string const& playLink, int64_t startTimestampMs,
                                  int subtitleIndex, SubtitleResetCallback cb) = 0;

  // ---- 音频 ----
  // 切音轨：`POST /v/api/v1/media/p` + `req="media.resetAudio"`（官方 `VB.y` / `ResetAudioReqParams`）。
  // 只在 HLS/转码会话里用：直连播放（`media/range`）的切轨是纯客户端行为
  // （播放层 PLAYER_SET_AUDIOSTREAM），不打这个接口（官方 `PlayerActivity.F` 分支 A）。
  // body：`audioEncoder` 恒为空串（官方就这么发，服务端不用它）、`audioIndex` = 服务端轨道号
  // （null → -1）、`startTimestamp`（秒 —— 官方 `SeekController.getCurrentPosition()` 已 /1000）、
  // `playLink` = play/play 的 `play_link` 原样。回包 `result`/`updateM3U8`。
  using AudioResetCallback = std::function<void(ApiResult, SubtitleResetResult)>;
  virtual void ResetAudioAsync(std::string const& playLink, int64_t startTimestampMs,
                               int audioIndex, AudioResetCallback cb) = 0;

  // ---- 播放信息面板 ----
  // 转码统计：`POST /v/api/v1/media/p` + `req="media.transcodeStatis"`（官方 `VB.z`）。
  // body 只有两个字段：`playLink`（play/play 的 `play_link` 原样，**相对路径**）与 `req`。
  // 官方只在**转码会话**发起（原画/网盘直连不发），面板可见期间每 30 秒重发一次；
  // 失败不隐藏列 B，而是把丢帧/坏帧置 0、转码帧率置空。
  // 回包 8 个字段 + video/audio 两个子对象，缺字段按 `-1` / 空串透出（由屏决定显示「-」还是隐藏）。
  using TranscodeStatisCallback = std::function<void(ApiResult, TranscodeStatis)>;
  virtual void TranscodeStatisAsync(std::string const& playLink,
                                    TranscodeStatisCallback cb) = 0;
};

// services 成员实现；屏幕层经 IUiServices 拿不到它，由 host 注入到屏上下文（见 UiHost.h 的 ScreenContext）
std::unique_ptr<IVodApi> CreateVodApi(IUiServices& services, ISession& session);
std::unique_ptr<ISession> CreateSession(IUiServices& services);
std::unique_ptr<IServerBook> CreateServerBook(IUiServices& services);
std::unique_ptr<IAccountBook> CreateAccountBook(IUiServices& services);
std::unique_ptr<ISearchHistory> CreateSearchHistory(IUiServices& services);

} // namespace ui
