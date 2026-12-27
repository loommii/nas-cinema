// SPDX-License-Identifier: AGPL-3.0-or-later
// IVodApi 实现。见 VodApi.h。

#include "ui/services/VodApi.h"

#include "ui/services/Json.h"
#include "ui/services/ModelMapper.h"
#include "ui/services/Qr.h"
#include "ui/services/SessionFacade.h"
#include "ui/services/Stores.h"
#include "ui/services/TextUtil.h"

#include "Log.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>

namespace ui::services
{
namespace
{

// 图片宽度按用途分开，别用一个「背景宽度」兼顾所有：
//   · 卡片海报 400：官方 `Oh0.g0` 默认值（`item_movies` 260 宽，400 已有 1.5× 余量）；
//   · 详情背景 1920：官方 `Oh0.g(1920, url)` + Glide 目标 1920×1080，必须与画布同宽，
//     否则服务端按 800 返回、屏上 2.4× 放大（对比度与锐度都会掉）；
//   · 标题 Logo 800：官方给 400（`Oh0.g0` 默认），这里给 800 —— logo 最多画到 1000×165，
//     400 宽的宽幅字标放大后会糊，这是我们比官方清楚的一处，保持。
constexpr int kCardPosterWidth = 400;
constexpr int kBackdropWidth = 1920;
constexpr int kLogoWidth = 800;
constexpr char kLoginV2MinVersion[] = "0.9.5";

ui::ApiResult ToUiResult(ApiResult const& result)
{
  ui::ApiResult out;
  out.transportOk = result.transportOk;
  out.code = result.code;
  out.message = !result.msg.empty() ? result.msg : result.error;
  out.authExpired = result.IsAuthFailure();
  out.dataTrue = result.Data() != nullptr && result.Data()->AsBool();
  return out;
}

ApiResult MakeSuccess()
{
  ApiResult result;
  result.transportOk = true;
  result.status = 200;
  result.code = 0;
  return result;
}

ApiResult MakeFailure(std::string message, int code = -1)
{
  ApiResult result;
  result.transportOk = true;
  result.status = 200;
  result.code = code;
  result.msg = std::move(message);
  return result;
}

ui::ApiResult MakeUiFailure(std::string message, int code = -1)
{
  ui::ApiResult result;
  result.transportOk = true;
  result.code = code;
  result.message = std::move(message);
  return result;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b)
{
  if (a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i)
  {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  }
  return true;
}

std::string BuildPosterUrl(std::string const& baseUrl, std::string const& path, int width)
{
  if (baseUrl.empty() || path.empty())
    return std::string();
  return BuildImageUrl(baseUrl, path, width);
}

int ParseYear(std::string const& releaseDate);

std::string BestBadge(std::vector<std::string> const& resolutions)
{
  // 与 CardBadges.cs:147-171 完全一致：4K > 1080P > 720P，字符串就是这三个。
  bool has4k = false;
  bool has1080 = false;
  bool has720 = false;
  for (auto const& raw : resolutions)
  {
    std::string lower = raw;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.find("4k") != std::string::npos || lower.find("2160") != std::string::npos)
      has4k = true;
    else if (lower.find("1080") != std::string::npos)
      has1080 = true;
    else if (lower.find("720") != std::string::npos)
      has720 = true;
  }
  if (has4k)
    return "4K";
  if (has1080)
    return "1080P";
  if (has720)
    return "720P";
  return std::string();
}

std::string BestPosterPath(MediaItem const& item)
{
  if (!item.poster.empty())
    return item.poster;
  if (!item.posterList.empty())
    return item.posterList.front();
  if (!item.posters.empty())
    return item.posters;
  return item.backdrop;
}

ui::MediaCard MakeCard(MediaItem const& item, std::string const& baseUrl)
{
  ui::MediaCard card;
  card.guid = item.guid;
  card.title = item.title;
  card.posterUrl = BuildPosterUrl(baseUrl, BestPosterPath(item), kCardPosterWidth);
  for (auto const& poster : item.posterList)
    card.posterList.push_back(BuildPosterUrl(baseUrl, poster, kCardPosterWidth));
  card.isFolder = item.IsDirectory();
  card.badge = BestBadge(item.resolutions);
  card.durationSec = item.duration;
  card.rating = item.voteAverage;
  card.watched = item.watched;
  card.year = ParseYear(item.releaseDate);
  // t101：官方卡片按类型画副标题、按 resolutions 画清晰度角标
  card.type = item.type;
  card.resolutions = item.resolutions;
  card.seasonNumber = item.seasonNumber > 0 ? item.seasonNumber : 0;
  card.episodeNumber = item.episodeNumber > 0 ? item.episodeNumber : 0;
  card.numberOfEpisodes = item.numberOfEpisodes;
  return card;
}

ui::MediaCard MakePlayRecordCard(PlayRecord const& record, std::string const& baseUrl)
{
  ui::MediaCard card;
  card.guid = record.guid;
  // 官方续播卡：Episode 用 tv_title，其它用 title（`GA.onBindViewHolder`）。
  card.title = (record.type == "Episode" && !record.tvTitle.empty()) ? record.tvTitle : record.title;
  card.posterUrl = BuildPosterUrl(baseUrl, record.poster.empty() ? record.backdrop : record.poster,
                                  kCardPosterWidth);
  // 官方续播卡底部进度条：`ts / duration`（没有总时长就不画）。
  if (record.duration > 0)
    card.progressPercent =
        std::max(0, std::min(100, record.ts * 100 / record.duration));
  card.type = record.type;
  card.parentGuid = record.parentGuid;
  card.favorite = record.favorite;
  card.mediaGuid = record.mediaGuid;
  card.resolutions = record.resolutions;
  card.watched = record.watched;
  card.seasonNumber = record.seasonNumber;
  card.episodeNumber = record.episodeNumber;
  card.numberOfEpisodes = record.numberOfEpisodes;
  return card;
}

// 官方排序字段（`Yh0.H(boolean)`）：create_time / vote_average / sort_title / release_date。
// 是 `sort_title` 而不是 `title`：`title` 服务端按默认序返回，只有 `sort_title` 才真按标题排。
std::string SortColumn(ui::LibrarySort sort)
{
  switch (sort)
  {
  case ui::LibrarySort::Name:
    return "sort_title";
  case ui::LibrarySort::Default:
  case ui::LibrarySort::DateAdded:
    return "create_time";
  case ui::LibrarySort::Year:
    return "release_date";
  case ui::LibrarySort::Rating:
    return "vote_average";
  default:
    return std::string();
  }
}

std::string SortType(ui::LibrarySort sort, bool ascending)
{
  // 官方 C1909o30 默认 create_time/DESC；Default 不能写空串，否则请求体与官方不一致。
  if (sort == ui::LibrarySort::Default)
    return "DESC";
  return ascending ? "ASC" : "DESC";
}

// 唯一的 item/list body 编码器。`ItemListQuery::types` 是 tags.type 的唯一来源；
// 旧调用若在 tags 里混入 "type"，这里跳过，去重由调用方/自测保证。
std::string SerializeItemListBody(ui::ItemListQuery const& query)
{
  JsonWriter writer;
  writer.BeginObject();
  if (query.scope == ui::GuidScope::Ancestor && !query.guid.empty())
    writer.Key("ancestor_guid").String(query.guid);
  else if (query.scope == ui::GuidScope::Parent && !query.guid.empty())
    writer.Key("parent_guid").String(query.guid);
  writer.Key("page").Int(query.page);
  writer.Key("page_size").Int(query.pageSize);
  writer.Key("sort_column").String(SortColumn(query.sort));
  writer.Key("sort_type").String(SortType(query.sort, query.ascending));

  bool hasOtherTags = false;
  for (auto const& tag : query.tags)
  {
    if (tag.first != "type")
    {
      hasOtherTags = true;
      break;
    }
  }
  if (!query.types.empty() || hasOtherTags)
  {
    // 官方 `ItemTags`：type 是字符串数组、genres 是整数、其余是字符串。
    writer.Key("tags");
    writer.BeginObject();
    if (!query.types.empty())
    {
      writer.Key("type");
      writer.BeginArray();
      for (auto type : query.types)
        writer.String(ui::MediaTypeName(type));
      writer.EndArray();
    }
    for (auto const& tag : query.tags)
    {
      if (tag.first == "type")
        continue;
      if (tag.first == "genres")
        writer.Key(tag.first).Int(std::atoll(tag.second.c_str()));
      else
        writer.Key(tag.first).String(tag.second);
    }
    writer.EndObject();
  }
  if (query.excludeGroupedVideo)
    writer.Key("exclude_grouped_video").Int(1);
  writer.EndObject();
  return writer.Build();
}


std::string GuidBody(std::string const& guid)
{
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("item_guid").String(guid);
  writer.EndObject();
  return writer.Build();
}

// `play/info` 的请求体（官方 `PlayInfoRequest`，5 个 guid）。
// 空串字段一律省略：服务端对缺省字段沿用自己记的值（官方 Gson 序列化 null 时同样省略）。
std::string PlayInfoBody(ui::PlayInfoRequest const& request)
{
  JsonWriter writer;
  writer.BeginObject();
  if (!request.itemGuid.empty()) writer.Key("item_guid").String(request.itemGuid);
  if (!request.mediaGuid.empty()) writer.Key("media_guid").String(request.mediaGuid);
  if (!request.videoGuid.empty()) writer.Key("video_guid").String(request.videoGuid);
  if (!request.audioGuid.empty()) writer.Key("audio_guid").String(request.audioGuid);
  if (!request.subtitleGuid.empty()) writer.Key("subtitle_guid").String(request.subtitleGuid);
  writer.EndObject();
  return writer.Build();
}

std::string ReadValidFlag(ui::IJsonValue const* data)
{
  // 缺字段按 true；字段存在时只有布尔 true 才算有效（C# 对 null 也按 false 处理）。
  if (!data || !data->IsObject())
    return std::string();
  auto const* valid = data->Find("valid");
  if (!valid)
    return std::string();
  return valid->AsBool() ? std::string() : std::string("账号不可用（valid=false）");
}

int ParseYear(std::string const& releaseDate)
{
  if (releaseDate.size() < 4)
    return 0;
  int year = 0;
  for (int i = 0; i < 4; ++i)
  {
    if (releaseDate[i] < '0' || releaseDate[i] > '9')
      return 0;
    year = year * 10 + (releaseDate[i] - '0');
  }
  return year;
}

struct HomeState
{
  std::mutex mutex;
  size_t pending = 0;
  std::vector<ui::MediaSection> sections;
  ui::ApiResult result;
  ui::IVodApi::SectionsCallback callback;

  void FinishIfDone()
  {
    bool done = false;
    ui::ApiResult resultCopy;
    std::vector<ui::MediaSection> sectionsCopy;
    ui::IVodApi::SectionsCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (pending != 0)
        return;
      done = true;
      resultCopy = result;
      sectionsCopy = sections;
      cb = callback;
    }
    if (done && cb)
      cb(resultCopy, std::move(sectionsCopy));
  }
};

} // namespace

VodApiImpl::VodApiImpl(ui::IUiServices& services, ui::ISession& session,
                       AuthxCredentials credentials)
    : m_services(services),
      m_session(session),
      m_apiKey(std::move(credentials.apiKey)),
      m_apiSecret(std::move(credentials.apiSecret))
{
  m_lastToken = CurrentToken();
}

void VodApiImpl::SetAuthFailedHandler(std::function<void()> handler)
{
  m_authGate.SetHandler(std::move(handler));
}

std::string VodApiImpl::CurrentBaseUrl() const
{
  return ToBaseUrl(m_session.Host());
}

std::string VodApiImpl::CurrentToken() const
{
  std::string token;
  if (m_services.Storage().GetString(kKeyToken, token))
    return token;
  return std::string();
}

void VodApiImpl::NotifyTokenIfChanged()
{
  const std::string token = CurrentToken();
  {
    std::lock_guard<std::mutex> lock(m_tokenMutex);
    if (token == m_lastToken)
      return;
    m_lastToken = token;
  }
  m_authGate.Reset();
}

void VodApiImpl::SendWith(std::string baseUrl, std::string method, std::string path,
                          std::string body, bool withToken,
                          std::function<void(ApiResult)> cb, bool suppressAuthFailed,
                          std::optional<std::string> explicitToken)
{
  if (baseUrl.empty())
  {
    ApiResult result;
    result.transportOk = false;
    result.error = "服务器地址为空";
    cb(std::move(result));
    return;
  }

  ApiSession api;
  api.host = std::move(baseUrl);
  if (explicitToken.has_value())
    api.token = std::move(*explicitToken);
  else
    api.token = withToken ? CurrentToken() : std::string();
  api.authx = Authx(AuthxCredentials{m_apiKey, m_apiSecret});
  const std::string requestToken = api.token;

  BuiltRequest built = BuildApiRequest(api, method, path, body);
  if (!built.ok)
  {
    ApiResult result;
    result.transportOk = false;
    result.error = built.error;
    cb(std::move(result));
    return;
  }

  ui::HttpRequest request;
  request.method = built.spec.method;
  request.url = built.spec.url;
  request.headers = built.spec.headers;
  request.body = built.spec.body;
  request.timeoutMs = built.spec.timeoutMs;

  auto self = this;
  m_services.Http().SendAsync(request, [self, requestToken, suppressAuthFailed,
                                        cb = std::move(cb)](ui::HttpResponse&& response) mutable {
    ApiResult parsed = ParseApiResponse(response.transportOk, response.status,
                                        std::move(response.body), std::move(response.error));
    self->NotifyTokenIfChanged();
    self->m_authGate.Handle(parsed, requestToken, self->CurrentToken(), suppressAuthFailed);
    cb(std::move(parsed));
  });
}

void VodApiImpl::SendSuppressed(std::string path, std::string body,
                                std::function<void(ApiResult)> cb)
{
  SendWith(CurrentBaseUrl(), "POST", std::move(path), std::move(body), true, std::move(cb),
           true);
}

void VodApiImpl::Send(std::string method, std::string path, std::string body,
                      std::function<void(ApiResult)> cb)
{
  SendWith(CurrentBaseUrl(), std::move(method), std::move(path), std::move(body), true,
           std::move(cb));
}

// 二进制端点（字幕文件）：响应体不是 JSON，不能进 ParseApiResponse。
// 只看 HTTP 层是否成功；业务错误由调用方按空字节处理（官方 `VB.I` 也是裸 Call<ResponseBody>）。
void VodApiImpl::SendBinary(std::string method, std::string path,
                            std::function<void(ApiResult, std::string)> cb)
{
  const std::string baseUrl = CurrentBaseUrl();
  if (baseUrl.empty())
  {
    ApiResult result;
    result.transportOk = false;
    result.error = "服务器地址为空";
    cb(std::move(result), std::string());
    return;
  }

  ApiSession api;
  api.host = baseUrl;
  api.token = CurrentToken();
  api.authx = Authx(AuthxCredentials{m_apiKey, m_apiSecret});

  BuiltRequest built = BuildApiRequest(api, method, path, std::string());
  if (!built.ok)
  {
    ApiResult result;
    result.transportOk = false;
    result.error = built.error;
    cb(std::move(result), std::string());
    return;
  }

  ui::HttpRequest request;
  request.method = built.spec.method;
  request.url = built.spec.url;
  request.headers = built.spec.headers;
  request.timeoutMs = built.spec.timeoutMs;

  auto self = this;
  const std::string requestToken = api.token;
  m_services.Http().SendAsync(
      request, [self, requestToken, cb = std::move(cb)](ui::HttpResponse&& response) mutable {
        ApiResult result;
        result.transportOk = response.transportOk;
        result.status = response.status;
        result.error = std::move(response.error);
        if (response.transportOk && response.status >= 200 && response.status < 300)
        {
          result.code = 0;
          self->NotifyTokenIfChanged();
          cb(std::move(result), std::move(response.body));
          return;
        }
        // 非 2xx：按网络/HTTP 层失败处理（不猜业务码，字幕文件端点没有 JSON 错误体）。
        if (result.transportOk) result.error = "HTTP " + std::to_string(response.status);
        cb(std::move(result), std::string());
      });
}

// ---------------- 登录 ----------------

void VodApiImpl::FinishLoginAsync(std::string baseUrl, std::string token,
                                  std::string sessionUser, std::function<void()> done)
{
  // 先落 token：/user/info 失败（断网、服务端异常）时仍要能进首页，只是名字退回占位符。
  // suppressAuthFailed：刚签发的 token 若撞上 -2，不能把刚建立的登录态清掉。
  m_session.Set(baseUrl, sessionUser, token);
  m_authGate.Reset();

  auto self = this;
  SendWith(baseUrl, "GET", "/v/api/v1/user/info", std::string(), true,
           [self, baseUrl, token, done = std::move(done) ](ApiResult response) mutable {
             // 这是一个额外的网络往返（最长 15 s）：期间用户可能在另一台服务器/另一个账号
             // 完成了新的登录或退出。迟到响应只允许补名，不允许把新会话覆盖回旧登录。
             const bool stillCurrent = (self->CurrentToken() == token);
             if (response.Ok() && response.Data() && stillCurrent)
             {
               const std::string username = json::Str(response.Data(), "username");
               if (!username.empty())
               {
                 // 服务端 username 是规范名（大小写/别名以它为准），重写会话并写账号簿记。
                 // 扫码路径没有账号簿记写入点，这里补上，否则「切到该账号」永远缺 token。
                 self->m_session.Set(baseUrl, username, token);
                 AccountStore(self->m_services.Storage())
                     .Add(baseUrl, username, token,
                          json::Num(response.Data(), "is_admin") != 0.0);
               }
             }
             else if (!stillCurrent)
             {
               FnTv::Log("登录收尾：/user/info 迟到（会话已被新的登录/退出改写），丢弃");
             }
             done();
           },
           true);
}

void VodApiImpl::LoginAsync(std::string const& host, std::string const& user,
                            std::string const& password, ResultCallback cb)
{
  const std::string baseUrl = ToBaseUrl(host);
  auto self = this;
  SendWith(baseUrl, "GET", "/v/api/v1/sys/version", std::string(), false,
           [self, baseUrl, user, password, cb  ](ApiResult version) mutable {
             std::string serverVersion;
             if (version.Ok() && version.Data())
               serverVersion = json::Str(version.Data(), "version");
             const bool useV2 = !serverVersion.empty() &&
                                CompareVersion(serverVersion, kLoginV2MinVersion) >= 0;

             JsonWriter writer;
             writer.BeginObject();
             writer.Key("username").String(user);
             writer.Key("password").String(useV2 ? Sha256Hex(password) : password);
             writer.EndObject();

             const std::string path =
                 useV2 ? "/v/api/v2/user/loginByPassword" : "/v/api/v1/login";
             self->SendWith(baseUrl, "POST", path, writer.Build(), false,
                            [self, baseUrl, user, cb  ](ApiResult response) mutable {
                              if (!response.Ok() || !response.Data())
                              {
                                cb(ToUiResult(response));
                                return;
                              }
                              std::string token = json::Str(response.Data(), "token");
                              std::string invalid = ReadValidFlag(response.Data());
                              if (token.empty() || !invalid.empty())
                              {
                                ApiResult failure = MakeFailure(
                                    token.empty() ? "服务器未返回 token" : invalid, -16);
                                cb(ToUiResult(failure));
                                return;
                              }

                              self->FinishLoginAsync(
                                  baseUrl, token, user, [self, baseUrl, cb]() mutable {
                                    // 服务器名（sys/config）只是本地簿记，失败不影响登录。
                                    self->SendWith(
                                        baseUrl, "GET", "/v/api/v1/sys/config", std::string(),
                                        true, [self, baseUrl, cb](ApiResult config) mutable {
                                          if (config.Ok() && config.Data())
                                          {
                                            std::string name =
                                                json::Str(config.Data(), "server_name");
                                            if (!name.empty())
                                              ServerStore(self->m_services.Storage())
                                                  .Add(baseUrl, name);
                                          }
                                          ApiResult success = MakeSuccess();
                                          cb(ToUiResult(success));
                                        });
                                  });
                            });
           });
}

void VodApiImpl::BeginQrLoginAsync(std::string const& host, QrTicketCallback cb)
{
  const std::string baseUrl = ToBaseUrl(host);
  auto self = this;
  SendWith(baseUrl, "GET", "/v/api/v1/sys/config", std::string(), false,
           [self, baseUrl, cb  ](ApiResult config) mutable {
             std::string serverName;
             if (config.Ok() && config.Data())
               serverName = json::Str(config.Data(), "server_name");

             self->SendWith(baseUrl, "PUT", "/v/api/v1/logincode/generate", std::string(), false,
                            [baseUrl, serverName, cb  ](ApiResult response) mutable {
                              ui::QrTicket ticket;
                              if (!response.Ok() || !response.Data())
                              {
                                cb(ToUiResult(response), ticket);
                                return;
                              }
                              std::string code = json::Str(response.Data(), "code");
                              if (code.empty())
                              {
                                cb(MakeUiFailure("服务器未返回登录码"), ticket);
                                return;
                              }
                              ticket.ticketId = code;
                              ticket.qrText = BuildQrPayload(code, serverName);
                              ticket.expiresInSec = 120;
                              cb(ToUiResult(response), std::move(ticket));
                            });
           });
}

void VodApiImpl::PollQrLoginAsync(std::string const& host, std::string const& ticketId,
                                  QrStatusCallback cb)
{
  {
    std::lock_guard<std::mutex> lock(m_cancelledQrMutex);
    if (m_cancelledQr.count(ticketId) != 0)
    {
      cb(ui::QrLoginStatus::Cancelled);
      return;
    }
  }

  const std::string baseUrl = ToBaseUrl(host);
  auto self = this;
  SendWith(baseUrl, "GET", "/v/api/v1/logincode/" + UrlEncode(ticketId), std::string(), false,
           [self, baseUrl, cb  ](ApiResult response) mutable {
             if (!response.transportOk || response.code != 0 || !response.Data())
             {
               // 传输失败 / 业务错误：C# 版不放弃，屏继续按间隔轮询（受 expiresInSec 约束）。
               cb(ui::QrLoginStatus::Pending);
               return;
             }
             const std::string status = json::Str(response.Data(), "status");
             if (EqualsIgnoreCase(status, "Success"))
             {
               const std::string token = json::Str(response.Data(), "token");
               if (token.empty())
               {
                 cb(ui::QrLoginStatus::Pending); // 已确认但 token 未到，继续轮询
                 return;
               }
               // 与密码登录共用收尾：服务端规范用户名 + 写账号簿记；补名失败不阻断。
               self->FinishLoginAsync(baseUrl, token, "(扫码)",
                                      [cb]() mutable { cb(ui::QrLoginStatus::Confirmed); });
               return;
             }
             if (EqualsIgnoreCase(status, "Expired") || EqualsIgnoreCase(status, "Invalid"))
             {
               cb(ui::QrLoginStatus::Expired);
               return;
             }
             if (EqualsIgnoreCase(status, "Scanned"))
             {
               cb(ui::QrLoginStatus::Scanned);
               return;
             }
             cb(ui::QrLoginStatus::Pending);
           });
}

void VodApiImpl::CancelQrLoginAsync(std::string const& /*host*/, std::string const& ticketId)
{
  // 服务端没有取消接口，本地记下即可：后续 Poll 直接回 Cancelled。
  std::lock_guard<std::mutex> lock(m_cancelledQrMutex);
  m_cancelledQr.insert(ticketId);
}

void VodApiImpl::LoginByQrAsync(std::string const& host, std::string const& payload,
                                ResultCallback cb)
{
  const std::string baseUrl = ToBaseUrl(host);
  auto self = this;
  SendWith(baseUrl, "GET", "/v/api/v1/logincode/" + UrlEncode(payload), std::string(), false,
           [self, baseUrl, cb  ](ApiResult response) mutable {
             if (!response.Ok() || !response.Data())
             {
               cb(ToUiResult(response));
               return;
             }
             const std::string status = json::Str(response.Data(), "status");
             if (!EqualsIgnoreCase(status, "Success"))
             {
               cb(MakeUiFailure("扫码尚未确认（status=" + status + "）", -16));
               return;
             }
             const std::string token = json::Str(response.Data(), "token");
             if (token.empty())
             {
               cb(MakeUiFailure("已确认但服务器未返回 token", -16));
               return;
             }
             // 兼容入口与轮询入口共用收尾（规范用户名 + 账号簿记）。
             self->FinishLoginAsync(baseUrl, token, "(扫码)", [cb]() mutable {
               cb(ToUiResult(MakeSuccess()));
             });
           });
}

void VodApiImpl::GetServerVersionAsync(std::string const& host,
                                       std::function<void(ui::ApiResult, std::string)> cb)
{
  SendWith(ToBaseUrl(host), "GET", "/v/api/v1/sys/version", std::string(), false,
           [cb  ](ApiResult response) mutable {
             std::string version;
             if (response.Ok() && response.Data())
               version = json::Str(response.Data(), "version");
             cb(ToUiResult(response), std::move(version));
           });
}

void VodApiImpl::LogoutAsync(ResultCallback cb)
{
  auto self = this;
  // 簿记删除与清 token 必须成对发生，且不能被 UI 生命周期挡住：用户在登出确认后立刻按 B
  // 离开账号页时，屏的存活校验会丢弃回包，只留「token 已清、簿记还留着死 token」。
  // 只删该账号条目（官方 HH.e），其它账号的免登录凭据保留。host/user 在清 token 前取。
  const std::string host = CurrentBaseUrl();
  const std::string user = m_session.User();
  Send("POST", "/v/api/v1/user/logout", "{}", [self, cb, host, user](ApiResult response) mutable {
    // 与 C# AccountPage 一致：无论服务端是否成功，本地都清登录态（只删 token）。
    self->m_session.ClearToken();
    if (!user.empty()) AccountStore(self->m_services.Storage()).Remove(host, user);
    cb(ToUiResult(response));
  });
}

void VodApiImpl::CheckTokenAsync(std::string const& host, std::string const& token,
                                 ResultCallback cb)
{
  // 候选 token 为空不是「用当前会话 token」：这是调用方漏传凭据，直接判无效（不发请求）。
  // 否则 SendWith 会退回 CurrentToken()，把「校验候选」变成「校验当前会话」，结果毫无意义。
  if (token.empty())
  {
    ui::ApiResult out;
    out.transportOk = true;
    out.code = 0;
    out.dataTrue = false;
    cb(std::move(out));
    return;
  }
  // 官方 VB.l：POST /v/api/v1/user/status/check，无 body，Authorization 带候选 token。
  // suppressAuthFailed=true：候选可能是别的账号的簿记 token，-2 不能经 AuthFailureGate
  // 清掉当前会话（调用方按三态自行处理）。
  SendWith(ToBaseUrl(host), "POST", "/v/api/v1/user/status/check", std::string(), true,
           [cb](ApiResult response) mutable {
             ui::ApiResult out = ToUiResult(response);
             // data 是 LoginModel 对象（status/token/valid），ToUiResult 的 dataTrue 只认
             // data 自身为 bool；这里显式取 data.valid（官方 C0644Ym 唯一消费的字段）。
             if (response.Ok() && response.Data())
               out.dataTrue = json::Flag(response.Data(), "valid");
             cb(std::move(out));
           },
           true, token);
}

// ---------------- 浏览 ----------------

void VodApiImpl::GetHomeSectionsAsync(SectionsCallback cb)
{
  auto self = this;
  const std::string baseUrl = CurrentBaseUrl();
  SendGet("/v/api/v1/mediadb/list", [self, baseUrl, cb  ](ApiResult libraries) mutable {
    if (!libraries.Ok())
    {
      cb(ToUiResult(libraries), std::vector<ui::MediaSection>{});
      return;
    }
    const auto libraryList = MapLibraries(libraries.Data());
    self->SendGet("/v/api/v1/play/list", [self, baseUrl, cb,
                                          libraryList  ](ApiResult playList) mutable {
      auto state = std::make_shared<HomeState>();
      state->result = ToUiResult(MakeSuccess());
      state->callback = cb;
      state->sections.resize(libraryList.empty() ? 1 : libraryList.size() + 1);

      if (playList.Ok())
      {
        const auto records = MapPlayRecords(playList.Data());
        ui::MediaSection section;
        section.title = "继续播放";
        for (auto const& record : records)
          section.items.push_back(MakePlayRecordCard(record, baseUrl));
        state->sections[0] = std::move(section);
      }

      if (libraryList.empty())
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->pending = 0;
        state->FinishIfDone();
        return;
      }

      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->pending = libraryList.size();
      }
      for (size_t index = 0; index < libraryList.size(); ++index)
      {
        const auto library = libraryList[index];
        const std::string body = SerializeItemListBody(ui::MakeHomeRowQuery(library.guid));
        self->SendPost("/v/api/v1/item/list", body,
                       [state, index, library, baseUrl  ](ApiResult items) mutable {
                         ui::MediaSection section;
                         section.title = library.title;
                         if (items.Ok())
                         {
                           const auto page = MapItemPage(items.Data());
                           for (auto const& item : page.items)
                             section.items.push_back(MakeCard(item, baseUrl));
                         }
                         {
                           std::lock_guard<std::mutex> lock(state->mutex);
                           state->sections[index + 1] = std::move(section);
                           if (state->pending > 0)
                             --state->pending;
                         }
                         state->FinishIfDone();
                       });
      }
    });
  });
}

void VodApiImpl::GetMediaLibrariesAsync(CardsCallback cb)
{
  // 首页一进来就预热 id→名称表：详情页的 genres 只有 id，等到打开详情再拉就来不及（首屏会显示数字）。
  EnsureGenreTableAsync();
  const std::string baseUrl = CurrentBaseUrl();
  SendGet("/v/api/v1/mediadb/list", [baseUrl, cb  ](ApiResult response) mutable {
    std::vector<ui::MediaCard> cards;
    if (response.Ok())
    {
      for (auto const& library : MapLibraries(response.Data()))
      {
        ui::MediaCard card;
        card.guid = library.guid;
        card.title = library.title;
        card.libraryKind = ui::ParseLibraryKind(library.category);
        card.tiled = library.viewType == 1;
        // 库设了自定义封面：官方只画这一张（MATCH_PARENT 宽 = 394），不做三格拼贴、不画倒影。
        if (library.posterType == 1 && !library.poster.empty())
        {
          card.customPoster = true;
          card.posterUrl = BuildPosterUrl(baseUrl, library.poster, kCardPosterWidth);
        }
        else
        {
          if (!library.posters.empty())
            card.posterUrl = BuildPosterUrl(baseUrl, library.posters.front(), kCardPosterWidth);
          // 首页库卡是三张 130 宽横向拼贴，只填 posterUrl 会只剩第一张。
          for (auto const& poster : library.posters)
            card.posterList.push_back(BuildPosterUrl(baseUrl, poster, kCardPosterWidth));
        }
        cards.push_back(std::move(card));
      }
    }
    cb(ToUiResult(response), std::move(cards));
  });
}

void VodApiImpl::GetItemsAsync(ui::ItemListQuery const& query, PageCallback cb)
{
  const std::string baseUrl = CurrentBaseUrl();
  const std::string body = SerializeItemListBody(query);
  SendPost("/v/api/v1/item/list", body, [baseUrl, cb  ](ApiResult response) mutable {
    std::vector<ui::MediaCard> cards;
    int total = 0;
    if (response.Ok())
    {
      const auto itemPage = MapItemPage(response.Data());
      total = itemPage.total;
      for (auto const& item : itemPage.items) cards.push_back(MakeCard(item, baseUrl));
    }
    cb(ToUiResult(response), std::move(cards), total);
  });
}

void VodApiImpl::GetItemDetailAsync(std::string const& guid, DetailCallback cb)
{
  EnsureGenreTableAsync();
  const std::string baseUrl = CurrentBaseUrl();
  SendGet("/v/api/v1/item/" + UrlEncode(guid), [this, baseUrl, cb](ApiResult response) mutable {
    ui::MediaDetail detail;
    if (!response.Ok() || !response.Data())
    {
      cb(ToUiResult(response), detail);
      return;
    }
    const MediaItem item = MapMediaItem(*response.Data());
    detail.guid = item.guid.empty() ? std::string() : item.guid;
    detail.title = item.title;
    detail.tvTitle = item.tvTitle;
    detail.overview = item.overview;
    detail.posterUrl = BuildPosterUrl(baseUrl, BestPosterPath(item), kCardPosterWidth);
    const std::string backdrop =
        !item.backdrops.empty() ? item.backdrops : (!item.backdrop.empty() ? item.backdrop : item.posters);
    detail.backdropUrl = BuildPosterUrl(baseUrl, backdrop, kBackdropWidth);
    detail.parentBackdropUrl = BuildPosterUrl(baseUrl, item.parentBackdrops, kBackdropWidth);
    detail.logoUrl = BuildPosterUrl(baseUrl, item.logo, kLogoWidth);
    detail.year = ParseYear(item.releaseDate);
    if (detail.year <= 0) detail.year = ParseYear(item.airDate);
    detail.rating = item.voteAverage;
    detail.genres = !item.genreNames.empty() ? item.genreNames : item.genreIds;
    detail.isFolder = item.IsDirectory();
    detail.watched = item.watched;
    detail.favorite = item.favorite;
    detail.type = item.type;
    detail.runtimeMinutes = static_cast<int>(item.runtimeMinutes);
    detail.contentRating = item.contentRating;
    detail.resolutions = item.resolutions;
    detail.ancestorName = item.ancestorName;
    detail.originalTitle = item.originalTitle;
    detail.countries = item.productionCountries;
    detail.numberOfSeasons = item.numberOfSeasons;
    detail.localNumberOfSeasons = item.localNumberOfSeasons;
    detail.localNumberOfEpisodes = item.localNumberOfEpisodes;
    detail.seasonNumber = item.seasonNumber;
    detail.episodeNumber = item.episodeNumber;
    detail.watchedSec = item.watchedTs;
    detail.durationSec = item.duration;
    detail.playItemGuid = item.playItemGuid;
    detail.canPlay = item.canPlay;
    detail.playError = item.playError;
    MapGenreNames(detail.genres);
    const ui::ApiResult uiResult = ToUiResult(response);
    // 官方 `C2154qM`：季条目详情拿到后，若自身没带 `parentBackdrops`，再用 `parent_guid`
    // 拉父剧集详情，把父剧集的 `backdrops` 当季详情底图（`C1417i20.f0` 取 `getBackdrops()`）。
    // 服务端季条目通常不返回 parentBackdrops，缺了这一步季详情只剩渐变底。
    if (detail.type == "Season" && detail.parentBackdropUrl.empty() && !item.parentGuid.empty())
    {
      const std::string parentGuid = item.parentGuid;
      SendGet("/v/api/v1/item/" + UrlEncode(parentGuid),
              [baseUrl, cb, uiResult, detail = std::move(detail)](ApiResult parent) mutable {
                if (parent.Ok() && parent.Data())
                {
                  const MediaItem parentItem = MapMediaItem(*parent.Data());
                  detail.parentBackdropUrl =
                      BuildPosterUrl(baseUrl, parentItem.backdrops, kBackdropWidth);
                }
                cb(uiResult, std::move(detail));
              });
      return;
    }
    cb(uiResult, std::move(detail));
  });
}

// `/tag/genres` 的 id→名称表：只拉一次并缓存，约束是「同一张表只能有一个加载在途」
// （下面的 m_genreLoading）。回调里串联新请求是允许的 —— 传输层每个请求独立线程，
// 见 `IHttpClient` 的线程模型说明。
void VodApiImpl::EnsureGenreTableAsync()
{
  {
    std::lock_guard<std::mutex> lock(m_genreMutex);
    if (m_genreTable || m_genreLoading) return;
    m_genreLoading = true;
  }
  SendGet("/v/api/v1/tag/genres?lan=zh-CN", [this](ApiResult response) mutable {
    auto table = std::make_shared<std::map<std::string, std::string>>();
    if (response.Ok() && response.Data() && response.Data()->IsArray())
    {
      auto const* list = response.Data();
      for (size_t i = 0; i < list->Size(); ++i)
      {
        auto const& entry = list->At(i);
        if (!entry.IsObject()) continue;
        const std::string id = std::to_string(static_cast<int64_t>(json::Num(&entry, "id")));
        // 服务端这张表用 `value` 放显示名（不是 `name`），两种都兼容。
        std::string name = json::Str(&entry, "name");
        if (name.empty()) name = json::Str(&entry, "value");
        if (!id.empty() && !name.empty()) (*table)[id] = name;
      }
    }
    std::lock_guard<std::mutex> lock(m_genreMutex);
    m_genreLoading = false;
    if (!m_genreTable && !table->empty()) m_genreTable = table;
  });
}

// 详情接口的 `genres` 只有整数 id（`genres:[1,2,9]`）；表已缓存时换成显示名，否则保持 id。
void VodApiImpl::MapGenreNames(std::vector<std::string>& genres) const
{
  // 官方类型串按 `tag/genres` 表的顺序（id 升序）渲染；条目自带的 `genres` 是无序的
  // （实测 `[2,3,30,9]`，官方界面显示 2/3/9/30）。先按 id 数值升序再换名字，否则类型顺序
  // 与官方不一致。非纯数字（接口直接给了名字）就保持原顺序。
  const bool allNumeric =
      !genres.empty() &&
      std::all_of(genres.begin(), genres.end(), [](std::string const& value) {
        return !value.empty() &&
               std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; });
      });
  if (allNumeric)
  {
    std::sort(genres.begin(), genres.end(), [](std::string const& a, std::string const& b) {
      return std::stoll(a) < std::stoll(b);
    });
  }

  std::shared_ptr<std::map<std::string, std::string>> table;
  {
    std::lock_guard<std::mutex> lock(m_genreMutex);
    table = m_genreTable;
  }
  if (!table) return;
  for (auto& genre : genres)
  {
    auto found = table->find(genre);
    if (found != table->end()) genre = found->second;
  }
}

// ISO639 语言码 → 中文名。官方 `SK.w`：先查本地 `iso_language_storage_zh-CN` 缓存，
// 没有再 `GET /v/api/v1/tag/iso6392?lan=zh-CN`（558 条）+ `iso6391`（185 条）拉全表并落盘。
// 只覆盖到服务端给的中文名；查不到由屏自己退回「未知」（官方 `Wk0.L` 判 und/空/N/A）。
namespace
{
constexpr char const* kLangCacheFile = "lang.json";

// 把 `[{key,value}]` 解析进 map（服务端两种表的字段名都是 key/value）。
void MergeLanguageRows(ui::IJsonValue const* data, std::map<std::string, std::string>& out)
{
  if (!data || !data->IsArray()) return;
  for (size_t i = 0; i < data->Size(); ++i)
  {
    auto const& entry = data->At(i);
    if (!entry.IsObject()) continue;
    const std::string key = json::Str(&entry, "key");
    const std::string value = json::Str(&entry, "value");
    if (!key.empty() && !value.empty()) out.emplace(key, value);
  }
}

// 把 map 序列化成数组形态 `[{"key":"chi","value":"中文"},…]`，给 LocalState 缓存用。
// 与接口回包同构，下次直接复用 MergeLanguageRows。
std::string SerializeLanguageTable(std::map<std::string, std::string> const& table)
{
  JsonWriter writer;
  writer.BeginArray();
  for (auto const& kv : table)
  {
    writer.BeginObject();
    writer.Key("key").String(kv.first);
    writer.Key("value").String(kv.second);
    writer.EndObject();
  }
  writer.EndArray();
  return writer.Build();
}
} // namespace

void VodApiImpl::GetLanguageTableAsync(LanguageTableCallback cb)
{
  // 已缓存：同步回调，不发请求（官方缓存命中同样同步返回）。
  {
    std::lock_guard<std::mutex> lock(m_langMutex);
    if (m_langTable)
    {
      if (cb) cb(ui::ApiResult{true, 0, {}, false}, *m_langTable);
      return;
    }
    if (m_langLoading)
    {
      // 已有请求在飞：不排队（播放页只拉一次，重复调用方拿到空表即可）。
      if (cb) cb(ui::ApiResult{true, 0, {}, false}, {});
      return;
    }
    m_langLoading = true;
  }

  // 先读落盘缓存。
  std::string cached;
  if (m_services.Storage().ReadFile(kLangCacheFile, cached) && !cached.empty())
  {
    auto doc = ui::services::ParseJson(cached);
    auto table = std::make_shared<std::map<std::string, std::string>>();
    MergeLanguageRows(doc.get(), *table);
    if (!table->empty())
    {
      std::lock_guard<std::mutex> lock(m_langMutex);
      m_langLoading = false;
      m_langTable = table;
      if (cb) cb(ui::ApiResult{true, 0, {}, false}, *table);
      return;
    }
  }

  // 缓存没有：拉两张表（iso6392 三字母 + iso6391 两字母），合并后落盘。
  auto self = this;
  SendGet("/v/api/v1/tag/iso6392?lan=zh-CN", [self, cb](ApiResult response) mutable {
    auto table = std::make_shared<std::map<std::string, std::string>>();
    if (response.Ok()) MergeLanguageRows(response.Data(), *table);
    // iso6391 是补充（部分服务端只给两字母码）；失败不影响主表。
    self->SendGet("/v/api/v1/tag/iso6391?lan=zh-CN",
                  [self, cb, table](ApiResult second) mutable {
                    if (second.Ok()) MergeLanguageRows(second.Data(), *table);
                    if (!table->empty())
                      self->m_services.Storage().WriteFile(kLangCacheFile,
                                                           SerializeLanguageTable(*table));
                    {
                      std::lock_guard<std::mutex> lock(self->m_langMutex);
                      self->m_langLoading = false;
                      if (!self->m_langTable && !table->empty()) self->m_langTable = table;
                    }
                    if (cb) cb(ui::ApiResult{true, 0, {}, false}, *table);
                  });
  });
}

void VodApiImpl::GetSeasonsAsync(std::string const& guid, CardsCallback cb)
{
  const std::string baseUrl = CurrentBaseUrl();
  SendGet("/v/api/v1/season/list/" + UrlEncode(guid), [baseUrl, cb  ](ApiResult response) mutable {
    std::vector<ui::MediaCard> cards;
    if (response.Ok())
    {
      for (auto const& season : MapSeasons(response.Data()))
      {
        ui::MediaCard card;
        card.guid = season.guid;
        // 季条目常常没有 title（只有 season_number）。UI 的 `DetailParts.h::SeasonTitle`
        // 按官方 `C2536vN.g()` 自己按季号出文案，这里只兜底没有 season_number 的情况，
        // 以及不自带该逻辑的调用方。
        card.title = season.title.empty() && season.seasonNumber > 0
                         ? "第 " + std::to_string(season.seasonNumber) + " 季"
                         : season.title;
        card.type = "Season";
        card.rating = season.rating;
        card.watched = season.watched;
        card.seasonNumber = season.seasonNumber;
        // 季卡副标题：本地集数 + 年份（`C2638wb0.h` 的 Season 分支，年份走 `Wk0.E` → air_date）
        card.numberOfEpisodes = season.episodeCount;
        card.year = ParseYear(season.airDate);
        card.posterUrl = BuildPosterUrl(baseUrl, season.poster, kCardPosterWidth);
        cards.push_back(std::move(card));
      }
    }
    cb(ToUiResult(response), std::move(cards));
  });
}

void VodApiImpl::GetEpisodesAsync(std::string const& seasonGuid, EpisodesCallback cb)
{
  const std::string baseUrl = CurrentBaseUrl();
  SendGet("/v/api/v1/episode/list/" + UrlEncode(seasonGuid),
          [baseUrl, cb](ApiResult response) mutable {
            std::vector<ui::EpisodeItem> episodes;
            if (response.Ok())
            {
              for (auto const& episode : MapEpisodes(response.Data()))
              {
                ui::EpisodeItem item;
                item.guid = episode.guid;
                item.title = episode.title;
                item.index = episode.episodeNumber;
                item.durationSec = episode.duration;
                item.watched = episode.watched;
                item.posterUrl = BuildPosterUrl(baseUrl, episode.poster, kCardPosterWidth);
                item.overview = episode.overview;
                item.watchedSec = episode.watchedTs;
                item.resolutions = episode.resolutions;
                episodes.push_back(std::move(item));
              }
            }
            cb(ToUiResult(response), std::move(episodes));
          });
}

void VodApiImpl::GetPersonAsync(std::string const& guid,
                                std::function<void(ui::ApiResult, ui::PersonInfo)> cb)
{
  const std::string baseUrl = CurrentBaseUrl();
  SendGet("/v/api/v1/person/" + UrlEncode(guid), [baseUrl, guid, cb  ](ApiResult response) mutable {
    ui::PersonInfo person;
    if (response.Ok() && response.Data())
    {
      person.guid = guid;
      person.name = json::Str(response.Data(), "name");
      person.originalName = json::Str(response.Data(), "original_name");
      person.biography = json::Str(response.Data(), "biography");
      person.isFavorite = json::Flag(response.Data(), "is_favorite");
      const std::string profile = json::Str(response.Data(), "profile");
      person.avatarUrl = BuildPosterUrl(baseUrl, profile, kCardPosterWidth);
      person.backdropUrl = BuildPosterUrl(baseUrl, profile, kBackdropWidth);
    }
    cb(ToUiResult(response), std::move(person));
  });
}

void VodApiImpl::GetPersonWorksAsync(std::string const& personGuid, std::string const& job,
                                     int page, int pageSize, CardsCallback cb)
{
  const std::string baseUrl = CurrentBaseUrl();
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("person_guid").String(personGuid);
  // `job` 服务端按原样字符串匹配（"Actor"/"Director"/"Writer"），大小写写错会命中 0 条；
  // 空串表示不传，等于「这个人的全部作品」。
  if (!job.empty()) writer.Key("job").String(job);
  writer.Key("page").Int(page);
  writer.Key("page_size").Int(pageSize);
  writer.EndObject();
  SendPost("/v/api/v1/person/item/list", writer.Build(),
           [baseUrl, cb  ](ApiResult response) mutable {
             std::vector<ui::MediaCard> cards;
             if (response.Ok())
             {
               const auto pageResult = MapItemPage(response.Data());
               for (auto const& item : pageResult.items)
                 cards.push_back(MakeCard(item, baseUrl));
             }
             cb(ToUiResult(response), std::move(cards));
           });
}

void VodApiImpl::SearchAsync(
    std::string const& keyword,
    std::function<void(ui::ApiResult, std::vector<ui::MediaCard>)> cb)
{
  const std::string baseUrl = CurrentBaseUrl();
  SendGet("/v/api/v1/search/list?q=" + UrlEncode(keyword),
          [baseUrl, cb  ](ApiResult response) mutable {
            std::vector<ui::MediaCard> cards;
            if (response.Ok())
            {
              for (auto const& item : MapSearchResult(response.Data()).items)
                cards.push_back(MakeCard(item, baseUrl));
            }
            cb(ToUiResult(response), std::move(cards));
          });
}

// ---------------- 播放与记录 ----------------

void VodApiImpl::GetPlayUrlAsync(ui::PlayInfoRequest const& request, PlayUrlCallback cb)
{
  const std::string baseUrl = CurrentBaseUrl();
  const std::string token = CurrentToken();
  if (token.empty())
  {
    ui::ApiResult result;
    result.transportOk = true;
    result.code = -2;
    result.authExpired = true;
    result.message = "未登录";
    cb(result, ui::PlayUrl{});
    return;
  }

  auto self = this;
  SendPost("/v/api/v1/play/info", PlayInfoBody(request),
           [self, baseUrl, token, cb  ](ApiResult response) mutable {
             ui::PlayUrl play;
             if (!response.Ok() || !response.Data())
             {
               cb(ToUiResult(response), play);
               return;
             }
             auto const* data = response.Data();
             const std::string mediaGuid = json::Str(data, "media_guid");
             if (mediaGuid.empty())
             {
               cb(MakeUiFailure("服务器没有返回 media_guid"), play);
               return;
             }
             play.url = baseUrl + "/v/api/v1/media/range/" + mediaGuid;
             // 进度上报要用的会话字段（全在同一次 play/info 回包里，见 PlayInfoModel.java）。
             play.mediaGuid = mediaGuid;
             play.videoGuid = json::Str(data, "video_guid");
             play.audioGuid = json::Str(data, "audio_guid");
             play.subtitleGuid = json::Str(data, "subtitle_guid");
             play.directLinkAudioIndex = json::Int(data, "direct_link_audio_index", -1);
             // 「选集」tab 的唯一判据（官方 `C0839bi.s()`）：非空 = 这是季里的一集。
             play.parentGuid = json::Str(data, "parent_guid");
             // 官方 `C0839bi.u()` 先看顶层 `type`，空才退回 `item.type`；这里一次合并好。
             play.type = json::Str(data, "type");
             if (auto const* item = data->Find("item"))
             {
               if (play.type.empty()) play.type = json::Str(item, "type");
               // 播放页标题两行（官方 `PlayerMediaInfoView`）：大标题剧集用 tv_title、
               // 非剧集用 title；上一行是「季 · 集 · 集名」。
               play.itemTitle = json::Str(item, "title");
               play.tvTitle = json::Str(item, "tv_title");
               play.episodeNumber = json::Int(item, "episode_number", -1);
               play.seasonNumber = json::Int(item, "season_number", -1);
               play.numberOfSeasons = json::Int(item, "number_of_seasons");
               // 官方 `PlayInfoModel` 用可空 `Integer`：字段缺失/为 null 与明确 -1 要分开
               // （issue #113，TV 详情按钮文案 null →「播放」、-1 →「未知集」）。
               auto const* episodeField = item->Find("episode_number");
               auto const* seasonField = item->Find("season_number");
               play.hasEpisodeNumber = episodeField != nullptr && !episodeField->IsNull();
               play.hasSeasonNumber = seasonField != nullptr && !seasonField->IsNull();
             }
             // 片头/片尾跳过（`PlayConfig.java` 的 `skip_opening` / `skip_ending`，单位秒）。
             if (auto const* pc = data->Find("play_config"))
             {
               if (pc->IsObject())
               {
                 play.hasPlayConfig = true;
                 play.skipOpeningSec = json::Int(pc, "skip_opening");
                 play.skipEndingSec = json::Int(pc, "skip_ending");
               }
             }
             // 续播夹逼照官方 `PlayInfoModel.getStartTimestamp()`：0 < watched_ts < duration 才续播，
             // 否则从 0 起。只读 `ts` 不读 `item.duration` 时，看完的影片重播会直接跳到片尾。
             double watchedSec = 0.0;
             double durationSec = 0.0;
             if (auto const* item = data->Find("item"))
             {
               watchedSec = json::Num(item, "watched_ts");
               durationSec = json::Num(item, "duration");
             }
             play.durationSec = durationSec > 0.0 ? static_cast<int>(durationSec) : 0;
             play.startMs = (watchedSec > 0.0 && (durationSec <= 0.0 || watchedSec < durationSec))
                                ? static_cast<int64_t>(watchedSec * 1000.0)
                                : 0;
             // 播放层自己按 Range 分块并在每次请求上重算 Authx，
             // 这里只给 token 与中继 Cookie。
             play.headers.emplace_back("Authorization", token);
             play.headers.emplace_back("Cookie", "mode=relay");
             cb(ToUiResult(response), std::move(play));
           });
}

void VodApiImpl::ReportPlayRecordAsync(ui::PlayRecordReport const& report, ResultCallback cb)
{
  // 空字段一律不带：服务端对缺省字段沿用旧值，而空串/0 会覆盖（官方 Gson 序列化 null 时同样省略）。
  JsonWriter writer;
  writer.BeginObject();
  if (!report.itemGuid.empty()) writer.Key("item_guid").String(report.itemGuid);
  writer.Key("ts").Int(report.ts);
  if (!report.mediaGuid.empty()) writer.Key("media_guid").String(report.mediaGuid);
  if (!report.videoGuid.empty()) writer.Key("video_guid").String(report.videoGuid);
  if (!report.audioGuid.empty()) writer.Key("audio_guid").String(report.audioGuid);
  if (!report.subtitleGuid.empty()) writer.Key("subtitle_guid").String(report.subtitleGuid);
  if (!report.resolution.empty()) writer.Key("resolution").String(report.resolution);
  if (report.bitrate > 0) writer.Key("bitrate").Int(report.bitrate);
  if (!report.playLink.empty()) writer.Key("play_link").String(report.playLink);
  if (report.directLinkAudioIndex >= 0)
    writer.Key("direct_link_audio_index").Int(report.directLinkAudioIndex);
  writer.EndObject();

  // 抑制 authFailed：心跳撞上过期 token 时不能把正在看的影片踢回登录屏（C# `SuppressAuthFailed`）。
  SendSuppressed("/v/api/v1/play/record", writer.Build(),
                 [cb  ](ApiResult response) mutable { cb(ToUiResult(response)); });
}

void VodApiImpl::SetWatchedAsync(std::string const& guid, bool watched, ResultCallback cb)
{
  SendWith(CurrentBaseUrl(), watched ? "POST" : "DELETE", "/v/api/v1/item/watched",
           GuidBody(guid), true, [cb  ](ApiResult response) mutable {
             cb(ToUiResult(response));
           });
}

void VodApiImpl::SetFavoriteAsync(std::string const& guid, bool favorite, ResultCallback cb)
{
  SendWith(CurrentBaseUrl(), favorite ? "PUT" : "DELETE", "/v/api/v1/item/favorite",
           GuidBody(guid), true, [cb  ](ApiResult response) mutable {
             cb(ToUiResult(response));
           });
}

void VodApiImpl::SetPlayConfigAsync(ui::PlayConfig const& config, ResultCallback cb)
{
  // 官方 `PlayConfig` 的字段是 `guid` / `skip_opening` / `skip_ending`；`skip_*` 是 Gson
  // `@SerializedName` 的 snake_case，`guid` 保持原名。`guid` 是服务端要求的条目 key
  // （官方传 `playInfoModel.getParentGUID()`）。
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("guid").String(config.guid);
  writer.Key("skip_opening").Int(config.skipOpeningSec);
  writer.Key("skip_ending").Int(config.skipEndingSec);
  writer.EndObject();
  SendWith(CurrentBaseUrl(), "POST", "/v/api/v1/play/setConfigByItem", writer.Build(), true,
           [cb  ](ApiResult response) mutable { cb(ToUiResult(response)); });
}

void VodApiImpl::GetPlayListAsync(CardsCallback cb)
{
  const std::string baseUrl = CurrentBaseUrl();
  SendGet("/v/api/v1/play/list", [baseUrl, cb  ](ApiResult response) mutable {
    std::vector<ui::MediaCard> cards;
    if (response.Ok())
    {
      for (auto const& record : MapPlayRecords(response.Data()))
        cards.push_back(MakePlayRecordCard(record, baseUrl));
    }
    cb(ToUiResult(response), std::move(cards));
  });
}

void VodApiImpl::RemovePlayRecordAsync(std::string const& guid, ResultCallback cb)
{
  SendWith(CurrentBaseUrl(), "DELETE", "/v/api/v1/play/record", GuidBody(guid), true,
           [cb  ](ApiResult response) mutable { cb(ToUiResult(response)); });
}

void VodApiImpl::GetServerConfigAsync(
    std::string const& host, std::function<void(ui::ApiResult, std::string serverName)> cb)
{
  SendWith(ToBaseUrl(host), "GET", "/v/api/v1/sys/config", std::string(), false,
           [cb](ApiResult response) mutable {
             std::string name;
             if (response.Ok() && response.Data())
               name = json::Str(response.Data(), "server_name");
             cb(ToUiResult(response), std::move(name));
           });
}

void VodApiImpl::GetFavoriteSumAsync(std::function<void(ui::ApiResult, int count)> cb)
{
  SendWith(CurrentBaseUrl(), "POST", "/v/api/v1/favorite/sum", std::string(), true,
           [cb](ApiResult response) mutable {
             int count = 0;
             if (response.Ok() && response.Data())
             {
               if (response.Data()->Find("totalCount"))
                 count = static_cast<int>(json::Num(response.Data(), "totalCount"));
               else
                 count = json::Int(response.Data(), "movieCount") +
                         json::Int(response.Data(), "tvCount") +
                         json::Int(response.Data(), "epiCount") +
                         json::Int(response.Data(), "personCount");
             }
             cb(ToUiResult(response), count);
           });
}

// 分类计数（t101）：`GET /v/api/v1/mediadb/sum` 直接就是 `{键: 数量}`，键是小写
// （total/movie/tv/live/video/favorite + 每个媒体库的 guid）。首页「分类」行只用到前 6 个，
// 库 guid 那些不进契约（首页卡片的查询形状见 MakeHomeRowQuery）。
void VodApiImpl::GetCategorySumAsync(
    std::function<void(ui::ApiResult, std::map<std::string, int> sums)> cb)
{
  SendGet("/v/api/v1/mediadb/sum", [cb](ApiResult response) mutable {
    std::map<std::string, int> sums;
    if (response.Ok() && response.Data() && response.Data()->IsObject())
    {
      for (char const* key : {"total", "movie", "tv", "live", "video", "favorite"})
      {
        if (response.Data()->Find(key))
          sums[key] = static_cast<int>(json::Num(response.Data(), key));
      }
    }
    cb(ToUiResult(response), std::move(sums));
  });
}

// 清晰度档位（t109）：`POST /v/api/v1/play/quality {"media_guid": ...}`（官方 `VB.M` +
// `PlayQualityRequest`）。返回数组是 `PlayQualityModel` 的子集：resolution（档位串）、bitrate、
// progressive、is_m3u8。空数组是正常结果（纯直连片源没有转码档位，官方 `Oh0.J` 同样按空处理）。
void VodApiImpl::GetPlayQualitiesAsync(std::string const& mediaGuid, QualitiesCallback cb)
{
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("media_guid").String(mediaGuid);
  writer.EndObject();

  SendPost("/v/api/v1/play/quality", writer.Build(),
           [cb  ](ApiResult response) mutable {
             std::vector<ui::PlayQuality> qualities;
             if (response.Ok() && response.Data() && response.Data()->IsArray())
             {
               auto const* list = response.Data();
               for (size_t i = 0; i < list->Size(); ++i)
               {
                 auto const& entry = list->At(i);
                 if (!entry.IsObject()) continue;
                 ui::PlayQuality quality;
                 quality.resolution = json::Str(&entry, "resolution");
                 if (quality.resolution.empty()) continue;
                 quality.bitrate = static_cast<int64_t>(json::Num(&entry, "bitrate"));
                 quality.progressive = json::Flag(&entry, "progressive");
                 quality.isM3u8 = json::Flag(&entry, "is_m3u8");
                 qualities.push_back(std::move(quality));
               }
             }
             cb(ToUiResult(response), std::move(qualities));
           });
}

// issue #95/#96：`POST /v/api/v1/stream`（官方 `VB.o` + `PlayerViewModel.q`）。
// 请求体 `StreamInfoParams` 的四项照官方组包：`media_guid`、`ip`（登录设备 uuid，官方用
// `device_uuid_key` 那套的等价物）、固定 `header: {"User-Agent":["trim_player"]}`、`level: 1`
// （实测 level=0 只回 file_stream、不回 direct_link_qualities）。
// `header` 回包是 `Map<String, List<String>>`，官方 `Oh0.y` 把数组值按单个空格拼成一个值；
// 多值头（如多条 User-Agent）拼成一行会改变语义，但官方就是这么发的，照抄。
void VodApiImpl::GetPlayStreamInfoAsync(std::string const& mediaGuid, PlayStreamInfoCallback cb)
{
  const std::string deviceId = GetOrCreateDeviceId(m_services.Storage());
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("media_guid").String(mediaGuid);
  writer.Key("ip").String(deviceId);
  writer.Key("header").BeginObject();
  writer.Key("User-Agent").BeginArray().String("trim_player").EndArray();
  writer.EndObject();
  writer.Key("level").Int(1);
  writer.EndObject();

  SendPost("/v/api/v1/stream", writer.Build(),
           [cb  ](ApiResult response) mutable {
             ui::PlayStreamInfo info;
             if (response.Ok() && response.Data())
             {
               auto const* data = response.Data();
               if (auto const* cloud = data->Find("cloud_storage_info");
                   cloud && cloud->IsObject())
               {
                 info.cloud.present = true;
                 info.cloud.cloudStorageType = json::Int(cloud, "cloud_storage_type");
                 info.cloud.cloudNickName = json::Str(cloud, "cloud_nick_name");
                 info.cloud.valid = json::Flag(cloud, "valid");
                 info.cloud.disabled = json::Flag(cloud, "disabled");
                 info.cloud.isVip = json::Flag(cloud, "is_vip");
               }
               if (auto const* list = data->Find("direct_link_qualities");
                   list && list->IsArray())
               {
                 for (size_t i = 0; i < list->Size(); ++i)
                 {
                   auto const& entry = list->At(i);
                   if (!entry.IsObject()) continue;
                   ui::DirectLinkQuality quality;
                   quality.url = json::Str(&entry, "url");
                   if (quality.url.empty()) continue;
                   quality.resolution = json::Str(&entry, "resolution");
                   quality.bitrate = static_cast<int64_t>(json::Num(&entry, "bitrate"));
                   quality.progressive = json::Flag(&entry, "progressive");
                   quality.isM3u8 = json::Flag(&entry, "is_m3u8");
                   info.directLinkQualities.push_back(std::move(quality));
                 }
               }
               if (auto const* header = data->Find("header"); header && header->IsObject())
               {
                 auto const* obj = dynamic_cast<JsonValue const*>(header);
                 for (size_t i = 0; obj && i < obj->Size(); ++i)
                 {
                   const std::string& key = obj->KeyAt(i);
                   if (key.empty()) continue;
                   auto const& value = obj->At(i);
                   std::string text;
                   if (value.IsArray())
                   {
                     for (const auto& part : json::StrArray(&value))
                     {
                       if (!text.empty()) text += ' ';
                       text += part;
                     }
                   }
                   else if (value.IsObject())
                   {
                     continue;
                   }
                   else
                   {
                     text = value.AsString();
                   }
                   if (!text.empty()) info.headers.emplace_back(key, text);
                 }
               }
             }
             cb(ToUiResult(response), std::move(info));
           });
}

// 取/切清晰度流（t109）：`POST /v/api/v1/play/play`（官方 `VB.e` + `PlayPlayReqParams`）。
// 字段映射照官方 `C1856nU` 的组包：media_guid / resolution / bitrate / start_timestamp /
// video_guid / audio_guid / subtitle_guid。`start_timestamp` 是秒（官方 `PlayInfoModel` 的 ts）。
// 原画档（resolution 为空）不发请求：直接回 `media/range/<media_guid>`，与 play/info 的起播地址
// 同形（官方 `PlayPlayModel.originalLink()`），续播由播放层 seek 完成。
// 8 参版本转调下面的 9 参版本、`video_encoder` 留空（与官方一致，由服务端决定编码）。
void VodApiImpl::GetPlayStreamAsync(std::string const& mediaGuid, std::string const& videoGuid,
                                    std::string const& audioGuid, std::string const& subtitleGuid,
                                    std::string const& resolution, int64_t bitrate,
                                    int64_t startTimestampMs,
                                    std::function<void(ui::ApiResult, ui::PlayStream)> cb)
{
  GetPlayStreamAsync(mediaGuid, videoGuid, audioGuid, subtitleGuid, resolution, bitrate,
                     startTimestampMs, std::string(), std::move(cb));
}

// issue #104：`videoEncoder` 非空才写蛇形 `video_encoder`（服务端只认蛇形，驼峰被忽略；
// 可选值 `hevc` / `h264`，`h265` 等回 8192 `TRIM_ERROR_PARAM_ERROR`）。官方 `C1856nU`
// 固定传 null，默认空串与此一致。原画分支不发 play/play，编码参数无意义。
void VodApiImpl::GetPlayStreamAsync(std::string const& mediaGuid, std::string const& videoGuid,
                                    std::string const& audioGuid, std::string const& subtitleGuid,
                                    std::string const& resolution, int64_t bitrate,
                                    int64_t startTimestampMs, std::string const& videoEncoder,
                                    std::function<void(ui::ApiResult, ui::PlayStream)> cb)
{
  const std::string baseUrl = CurrentBaseUrl();
  if (resolution.empty())
  {
    ui::PlayStream stream;
    if (mediaGuid.empty())
    {
      cb(MakeUiFailure("服务器没有返回 media_guid"), stream);
      return;
    }
    stream.url = baseUrl + "/v/api/v1/media/range/" + mediaGuid;
    ui::ApiResult result;
    result.transportOk = true;
    result.code = 0;
    cb(result, std::move(stream));
    return;
  }

  JsonWriter writer;
  writer.BeginObject();
  writer.Key("media_guid").String(mediaGuid);
  writer.Key("resolution").String(resolution);
  if (bitrate > 0) writer.Key("bitrate").Int(bitrate);
  if (startTimestampMs > 0) writer.Key("start_timestamp").Int(startTimestampMs / 1000);
  if (!videoGuid.empty()) writer.Key("video_guid").String(videoGuid);
  if (!audioGuid.empty()) writer.Key("audio_guid").String(audioGuid);
  if (!subtitleGuid.empty()) writer.Key("subtitle_guid").String(subtitleGuid);
  if (!videoEncoder.empty()) writer.Key("video_encoder").String(videoEncoder);
  writer.EndObject();

  SendPost("/v/api/v1/play/play", writer.Build(),
           [baseUrl, cb  ](ApiResult response) mutable {
             ui::PlayStream stream;
             if (response.Ok() && response.Data())
             {
               stream.playLink = json::Str(response.Data(), "play_link");
               // `play_link` 是相对路径（官方 `PlayPlayModel.playLink()` = base + playLink）。
               if (!stream.playLink.empty())
               {
                 if (stream.playLink.front() == '/')
                   stream.url = baseUrl + stream.playLink;
                 else
                   stream.url = stream.playLink;
               }
             }
             // -7015 = 官方 `TRIM_ERROR_STRM_NO_PERMISSION`（云盘 STRM 无转码权限）。
             stream.noStrmPermission = response.code == -7015;
             cb(ToUiResult(response), std::move(stream));
           });
}

// 原地切清晰度（t110）：`POST /v/api/v1/media/p` + `req="media.resetQuality"`。
// 官方 `C1264gb.f()` 组包：`PlayQualityReqParams(playLink, startTimestamp, Quality(res,bitrate), true, null)`，
// `req` 默认 `media.resetQuality`（`PlayQualityReqParams` 的默认参数），`clearCache=true`。
// 字段名是 camelCase（`playLink` / `startTimestamp` / `clearCache`），服务端按这组名字解析，
// 写成 snake_case 会回 `playLink missing or not string`（已实测）。
// 与 `play/play` 的差别：复用同一个转码会话，服务端只重写 `preset.m3u8`，不冷启动新会话。
void VodApiImpl::ResetPlayQualityAsync(std::string const& playLink, int64_t startTimestampMs,
                                       std::string const& resolution, int64_t bitrate,
                                       QualityResetCallback cb)
{
  if (playLink.empty() || resolution.empty())
  {
    cb(MakeUiFailure("缺少 play_link 或 resolution"), ui::QualityResetResult{});
    return;
  }

  JsonWriter writer;
  writer.BeginObject();
  writer.Key("playLink").String(playLink);
  writer.Key("startTimestamp").Int(startTimestampMs / 1000);
  writer.Key("quality").BeginObject();
  writer.Key("resolution").String(resolution);
  writer.Key("bitrate").Int(bitrate);
  writer.EndObject();
  writer.Key("clearCache").Bool(true);
  writer.Key("req").String("media.resetQuality");
  writer.EndObject();

  SendPost("/v/api/v1/media/p", writer.Build(),
           [cb  ](ApiResult response) mutable {
             ui::QualityResetResult reset;
             if (response.Ok() && response.Data())
             {
               // 官方 `ResetMediaModel.result` / `.updateM3U8`；`result` 是字符串 "succ"。
               reset.ok = json::Str(response.Data(), "result") == "succ";
               reset.updateM3u8 = json::Flag(response.Data(), "updateM3U8");
             }
             cb(ToUiResult(response), reset);
           });
}

// ---------------- 字幕 ----------------

// 官方 `SubtitleStream` → `ui::SubtitleTrack`。字段名与语义的易错点。
// `languageName` 服务端不给（官方是异步查 `/tag/iso6392`），这里留空，由屏回落「未知」。
static ui::SubtitleTrack MapSubtitleTrack(ui::IJsonValue const& entry)
{
  ui::SubtitleTrack track;
  track.guid = json::Str(&entry, "guid");
  track.language = json::Str(&entry, "language");
  track.title = json::Str(&entry, "title");
  track.format = json::Str(&entry, "format");
  track.codecName = json::Str(&entry, "codec_name");
  track.trimId = json::Str(&entry, "trim_id");
  track.url = json::Str(&entry, "url");
  track.index = json::Int(&entry, "index", -1);
  track.fileSize = json::Int(&entry, "file_size", 0);
  track.isExternal = json::Int(&entry, "is_external", 0) == 1;
  track.isDefault = json::Int(&entry, "is_default", 0) == 1;
  track.isForced = json::Int(&entry, "forced", 0) == 1;
  track.isBitmap = json::Int(&entry, "is_bitmap", 0) == 1;
  // 官方 `isPgs()` 是两个条件任一：codec_name 命中 或 is_bitmap==1。
  track.isPgs = track.codecName == "hdmv_pgs_subtitle" || track.isBitmap;
  // `isExtraFile = extra_file==1 && !isPgs()`（官方 `SubtitleStream.isExtraFile()`）。
  track.isExtraFile = json::Int(&entry, "extra_file", 0) == 1 && !track.isPgs;
  return track;
}

void VodApiImpl::SearchSubtitlesAsync(std::string const& mediaGuid, std::string const& lan,
                                      SubtitleSearchCallback cb)
{
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("lan").String(lan);
  writer.Key("media_guid").String(mediaGuid);
  writer.EndObject();

  SendPost("/v/api/v1/subtitle/search", writer.Build(),
           [cb = std::move(cb), lan](ApiResult response) mutable {
             std::vector<ui::SubtitleSearchResult> results;
             if (response.Ok() && response.Data())
             {
               // 回包 `SearchSubtitleModel{lan, subtitles:[...]}`。
               if (auto const* list = response.Data()->Find("subtitles");
                   list && list->IsArray())
               {
                 for (size_t i = 0; i < list->Size(); ++i)
                 {
                   auto const& entry = list->At(i);
                   if (!entry.IsObject()) continue;
                   ui::SubtitleSearchResult item;
                   item.filename = json::Str(&entry, "filename");
                   item.source = json::Str(&entry, "source");
                   item.sourceId = json::Str(&entry, "source_id");
                   item.trimId = json::Str(&entry, "trim_id");
                   item.format = json::Str(&entry, "format");
                   item.type = json::Str(&entry, "type");
                   item.downloadCount = static_cast<int64_t>(json::Num(&entry, "download"));
                   item.isExisting = json::Flag(&entry, "is_exit_file");
                   results.push_back(std::move(item));
                 }
               }
             }
             cb(ToUiResult(response), lan, std::move(results));
           });
}

void VodApiImpl::DownloadSubtitleAsync(std::string const& mediaGuid, std::string const& trimId,
                                       SubtitleDownloadCallback cb)
{
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("media_guid").String(mediaGuid);
  writer.Key("trim_id").String(trimId);
  // 官方恒传 0（异步下载，`SearchDownloadReqParams` 的默认值）。
  writer.Key("sync_download").Int(0);
  writer.EndObject();

  SendPost("/v/api/v1/subtitle/download", writer.Build(),
           [cb = std::move(cb)](ApiResult response) mutable {
             ui::SubtitleTrack track;
             if (response.Ok() && response.Data() && response.Data()->IsObject())
               track = MapSubtitleTrack(*response.Data());
             cb(ToUiResult(response), std::move(track));
           });
}

void VodApiImpl::PreDownloadSubtitleAsync(std::string const& mediaGuid,
                                          std::string const& subtitleGuid, ResultCallback cb)
{
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("media_guid").String(mediaGuid);
  writer.Key("subtitle_guid").String(subtitleGuid);
  writer.EndObject();

  SendPost("/v/api/v1/subtitle/predownload", writer.Build(),
           [cb = std::move(cb)](ApiResult response) mutable { cb(ToUiResult(response)); });
}

void VodApiImpl::MarkNasSubtitleAsync(std::string const& mediaGuid, std::string const& filePath,
                                      SubtitleDownloadCallback cb)
{
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("media_guid").String(mediaGuid);
  // `filepaths` 是数组（官方 `MarkSubtitleRequest(filepaths = Collections.singletonList(path))`）。
  writer.Key("filepaths").BeginArray().String(filePath).EndArray();
  writer.EndObject();

  Send("PUT", "/v/api/v1/subtitle/mark", writer.Build(),
       [cb = std::move(cb)](ApiResult response) mutable {
         ui::SubtitleTrack track;
         if (response.Ok() && response.Data() && response.Data()->IsObject())
           track = MapSubtitleTrack(*response.Data());
         cb(ToUiResult(response), std::move(track));
       });
}

void VodApiImpl::DeleteSubtitleAsync(std::string const& subtitleGuid, std::string const& label,
                                     ResultCallback cb)
{
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("subtitle_guid").String(subtitleGuid);
  writer.Key("label").String(label);
  writer.EndObject();

  // DELETE 带 body（官方 `@HTTP(method = "DELETE", hasBody = true)`）。
  Send("DELETE", "/v/api/v1/subtitle/del", writer.Build(),
       [cb = std::move(cb)](ApiResult response) mutable { cb(ToUiResult(response)); });
}

void VodApiImpl::FetchSubtitleFileAsync(std::string const& subtitleGuid, SubtitleFileCallback cb)
{
  SendBinary("GET", "/v/api/v1/subtitle/dl/" + UrlEncode(subtitleGuid),
             [cb = std::move(cb)](ApiResult result, std::string bytes) mutable {
               std::vector<uint8_t> data(bytes.begin(), bytes.end());
               cb(ToUiResult(result), std::move(data));
             });
}

void VodApiImpl::ListServerPathAsync(std::string const& path, ServerPathCallback cb)
{
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("path").String(path);
  writer.EndObject();

  SendPost("/v/api/v1/server/path", writer.Build(),
           [cb = std::move(cb)](ApiResult response) mutable {
             std::vector<ui::IVodApi::ServerDirEntry> entries;
             if (response.Ok() && response.Data())
             {
               // 回包是 `AuthDirList[]`（官方 `VB.a`）。每个目录条目自己的 `files[]`
               // 才是内容；根请求的数组元素就是授权目录，其 files[] 即根下列表。
               auto collect = [&entries](ui::IJsonValue const& list) {
                 if (!list.IsArray())
                   return;
                 for (size_t i = 0; i < list.Size(); ++i)
                 {
                   auto const& item = list.At(i);
                   if (!item.IsObject())
                     continue;
                   ui::IVodApi::ServerDirEntry entry;
                   entry.path = json::Str(&item, "path");
                   entry.filename = json::Str(&item, "filename");
                   entry.isDir = json::Flag(&item, "is_dir") || json::Flag(&item, "isRoot") ||
                                 json::Flag(&item, "isSubRoot");
                   if (entry.filename.empty() && !entry.path.empty())
                   {
                     const size_t pos = entry.path.find_last_of("/\\");
                     entry.filename = pos == std::string::npos ? entry.path
                                                               : entry.path.substr(pos + 1);
                   }
                   if (!entry.filename.empty())
                     entries.push_back(std::move(entry));
                 }
               };

               if (response.Data()->IsArray())
               {
                 // 数组元素可能是「授权目录」（内容在 files[]）或直接是条目。
                 for (size_t i = 0; i < response.Data()->Size(); ++i)
                 {
                   auto const* files = response.Data()->At(i).Find("files");
                   if (files && files->IsArray())
                   {
                     collect(*files);
                     break;
                   }
                 }
                 if (entries.empty())
                   collect(*response.Data());
               }
               else if (response.Data()->IsObject())
               {
                 if (auto const* files = response.Data()->Find("files"))
                   collect(*files);
               }
             }
             cb(ToUiResult(response), std::move(entries));
           });
}

void VodApiImpl::ResetSubtitleAsync(std::string const& playLink, int64_t startTimestampMs,
                                    int subtitleIndex, SubtitleResetCallback cb)
{
  if (playLink.empty())
  {
    // 官方 `PlayerViewModel.z`：playLink 为空直接报「切换字幕失败」，不发请求。
    ApiResult failure;
    failure.transportOk = true;
    failure.code = -1;
    failure.error = "缺少 play_link";
    cb(ToUiResult(failure), ui::SubtitleResetResult{});
    return;
  }

  JsonWriter writer;
  writer.BeginObject();
  writer.Key("subtitleIndex").Int(subtitleIndex);
  writer.Key("startTimestamp").Int(startTimestampMs / 1000);
  writer.Key("playLink").String(playLink);
  writer.Key("req").String("media.resetSubtitle");
  writer.EndObject();

  SendPost("/v/api/v1/media/p", writer.Build(),
           [cb = std::move(cb)](ApiResult response) mutable {
             ui::SubtitleResetResult reset;
             if (response.Ok() && response.Data())
             {
               reset.ok = json::Str(response.Data(), "result") == "succ";
               reset.updateM3u8 = json::Flag(response.Data(), "updateM3U8");
             }
             cb(ToUiResult(response), reset);
           });
}

void VodApiImpl::ResetAudioAsync(std::string const& playLink, int64_t startTimestampMs,
                                 int audioIndex, AudioResetCallback cb)
{
  if (playLink.empty())
  {
    // 官方 `PlayerActivity.F` 分支 C 只在 `playPlayModel != null` 时发请求；
    // playLink 为空意味着当前会话不是转码会话，调用方应改走客户端切轨。
    ApiResult failure;
    failure.transportOk = true;
    failure.code = -1;
    failure.error = "缺少 play_link";
    cb(ToUiResult(failure), ui::SubtitleResetResult{});
    return;
  }

  // 官方 `ResetAudioReqParams`（VB.y）：audioEncoder 恒为空串（字段必须在，服务端按字段
  // 存在性校验）、audioIndex 取 `AudioStream.index`（null → -1）、
  // startTimestamp 是秒（`SeekController.getCurrentPosition()` 已 /1000）。
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("audioEncoder").String("");
  writer.Key("audioIndex").Int(audioIndex);
  writer.Key("startTimestamp").Int(startTimestampMs / 1000);
  writer.Key("playLink").String(playLink);
  writer.Key("req").String("media.resetAudio");
  writer.EndObject();

  SendPost("/v/api/v1/media/p", writer.Build(),
           [cb = std::move(cb)](ApiResult response) mutable {
             // 回包与 resetSubtitle 同构（`ResetMediaModel`）：`result == "succ"` + `updateM3U8`。
             ui::SubtitleResetResult reset;
             if (response.Ok() && response.Data())
             {
               reset.ok = json::Str(response.Data(), "result") == "succ";
               reset.updateM3u8 = json::Flag(response.Data(), "updateM3U8");
             }
             cb(ToUiResult(response), reset);
           });
}

void VodApiImpl::TranscodeStatisAsync(std::string const& playLink, TranscodeStatisCallback cb)
{
  if (playLink.empty())
  {
    // 空 playLink = 当前会话没有转码（原画/直连），官方在这种会话里根本不发这个请求。
    ApiResult failure;
    failure.transportOk = true;
    failure.code = -1;
    failure.error = "缺少 play_link";
    cb(ToUiResult(failure), ui::TranscodeStatis{});
    return;
  }

  JsonWriter writer;
  writer.BeginObject();
  writer.Key("playLink").String(playLink);
  writer.Key("req").String("media.transcodeStatis");
  writer.EndObject();

  SendPost("/v/api/v1/media/p", writer.Build(),
           [cb = std::move(cb)](ApiResult response) mutable {
             ui::TranscodeStatis stats;
             if (response.Ok() && response.Data())
             {
               auto const* data = response.Data();
               stats.result = json::Str(data, "result");
               stats.reqid = json::Str(data, "reqid");
               stats.resolution = json::Str(data, "resolution");
               stats.bitrate = static_cast<int64_t>(json::Num(data, "bitrate"));
               stats.transcoded = json::Flag(data, "transcoded");
               // 转码原因是整数数组（1..6），空数组 = 不是因转码而转（服务端偶尔漏给）。
               if (auto const* reasons = data->Find("transcodingReason");
                   reasons && reasons->IsArray())
               {
                 for (size_t i = 0; i < reasons->Size(); ++i)
                   stats.transcodingReason.push_back(
                       static_cast<int>(reasons->At(i).AsNumber()));
               }
               if (auto const* video = data->Find("video"); video && video->IsObject())
               {
                 stats.video.encoder = json::Str(video, "encoder");
                 stats.video.dynamicRange = json::Str(video, "dynamicRange");
                 stats.video.transcodingRate = json::Str(video, "transcodingRate");
                 // 官方 `video.selectedGpu` 是字符串（`String.valueOf` 之后直接显示 0/1）。
                 stats.video.selectedGpu = json::Str(video, "selectedGpu");
                 stats.video.droppedFrames = json::Int(video, "droppedFrames", -1);
                 stats.video.corruptedFrames = json::Int(video, "corruptedFrames", -1);
                 stats.video.decodeMethod = json::Int(video, "decodeMethod", -1);
                 stats.video.encodeMethod = json::Int(video, "encodeMethod", -1);
               }
               if (auto const* audio = data->Find("audio"); audio && audio->IsObject())
               {
                 stats.audio.encoder = json::Str(audio, "encoder");
                 stats.audio.channels = json::Int(audio, "channels");
               }
             }
             cb(ToUiResult(response), stats);
           });
}

void VodApiImpl::GetFavoriteListAsync(
    std::string const& type, int page, int pageSize, ui::LibrarySort sort, bool ascending,
    std::vector<std::pair<std::string, std::string>> const& tags, PageCallback cb)
{
  const std::string baseUrl = CurrentBaseUrl();
  // 官方 `C0234Ir.T()` 把 type 交给 `C1909o30.e(type, "type")`，最终落在 tags.type，
  // 且值是字符串数组（`f()` 对 type 调 `Collections.singletonList`）。放在 body 顶层会被
  // 服务端忽略——六个 tab 会拿到同一批收藏（实测 total 都是 3）。
  // 筛选标签同样在 `tags` 里（`C2794yN.a` → `MoviesViewModel.o`），不能丢。
  // 这里复用 item/list 的编码器，保证 tags.type 的数组形态只有一处实现。
  ui::ItemListQuery query;
  query.page = page;
  query.pageSize = pageSize;
  query.sort = sort;
  query.ascending = ascending;
  if (!type.empty())
  {
    const auto parsed = ui::ParseMediaType(type);
    if (parsed != ui::MediaType::Unknown)
      query.types.push_back(parsed);
  }
  for (auto const& tag : tags)
  {
    // tab 自己的 type 优先；筛选面板里不会出现 type 组（只有「全部」tab 有），这里仍防一手。
    if (tag.first == "type")
    {
      if (type.empty())
      {
        const auto parsed = ui::ParseMediaType(tag.second);
        if (parsed != ui::MediaType::Unknown)
          query.types.push_back(parsed);
      }
      continue;
    }
    query.tags.push_back(tag);
  }
  const std::string body = SerializeItemListBody(query);
  SendPost("/v/api/v1/favorite/list", body, [baseUrl, cb](ApiResult response) mutable {
    std::vector<ui::MediaCard> cards;
    int total = 0;
    if (response.Ok())
    {
      const auto itemPage = MapItemPage(response.Data());
      total = itemPage.total;
      for (auto const& item : itemPage.items) cards.push_back(MakeCard(item, baseUrl));
    }
    cb(ToUiResult(response), std::move(cards), total);
  });
}

void VodApiImpl::GetUserInfoAsync(std::function<void(ui::ApiResult, ui::UserInfo)> cb)
{
  SendGet("/v/api/v1/user/info", [cb](ApiResult response) mutable {
    ui::UserInfo info;
    if (response.Ok() && response.Data())
    {
      info.username = json::Str(response.Data(), "username");
      info.admin = json::Num(response.Data(), "is_admin") != 0.0;
      info.lan = json::Str(response.Data(), "lan");
      auto const* audioLan = response.Data()->Find("audio_lan");
      // 空串是「任意语言」这个合法选项，null/缺失才表示音频组不可用（官方 GS.java case 1）。
      info.hasAudioLan = audioLan && !audioLan->IsNull();
      if (info.hasAudioLan) info.audioLan = audioLan->AsString();
    }
    cb(ToUiResult(response), std::move(info));
  });
}

// issue #63：官方 DS.java 的两套 body —— 字幕只带 lan；音频带 audio_lan + 当前缓存的 lan
// （取不到发空串，服务端用它避免把字幕偏好覆盖掉）。
void VodApiImpl::UpdateUserLanguageAsync(ui::UserLanguageUpdate const& update,
                                         ResultCallback cb)
{
  JsonWriter writer;
  writer.BeginObject();
  if (update.audio)
  {
    writer.Key("audio_lan").String(update.value);
    writer.Key("lan").String(update.cachedLan);
  }
  else
  {
    writer.Key("lan").String(update.value);
  }
  writer.EndObject();
  SendPost("/v/api/v1/user/info", writer.Build(),
           [cb](ApiResult response) mutable { cb(ToUiResult(response)); });
}

void VodApiImpl::GetServerInfoAsync(ServerInfoCallback cb)
{
  SendGet("/v/api/v1/server/info", [cb](ApiResult response) mutable {
    ui::ServerInfo info;
    if (response.Ok() && response.Data())
    {
      info.guid = json::Str(response.Data(), "guid");
      info.name = json::Str(response.Data(), "name");
      info.lan = json::Str(response.Data(), "lan");
      // 字段存在且为数组才参与过滤；缺失/null 时不过滤（官方只判 getSupportedLanguages() != null）。
      auto const* supported = response.Data()->Find("supported_languages");
      info.hasSupportedLanguages = supported && !supported->IsNull() && supported->IsArray();
      if (info.hasSupportedLanguages) info.supportedLanguages = json::StrArray(supported);
    }
    cb(ToUiResult(response), std::move(info));
  });
}

// issue #62：官方 `VB.Q`（body 是 HashMap，字段是 key/mdb_guid/value，value 传 null）与
// `C2584vw` case 3。服务端没存过这条时回 code=-6「Not Found」，与其它业务错误一样交回调用方。
void VodApiImpl::GetAccountSettingAsync(std::string const& key, std::string const& mdbGuid,
                                        AccountSettingCallback cb)
{
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("key").String(key);
  writer.Key("mdb_guid").String(mdbGuid);
  writer.Key("value").Null();
  writer.EndObject();
  SendPost("/v/api/v1/user/getData", writer.Build(), [key, mdbGuid, cb](ApiResult response) mutable {
    ui::AccountSetting setting;
    setting.key = key;
    setting.mdbGuid = mdbGuid;
    if (response.Ok() && response.Data())
    {
      // 服务端原样回 {key, mdb_guid, value}；value 是序列化字符串（官方 `UserSettingModel`）。
      auto const* value = response.Data()->Find("value");
      if (value && !value->IsNull())
      {
        setting.value = value->AsString();
        setting.hasValue = true;
      }
    }
    cb(ToUiResult(response), std::move(setting));
  });
}

// issue #62：官方 `VB.c0`（`@Body UserSettingModel`，字段 key / mdb_guid / value）。
// 这里返回体的 data 不消费：成功只看 code=0（官方 `Yf` case 24 的 onFail 是空操作）。
void VodApiImpl::SetAccountSettingAsync(ui::AccountSetting const& setting, ResultCallback cb)
{
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("key").String(setting.key);
  writer.Key("mdb_guid").String(setting.mdbGuid);
  writer.Key("value").String(setting.value);
  writer.EndObject();
  SendPost("/v/api/v1/user/setData", writer.Build(),
           [cb](ApiResult response) mutable { cb(ToUiResult(response)); });
}

void VodApiImpl::GetActorListAsync(std::string const& guid, PersonsCallback cb)
{
  const std::string baseUrl = CurrentBaseUrl();
  JsonWriter writer;
  writer.BeginObject();
  writer.Key("page").Int(1);
  writer.Key("page_size").Int(60);
  writer.EndObject();
  SendWith(CurrentBaseUrl(), "POST", "/v/api/v1/person/list/" + UrlEncode(guid), writer.Build(),
           true, [baseUrl, cb](ApiResult response) mutable {
             std::vector<ui::PersonInfo> persons;
             if (response.Ok() && response.Data())
             {
               auto const* list = response.Data()->Find("list");
               if (list && list->IsArray())
               {
                 for (size_t i = 0; i < list->Size(); ++i)
                 {
                   auto const& entry = list->At(i);
                   if (!entry.IsObject())
                     continue;
                   ui::PersonInfo person;
                   person.guid = json::Str(&entry, "person_guid");
                   person.name = json::Str(&entry, "name");
                   person.role = json::Str(&entry, "role");
                   // 官方卡片副标题：演员显示「饰 <角色>」，导演/编剧显示职务（`item_actor.xml`）。
                   if (person.role.empty())
                   {
                     const std::string job = json::Str(&entry, "job");
                     if (job == "Director")
                       person.role = "导演";
                     else if (job == "Actor")
                       person.role = "演员";
                     else if (job == "Writer" || job == "Screenplay")
                       person.role = "编剧";
                     else
                       person.role = job;
                   }
                   else
                   {
                     person.role = "饰 " + person.role;
                   }
                   const std::string profile = json::Str(&entry, "profile_path");
                   person.avatarUrl = BuildPosterUrl(baseUrl, profile, kCardPosterWidth);
                   persons.push_back(std::move(person));
                 }
               }
             }
             cb(ToUiResult(response), std::move(persons));
           });
}

// 详情页下半部分：官方 `GET /v/api/v1/stream/list/<guid>` 一次返回 video/audio/subtitle + files。
// 取「默认音轨 / 默认字幕」，没有默认标记就取第一条。
//
// 一部片可能有多个媒体文件（TV 放送版 / 限制解除版…），此时四个数组里每个文件的流都在。
// 官方客户端每条流都按 `media_guid` 过滤（`MediaStreamInfoModel.subtitleData/audioData`，
// 视频/文件按 `guid` 匹配，`C2107qN.java:289-380`），不过滤就会出现「4 条字幕、两两重复」。
// 这里 `mediaGuid` 为空时退回「首个视频流的 media_guid」（官方详情页 `MoviesViewModel.j`
// 的兜底），两者都没有就不过滤（老服务端不给 media_guid 时不能把整组流丢掉）。
void VodApiImpl::GetMediaStreamsForMediaAsync(std::string const& guid,
                                              std::string const& mediaGuid, StreamsCallback cb)
{
  SendGet("/v/api/v1/stream/list/" + UrlEncode(guid),
          [cb, mediaGuid](ApiResult response) mutable {
    ui::MediaStreams streams;
    if (response.Ok() && response.Data())
    {
      auto const* data = response.Data();
      auto const* videos = data->Find("video_streams");
      auto const* audios = data->Find("audio_streams");
      auto const* subtitles = data->Find("subtitle_streams");
      auto const* files = data->Find("files");

      // 过滤键：调用方给的优先，否则首个视频流的 media_guid。
      std::string key = mediaGuid;
      if (key.empty() && videos && videos->IsArray() && videos->Size() > 0)
        key = json::Str(&videos->At(0), "media_guid");

      // 列表里没有任何一条带 media_guid 时不能按它过滤：老服务端的字段缺失，
      // 过滤会把整组流清空。只有「确认这组流按文件分组」时才启用。
      auto hasMediaGuid = [](ui::IJsonValue const* list) {
        if (!list || !list->IsArray()) return false;
        for (size_t i = 0; i < list->Size(); ++i)
          if (!json::Str(&list->At(i), "media_guid").empty()) return true;
        return false;
      };
      const bool filterVideos = !key.empty() && hasMediaGuid(videos);
      const bool filterAudios = !key.empty() && hasMediaGuid(audios);
      const bool filterSubtitles = !key.empty() && hasMediaGuid(subtitles);

      // 通过过滤的下标（保序）。视频/文件用 `guid` 匹配，其余用 `media_guid`。
      auto accepted = [&key](ui::IJsonValue const* list, bool filter, char const* field) {
        std::vector<size_t> out;
        if (!list || !list->IsArray()) return out;
        for (size_t i = 0; i < list->Size(); ++i)
        {
          if (filter && json::Str(&list->At(i), field) != key) continue;
          out.push_back(i);
        }
        return out;
      };
      const std::vector<size_t> videoIdx = accepted(videos, filterVideos, "media_guid");
      const std::vector<size_t> audioIdx = accepted(audios, filterAudios, "media_guid");
      const std::vector<size_t> subtitleIdx = accepted(subtitles, filterSubtitles, "media_guid");
      streams.mediaGuid = key;

      if (!videoIdx.empty())
      {
        auto const& video = videos->At(videoIdx.front());
        streams.videoGuid = json::Str(&video, "guid");
        streams.videoCodec = json::Str(&video, "codec_name");
        streams.resolutionType = json::Str(&video, "resolution_type");
        streams.colorRangeType = json::Str(&video, "color_range_type");
        streams.videoBps = json::Int(&video, "bps");
        streams.videoBitDepth = json::Int(&video, "bit_depth");
        streams.videoDurationSec = json::Int(&video, "duration");
        streams.videoHeight = json::Int(&video, "height");
        // 播放信息面板的列 D / 媒体源列：官方 `PlayerInfoView.setVideoInfo` 直接读这几个原值。
        streams.videoWidth = json::Int(&video, "width");
        streams.videoFrameRate = json::Str(&video, "avg_frame_rate");
        streams.videoPixFmt = json::Str(&video, "pix_fmt");
        streams.videoWrapper = json::Str(&video, "wrapper");
      }
      if (!audioIdx.empty())
      {
        streams.audioCount = static_cast<int>(audioIdx.size());
        size_t audioPick = audioIdx.front();
        for (size_t i : audioIdx)
        {
          if (json::Int(&audios->At(i), "is_default") == 1)
          {
            audioPick = i;
            break;
          }
        }
        for (size_t i : audioIdx)
        {
          auto const& entry = audios->At(i);
          ui::StreamOption option;
          option.label = json::Str(&entry, "title");
          const std::string language = json::Str(&entry, "language");
          if (option.label.empty()) option.label = language;
          else if (!language.empty()) option.label += "（" + language + "）";
          option.detail = json::Str(&entry, "codec_name");
          const std::string channels = std::to_string(json::Int(&entry, "channels"));
          if (channels != "0") option.detail += " · " + channels + " 声道";
          const std::string audioType = json::Str(&entry, "audio_type");
          if (!audioType.empty()) option.detail += " · " + audioType;
          option.guid = json::Str(&entry, "guid");
          option.index = json::Int(&entry, "index", -1);
          option.selected = (i == audioPick);
          // 服务端 `title`（如「[国语] DTS环绕声」）必须映射：官方播放页
          // `CS.java:390-407` 的右侧说明是 `codec + channelLayout + title`，且同一 `language`
          // 下多条音轨只能靠它区分（实测 8 条音轨 language 全是 chi，缺 title 就全显示「中文」）。
          option.title = json::Str(&entry, "title");
          // 详情页下拉按官方 `VZ.j` 自己拼行文本：语言码 + 编解码 + 声道布局（见 DetailScreen）。
          option.languageName = language;
          option.codecName = json::Str(&entry, "codec_name");
          option.channelLayout = json::Str(&entry, "channel_layout");
          option.isDefault = json::Int(&entry, "is_default") == 1;
          // 播放信息面板的音频列取「当前选中轨」，所以规格字段要挂在每条 option 上。
          // `sample_rate` / `bps` 服务端给的是字符串（"48000"），`json::Int` 会读到 0。
          option.channels = json::Int(&entry, "channels");
          const std::string optionRate = json::Str(&entry, "sample_rate");
          option.sampleRate = optionRate.empty() ? json::Int(&entry, "sample_rate")
                                                 : std::atoi(optionRate.c_str());
          const std::string optionBps = json::Str(&entry, "bps");
          option.bps = optionBps.empty() ? json::Int(&entry, "bps") : std::atoi(optionBps.c_str());
          streams.audioOptions.push_back(std::move(option));
        }
        auto const& audio = audios->At(audioPick);
        streams.audioLanguage = json::Str(&audio, "language");
        streams.audioCodec = json::Str(&audio, "codec_name");
        streams.audioType = json::Str(&audio, "audio_type");
        // 服务端 sample_rate 是字符串（"48000"），json::Int 会读到 0。
        const std::string sampleRate = json::Str(&audio, "sample_rate");
        streams.audioSampleRate = sampleRate.empty() ? json::Int(&audio, "sample_rate")
                                                     : std::atoi(sampleRate.c_str());
      }
      if (!subtitleIdx.empty())
      {
        streams.subtitleCount = static_cast<int>(subtitleIdx.size());
        // 默认字幕只按 `is_default` 取，没有就第一条（官方 `C2107qN.h0()`：item 带
        // `subtitleGUID` 就按它，否则取过滤后第一条）。不按语言偏好猜：用户真正选过的那条
        // 只有 `play/info` 回包知道（`play/record` 记忆），详情页用它覆盖（`LoadRememberedStreams`）。
        size_t subtitlePick = subtitleIdx.front();
        for (size_t i : subtitleIdx)
        {
          if (json::Int(&subtitles->At(i), "is_default") == 1)
          {
            subtitlePick = i;
            break;
          }
        }
        for (size_t i : subtitleIdx)
        {
          auto const& entry = subtitles->At(i);
          ui::StreamOption option;
          // `detail` 只放纯格式名（播放页要用它拼文件名 `sub-<guid>.<format>`，
          // 混进「· 外挂」会变成非法扩展名）。外挂/默认标记走 `guid` 之外的独立字段。
          option.label = json::Str(&entry, "language");
          if (option.label.empty()) option.label = json::Str(&entry, "title");
          const std::string format = json::Str(&entry, "format");
          option.detail = format.empty() ? json::Str(&entry, "codec_name") : format;
          option.guid = json::Str(&entry, "guid");
          option.index = json::Int(&entry, "index", -1);
          option.title = json::Str(&entry, "title");
          option.isExternal = json::Int(&entry, "is_external") == 1;
          option.isDefault = json::Int(&entry, "is_default") == 1;
          // 官方 `isPgs() = codec_name 命中 || is_bitmap==1`（`SubtitleStream.isPgs`）。
          // 播放页据此做图像轨门控，缺这一位屏内 `isPgs` 恒 false。
          option.isBitmap = json::Int(&entry, "is_bitmap") == 1;
          // 详情页下拉按官方 `VZ` 自己拼行文本：原始语言码走 `languageName`（屏查语言表转中文名）。
          option.languageName = json::Str(&entry, "language");
          option.codecName = json::Str(&entry, "codec_name");
          option.selected = (i == subtitlePick);
          streams.subtitleOptions.push_back(std::move(option));
        }
        auto const& subtitle = subtitles->At(subtitlePick);
        streams.subtitleLanguage = json::Str(&subtitle, "language");
        streams.subtitleCodec = json::Str(&subtitle, "codec_name");
      }
      // 「查看全部」弹窗（官方 `MediaStreamDialog`）：三组流按服务端原始顺序全量保留，
      // 不按媒体文件过滤。弹窗行文案照 `C2175r8.c()` 逐字段拼，所以这里原值照收。
      auto textField = [](ui::IJsonValue const* obj, std::string_view name) -> std::string {
        auto const* value = obj ? obj->Find(name) : nullptr;
        if (!value || value->IsNull()) return std::string();
        const std::string text = value->AsString();
        if (!text.empty()) return text;
        if (value->AsNumber() != 0.0)
        {
          char buffer[64] = {};
          std::snprintf(buffer, sizeof(buffer), "%.0f", value->AsNumber());
          return buffer;
        }
        return std::string();
      };
      auto present = [](ui::IJsonValue const* obj, std::string_view name) -> bool {
        auto const* value = obj ? obj->Find(name) : nullptr;
        return value && !value->IsNull();
      };
      if (videos && videos->IsArray())
      {
        streams.videoStreams.reserve(videos->Size());
        for (size_t i = 0; i < videos->Size(); ++i)
        {
          auto const& entry = videos->At(i);
          ui::MediaStreamVideo video;
          video.resolutionType = json::Str(&entry, "resolution_type");
          video.codecName = json::Str(&entry, "codec_name");
          video.profile = json::Str(&entry, "profile");
          video.level = json::Str(&entry, "level");
          video.displayAspectRatio = json::Str(&entry, "display_aspect_ratio");
          video.rFrameRate = json::Str(&entry, "r_frame_rate");
          video.colorRangeType = json::Str(&entry, "color_range_type");
          video.colorPrimaries = json::Str(&entry, "color_primaries");
          video.colorSpace = json::Str(&entry, "color_space");
          video.colorTransfer = json::Str(&entry, "color_transfer");
          video.pixFmt = json::Str(&entry, "pix_fmt");
          video.width = json::Int(&entry, "width");
          video.height = json::Int(&entry, "height");
          video.progressive = json::Int(&entry, "progressive");
          video.hasBps = present(&entry, "bps");
          video.bps = static_cast<int64_t>(json::Num(&entry, "bps"));
          video.hasBitDepth = present(&entry, "bit_depth");
          video.bitDepth = json::Int(&entry, "bit_depth");
          video.hasRefs = present(&entry, "refs");
          video.refs = json::Int(&entry, "refs");
          streams.videoStreams.push_back(std::move(video));
        }
      }
      if (audios && audios->IsArray())
      {
        streams.audioStreams.reserve(audios->Size());
        for (size_t i = 0; i < audios->Size(); ++i)
        {
          auto const& entry = audios->At(i);
          ui::MediaStreamAudio audio;
          audio.language = json::Str(&entry, "language");
          audio.codecName = json::Str(&entry, "codec_name");
          audio.profile = json::Str(&entry, "profile");
          audio.channelLayout = json::Str(&entry, "channel_layout");
          audio.sampleRate = textField(&entry, "sample_rate");
          audio.bps = textField(&entry, "bps");
          audio.hasChannels = present(&entry, "channels");
          audio.channels = json::Int(&entry, "channels");
          audio.isDefault = json::Int(&entry, "is_default") == 1;
          streams.audioStreams.push_back(std::move(audio));
        }
      }
      if (subtitles && subtitles->IsArray())
      {
        streams.subtitleStreams.reserve(subtitles->Size());
        for (size_t i = 0; i < subtitles->Size(); ++i)
        {
          auto const& entry = subtitles->At(i);
          ui::MediaStreamSubtitle subtitle;
          subtitle.language = json::Str(&entry, "language");
          subtitle.codecName = json::Str(&entry, "codec_name");
          subtitle.isDefault = json::Int(&entry, "is_default") == 1;
          subtitle.isForced = json::Int(&entry, "forced") == 1;
          subtitle.isExternal = json::Int(&entry, "is_external") == 1;
          streams.subtitleStreams.push_back(std::move(subtitle));
        }
      }
      if (files && files->IsArray() && files->Size() > 0)
      {
        // 文件按 `guid` 匹配过滤键；匹配不到退回 files[0]（单文件的老服务端照旧）。
        size_t filePick = 0;
        for (size_t i = 0; !key.empty() && i < files->Size(); ++i)
        {
          if (json::Str(&files->At(i), "guid") == key)
          {
            filePick = i;
            break;
          }
        }
        auto const& file = files->At(filePick);
        streams.filePath = json::Str(&file, "path");
        streams.fileSize = static_cast<int64_t>(json::Num(&file, "size"));
        streams.fileCreatedMs = static_cast<int64_t>(json::Num(&file, "create_time"));
        streams.addedMs = static_cast<int64_t>(json::Num(&file, "timestamp"));
      }
    }
    auto result = ToUiResult(response);
    cb(result, std::move(streams));
  });
}

void VodApiImpl::GetMediaStreamsAsync(std::string const& guid, StreamsCallback cb)
{
  GetMediaStreamsForMediaAsync(guid, std::string(), std::move(cb));
}

// 官方 `FilterListItemView.g()` 的标题 switch：服务端返回字段名，界面要显示中文分类名。
// 文案照 `res/values/strings.xml`。
char const* FilterGroupTitle(std::string const& key)
{
  if (key == "type") return "影视类型";
  if (key == "genres") return "类型";
  if (key == "locate") return "国家和地区";
  if (key == "decade") return "发行年份";
  if (key == "resolution") return "分辨率";
  if (key == "color_range") return "视频动态范围";
  if (key == "audio_type") return "音频规格";
  if (key == "recognition_status") return "匹配状态";
  if (key == "watched") return "是否已观看";
  return "";
}

// 界面用官方单数 key（`resolution` / `decade`，见 `C0235Is.e` 的 `put`），
// 服务端 `/tag/list` 返回的是复数 `resolutions` / `decades`。
std::string ServerTagKey(std::string const& key)
{
  if (key == "resolution") return "resolutions";
  if (key == "decade") return "decades";
  return key;
}

// 官方 `MainActivity` 里写死的四张显示名表（服务端只给 key）。值照 strings.xml。
char const* FixedFilterLabel(std::string const& key, std::string const& value)
{
  if (key == "resolution")
  {
    if (value == "480p") return "480p";
    if (value == "720p") return "720p";
    if (value == "1080p") return "1080p";
    if (value == "4k") return "4k";
    if (value == "8k") return "8k";
    if (value == "Others") return "其他";
    return nullptr;
  }
  if (key == "color_range")
  {
    if (value == "DolbyVision") return "杜比视界";
    if (value == "HDR10") return "HDR10";
    if (value == "HLG") return "HLG";
    if (value == "SDG") return "SDG";
    if (value == "Others") return "其他";
    return nullptr;
  }
  if (key == "audio_type")
  {
    if (value == "DolbySurround") return "杜比环绕";
    if (value == "DolbyAtmos") return "杜比全景声";
    if (value == "DTS-HD") return "DTS-HD";
    if (value == "DTS") return "DTS";
    if (value == "Stereo") return "立体声";
    if (value == "Others") return "其他";
    return nullptr;
  }
  if (key == "decade")
  {
    if (value == "Recent") return "今年";
    if (value == "Others") return "其他";
    return nullptr;
  }
  if (key == "recognition_status")
  {
    if (value == "1") return "未匹配";
    if (value == "2") return "已匹配";
    if (value == "3") return "读取 NFO";
    return nullptr;
  }
  if (key == "watched")
  {
    if (value == "1") return "已观看";
    if (value == "0") return "未观看";
    return nullptr;
  }
  if (key == "type")
  {
    if (value == "Movie") return "电影";
    if (value == "TV") return "电视节目";
    if (value == "LiveChannel") return "电视直播";
    return nullptr;
  }
  return nullptr;
}

void VodApiImpl::GetFilterTagsAsync(ui::FilterTagQuery const& query, FilterGroupsCallback cb)
{
  const std::string path = "/v/api/v1/tag/list?ancestor_guid=" + UrlEncode(query.ancestorGuid) +
                           "&parent_guid=" + UrlEncode(query.parentGuid) +
                           "&is_favorite=" + (query.favorite ? "1" : "0") +
                           "&type=" + UrlEncode(query.favoriteType);
  SendGet(path, [this, cb, query](ApiResult tags) mutable {
    std::vector<ui::FilterGroup> empty;
    if (!tags.Ok() || !tags.Data())
    {
      cb(ToUiResult(tags), std::move(empty));
      return;
    }
    // 官方拿两张服务端表把 key 换成显示名：`genres` 是整数 id → 名称，
    // `locate` 是 ISO3166 二字码 → 国名。其余分组是本地写死的表（`FixedFilterLabel`）。
    struct LabelTables
    {
      std::map<std::string, std::string> genres;
      std::map<std::string, std::string> countries;
    };
    auto tables = std::make_shared<LabelTables>();
    auto pending = std::make_shared<std::atomic<int>>(2);
    auto assemble = [tags, tables, query]() {
      std::vector<ui::FilterGroup> ready;

      // 官方 `C0235Is.a()`：服务端数组为空时整组不出现，不是留一个只有「全部」的空组。
      auto addServerGroup = [&](char const* groupKey) {
        auto const* array = tags.Data()->Find(ServerTagKey(groupKey));
        if (!array || !array->IsArray() || array->Size() == 0) return;
        ui::FilterGroup group;
        group.key = groupKey;
        group.title = FilterGroupTitle(groupKey);
        group.options.push_back(ui::FilterTagOption{"", "全部"});
        for (size_t i = 0; i < array->Size(); ++i)
        {
          auto const& entry = array->At(i);
          // 契约里的 IJsonValue 没有类型判断：字符串取 AsString（数字会给空串），
          // 空则退回 AsNumber（genres / recognition_status 是整数）。
          std::string value = entry.AsString();
          if (value.empty())
          {
            const double number = entry.AsNumber();
            if (number != 0.0) value = std::to_string(static_cast<int64_t>(number));
          }
          if (value.empty()) continue;
          std::string label;
          if (char const* fixed = FixedFilterLabel(groupKey, value)) label = fixed;
          if (label.empty() && std::string_view(groupKey) == "genres")
          {
            auto found = tables->genres.find(value);
            if (found != tables->genres.end()) label = found->second;
          }
          if (label.empty() && std::string_view(groupKey) == "locate")
          {
            auto found = tables->countries.find(value);
            if (found != tables->countries.end()) label = found->second;
          }
          if (label.empty()) label = value;
          group.options.push_back(ui::FilterTagOption{std::move(value), std::move(label)});
        }
        ready.push_back(std::move(group));
      };

      // 官方 `C0235Is.b(context, includeLive)`：收藏「全部」有电视直播，媒体库没有。
      auto addTypeGroup = [&](bool includeLive) {
        ui::FilterGroup group;
        group.key = "type";
        group.title = FilterGroupTitle("type");
        group.options.push_back(ui::FilterTagOption{"", "全部"});
        group.options.push_back(ui::FilterTagOption{"Movie", "电影"});
        group.options.push_back(ui::FilterTagOption{"TV", "电视节目"});
        if (includeLive) group.options.push_back(ui::FilterTagOption{"LiveChannel", "电视直播"});
        ready.push_back(std::move(group));
      };

      auto addWatchedGroup = [&]() {
        ui::FilterGroup group;
        group.key = "watched";
        group.title = FilterGroupTitle("watched");
        group.options.push_back(ui::FilterTagOption{"", "全部"});
        group.options.push_back(ui::FilterTagOption{"1", "已观看"});
        group.options.push_back(ui::FilterTagOption{"0", "未观看"});
        ready.push_back(std::move(group));
      };

      // 收藏页严格照 `C0235Is.e()` 的 `str` 分支：
      //   · LiveChannel 只走 genres，且没有 watched；
      //   · 只有「全部」tab 有影视类型（含电视直播）；
      //   · 电影/电视节目/单集/人物没有影视类型；
      //   · 其余组按服务端非空数组出现，watched 恒在最后。
      if (query.favorite)
      {
        if (query.favoriteType == "LiveChannel")
        {
          addServerGroup("genres");
          return ready;
        }
        if (query.favoriteType.empty()) addTypeGroup(true);
        addServerGroup("genres");
        addServerGroup("resolution");
        addServerGroup("color_range");
        addServerGroup("audio_type");
        addServerGroup("locate");
        addServerGroup("decade");
        addServerGroup("recognition_status");
        addWatchedGroup();
        return ready;
      }

      // 目录页官方 `str = "Video"`：只保留分辨率/动态范围/音频/观看状态，
      // 没有影视类型、类型、地区、年份和匹配状态。
      if (query.folder)
      {
        addServerGroup("resolution");
        addServerGroup("color_range");
        addServerGroup("audio_type");
        addWatchedGroup();
        return ready;
      }

      // 媒体库：官方 `b(context, false)` 的影视类型没有电视直播；分类卡不限定库，不出类型组。
      if (!query.classify) addTypeGroup(false);
      addServerGroup("genres");
      addServerGroup("resolution");
      addServerGroup("color_range");
      addServerGroup("audio_type");
      addServerGroup("locate");
      addServerGroup("decade");
      addServerGroup("recognition_status");
      addWatchedGroup();
      return ready;
    };
    // 两张表都回来了才组装，否则分组会拿 id 当显示名。
    auto finish = [cb, tags, pending, assemble]() {
      if (pending->fetch_sub(1) != 1) return;
      cb(ToUiResult(tags), assemble());
    };
    SendGet("/v/api/v1/tag/genres?lan=zh-CN", [this, tables, finish](ApiResult names) mutable {
      if (names.Ok() && names.Data() && names.Data()->IsArray())
      {
        auto const* list = names.Data();
        auto shared = std::make_shared<std::map<std::string, std::string>>();
        for (size_t i = 0; i < list->Size(); ++i)
        {
          auto const& entry = list->At(i);
          if (!entry.IsObject()) continue;
          const std::string id = std::to_string(static_cast<int64_t>(json::Num(&entry, "id")));
          const std::string value = json::Str(&entry, "value");
          if (!value.empty())
          {
            tables->genres[id] = value;
            (*shared)[id] = value;
          }
        }
        // 顺手把这份表存进详情页用的缓存，省掉一次重复请求。
        if (!shared->empty())
        {
          std::lock_guard<std::mutex> lock(m_genreMutex);
          if (!m_genreTable) m_genreTable = shared;
        }
      }
      finish();
    });
    SendGet("/v/api/v1/tag/iso3166?lan=zh-CN", [tables, finish](ApiResult names) mutable {
      if (names.Ok() && names.Data() && names.Data()->IsArray())
      {
        auto const* list = names.Data();
        for (size_t i = 0; i < list->Size(); ++i)
        {
          auto const& entry = list->At(i);
          if (!entry.IsObject()) continue;
          const std::string key = json::Str(&entry, "key");
          const std::string value = json::Str(&entry, "value");
          if (!key.empty() && !value.empty()) tables->countries[key] = value;
        }
      }
      finish();
    });
  });
}

std::unique_ptr<ui::IVodApi> CreateVodApiWithCredentials(ui::IUiServices& services,
                                                        ui::ISession& session,
                                                        AuthxCredentials credentials)
{
  return std::make_unique<VodApiImpl>(services, session, std::move(credentials));
}

} // namespace ui::services
