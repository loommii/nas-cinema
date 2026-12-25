// SPDX-License-Identifier: AGPL-3.0-or-later
// IVodApi 的实现（领域门面）。语义对齐官方 APK 的接口行为；
// HTTP/JSON/Authx/存储全部走 services 内部实现，屏幕层只认 IVodApi。
//
// 线程：所有 *Async 回调都在工作线程（IHttpClient 的约定）；本类不做线程切换。
#pragma once

#include "ui/contracts/IVodApi.h"
#include "ui/contracts/IUiServices.h"
#include "ui/services/ApiCore.h"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

namespace ui::services
{

class VodApiImpl final : public ui::IVodApi
{
public:
  VodApiImpl(ui::IUiServices& services, ui::ISession& session, AuthxCredentials credentials);
  ~VodApiImpl() override = default;

  void SetAuthFailedHandler(std::function<void()> handler) override;

  // 连接/会话
  void LoginAsync(std::string const& host, std::string const& user, std::string const& password,
                  ResultCallback cb) override;
  void BeginQrLoginAsync(std::string const& host, QrTicketCallback cb) override;
  void PollQrLoginAsync(std::string const& host, std::string const& ticketId,
                        QrStatusCallback cb) override;
  void CancelQrLoginAsync(std::string const& host, std::string const& ticketId) override;
  void LoginByQrAsync(std::string const& host, std::string const& payload,
                      ResultCallback cb) override;
  void GetServerVersionAsync(std::string const& host,
                             std::function<void(ui::ApiResult, std::string)> cb) override;
  void LogoutAsync(ResultCallback cb) override;
  void CheckTokenAsync(std::string const& host, std::string const& token,
                       ResultCallback cb) override;

  // 浏览
  void GetHomeSectionsAsync(SectionsCallback cb) override;
  void GetMediaLibrariesAsync(CardsCallback cb) override;
  void GetItemsAsync(ui::ItemListQuery const& query, PageCallback cb) override;
  void GetItemDetailAsync(std::string const& guid, DetailCallback cb) override;
  void GetSeasonsAsync(std::string const& guid, CardsCallback cb) override;
  void GetEpisodesAsync(std::string const& seasonGuid, EpisodesCallback cb) override;
  void GetPersonAsync(std::string const& guid,
                      std::function<void(ui::ApiResult, ui::PersonInfo)> cb) override;
  void GetPersonWorksAsync(std::string const& personGuid, std::string const& job, int page,
                           int pageSize, CardsCallback cb) override;
  void SearchAsync(std::string const& keyword,
                   std::function<void(ui::ApiResult, std::vector<ui::MediaCard>)> cb) override;

  // 播放与记录
  void GetPlayUrlAsync(PlayInfoRequest const& request, PlayUrlCallback cb) override;
  void SetWatchedAsync(std::string const& guid, bool watched, ResultCallback cb) override;
  void SetFavoriteAsync(std::string const& guid, bool favorite, ResultCallback cb) override;
  void SetPlayConfigAsync(ui::PlayConfig const& config, ResultCallback cb) override;
  void GetPlayListAsync(CardsCallback cb) override;
  void RemovePlayRecordAsync(std::string const& guid, ResultCallback cb) override;
  void ReportPlayRecordAsync(ui::PlayRecordReport const& report, ResultCallback cb) override;

  // t81 追加
  void GetServerConfigAsync(
      std::string const& host,
      std::function<void(ui::ApiResult, std::string serverName)> cb) override;
  void GetFavoriteSumAsync(std::function<void(ui::ApiResult, int count)> cb) override;
  void GetFavoriteListAsync(std::string const& type, int page, int pageSize, ui::LibrarySort sort,
                            bool ascending,
                            std::vector<std::pair<std::string, std::string>> const& tags,
                            PageCallback cb) override;
  void GetUserInfoAsync(std::function<void(ui::ApiResult, ui::UserInfo info)> cb) override;
  void UpdateUserLanguageAsync(ui::UserLanguageUpdate const& update, ResultCallback cb) override;
  void GetServerInfoAsync(ServerInfoCallback cb) override;
  void GetAccountSettingAsync(std::string const& key, std::string const& mdbGuid,
                              AccountSettingCallback cb) override;
  void SetAccountSettingAsync(ui::AccountSetting const& setting, ResultCallback cb) override;
  void GetActorListAsync(std::string const& guid, PersonsCallback cb) override;
  void GetMediaStreamsAsync(std::string const& guid, StreamsCallback cb) override;
  void GetMediaStreamsForMediaAsync(std::string const& guid, std::string const& mediaGuid,
                                    StreamsCallback cb) override;
  void GetLanguageTableAsync(LanguageTableCallback cb) override;
  void GetFilterTagsAsync(ui::FilterTagQuery const& query, FilterGroupsCallback cb) override;
  // t101
  void GetCategorySumAsync(
      std::function<void(ui::ApiResult, std::map<std::string, int> sums)> cb) override;
  // t109：分辨率切换
  void GetPlayQualitiesAsync(std::string const& mediaGuid, QualitiesCallback cb) override;
  void GetPlayStreamAsync(std::string const& mediaGuid, std::string const& videoGuid,
                          std::string const& audioGuid, std::string const& subtitleGuid,
                          std::string const& resolution, int64_t bitrate,
                          int64_t startTimestampMs,
                          std::function<void(ui::ApiResult, ui::PlayStream)> cb) override;
  void GetPlayStreamAsync(std::string const& mediaGuid, std::string const& videoGuid,
                          std::string const& audioGuid, std::string const& subtitleGuid,
                          std::string const& resolution, int64_t bitrate,
                          int64_t startTimestampMs, std::string const& videoEncoder,
                          std::function<void(ui::ApiResult, ui::PlayStream)> cb) override;
  void ResetPlayQualityAsync(std::string const& playLink, int64_t startTimestampMs,
                             std::string const& resolution, int64_t bitrate,
                             QualityResetCallback cb) override;
  // issue #95/#96：`/v/api/v1/stream`（云盘信息 / 直连档位 / 播放 header）。
  void GetPlayStreamInfoAsync(std::string const& mediaGuid, PlayStreamInfoCallback cb) override;

  // 字幕
  void SearchSubtitlesAsync(std::string const& mediaGuid, std::string const& lan,
                            SubtitleSearchCallback cb) override;
  void DownloadSubtitleAsync(std::string const& mediaGuid, std::string const& trimId,
                             SubtitleDownloadCallback cb) override;
  void PreDownloadSubtitleAsync(std::string const& mediaGuid, std::string const& subtitleGuid,
                                ResultCallback cb) override;
  void MarkNasSubtitleAsync(std::string const& mediaGuid, std::string const& filePath,
                            SubtitleDownloadCallback cb) override;
  void DeleteSubtitleAsync(std::string const& subtitleGuid, std::string const& label,
                           ResultCallback cb) override;
  void FetchSubtitleFileAsync(std::string const& subtitleGuid, SubtitleFileCallback cb) override;
  void ListServerPathAsync(std::string const& path, ServerPathCallback cb) override;
  void ResetSubtitleAsync(std::string const& playLink, int64_t startTimestampMs,
                          int subtitleIndex, SubtitleResetCallback cb) override;

  // 音频切换：`media/p` + `media.resetAudio`，只在转码会话里用。
  void ResetAudioAsync(std::string const& playLink, int64_t startTimestampMs, int audioIndex,
                       AudioResetCallback cb) override;

  // 转码统计：`media/p` + `media.transcodeStatis`（播放信息面板列 B），只在转码会话里用。
  void TranscodeStatisAsync(std::string const& playLink, TranscodeStatisCallback cb) override;

private:
  // 登录成功后的统一收尾（官方 LoginViewModel.g 的等价物）：先落 token（补名失败也不能
  // 丢登录态），再取 `/user/info` 拿服务端规范用户名；成功则重写会话并写账号簿记，
  // 失败只降级（保留会话名、不写簿记），不阻断登录。
  void FinishLoginAsync(std::string baseUrl, std::string token, std::string sessionUser,
                        std::function<void()> done);
  // 统一的「发一个 JSON 请求 → 解析 → 鉴权失效判定 → 回调」管道。
  void EnsureGenreTableAsync();
  void MapGenreNames(std::vector<std::string>& genres) const;
  void Send(std::string method, std::string path, std::string body,
            std::function<void(ApiResult)> cb);
  // baseUrl/token 明确给出（登录、扫码这些尚未建立会话的请求用）。
  // suppressAuthFailed：code=-2 时不触发「回登录屏」（播放心跳专用，见 ReportPlayRecordAsync）。
  // explicitToken 有值时用它作 Authorization（校验别的账号的候选 token，issue #61）；
  // 无值（nullopt）时按 withToken 取当前会话 token。不用空串当哨兵：空 token 是合法的
  // 「调用方传了空」，不能静默退回当前会话 token。
  void SendWith(std::string baseUrl, std::string method, std::string path, std::string body,
                bool withToken, std::function<void(ApiResult)> cb,
                bool suppressAuthFailed = false,
                std::optional<std::string> explicitToken = std::nullopt);
  // 当前会话的 POST，且抑制 authFailed（播放进度上报）。
  void SendSuppressed(std::string path, std::string body, std::function<void(ApiResult)> cb);
  // 拉原始字节（`/subtitle/dl/{guid}` 这类非 JSON 端点）。不走 ParseApiResponse：
  // 它按 JSON 解析，会把字幕文件当协议错误。鉴权/签名仍走 BuildApiRequest。
  void SendBinary(std::string method, std::string path,
                  std::function<void(ApiResult, std::string)> cb);
  // 会话 token 变化时复位「token 失效已处理」标记（每个登录周期只处理一次）。
  void NotifyTokenIfChanged();

  void SendGet(std::string path, std::function<void(ApiResult)> cb)
  {
    Send("GET", std::move(path), std::string(), std::move(cb));
  }
  void SendPost(std::string path, std::string body, std::function<void(ApiResult)> cb)
  {
    Send("POST", std::move(path), std::move(body), std::move(cb));
  }

  std::string CurrentBaseUrl() const;
  std::string CurrentToken() const;

  ui::IUiServices& m_services;
  ui::ISession& m_session;
  std::string m_apiKey;
  std::string m_apiSecret;
  AuthFailureGate m_authGate;
  std::set<std::string> m_cancelledQr;
  std::mutex m_cancelledQrMutex;
  std::mutex m_tokenMutex;
  std::string m_lastToken;
  // `/tag/genres` 的 id→名称表（详情页 genres 只有 id）；空 = 还没拉过。
  // mutable：`MapGenreNames` 是 const 成员但要在其中加锁读缓存。
  mutable std::mutex m_genreMutex;
  std::shared_ptr<std::map<std::string, std::string>> m_genreTable;
  bool m_genreLoading = false;

  // ISO639 语言码 → 中文名（`/tag/iso6392` + `/tag/iso6391`，落盘 `lang.json`）。
  // 与 genres 表同套路：只拉一次、缓存到 LocalState，之后同步返回。
  mutable std::mutex m_langMutex;
  std::shared_ptr<std::map<std::string, std::string>> m_langTable;
  bool m_langLoading = false;
};

// 注入口令的工厂（桌面自测用；UWP 侧由 AuthxConfigUwp 读 Assets/authx.json 后调它）。
std::unique_ptr<ui::IVodApi> CreateVodApiWithCredentials(ui::IUiServices& services,
                                                        ui::ISession& session,
                                                        AuthxCredentials credentials);

} // namespace ui::services
