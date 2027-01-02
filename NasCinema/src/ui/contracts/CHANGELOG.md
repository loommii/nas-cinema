# NasCinema `src/ui/contracts/` CHANGELOG

> 只追加。每次改动接口都必须在此记一条：改了什么、为什么、对实现方的影响。
> 契约规则见 `NasCinema/src/kodi/contracts/README.md`（与 UI 契约同一套纪律）。

- **2026-12-31（PR #135 评审修复）`IVodApi.h` 新增 inline `JoinHostPortText`；`IServerDiscovery::Cancel()` 语义收敛**
  - `IVodApi.h` 在 `NormalizeHostText` 旁新增 `JoinHostPortText(host, port)`：统一去 scheme/尾斜杠、
    host 已带数字端口不重复拼、空 host / port=0 原样返回；`ui/screens/ServerListScreen.cpp` 与
    `ui/services/SessionFacade.cpp`（`JoinHostPort`）改用它；删除无生产调用的 `ui/services/Mdns.h`
    `FormatMdnsHostPort` 及对应自测断言。
  - `IServerDiscovery::Cancel()` 按契约落实：`ui/services/ServerDiscoveryUwp.cpp` 每轮扫描使用独立
    取消令牌，取消后跳过回调，旧扫描不会被下一轮 `DiscoverAsync` 复位复活。

- **2026-12-31（局域网自动发现收尾，issue #133）`IServerDiscovery` 追加 `Cancel()`、`ServerEntry` 追加 `fromLocal`（additive）**
  - `IUiServices.h` 的 `IServerDiscovery` 新增 `virtual void Cancel() {}`（默认空实现）：
    `ServerListScreen::OnLeave` 调它立即停掉正在进行的 mDNS 扫描（关 socket，迟到回调不再落地）。
    实现方：`ui/services/ServerDiscoveryUwp.cpp`（置取消位、唤醒等待循环）；mock 不需要改。
  - `IVodApi.h` 的 `ServerEntry` 追加 `bool fromLocal = true`（对齐官方 `isFromLocal`）：
    列表页只预填手动添加的历史服务器（发现后保存的不预填）、卡片显示「手动添加」角标。
    实现方：`ui/services/Stores.{h,cpp}`（`ServerStore` 行尾追加 `|0` 表示非手动，旧格式按手动读）、
    `ui/services/SessionFacade.cpp`（`ServerBookImpl` 透传 `fromLocal`；`JoinHostPort` 已带端口时不再重复拼）、
    `ui/screens/ServerListScreen.cpp`（预填过滤/发现落库 `fromLocal=false`/角标）、
    `ui/selfcheck/screens/ScreensSelfCheck.cpp`（FakeServerBook 补字段与按 host:port 去重）。

- **2026-12-30（播放页设置「高级」可做部分，issue #130）`IPlaybackBridge` 追加声道/图像显示两个纯虚接口**
  - `IPlaybackBridge.h` 新增 `SetAudioChannelMode(int officialValue)`（0 立体声强制 2ch / 1 环绕声跟随设备）
    与 `SetVideoDisplayMode(int officialValue)`（0 自动 / 1 SDR / 2 HDR；3 杜比视界按 0 处理）。
    都只记进程级全局偏好（音频 sink 声道偏好 / 渲染器图像显示模式），sink 与渲染器在下一次
    重开播放的 Initialize / Configure 读取，因此 UI 须按原进度重开播放。
  - 仅做 Kodi Xbox 已实现部分：声道两档 + 图像显示三档（本地只映射 HDR10）；音频直通与杜比视界
    输出按 Kodi Xbox 构建排除不做，UI 灰显禁用。
  - 实现方：`kodi/audio/AESinkXAudio.{h,cpp}`、`kodi/render/WinSystem.{h,cpp}`、
    `kodi/render/dx/RendererBase.{h,cpp}`、`kodi/bridge/UiPlaybackBridge.cpp`、
    `ui/framework/selfcheck/NullPlaybackBridge.cpp`、`ui/selfcheck/screens/ScreensSelfCheck.cpp`；
    调用方：`ui/screens/PlayerScreen.cpp`（设置 tab 第 5 项「高级」，全局落 LocalState
    `player_audio_channel` 缺省 1 = 环绕声、`player_video_display` 缺省 0 = 自动）。

- **2026-12-27（渲染器不可用错误码，issue #111）`OnError` 约定追加 -2（additive）**
  - `IPlaybackBridge.h` 新增 `kPlaybackErrorRendererUnavailable = -2`：播放层选不出渲染器或
    渲染器配置连续失败时，`CVideoPlayer` 经 `OnPlayBackError(-2)` 上报，桥转 `OnError(-2, "renderer")`；
    `PlayerScreen` 显示专用文案并增加「切换清晰度」按钮打开转码档抽屉。原 410/4xx 语义不变。
  - 实现方：`kodi/player/IVideoPlayer.h`（同值常量）、`kodi/player/VideoPlayerVideo`、
    `kodi/player/VideoPlayer.cpp`、`kodi/bridge/UiPlaybackBridge.cpp`、`ui/screens/PlayerScreen.cpp`。

- **2026-12-26（季详情大卡与区间分组，issue #105）`EpisodeItem` 追加 3 字段（additive）**
  - `IVodApi.h` 的 `EpisodeItem` 追加 `overview`（`overview`）、`watchedSec`（`watched_ts` 秒）、
    `resolutions`（`media_stream.resolutions[]`）：官方 `item_episode_card_large.xml` 的
    描述区、续播进度条与 1080 角标都用同一条 `episode/list` 回包的这三个字段。
  - 实现方：`ui/services/ModelMapper.cpp`（`MapEpisode` 解析 watched_ts 与 media_stream.resolutions）、
    `ui/services/VodApi.cpp`（`GetEpisodesAsync` 透传）；自测桩按需填充，旧调用方不受影响。

- **2026-12-25（播放页解码方式硬解/软解，issue #103）`IPlaybackBridge::SetDecodingMode(bool)` 追加（纯虚）**
  - `IPlaybackBridge.h` 新增 `SetDecodingMode(bool forceSoftware)`：false = 硬解（默认），true = 软解。
    桥只记会话设置，`OpenFile` 时放进 `CPlayerOptions::forceSoftwareDecode`，由
    `CVideoPlayer::OpenVideoStream` 置/清 `CDVDStreamInfo::codecOptions` 的 `CODEC_FORCE_SOFTWARE`；
    因此 UI 须按原进度重开播放，并在 `OnPlaybackReady`（AVStarted，新解码器已创建）之后用
    `PlaybackMediaInfo::hwDecode` 判实际结果。
  - 实现方：`kodi/player/IVideoPlayer.h`、`kodi/player/VideoPlayer.cpp`、`kodi/bridge/UiPlaybackBridge.cpp`、
    `ui/framework/selfcheck/NullPlaybackBridge.cpp`、`ui/selfcheck/screens/ScreensSelfCheck.cpp`；
    调用方：`ui/screens/PlayerScreen.cpp`（设置 tab 第 4 项、按视频 guid 落 LocalState
    `player_decode_<guid>`：0 硬解 / 1 软解，缺省硬解）。
  - 不做热切，不解析 `play/play` 的 `is_hard_decode`，不做软解 HDR 强制 SDR 映射。

- **2026-12-25（转码视频编码设置，issue #104）`IVodApi::GetPlayStreamAsync` 追加 9 参重载（additive）**
  - `IVodApi.h` 新增 `GetPlayStreamAsync(mediaGuid, videoGuid, audioGuid, subtitleGuid, resolution,
    bitrate, startTimestampMs, std::string const& videoEncoder, cb)`，带默认实现：忽略 encoder 转发到
    原 8 参纯虚版本，旧实现方与旧自测桩不改也能编译。
  - 目的：把本地偏好「视频编码（自动/HEVC/H264）」带进新建转码会话的 `play/play`（服务端只认蛇形
    `video_encoder`，可选 `hevc`/`h264`；空串 = 不传字段，与官方一致）。原地切档 `media/p resetQuality`
    不带编码，沿用会话已有编码。
  - 实现方：`ui/services/VodApi` 覆写 9 参版本、8 参转调它；`ui/screens/PlayerScreen`（`SelectQuality`
    传偏好，8192/68157457 时回退一次空 encoder）；自测桩 `ScreensSelfCheck::FakeVod` 覆写 9 参记录
    encoder，`FrameworkSelfCheck::StubVodApi` 沿用默认转发。

- **2026-12-23（播放页 STRM / 云盘直连 UI，issue #95/#98）`PlaybackMediaInfo` 追加（additive）**
  - `IPlaybackBridge.h` 的 `PlaybackMediaInfo` 追加 `containerFormat`（解封装器探测的容器名，ffmpeg
    `iformat->name`，可能带逗号别名）与 `videoCodec`（视频流 avcodec 名），STRM 的 `stream/list`
    没有媒体信息时播放信息面板用它们补全（官方 `isStrmM3u8` + `PlayerInfoView.v`）。
    实现方：`CVideoPlayer::GetContainerFormat/GetVideoCodecName` + `UiPlaybackBridge::MediaInfo` 已填；
    自测桩可默认空（`FakePlaybackBridge::SetMediaMeta` 用于 STRM HLS 断言）。

- **2026-12-23（云盘直连外链播放，issue #95/#97）`IPlaybackBridge::OpenAsync` 追加 `directLink`（additive）**
  - `IPlaybackBridge.h` 的 `OpenAsync` 末尾追加 `bool directLink = false`：true = URL 是云盘直连外链，
    输入层只发传入的 headers，不发本服务端的 Cookie / Authx / Authorization。
    实现方：`kodi/bridge/UiPlaybackBridge`（会话级传给 `HttpOptions::directLink`）、
    自测桩 `ScreensSelfCheck::FakePlaybackBridge` / `NullPlaybackBridge` 已同步；旧调用方不改也能编译。

- **2026-12-23（接入 `/v/api/v1/stream`，issue #95/#96）`IVodApi` 追加（additive）**
  - `IVodApi.h` 新增 `CloudStorageInfo`（`present` / `cloudStorageType` / `cloudNickName` /
    `valid` / `disabled` / `isVip`，`isStrm()` = 类型 9001）、`DirectLinkQuality`（`resolution` /
    `bitrate` / `progressive` / `isM3u8` / `url`）、`PlayStreamInfo`（`cloud` /
    `directLinkQualities` / `headers`）与纯虚
    `GetPlayStreamInfoAsync(mediaGuid, PlayStreamInfoCallback)` → `POST /v/api/v1/stream`
    （官方 `VB.o` + `PlayerViewModel.q`：body `media_guid` + `ip`(device uuid) +
    `header:{User-Agent:[trim_player]}` + `level:1`；`header` 数组值按单个空格拼，官方 `Oh0.y`）。
    实现方：`ui/services/VodApi`、自测桩 `ScreensSelfCheck::FakeVod` 与
    `FrameworkSelfCheck::StubVodApi` 已补齐；`ServicesSelfCheck` 补夹具/断言。

- **2026-12-23（详情页「查看全部」播放信息弹窗，issue #87）`MediaStreams` 追加（additive）**
  - `IVodApi.h` 新增 `MediaStreamVideo` / `MediaStreamAudio` / `MediaStreamSubtitle` 与
    `MediaStreams::{videoStreams, audioStreams, subtitleStreams}`：`stream/list` 三组全量流的原始字段，
    不按媒体文件过滤（官方 `VideoInfoView.dispatchKeyEvent` 直接列 `MediaStreamInfoModel` 的三组数组，
    与详情页下拉用的 `videoCodec` / `audioOptions` / `subtitleOptions` 是两套口径）。
    实现方：`ui/services/VodApi::GetMediaStreamsForMediaAsync` 已填充；`ScreensSelfCheck::FakeVod` 与
    `ServicesSelfCheck` 补夹具/断言。旧实现者不改也能编译（新字段默认空数组）。

- **2026-12-23（播放页「跳过片头片尾」时长设置，issue #86）`IVodApi` / `PlayUrl` 追加（additive）**
  - `IVodApi` 新增 `PlayConfig{guid, skipOpeningSec, skipEndingSec}` 与纯虚
    `SetPlayConfigAsync(PlayConfig const&, ResultCallback)` → `POST /v/api/v1/play/setConfigByItem`
    （官方 `VB.x`，body `{guid, skip_opening, skip_ending}`；`guid` = `play/info` 的 `parent_guid`）。
    实现方：`ui/services/VodApi`、自测桩 `ScreensSelfCheck::FakeVod` 与 `FrameworkSelfCheck::StubVodApi` 已补齐。
  - `PlayUrl` 追加 `bool hasPlayConfig = false`：区分 `play_config` 对象存在与缺失（官方判
    `playInfoModel.getPlayConfig() != null`，旧字段只摊平成两个 0，丢掉了存在性）。
    实现方：`ui/services/VodApi::GetPlayUrlAsync` 在 `play_config` 为 object 时置真。

- **2026-12-22（Movie / Season / 人物 简介弹窗对齐官方 `dialog_profile`，issue #83）四处 additive 追加**
  - `IDrawContext::FillGradientRect3(r, start, center, end, dir)`：带 0.5 色标的三段线性渐变，
    对应官方 drawable 的 startColor/centerColor/endColor（`bg_details`、`bg_details_trans_deep`）。
    默认实现退化为两端渐变，旧桩不覆写即可编译；实现方：`backend/d2d/D2DDrawContext`（3 个
    `D2D1_GRADIENT_STOP`）与 `host/UiHostImpl` 的 `DrawProxy` 转发。
  - `TextStyle` 追加 `lineHeight`（像素，0 = 沿用 `lineSpacing` 倍数）：DWrite 的 PROPORTIONAL
    行距是「自然行高 × 倍数」，官方 TextView 的行高是「字号 × 倍数」的绝对值（36sp 正文 52、
    28sp 简介 40.6）。>0 时后端按 `DWRITE_LINE_SPACING_METHOD_UNIFORM` 精确排每行，MeasureText /
    DrawText / Ellipsize 都生效；实现方：`backend/d2d/D2DDrawContext`（TextKey 与缓存键补该字段）。
  - `IPosterLoader::RequestBlurred(url, maxWidth, maxHeight, radius, sampling, cb)`：先按目标尺寸
    等比解码，再下采样 `sampling` 倍，在小图上做 CPU 高斯近似模糊（官方 Glide
    `BlurTransformation(radius, sampling)`：`BgCoverView` 弹窗背景 1920×1080/sampling 3/radius 25、
    人物页背景 sampling 10）。缓存键与 inflight 去重把 radius 与 sampling 算进去，与同尺寸清晰请求
    互不串用。默认实现转发到 `Request`（不模糊），旧桩不改也能编译；实现方：`ui/services/PosterLoader`。
  - `MediaDetail` 追加 `tvTitle`（`tv_title`：Season/Episode 上的剧名）与 `parentBackdropUrl`
    （`parentBackdrops` 的完整 URL：季详情页面背景用父剧集背景，官方 `C1989p00`）。实现方：
    `ui/services/VodApi` 已映射；`ScreensSelfCheck` 的 `FakeVod` 可选用它们造夹具。
  - `PersonInfo` 追加 `backdropUrl`（同一张人物图 1920 宽的 URL，官方 `C0997dS` 的
    `bgCover.a(10, imageUrl)` 与简介弹窗背景用）。实现方：`ui/services/VodApi::GetPersonAsync`。

- **2026-12-21（启动校验屏加载转圈，issue #77）`IDrawContext` 追加可选旋转 `PushRotate/PopRotate`**
  - 新增 `PushRotate(float radians, Point const& origin)` 与 `PopRotate()`，均带空默认实现：
    启动校验屏加载态要让官方 `ic_loading` 旋转，而 `PushTransform` 只做平移+缩放。
  - 实现方影响：`backend/d2d/D2DDrawContext`（`Matrix3x2F::Rotation` 叠在设计画布空间）与
    `host/UiHostImpl` 的 `DrawProxy` 转发；其它桩不覆写也保持原行为。

- **2026-12-20（输入框架债，issue #68）`InputEvent` 补 `synthetic`；`UiTypes.h` 补 `SameUser`；新增 `framework/LongPressGesture.h`**
  - `IInputSource.h`：`InputEvent` 追加 `bool synthetic = false`。非重复键的 KeyUp 丢失时，
    `InputSource` 在按住过期（1500 ms，可配置）后向队列补发一条该键的 `KeyUp` 并置 `synthetic=true`。
    消费者按普通 KeyUp 同等复位按下状态机；`LongPressGesture` 对合成 KeyUp 只复位、不产生短按（fail-closed）。
    实现方影响：`InputSource.cpp` 补发；现有构造 `InputEvent{}` 的代码不受影响（默认值聚合初始化仍成立）。
  - `UiTypes.h`：新增 `ui::SameUser(a,b)`（ASCII 忽略大小写）。统一账号名比较口径：
    `AccountScreen` 的当前账号判定/提示条/焦点恢复、`IAccountBook::TokenFor`/`Add(host,user)`、
    `UiHostImpl::TryRestorePendingPlay` 的 pending_play 账号校验、`AccountStore` 的 `EqualsIgnoreCase`。
    官方比的是 user guid，本项目以 username 为键；生产数据同源，仅防脏数据/手工改 LocalState 的大小写漂移。
  - 新增 `ui/framework/LongPressGesture.h`（header-only，无契约变化）：A/Enter 短按/长按互斥状态机——
    KeyDown 锁定目标并消费、帧 dt 累计 800 ms 到点立即触发长按、长按后抬手不短按、按住期重复 DOWN 吞掉、
    合成 KeyUp 只复位不短按、`Reset()` 清空。`AccountScreen`（账号卡/动作按钮）与 `PlayerScreen`
    （外挂字幕行删除）改用它；`UiHostImpl::Dispatch` 的 A/Enter 注释随之更新（行为不变：屏先拿、未消费才 ActivateFocus）。
  - `PlayerScreen` 字幕删除从「墙钟计时 + KeyUp 时比较 + KeyDown 放行给焦点激活」改为统一组件：
    长按到点立即弹删除框（不等抬手），短按在 KeyUp 时补发 `Focus().Activate()`；自检不再真 sleep。

- **2026-12-19（账号级列表偏好，补丁）本地兜底键按账号隔离（无接口变化）**
  - 实机换账号验收发现：列表偏好/卡片样式的本机 LocalSettings 兜底键没有账号维度
    （`pref_list_<key>|<guid>`、`pref_card_*`），换账号后在服务端无记录（code=-6）时会读到上一个账号留下的值。
    官方本地 `SortEntity` 是按 `(guid, userGuid)` 隔离的，现本地键加 `@<host>|<user>` 作用域
    （`pref_list_<key>|<guid>@<host>|<user>`、`pref_card_*@<host>|<user>`），不再退回无作用域的旧键。
    无契约变化；仅屏层 `AccountPrefs.h` / `CardPaint.h` / `PersonDetailScreen` / `SettingsScreen` 改用作用域键。

- **2026-12-19（账号级列表偏好，issue #62）`IVodApi` 补 `user/getData` / `user/setData`；`MediaCard` 补 `tiled`**
  - 新增 `AccountSetting{key, mdbGuid, value, hasValue}`、`AccountSettingCallback` 与两条纯虚：
    `GetAccountSettingAsync(key, mdbGuid, cb)`（`POST /v/api/v1/user/getData`，body `{key, mdb_guid, value:null}`；
    服务端没存过该 key 时回 `code=-6`，`hasValue=false`）与
    `SetAccountSettingAsync(setting, ResultCallback)`（`POST /v/api/v1/user/setData`，body `{key, mdb_guid, value}`，
    `value` 是序列化成字符串的 JSON）。官方封装 `C1198fl.l` 的「先 getData 旧值 → 本地合并一个字段 → setData」。
  - 账号键与取值（官方 `UserSettingData`）：`mdb:list:setting`（mdb_guid=库 guid）、`mdb:list:setting:folder`
    （目录 guid）、`mdb:list:setting:other:folder`（库 guid）、`favorite:list:setting:<小写 type / all>`（mdb_guid=""）、
    `playlist:setting`（`view_type` = `card`/`button`，mdb_guid=""）、`list:card:setting`（`{score,watched,resolution}`，
    mdb_guid=""）；`sort_type` = ASC/DESC，`sort_field` = create_time/vote_average/release_date/sort_title，
    `view_type` = vertical_poster/horizontal_poster/list。解码/合并/默认值收在 `services/AccountSettingsModel.h`。
  - `MediaCard` 追加 `tiled`（`mediadb/list` 的 `view_type == 1`，官方 `MediaAlbumModel.isTiled()`）：
    库根偏好里非 IPTV 非平铺库的 `sort_field` 会被强制成 `sort_title`，首页库卡经导航参数 `libraryTiled=1` 传进列表页。
  - 实现方影响：`ui/services/VodApi.*`、`ModelMapper` 已实现；两个 fake（`ScreensSelfCheck.cpp` 的 `FakeVod`、
    `FrameworkSelfCheck.cpp` 的 `StubVodApi`）补桩。屏层走 `screens/AccountPrefs.h` 统一读写（账号优先 → LocalSettings
    `pref_list_<key>|<guid>` 兜底 → 默认；写失败：列表/选集静默、外观开关弹「操作失败」且不回退）；
    季详情 / 全部剧集 / 播放页选集抽屉加 `ViewTypeSwitcher`（`screens/ViewTypeSwitcher.h`）。

- **2026-12-19（设置页语言偏好同步，issue #63）`IVodApi` 补语言偏好读写与服务器信息**
  - `UserInfo` 追加 `lan` / `audioLan` / `hasAudioLan`（`audio_lan` 为 `null`/缺失与空串 `""` 是两种语义：
    前者隐藏「首选音频语言」组，后者是「任意语言」合法选项）；`GetUserInfoAsync` 解析这两个字段。
  - 新增 `UserLanguageUpdate{audio, value, cachedLan}` 与纯虚
    `IVodApi::UpdateUserLanguageAsync(update, ResultCallback)`：`audio=false` 发
    `{"lan": value}`；`audio=true` 发 `{"audio_lan": value, "lan": cachedLan}`
    （`POST /v/api/v1/user/info`，对齐官方 `DS.java`；返回体不解析，code=0 即成功）。
  - 新增 `ServerInfo{guid, name, lan, hasSupportedLanguages, supportedLanguages}` 与纯虚
    `IVodApi::GetServerInfoAsync(ServerInfoCallback)`：`GET /v/api/v1/server/info`（官方 `VB.b0`），
    设置页按 `supported_languages` 过滤语言选项（缺失/null 时 `hasSupportedLanguages=false`，不过滤）。
  - 实现方影响：`ui/services/VodApi.*` 已实现；两个 fake（`ScreensSelfCheck.cpp` 的 `FakeVod`、
    `FrameworkSelfCheck.cpp` 的 `StubVodApi`）补桩。`SettingsScreen` 改为读写服务端偏好并补
    `m_token`/`m_epoch` 异步校验与右侧滚动。

- **2026-12-18（token 状态校验，issue #61）`IVodApi::CheckTokenAsync` + 三态分类；`ISession::Token()`；`IAccountBook` 补两个 additive 方法**
  - 新增纯虚 `IVodApi::CheckTokenAsync(host, token, ResultCallback)`：发
    `POST /v/api/v1/user/status/check`（官方 `VB.l`，无 body），用显式候选 token 作
    `Authorization`，内部 `suppressAuthFailed=true`（候选 token 可能属于别的账号，其 `-2`
    不得触发全局 AuthFailedHandler）。实现把 `data.valid == true` 映射到 `ApiResult::dataTrue`；
    响应里的 `data.token` 不消费（该接口不是刷新端点，官方三处调用同样只读 `valid`）。
    纯虚新增（所有实现已同步补桩）；`token` 为空时直接返回 Invalid、不发请求。
  - 新增自由函数 `ClassifyTokenCheck(ApiResult)` → `TokenCheck{Valid,Invalid,Unavailable}`：
    `transportOk && code==0 && dataTrue` = Valid；`code==-2` 或 `code==0 && dataTrue==false`
    = Invalid；`transportOk==false` 或其它非零业务/协议码 = Unavailable（HTTP 非 2xx、坏 JSON、
    服务端 5xx 都归此类，调用方保留 token 给重试，不清登录态）。
  - `ISession` 新增纯虚 `Token()`（取当前会话 token 原值，启动校验用）；三个实现
    （`SessionImpl` / screens 与 framework 两个自测桩）同步补。纯虚新增，所有实现已同步。
  - 新增自由函数 `NormalizeHostText` / `SameHost`：屏层与服务层共用的 host 规范化与
    大小写无关比较（Trim + 去 scheme + 去尾斜杠）；`ScreenProbe.h` 的 `NormalizeScreenHost`、
    `SessionFacade` 的 `StripScheme`、`LoginScreen` 均改为复用，不再各写一套。
  - `IAccountBook` 新增两个**带默认实现的 additive 方法**，旧 fake 不改也能编译：
    `FirstCredential(host)`（默认遍历 `List`+`TokenFor`，返回第一条带非空 token 的
    `{user,token}`，对应官方 `HH.a()` 取最近登录账号 `get(0)`）与
    `ClearToken(host,user)`（默认 no-op；services 实现为「留卡清 token」，供切账号判定失效后
    保留账号卡但清空其 token，区别于选服务器失效路径的整卡 `Remove`）。
  - 实现方影响：`ui/services/VodApi.*`、`ui/services/SessionFacade.cpp` 已实现；两个 fake
    （`ScreensSelfCheck.cpp` 的 `FakeVod/FakeSession/FakeAccountBook`、
    `FrameworkSelfCheck.cpp` 的 `StubVodApi/StubSession`）补桩。

- **2026-12-17（字幕，修订上一条语义）`SubtitleChoice` 收敛为字幕选择唯一权威**
  - 上一条（同日）把 `SetSubtitleChoice` 定位为「播放页离开时记录」；现修订为：它是字幕选择的
    **唯一权威**（含关闭哨兵 `_no_display_`）。写方有两处 —— 播放页 `OnLeave` 写入本会话实际
    生效的选择，详情页手选立即写入；覆盖为空时 `play/info` 的服务端记忆作为种子写入一次。
    详情页不再另存选中的下标/关闭标记，标签、面板勾选、打开焦点、起播参数都由它推导；
    `OnResume` 不再复位手选（从人物页/全部剧集返回也保持手选）。修复审查 Blocker：
    `ApplySessionSubtitleChoice` 在任意 `OnResume` 把手选字幕复位回旧覆盖。
  - 实现方影响：`host/WatchedState::SetSubtitleChoice` 不推进 `Revision()`（那是「已看」过滤
    条件用的），`Clear()` 一并清理；默认实现不变（no-op/空串），fake 无需改动。

- **2026-12-17（字幕）`IWatchedState` 新增会话内字幕选择覆盖（additive、带默认实现）**
  - `SetSubtitleChoice(guid, subtitleGuid)` / `SubtitleChoice(guid)`：播放页离开时按条目
    guid 记录本会话实际生效的字幕选择（关闭 = `_no_display_`），详情页返回/再起播时优先于
    `play/info` 的旧记忆。修复 issue #56（关闭字幕后退出播放页，详情再起播恢复旧内嵌字幕）：
    详情屏常驻实例的旧值此前会作为 `play/info` 请求参数把关闭状态盖回去，且播完不补发
    `play/record` 时服务端可能仍是旧值；此覆盖不依赖服务端落库。
  - 实现方影响：`host/WatchedState` 已实现并在 `Clear()` 时一并清理；两个 fake（
    `ScreensSelfCheck` 等）无需改动（默认 no-op/空串）。

- **2026-12-16（字幕回执）`OnSubtitleApplied` 覆盖运行中内嵌切轨（无签名变化）**
  - `SelectSubtitle(index, token)` 成功入队不再等同生效：播放线程真正 `OpenStream` 成功后经
    `OnSubtitleApplied(token, index)` 回执，打不开则经 `OnSubtitleErrorWithToken`。早于 demux
    就绪的请求在首次打开目标流后回执；计划起播仍走 `OpenAsync`，不产生切轨回执。
  - UI 在收到 Applied 前保持 pending 且不把新轨标为可见；失败必须回滚到原选择并重新应用旧轨。
    实现方（`UiPlaybackBridge`）须把播放层回调接到观察者，自测桩应模拟真实成功/失败回执。

- **2026-12-16（字幕）`OpenAsync` 用类型化 `SubtitleStartMode` 替代轨号加 visible（破坏性迁移，已同步仓内实现）**
  - 新增 `Default`（无明确选择，采用默认规则）、`Disabled`（关闭或外挂，内置流完全不参与）、
    `Embedded`（只打开给定的那一条）。删除 6 参 bool 重载，原 5 参入口改为带默认模式的同一纯虚接口。
  - `IPlaybackObserver` 新增带默认实现的 `OnSubtitleApplied(token, index)`，只在流真正打开或外挂
    解析成功后回报；`LoadSubtitleFile` 返回 true 仍只表示受理。实现方须迁移调用与自测桩，
    不能在收到 Applied 以前把字幕标成正在显示。
  - 同次新增默认空实现的 `OnAVStarted()`：`Playing` 只表示 `OpenFile` 返回，早于解封装与
    首组流就绪；重开后的外挂/显示恢复须等 `OnAVStarted()`，否则缓存文件会被随后建流复位。

- **2026-12-15（已看）明确 `IWatchedState` 进度覆盖的三态（语义补充，无签名变化）**
  - `Progress`：`-1` = 无覆盖，`0` = 明确无可续播进度，`>0` = 进度秒数。
    `SetProgress(guid, 0)` 是已看确认后的墓碑值，不删除条目 —— 否则迟到的详情回包会把
    服务端旧 `watched_ts` 重新填回来。
  - 实现方影响：`WatchedState` 原有 `>= 0` 的写入即可表达，无签名改动；各屏在已看成功时
    先写会话覆盖，更新本屏模型，不能只在离屏时依赖 `OnResume` 一次校正。

- **2026-12-13（字幕）新增 `IVodApi::ListServerPathAsync`（additive，纯虚）**
  - `ListServerPathAsync(path, cb)`：`POST /v/api/v1/server/path {path}`（官方 `VB.a`），
    回包是该目录的条目集合 `ServerDirEntry{path, filename, isDir}`。
    供播放页「添加 NAS 字幕文件」的文件浏览器使用（官方 `NasSubtitleFileRootView`）；
    `path` 空 = 服务器根，条目的 `path` 是绝对路径、可直接传给 `MarkNasSubtitleAsync`。
  - 实现方影响：`ui/services/VodApi.*` 已实现；两个 fake（`ScreensSelfCheck.cpp` 的 `FakeVod`、
    `FrameworkSelfCheck.cpp` 的 `StubVodApi`）补空实现（`ScreensSelfCheck` 的桩带两级目录
    供 UI 测试进入目录/回填）。

- **2026-12-08（播放信息）新增 `IVodApi::TranscodeStatisAsync`；`MediaStreams`/`StreamOption` 补面板字段（additive）**
  - `IVodApi::TranscodeStatisAsync(playLink, cb)`（纯虚）：`POST /v/api/v1/media/p` +
    `req="media.transcodeStatis"`，body 只有 `playLink`（`play/play` 的 `play_link` 原样、
    相对路径）与 `req`。回包 `TranscodeStatis{result,reqid,resolution,bitrate,transcoded,
    transcodingReason[],video{},audio{}}`。
  - **只在转码会话发起**：`playLink` 为空 = 原画/网盘直连，直接回失败且不发请求（官方同语义）。
    面板可见期间由屏按 30 秒重发；失败不隐藏列 B，而是把丢帧/坏帧当 0、转码帧率留空。
  - 缺字段按 `-1` / 空串透出，**不在服务层兜 0** —— 「服务端没给」与「真的是 0」必须能区分。
  - `MediaStreams` 追加 `videoWidth` / `videoFrameRate` / `videoPixFmt` / `videoWrapper`：
    官方 `PlayerInfoView.setVideoInfo` 直接显示这几个原值（与进度上报用的 `videoHeight`
    不是同一用途，别混用）。`StreamOption` 追加 `channels` / `sampleRate` / `bps`：
    面板的音频列取**当前选中轨**，规格字段必须逐条带。
  - 实现方影响：`ui/services/VodApi.*` 已实现；两个 fake（`ScreensSelfCheck.cpp` 的 `FakeVod`、
    `FrameworkSelfCheck.cpp` 的 `StubVodApi`）补空实现。顺带修好框架自测：它自 t115
    起就因缺字幕/音频一族纯虚实现而编不过（另有 `FnTv::SetLoopPhase` 桩缺失导致链接失败）。

- **2026-12-08（播放信息）新增桥 `MediaInfo`：播放层解码参数的只读快照（additive，带默认实现）**
  - `IPlaybackBridge::MediaInfo(PlaybackMediaInfo&) const`（**带默认实现，返回 false**）：
    播放信息面板要的本地部分 —— 缓冲时长、客户端硬解/软解、解码器名、像素格式、
    解码尺寸、解码帧率、实时码率、音频解码器/声道布局/采样率。
  - 数据全部来自已移植的 `CProcessInfo`（解码器/渲染器/播放器三边都在写，此前从没读过）
    与 `m_State.cache_time`（`GetQueueTime()` 派生），**不新增任何可写状态、不改播放行为**。
  - `cachedSeconds` 语义：播放器队列里排队的播放时长（上限约 8 秒），**不是**网络已下载时长 ——
    输入流没有缓存状态接口（移植时砍掉了 `XFILE::SCacheStatus`），与官方
    `getFormattedDisplayCachedDuration()` 数值不同、含义一致。
    **2026-12-24 更正（#99）**：非 HLS 的 HTTP 输入已接 `IInputStream::GetCacheStatus`
    （`CCachedInputStream`），`cachedSeconds` 变为 `GetCachingTimes().time`（已缓存字节 /
    实测速率 + 队列时长，可到预读窗口量级）；无缓存状态的输入（本地文件 / HLS）仍走上段
    的队列时长兜底。见 `kodi/contracts/CHANGELOG.md` 同日 `GetCacheStatus/SetReadRate` 条。
  - 为什么与 `PlaybackInfo` 分开：面板只在可见时按 1 Hz 取，且要拷字符串，不进每帧热路径；
    分开也让实现者按需实现（默认实现 → 现有实现者零改动）。
  - 实现方影响：只有 `kodi/bridge/UiPlaybackBridge.cpp` 需要实现；
    `ui/framework/selfcheck/NullPlaybackBridge.cpp` 与 `ui/selfcheck/screens/ScreensSelfCheck.cpp`
    的假桥因默认实现**无需改动**。kodi 侧新增 `CVideoPlayer::GetCacheTime/GetVideoDecodeInfo/
    GetVideoBitrateBps/GetAudioDecodeInfo` 属播放层内部 API，不进契约。

- **2026-12-06（评审）`IPlaybackBridge::SetAspectRatio(int)` 新增；`IHttpClient` 补线程模型契约**
  - `IPlaybackBridge::SetAspectRatio(int officialValue)`（纯虚，实现点已补）：官方取值
    `0 默认 / 4 16:9 / 5 4:3 / 6 21:9`。只记设定值，几何在每次打开后首个可渲染帧按
    **片源宽高比**换算下发（官方同样在 `STATE_PREPARED` 应用）。语义是官方 `MeasureHelper`
    的「强制显示宽高比（拉伸铺满）」，**不是裁切、也不是等比 letterbox**。
  - `IHttpClient`（**无签名变化，只补注释契约**）：明确「每次 `SendAsync` 在独立传输线程执行、
    回调也在该线程；传输层不持有共享回调线程、不占固定线程池」。这是 `VodApi` 里多处
    「响应回调内链式发下一个请求」得以安全的前提；若将来换成固定线程池，那些链式调用会互相等待。
  - 实现方影响：`kodi/bridge/UiPlaybackBridge.cpp`、`ui/framework/selfcheck/NullPlaybackBridge.cpp`、
    `ui/selfcheck/screens/ScreensSelfCheck.cpp` 的假桥同步补 `SetAspectRatio`。

- **2026-12-05（音频）播放页音频切换：新增桥 `SelectAudio` 与 `IVodApi::ResetAudioAsync`（additive）**
  - `IPlaybackBridge::SelectAudio(int index)`（纯虚，三个实现点已补）：内嵌音轨切换 = Kodi
    `PLAYER_SET_AUDIOSTREAM`（关流 → 开流 → `trickplay` seek 回位），直连播放纯客户端、不打接口。
  - `IVodApi::ResetAudioAsync(playLink, startTimestampMs, audioIndex, cb)`：`POST /v/api/v1/media/p`
    + `req="media.resetAudio"`。**只在 HLS/转码会话里用**；body 五字段照官方 `ResetAudioReqParams`
    （`audioEncoder` 恒为空串但字段必须在、`startTimestamp` 是**秒**、`playLink` 原样）。
  - 顺带修直连播放「详情页记住的 `audio_guid` 从未生效」：起播由 `ApplyServerAudioSelection`
    按 请求值 → 回包 → `is_default` → 第一条选轨并下发桥。

- **2026-12-05（字幕）修 `play/info` 回包被当成「服务端记忆」写回心跳的 bug（无签名变化）**
  - 实测：`play/info` **不持久化**——请求带 `subtitle_guid=bul` 只影响当次回包，
    之后再查仍是旧记忆（chi）。真正写库的是 `play/record` 心跳。
  - 我们原来 `m_record.subtitleGuid = url.subtitleGuid`（回包值）→ 心跳把**旧记忆**写回，
    用户的更换永远存不下来。改为**请求值优先、回包兜底**（官方 `VideoDataController`
    语义；官方从回包取，我们直接取请求值，更稳）。
  - 起播选轨同样改为「请求值优先、回包兜底」。
  - 另实测：`play/info` 只有**同时带 `media_guid`** 时才采纳 `subtitle_guid`/`audio_guid`
    （`{item}`/`{item,sub}`/`{item,media}` 都被忽略，`{item,media,sub}` 才生效）。
    因此详情页 `AttachStreamChoice` 必须带 `media`（优先用 `play/info` 回包值）。

- **2026-12-05（字幕）详情页也用 `GetPlayUrlAsync` 取服务端记住的轨（语义补充，无签名变化）**
  - 实机实测（2026-12-05，直接调 `/v/api/v1`）：
    · `/item/{guid}` **不返回任何 `*_guid`**（38 个 key 里没有 `subtitle_guid`）；
    · `stream/list` 的 `is_default=1` 是**文件内默认轨**（《蜘蛛侠》是 eng），与用户选择无关；
    · `play/info {item_guid}` 返回的 `subtitle_guid` 才是服务端**记住的用户选择**：
      先 `play/record` 上报 chi，再查回 chi；上报 bul 就回 bul；
    · `play/info` 只带 `item_guid + subtitle_guid` 会被忽略，带齐 5 个 guid 才采纳 ——
      所以「只发 item_guid、让服务端用记忆值」是唯一正确用法。
  - 官方详情页因此用 5 个空 guid 调 `play/info`（`Yh0.F(guid)` → `C2019pL`，`Yh0.java:113`）。
  - `DetailScreen::LoadRememberedStreams` 照此调用：回包填 `m_remembered{Media,Audio,Subtitle}Guid`，
    落到面板选中项与 `AttachStreamChoice` 上报的 guid；用户手动点过下拉则以用户为准。
  - 同时删掉 VodApi 里自造的「字幕默认先中文」规则（详情页因此永远显示中文）：默认只按
    `is_default`、否则第一条，与官方 `C2107qN.h0()` 一致。

- **2026-12-05（字幕）`GetPlayUrlAsync` 改签名为 `PlayInfoRequest`（破坏性），`MediaStreams` 追加 `videoGuid`（additive）**
  - 动机：详情页选的中文字幕进入播放页后仍是英文。原因是我们的 `play/info` 只发了
    `{"item_guid"}`，选择只落在客户端（`m_prefSubtitleGuid` 只用于进度上报与面板勾选），
    播放层 `OpenDefaultStreams` 永远挑第一条字幕流。官方做法是把用户在详情页选定的
    media/video/audio/subtitle 四个 guid 连同 item_guid 一起发给 `play/info`
    （`PlayerActivity.C()`，PlayerActivity.java:165-218 → `C2019pL` → `PlayInfoRequest`），
    **由服务端决定出流**，回包的 `subtitle_guid` 是权威值（`C0839bi.e()` 也以它为准）。
  - 新增 `struct PlayInfoRequest { itemGuid, mediaGuid, videoGuid, audioGuid, subtitleGuid }`；
    `GetPlayUrlAsync(PlayInfoRequest const&, PlayUrlCallback)` 取代 `GetPlayUrlAsync(std::string const& guid, ...)`。
    空串 = 不指定（服务端用自己的默认值）。
  - `MediaStreams::videoGuid`：当前媒体文件里首个视频流的 guid（官方 `MoviesViewModel.A.getGuid()`，
    随 `play/info` 的 `video_guid` 上报，`Yh0.x`）。
  - 播放页不再在起播后补一次客户端切轨（删掉 `ApplyPreferredSubtitle`），也不再拿入口选择覆盖
    回包的 `m_record.*Guid`：这两步都是「服务端不知道用户选了什么」的绕路。手动点字幕列表仍走
    `SelectSubtitle`（官方 `H()` 同）。
  - 对实现方的影响：`VodApiImpl` 与 `selfcheck` 的 `FakeVod` 必须改签名（纯虚）。

- **2026-12-05（字幕）`MediaStreams` 追加 `mediaGuid`，`IVodApi` 追加 `GetMediaStreamsForMediaAsync`（additive）**
  - 动机：一集有两个媒体文件（TV 放送版 / 限制解除版）时，`GET /v/api/v1/stream/list/<item_guid>`
    把每个文件的音轨/字幕都返回，不过滤就会出现 4 条字幕、两两重复（实机《学生会也有洞！》EP04：
    4 条字幕 / 2 条音轨 / 2 个文件，官方客户端只显示 2 条）。官方每条流都按 `media_guid` 过滤
    （`MediaStreamInfoModel.subtitleData(guid)` / `audioData(guid)`，视频/文件按 `guid` 匹配，
    `C2107qN.java:289-380`）。
  - `MediaStreams::mediaGuid`：这批流所属的媒体文件 guid（空 = 服务端没给，未过滤）。
  - `GetMediaStreamsForMediaAsync(guid, mediaGuid, cb)`：**非纯虚**，默认实现忽略 `mediaGuid` 退回
    `GetMediaStreamsAsync`，旧实现者不改也能编译。`mediaGuid` 空 = 按首个视频流的 `media_guid`
    过滤（官方详情页 `MoviesViewModel.j` 的兜底）；服务端整组都不带 `media_guid` 时不过滤。
  - 文件信息也改为按 `guid` 匹配（匹配不到退回 `files[0]`），不再是盲目 `files[0]`。
  - 播放页用法：`OnEnter` 先按首个文件预拉一次（首帧上报当帧就要档位），`play/info` 回包若选了
    别的文件再按回包的 `media_guid` 重拉；两次结果按 `MediaStreams::mediaGuid` 去重。

- **2026-12-05（t115）`IPlaybackBridge` 追加字幕三方法 `SelectSubtitle` / `SetSubtitleVisible` / `SetSubtitleStyle`（additive，纯虚）**
  - 动机：播放页字幕 tab（UI 侧）需要切轨、显隐、样式三项能力；播放层字幕链路在 M2/M4/M5 落地，
    接口先立，UI 先能编过。
  - 签名：
    · `SelectSubtitle(int index)` —— 内嵌轨号，-1 = 关；是「换轨」，不是「隐藏」。
    · `SetSubtitleVisible(bool)` —— 对应 Kodi `PLAYER_SET_SUBTITLESTREAM_VISIBLE`。
    · `SetSubtitleStyle(int fontScale, int marginV, int offsetMs)` —— 字号百分比（90/100/125/150/200）、
      距底像素、时间偏移毫秒；映射到播放层 `CVideoSettings`（m_SubtitleDelay / 垂直位置）由实现定。
  - 三个都是**纯虚**：实现方（`kodi/bridge/UiPlaybackBridge.cpp` 与桌面自测桩
    `ui/framework/selfcheck/NullPlaybackBridge.cpp`）必须给出定义，否则编不过。本轮先落**空实现 + 日志**，
    M5 再填真逻辑（投 worker、接字幕流线程）。
  - 并发：与 Pause/SetSpeed 同语义 —— **立即返回**，内部投 worker 串行执行。

- **2026-12-04（t114）`PlayUrl` 追加 `itemTitle` / `tvTitle` / `episodeNumber` / `seasonNumber` / `numberOfSeasons`（additive）**
  - 播放页标题两行与结束页名字的唯一来源（官方 `PlayerMediaInfoView.setMediaInfo`，PlayerMediaInfoView.java:55-110）：
    · 剧集：大标题 = `tv_title`（剧名），上一行 = `[第N季 · ]第N集 · 集名`；
      季前缀只在 `numberOfSeasons > 1` 时出现，`seasonNumber` -1=未知季 / 0=特别篇，
      `episodeNumber` -1=未知集；· 非剧集：大标题 = `item.title`，无上一行。
  - 结束页名字（官方 `TrimPlayerView.O()`）：剧集 `<集号>.<集名>`，非剧集 `item.title`。
  - `ScreenParams.title` 退化为回包到达前的占位。既有实现者不改也能编译（都有默认值）。

- **2026-12-04（t113）`PlayUrl` 追加 `type` / `skipOpeningSec` / `skipEndingSec`（additive）**
  - `type`：`play/info` 顶层 `type`，为空时退回 `item.type`（官方 `C0839bi.u()` 同序）。
  - `skipOpeningSec` / `skipEndingSec`：`play_config.skip_opening` / `skip_ending`（秒）。
    官方语义在播放页落地：片头 `>0`、片尾 `>=3`，且 `片头+片尾 <= 时长-5`（时长未知时视同有效）；
    「继续观看」起点取 `max(ts, 片头)`（`C0839bi.f()` / `h()` / `y(true)`）；
    片尾进区间（剩 `3s..片尾`）提示「即将自动跳过片尾并自动播放<集名>」，3.5 s 后按播完处理。
  - 既有实现者不改也能编译（新字段带默认值，0/空 = 没设置）。

- **2026-12-04（t112）`PlayUrl` 追加 `parentGuid`（additive）**
  - 逐字段加 `std::string parentGuid`：`play/info` 回包的 `parent_guid`，非空 = 该 guid 是
    某一季里的一集，值是季 guid。
  - **为什么**：官方的「选集」tab 只认这一项（`C0839bi.s()` → `TT.java:38-41`），不看入口参数。
    我们的播放页原先靠入口屏传的 `ScreenParams.extra["season"]`，从首页「继续播放」直接起播时
    没有任何入口参数可带（`PlayRecord` 里也没有季 guid）→ 剧集没有选集 UI、没有下一集。
  - 实现方：`services` 解析 `parent_guid`（已做）；`screens` 以它补季 guid、拉同季剧集、
    修正选集网格的默认焦点（按 guid 反查下标，入口 `index` 只在从详情/选集进时可靠）。
  - 既有实现者不改也能编译（新字段带默认值，空 = 非剧集）。
  - **判据收紧（同日晚些时候）**：播放页的「选集」tab 现在**只认** `parent_guid`，入口参数
    `ScreenParams.extra["season"]` 不再被读取（官方 `Yh0.A` 只传 guid，判据是 `C0839bi.s()`）。
    代价：回包到达前默认抽屉页是「分辨率」，到达后若有 `parent_guid` 再切「选集」。

- **2026-12-04（代码评审修复 t111）`IPlaybackBridge` 并发与生命周期的行为契约收紧 + `DebugInfo()`（additive）**
  - **`IPlaybackBridge::DebugInfo()`**（新增虚函数，**带默认实现返回空串**）：返回音画诊断行
    （Kodi `GetDebugInfo` 的 audio/video/general 拼接 + 宽高比）。动机：`App::EmitHeartbeat`
    以前从 DEVHOOKS 自建播放器取 A/V 字段，正式播放走桥里的另一台 `CVideoPlayer`，
    心跳永远缺这些字段（评审 P1-4）。旧实现者不改也能编译。
  - **实现语义（不是签名变化，但所有实现方都必须遵守）**：
    · `Pause/Resume/SetSpeed` 也必须在内部 worker 上串行于 Open/Close —— `CVideoPlayer`
      的这些入口会改写非 atomic 成员，UI 线程直调是数据竞争（评审 P0-4）；
    · `Info()` 只返回快照，不得在调用线程上读播放器成员（同上）；
    · `RenderVideo()` 取「与 Open/Close 互斥」的锁必须用 try_lock：Open/Close 跨阻塞调用
      持锁（HLS 冷启动可达数十秒），渲染线程等锁会冻结主循环（评审 P0-3）；
    · `SetObserver(nullptr)` 返回后不得再有观察者回调（回调与清观察者互斥，评审 P0-5）；
    · `OnEnded()` 只对应「自然播完」，用户主动关闭/换片**不得**触发（评审 P0-2）。
  - 影响：`services` 无改动；`ui/framework/selfcheck/NullPlaybackBridge` 默认实现兜底；
    桥的自测接线在 `kodi/player/selfcheck`（`PlayerEventRelay`，不依赖 winrt）。

- **2026-12-04（t110）分辨率切换改走原地 resetQuality（实机修复）**
  - **`IVodApi::ResetPlayQualityAsync(playLink, startTimestampMs, resolution, bitrate, cb)`**（新增纯虚）：
    `POST /v/api/v1/media/p` + `req="media.resetQuality"`，body 是官方 `PlayQualityReqParams`
    （**camelCase**：`playLink` / `startTimestamp`(秒) / `quality{resolution,bitrate}` / `clearCache`）。
  - **`QualityResetResult{updateM3u8, ok}`**（新增结构）：官方 `ResetMediaModel` 里实际被消费的两项；
    `updateM3u8=true` = 服务端已原地重写 `preset.m3u8`。
  - **为什么**：t109 用 `play/play` 切档，每次都会在服务端**新建转码会话**（新 hash），
    新会话冷启动导致切档后黑屏 / 分片拉不到（0.1.0.133 实机复现）。官方 `C1264gb.f()` 从来不这么做——
    它只在起播时 `play/play` 取流，切档一律 `media/p` 原地改清单。实测：同一 `preset.m3u8` 地址
    在 `resetQuality` 后内容从 `1280x720/BANDWIDTH=2000000` 变为 `1920x1080/BANDWIDTH=3131375`。
  - **另有实测结论**：`play/play` 的 `video_guid` 是**必填**——不带时服务端回
    `1001 System busy, please retry later`（不是权限或限流，就是缺参数）。
  - **影响**：`services/VodApi` 新增该方法；两个自测假件补桩；`PlayerScreen::SelectQuality` 改为
    「直连→转码」首次仍用 `play/play` 建会话、「转码档之间」走 `resetQuality` 原地切，
    重开时复用同一个 `preset.m3u8`（hash 不变）。

- **2026-12-04（t109）分辨率切换：清晰度档位 + play/play**
  - **`IVodApi::GetPlayQualitiesAsync(mediaGuid, QualitiesCallback)`**（新增纯虚）：`POST /v/api/v1/play/quality`，
    body 用 **media_guid**（官方 `PlayQualityRequest` 的 `guid`；不是 item guid）。返回
    `PlayQuality{resolution, bitrate, progressive, isM3u8}`；空 resolution 的行被丢弃，
    空数组 = 纯直连片源（官方 `Oh0.J` 同样按空处理）。
  - **`IVodApi::GetPlayStreamAsync(mediaGuid, videoGuid, audioGuid, subtitleGuid, resolution, bitrate,
    startTimestampMs, cb)`**（新增纯虚）：`POST /v/api/v1/play/play`（官方 `PlayPlayReqParams`）。
    `resolution` 为空 = 原画：**不发请求**，直接回 `media/range/<mediaGuid>`（官方
    `PlayPlayModel.originalLink()`）。`start_timestamp` 按**秒**发（官方 `PlayInfoModel` 的 ts）。
    回包 `PlayStream{url, playLink, noStrmPermission}`：`playLink` 是相对路径（进度上报要原样），
    `noStrmPermission` = 服务端 `-7015`（官方 `TRIM_ERROR_STRM_NO_PERMISSION`，云盘 STRM 无转码权限）。
  - **依据**：`tmp/_jadx` 的 `VB.M` / `VB.e`、`PlayQualityRequest`、`PlayPlayReqParams`、`C1856nU`
    （组包字段与顺序）、`C1264gb.e()`（原画 = 列表首项）、`AX.java` / `fragment_resoluion.xml`（UI）。
  - **影响**：`services/VodApi` 新增两个方法；三个 `IVodApi` 实现（services 真实现 + framework/screens
    两个自测假件）补桩；`screens/PlayerScreen` 的分辨率 tab 从「未实现」改为常规/高级两页。
    `PlayUrl` / `PlayRecordReport` 无改动。

- **2026-12-03（t108）播放会话闭环：进度上报 + 播完标记已看 + 返回刷新**
  - **`IVodApi::ReportPlayRecordAsync(PlayRecordReport const&, ResultCallback)`**（新增纯虚）
    - 对应 `POST /v/api/v1/play/record`（官方 `PlayingRecordParams` 的子集）。请求体**不含
      `watched`**：服务端缺省 = 播放中，写 0 会清掉已看状态（`FnApiClient.PlayRecordAsync` 注释、
      官方心跳里该字段是 null）。空字段一律不带；`direct_link_audio_index < 0` 不带。
    - 实现方必须在「抑制 authFailed」路径上发送：心跳撞上过期 token 不能把用户踢回登录屏
      （C# `SuppressAuthFailed` 同思路）。屏侧失败只记日志、不弹错。
  - **`PlayRecordReport`**（新增结构）：`itemGuid / mediaGuid / videoGuid / audioGuid /
    subtitleGuid / resolution / playLink / bitrate / directLinkAudioIndex / ts(秒)`。
  - **`PlayUrl` 追加会话字段**（additive，全来自同一次 `play/info`）：`mediaGuid / videoGuid /
    audioGuid / subtitleGuid / directLinkAudioIndex / durationSec`。进度上报不用二次请求。
    `startMs` 改为按官方 `PlayInfoModel.getStartTimestamp()` 夹逼：`0 < watched_ts < duration`
    才续播，否则 0（否则看完的影片重播会跳到片尾）。
  - **`MediaStreams` 追加 `int videoHeight`**（additive）：上报的 `resolution` 是服务端档位串
    （`2160/1080/720…`），由 `height` 推导；与已有的 `resolutionType`（`4k`）不是一套词表。
  - **`Screen::OnResume()`**（框架，默认空实现）：`Navigation::Pop` 露出上一屏时调用。
    播放页退出后首页「继续播放」/分类计数/库行、详情页已看角标必须刷新——`OnEnter` 不会重跑。
  - **影响**：`services/VodApi` 新增上报方法与夹逼；`screens/PlayerScreen` 接线
    `PlaybackSessionReporter`（15 s 心跳 + 起播/暂停/恢复/seek/退出立即发 + 播完恰好一次
    `item/watched`）；`HomeScreen / DetailScreen / TvDetailScreen / SeasonDetailScreen` 实现
    `OnResume`；三个自测假件补 `ReportPlayRecordAsync` 与新增字段。

- **2026-12-02（t107）收藏筛选：选项按官方 APK 分组 + tags 真正进请求**
  - **`IVodApi::GetFilterTagsAsync`**（**破坏性**：所有实现与调用点都要改）
    - `(ancestorGuid, parentGuid, favorite, type, cb)` → `(FilterTagQuery const&, cb)`。
    - `FilterTagQuery` 带 `favorite/favoriteType/folder/classify/classifyType/ancestorGuid/parentGuid`；
      服务端原始数组由 services 按官方 `C0235Is.e()` 的上下文分支组包。
  - **`IVodApi::GetFavoriteListAsync`**（**破坏性**：所有实现与调用点都要补 `tags`）
    - `(type, page, pageSize, sort, ascending, tags, cb)`：收藏列表的筛选条件走 body 的 `tags`
      （官方 `C1909o30.d`）；不传等于筛选界面完全不生效。
  - **依据**：`C0235Is.e()` 的 tab 分支（只有「全部」有影视类型且含电视直播；LiveChannel 只走
    genres；空数组整组不出现；watched 恒在）、`C2794yN.a()` 的选中回调、`C1909o30.f()` 的
    `tags` 编码。
  - **影响**：`services/VodApi` 新增上下文组包与收藏 tags；`LibraryScreen` 按 tab 缓存筛选分组/
    已选条件并把 tags 传给收藏请求；两个自测假件补新签名和选项夹具。
  - **说明**：本轮只对齐选项与请求链路；**筛选项的 UI 仍保持原内联条**，重叠问题回滚后另案处理。

- **2026-12-02（t106）收藏页排序**
  - **`IVodApi::GetFavoriteListAsync`**（**破坏性**：所有实现与调用点都要补两个参数）
    - `(type, page, pageSize, LibrarySort sort, bool ascending, cb)`：收藏列表的
      `sort_column` / `sort_type` 由调用方给；`LibrarySort::Default` 退回服务端默认
      （`create_time` + `DESC`）。
  - **依据**：官方 `C0234Ir.T()` 的排序行按类型裁剪——Movie/TV 四种；LiveChannel/Episode/全部
    只有 `create_time` + `title`；Person 只有 `create_time`。排序值最终写进 `C1909o30.c` 的
    `sort_column`/`sort_type`；`FavoriteTypeViewModel.t()` 按 `favorite:list:setting:<type>`
    记忆每个 tab 的排序。
  - **影响**：`services/VodApi` 用 `SortColumn/SortType` 生成 body；`LibraryScreen` 按类型构建
    排序行、切 tab 记住各自排序、不支持时回落 `create_time/DESC`；两个自测假件补参数。

- **2026-12-02（t105）库卡 1:1 补齐：自定义封面**
  - **`MediaCard`**（additive，默认 `false`）
    - `bool customPoster`：库设了自定义封面时（`mediadb/list` 的 `poster_type == 1`），官方只画
      `poster` 这一张、宽度 `MATCH_PARENT`，倒影与另外两格全隐藏（`UI.java:141-158`）。
      自动拼贴（`posters[0..2]`）时为 false。旧实现无条件读 `posterList`，用户自定义库封面时画不出来。
  - **依据**：`MediaAlbumModel.isCustomPoster()` 就是 `poster_type == 1`；`UI.m()` 空 URL 分支用
    `big_video_placeholder`（IPTV 库换 `placeholder_iptv_library`）。
  - **影响**：`services/VodApi.GetLibrariesAsync` 多一条分支；`HomeScreen::DrawLibraryTile` 单图 394×222、
    不画倒影；自测夹具新增 `lib-custom` 并加两条像素断言（列缝处是海报 / 名称条下是卡片底色）。

- **2026-12-02（t103）人物页 1:1：人物详情补三个字段 + 作品按职务分段**
  - **`PersonInfo`**（additive，带默认值）
    - `std::string originalName`、`std::string biography`、`bool isFavorite`：官方人物页顶部是
      「姓名 40sp → 原名 24sp(+4) → 简介（`ProfileView` 28sp、5 行截断，+16）→ 收藏按钮 80 圆(+28)」，
      数据都在 `GET /v/api/v1/person/<guid>`（`ActorDetailModel` 的 `original_name`/`biography`/`is_favorite`）。
      之前 `PersonInfo` 只有 guid/name/avatarUrl/role，页面因此只能画名字。
  - **`IVodApi`**
    - `GetPersonWorksAsync(personGuid, page, pageSize, cb)` → `GetPersonWorksAsync(personGuid, job, page, pageSize, cb)`
      （**破坏性**：实现方与调用点都要补 `job`）。`job` 为空 = 全部作品。
  - **依据**：官方人物页三段是「作为演员 / 作为导演 / 作为编剧」，走 `POST /v/api/v1/person/item/list`
    的 `job` 过滤（`ActorMoiveListRequest` 的 `job`，默认 `page_size=200`；`PersonDetailActivity.D()`
    对空列表直接 return，标题一起不显示）。服务端 `job` 按原样字符串匹配（`Actor` / `Director` / `Writer`），
    大小写写错会命中 0 条 —— 已在测试服务器逐值验证。
  - **影响**：`services/VodApi` 解析三个字段并按 `job` 组请求体；`PersonDetailScreen` 重写版式
    （三段横排 + 收藏按钮 + 简介）；两个自检桩补 `job` 参数。

- **2026-12-01（t102）列表接口回传 total：列表页「共 N 项」与翻页判据**
  - **`IVodApi`**
    - 新增 `using PageCallback = std::function<void(ApiResult, std::vector<MediaCard> cards, int total)>`。
    - `GetLibrariesAsync` / `GetFolderItemsAsync(LibraryQuery)` / `GetFolderItemsAsync(parentGuid…)` /
      `GetFavoriteListAsync` 的回调由 `CardsCallback` 换成 `PageCallback`（**破坏性**：所有实现与调用点
      都要补第三个参数）。
    - 其余列表接口（季 / 人物作品 / 继续观看）保持 `CardsCallback`：它们不显示计数。
  - **依据**：官方列表页的 `tv_count` 用服务端 total（`Y9.java` → `plurals.movies_count_s`），
    翻页判据是「已加载 < total」（`CW` mode 2），不是「返回不足一页」（主机实测）。
  - **影响**：`services/VodApi` 改用 `MapItemPage().total`；`HomeScreen` 两处忽略 total；
    `LibraryScreen` 用它显示「共 N 项」并决定还有没有下一页；两个自检桩回 `cards.size()`。
    列表页 `LibraryQuery::pageSize` 改为 50（官方 `C1909o30` 的 `page_size`）。

- **2026-12-01（t101）首页 1:1 官方：分类行 + 卡片元数据 + 分类计数接口**
  - **`MediaCard`**（additive，全部带默认值）
    - `std::string type`：`Movie` / `TV` / `Episode` / `LiveChannel`，续播卡副标题按它分支。
    - `std::vector<std::string> resolutions`：官方 `media_stream.resolutions`；卡片右下角是**图片**
      角标（最多画 2 个），旧的 `badge`（单值最高清晰度）保留给其它屏。
    - `seasonNumber` / `episodeNumber` / `numberOfEpisodes`：续播卡「第 N 季 · 第 N 集」「共 N 集」。
  - **`IVodApi`**
    - 新增纯虚 `GetCategorySumAsync(cb)` → `GET /v/api/v1/mediadb/sum` 的 `{key: count}`
      （`total/movie/tv/live/video/favorite` + 每个库 guid）。首页「分类」行 6 张卡的数字来源。
    - **新增纯虚会打断所有实现**：`services/VodApi`、`framework/selfcheck`、`screens-selfcheck`
      三处已补齐；以后新增实现必须给（返回空 map + ok 即可）。
  - **依据**：模拟器实测 + 官方 `item_main_*` / `item_movies*` / `ClassifyModel` / `KI.java`。
  - **影响**：`HomeScreen` 重写行几何（列表顶 = 行顶 + 84、行距 52/0、卡距 40、首末 80）与五种卡片；
    `LibraryScreen` 新增 `classify` 模式（`tags.type` 整类列表）；`ModelMapper` 补 6 个字段。

- **2026-12-01（t100）账号页对齐官方 + 焦点态规则收口**
  - **`IAccountBook`**
    - 新增 `std::string TokenFor(host, user) const`（**additive，默认返回空**）：账号簿里本来就存了
      token（t84 的 `Add(host,user,token)`），但一直没有取值入口，所以「切换到该账号」无从实现。
      返回空 = 旧记录/没登录过，调用方引导重新登录，不要硬切。
  - **`IFocusManager` / `Element`（实现层，不改接口）**：`FocusManager::Add` 的 `ringRadius` 默认由
    `0` 改为 `-1`（= 控件自绘焦点态）。`0` 不是「不画」而是「画一圈直角白框」，任何漏传参数的控件都会
    多出一圈；`Element::FocusRingRadius()` 同样改为 `-1`。要外框的控件显式传值。
  - **依据**：账号页实机截图与官方 APK 对照 —— 卡片边框画成了青色（`Color::FromBytes(0x26,0xFF,0xFF,0xFF)`
    把 ARGB 当 RGBA）、卡片外多一圈白框、没有「退出登录/切换到该账号」按钮、顺序与初始焦点都与官方相反。
  - **影响**：`services/SessionFacade` 实现 `TokenFor`；屏内 15 处 ARGB 误用改为 `style::` 令牌
    （`borderBorder1` / `overlayDim` / `dialogScrim` / `toastDark` / `white20`）；账号页顺序改
    `[添加用户, 账号…]` 并在进入时选中当前账号。

- **2026-12-01（t98）文本输入修主线程卡死 + 日志去内容化（第三方代码审查后的加固）**
  - **`ITextInput`**
    - 新增纯虚 `void Frame(double dtSeconds)`：宿主每帧在应用线程调用。TSF 回调攒下的动作
      （通知屏、同步布局、重算遮挡、结束会话）一律在此落地 —— **平台调用不得发生在 TSF 回调栈上**，
      否则与文本服务互锁，主线程卡死（主机实测：进输入框即冻屏，看门狗报「5 秒未推进」）。
    - `BeginEdit` 增加 `bool password = false`：后端据此设 `CoreTextInputScope::Password`（关 IME 学习/联想），
      并且**不得把内容写进日志**（`playback.log` 会被 Device Portal 整份拉走）。
    - `SetSink` 语义明确：换 sink 等于换输入对象，先结束旧会话（`OnClosed` 打到旧 sink），再绑定新的。
    - 删除 `RequestKeyboard` / `HideKeyboard`（无产品调用方；弹收由 `BeginEdit` / `EndEdit` 决定）。
    - 字符通道门写进契约：本会话收到过 `TextUpdating`，或 `TryShow` 被受理 → 丢弃窗口字符；
      两者都不成立（PC 无软键盘）才用窗口字符兜底。两条都取会重复插入。
  - **依据**：0.1.0.53 在主机上「搜索框按 A」后日志停在编辑会话开始处；另发现 `Log()` 的窄格式 `%ls`
    在 CRT 默认 "C" 区域下遇非 ASCII 直接失败（实测 `rc=-1 errno=42`、缓冲区 0 字节），整行被静默丢弃。
  - **影响**：`framework/SystemTextInput` 重写回调层（只置脏位 + 事件 token 撤销 + 缓存画布换算）；
    `UiHostImpl::Frame` 调 `ITextInput::Frame`；`Log.cpp` 切 `LC_CTYPE=.UTF-8` 并对格式化失败留兜底行；
    `TextEditBox` 移除只写不读的 `m_initial`。

- **2026-12-01（t97）文本输入回到系统虚拟键盘（删自绘键盘）**
  - **`ITextInput`**
    - 新增纯虚 `bool Editing() const`：宿主据此决定按键先交给谁（原先靠 `dynamic_cast<SoftKeyboard>`）。
    - `TextInputBackend` 收敛为 `None / SystemOsk`（删除 `SelfDrawn`、`CoreTextEditContext`、`InputPane`；
      **枚举值变化，不得序列化**）。
    - `EndEdit` 语义明确：系统键盘路径**不回滚**（字符已逐字同步给 sink），屏不要假设取消会还原文本。
    - `OnKey` 语义明确：编辑期间宿主先交给实现；实现返回 false = 已结束编辑、事件属于应用。
  - **依据**：主机实测（t97）证明纯 CoreWindow 也能弹系统键盘，条件是 `NotifyFocusEnter()` +
    `InputPane::TryShow()` 两步；`Visible/OccludedRect` 不反映可见性，判据只看截图。
    结论以系统键盘 spike 的主机实测为准（取代 t72 的旧结论）。
  - **影响**：`framework/SoftKeyboard` 删除；新增 `framework/SystemTextInput`（`TextInputBackend::SystemOsk`）；
    `IUiHost::Init` 增加 `ITextInput&` 参数（上层注入：UWP 传真实现，离屏自检传 `TestTextInput` 替身）。
  - **屏侧**：`TextEditBox` 接口不变；登录/添加服务器页按 A 起系统键盘；搜索页保留官方 6×6 字母网格，
    输入框与「系统键盘」按钮改为起系统键盘；删除「中文/拼音未实现」提示。

- **2026-11-30（t65）首次创建 Phase 2 UI 契约**，共 5 个头文件 + 本文件。全部为自研（c 类），SPDX `AGPL-3.0-or-later`。
  - `UiTypes.h`：`Point` / `Size` / `Rect`（含 `Right/Bottom/Center/Contains/Inset/Intersect`）/ `Thickness` / `Color`（RGBA 0..1，`FromBytes`）/ `HAlign` / `VAlign` / `Overflow` / `IBitmap`（width/height 只读，句柄由 backend/services 产出）。常量 `kDesignWidth=1920`、`kDesignHeight=1080`，坐标单位 dip。
  - `IDrawContext.h`：裁剪栈（`PushClip/PopClip`）、变换栈（`PushTransform/PopTransform`）、图元（`FillRect/FillRoundedRect/StrokeRect/StrokeRoundedRect/FillGradientRect/DrawLine/DrawFocusRing`）、文本（`DrawText/DrawIcon/MeasureText/Ellipsize`）、位图（`DrawBitmap/DrawNineSlice`）、诊断（`IsTextRasterizedAtTarget`）、`TextStyle`/`IconStyle`/`Gradient`；`IDrawContextFactory`（每帧 Acquire/Release）。
  - `IInputSource.h`：`Key`（A/B/X/Y/DPad/摇杆方向/肩键/View/Menu/键盘调试键）、`InputKind`（KeyDown/KeyUp/Repeat/Thumb/Char）、`InputEvent`；`IInputSource`（Push/Poll/Flush，Push 线程安全非阻塞、队列满丢最旧）。
  - `IUiServices.h`：`HttpRequest/HttpResponse` + `IHttpClient`（异步、可取消、回调在工作线程）、只读 `IJsonValue`/`IJsonReader`、`IStorage`（键值 + LocalState 文件）、`IImageDecoder`（WebP→BGRA，走 libavcodec `ff_webp_decoder`）、`IQrEncoder`、`IServerDiscovery`（mDNS `_trim_media._tcp.local`）、`DiscoveredServer`、聚合 `IUiServices` 与工厂 `CreateUiServices()`。
  - `UiHost.h`：`IUiHost`（`Init(DX::DeviceResources&, IDrawContextFactory&, IUiServices&, IInputSource&)` / `Input()` / `Frame(dt)` / `Render()` / `Shutdown()` / `CurrentScreenName()`）与工厂 `CreateUiHost()`。`DX::DeviceResources` 只前向声明，避免 UI 契约依赖渲染实现头。

  **兼容性**：本次为新增（此前无 `src/ui/`），对 `src/kodi/` 零影响；契约独立编译已验证（`cl /c /std:c++17 /permissive- /utf-8 /EHsc`，exit 0）。

- **2026-11-30（t65 修订）新增 `ITextInput.h`**：文本输入抽象。
  - 背景更正：Xbox **有**平台统一的系统虚拟键盘，纯 CoreWindow/DirectX 也有官方路径
    （`CoreTextEditContext` 首选；`InputPane.TryShow` / `CoreInputView.TryShow(Gamepad)` 兜底；
    自绘字符网格降为第三兜底、默认不做）。上一版「CoreWindow 拿不到软键盘」的前提**作废**。
  - 内容：`TextInputBackend`（None/CoreTextEditContext/InputPane/SelfDrawn）、`TextInputState`（text/caret/selection/composing/composition）、
    `ITextInputSink`（`OnTextUpdated` / `OnCompositionChanged` / `OnClosed` / `OnOccluded`）、
    `ITextInput`（`Backend/IsAvailable/SetSink/BeginEdit(caretRect, initialText)/UpdateCaretRect/EndEdit(commit)/OnKey/RequestKeyboard/HideKeyboard`）。
  - 强制生命周期：进入文本域才 `BeginEdit`，离开必须 `EndEdit(commit)` + `HideKeyboard()`；必须处理系统 `FocusRemoved`（→ `OnClosed`）；
    光标变化要 `UpdateCaretRect` 以驱动 IME 候选窗定位与 `OnOccluded` 遮挡区（键盘挡住下半屏时屏要让位）。
  - 依据：CoreTextEditContext / InputPane.TryShow / CoreInputView.TryShow / GDK 虚拟键盘文档 / MonoGame 社区实测。

- **2026-11-30（t75）审核驱动的契约补丁**（captain 逐头审核 10 条）。
  **3 处 BREAKING 会动实现方，已即时通知 captain**：
  - **BREAKING** `IUiServices.h` `IImageDecoder::DecodeAsync`：`std::string bytes` + 回调 `shared_ptr<IBitmap>`
    → `std::shared_ptr<const std::string> encoded` + 回调 `ImageBuffer const&`（BGRA + w/h/stride）。
    理由：按值拷 0.5–2 MB 海报；且 services 不能造 D3D 纹理。纹理改由 `IBitmapFactory::CreateFromBgra`（backend）上传，
    `IUiServices::Bitmaps()` 暴露工厂，工厂函数签名改为 `CreateUiServices(IBitmapFactory&)`。
  - **BREAKING** `IUiServices.h` `IQrEncoder::Encode(text, size) -> shared_ptr<IBitmap>`
    → `QrMatrix Encode(std::string_view)`；`modules[y*size+x]`，1=深色，**不含 quiet zone**。
  - **BREAKING** `ITextInput.h` `ITextInputSink::OnClosed()` → `OnClosed(TextInputCloseReason)`
    （`Submitted` / `Cancelled` / `SystemDismissed` / `FocusLost`）。
  - **BREAKING** `IDrawContext.h` `Ellipsize(text, style, width) -> std::wstring`
    → `Ellipsize(text, style, width, std::wstring& out)`（避免每帧分配；缓存责任在 framework）。
  - 新增 `UiTypes.h`：`ImageBuffer`（BGRA/自上而下/stride 字节）、`QrMatrix`、`IBitmapFactory`（CreateFromBgra/CreateSolid）。
  - 新增 `IDrawContext.h`：`PushOpacity/PopOpacity`（整层淡入）、`PushClipRounded(rect, radius)`（海报圆角）；
    `MeasureText` 明确为纯函数、`Ellipsize` 写调用方缓冲，框架按 `(text, style, maxWidth)` 缓存。
  - 新增 `IVodApi.h`：`IVodApi`（登录/扫码/版本/登出、首页分区、库、目录 `parent_guid`、详情、季/集、演职员、搜索、播放地址、播放记录、继续观看）
    + `ISession`（`ClearToken` 只删 token）/`IServerBook`/`IAccountBook`/`ISearchHistory` + `CreateVodApi/CreateSession/...` 工厂。
  - 新增 `IPlaybackBridge.h`：`IPlaybackBridge`（OpenAsync/CloseAsync/Pause/Resume/`SetSpeed(倍率)`/SeekTo/Info/RenderVideo）
    + `IPlaybackObserver`（工作线程回调）+ `IPlaybackCapability`（CanPlayUhdNow/CanPlayHdrNow/MemoryLimitMB）+ `IDisplayMode`；
    **kodi 类型不出现在 ui/ 公开面**。
  - 语义更正：`IInputSource.h` 的 `InputKind::Char` 改为「系统键盘 + PC 键盘统一字符入口」（不是「PC 调试专用」），
    并删掉「Xbox 无系统键盘」的错误注释；`ITextInput.h` 的 `OnOccluded` 明确为**设计画布单位**并写换算公式；
    路径 A 要求同时处理 `TextRequested` 与 `SelectionRequested`。
  - 兼容性：t65 的全部接口除上述签名外保持不变；`IUiHost` 5 个方法未动。

- **2026-11-30（t76）二次补丁：ScreenContext / 扫码两步 / 线程与 seek 语义 / 库筛选排序 / token 失效出口**
  （append-only；**无 BREAKING**，`IUiHost::Init` 增加一个参数属 additive 但需实现方同步，见下）
  - **新增 `UiHost.h::ScreenContext`**（P0）：屏拿服务的唯一合法途径，含 `IVodApi`/`ISession`/`IServerBook`/
    `IAccountBook`/`ISearchHistory`/`IPlaybackBridge`/`ITextInput`/`IImageDecoder`/`IBitmapFactory`/`IDrawContext`。
    写明「host 构造并持有（App 会话）；`draw` 仅 Render 期间有效；Push/Pop 传同一个 ctx；屏不得存 `&` 跨帧」。
    消除 `IVodApi.h` 里对不存在的 ScreenContext 的悬空引用。
  - **`IUiHost::Init` 增加 `IPlaybackBridge& playback` 参数**（additive，但**实现方需改 Init 签名**；`CreateUiHost()` 不变）。
  - **扫码登录补两步**（P0）：`BeginQrLoginAsync(host, cb(ApiResult, QrTicket))` + `PollQrLoginAsync(host, ticketId, cb(QrLoginStatus))`
    + `CancelQrLoginAsync`；新增 `QrTicket{ticketId, qrText, expiresInSec}` 与 `QrLoginStatus{Pending,Scanned,Confirmed,Expired,Cancelled}`；
    `LoginByQrAsync` 语义收窄为「扫码已确认后的一次性确认登录」（兼容保留）。
  - **线程义务**（P1）：`IVodApi` 顶部写明回调在工作线程、屏必须回投 UI 线程、不得在回调里碰 UI；过期应答按序号丢弃。
  - **token 失效统一出口**（P1）：`IVodApi::SetAuthFailedHandler(std::function<void()>)`（services 保证每个登录周期只调一次）
    + `ApiResult::authExpired` 字段；屏不各判 `code == -2`。
  - **播放桥线程语义**（P1）：`Info()`/`IDisplayMode::Current()` 明确「线程安全，返回值快照」；
    `SeekTo` 明确**立即返回**（桥内部投到播放线程执行 `SeekTimeEx(syncDemuxer=true)`，UI 只做节流）；
    `RenderVideo()` 明确只在渲染线程调用、不得与 Open/Close 并发（实现内加锁）、未播放时 no-op。
  - **`OnPosition` 频率**（P1）：由「约 1 Hz」改为 **4–5 Hz**，并写明 UI 仍需按本地时钟插值（回调只做校准）。
  - **库筛选/排序**（P2）：新增 `LibraryQuery{parentGuid, category, sort, ascending, page, pageSize}`、
    `LibraryCategory{All,Movie,TvShow,Other}`、`LibrarySort{Default,Name,DateAdded,Year,Rating,LastPlayed}`；
    `GetLibrariesAsync(LibraryQuery const&, CardsCallback)` 与 `GetFolderItemsAsync(LibraryQuery const&, CardsCallback)`（原分页重载保留）。
  - **目录条目**（P2）：`GetItemDetailAsync` 注释补「只对 `isFolder==false` 调用」，与 `GetFolderItemsAsync` 双向说明（AGENTS 规则 7c）。
  - **能力边界**（P2）：`IVodApi.h` 顶部写明 **Phase 1 不提供音轨/字幕选择**，屏不得做死按钮。

- **2026-11-30（t77）决策变更：文本输入默认后端改为 `SelfDrawn`（自绘键盘为主路径）**
  （**不是缺陷修复**，是平台能力结论更新；依据 t72 主机实测）
  - `ITextInput.h`：`TextInputBackend` 枚举顺序调整并写清默认值 —— `SelfDrawn`（**默认**，本应用主路径）/
    `CoreTextEditContext`（保留实现：将来系统支持、USB 键盘、IME 候选窗）/ `InputPane`（历史路径，实测
    `TryShow` 返回 true 但 `Visible=false`，**不要再用于弹键盘**）。**枚举值变化，不得序列化**。
  - 文件头注释改为按实测写：平台有系统虚拟键盘，但本应用形态（纯 CoreWindow 全屏 UWP）三条路径都召不出
    （`CoreInputView.IsKindSupported` 均 false / `InputPane.Visible=false` / `OccludedRect=0×0` / 截图无键盘）。
  - 影响：`framework` 需提供 `SoftKeyboard`（1280×420、网格焦点、A 输入/X 删除/Y 切页/B 取消/Menu 提交），
    它就是 `SelfDrawn` 后端的实现；屏仍只调 `ITextInput`，**切换后端不改屏代码**。
  - 规格 §4 重写为实测表 + 陷阱（`TryShow` 的 true 是假信号；SDK 有枚举≠平台支持） + 新三路径顺序；
    §1 目录与 §8 里程碑把 `SoftKeyboard` 加回 framework 默认控件（撤销 651a8bd 的删除）；§10 追加本条记录。

- **2026-11-30（t81）领域模型补字段 + 服务端配置/收藏/账号/演职员**（**全部 append-only**，不动既有签名）
  来源：ui-screen-engineer 逐处对照 C# 代码提出的缺口（行号已核对），t73/t74 需要这些字段才能把布局数值追到 C#。
  - `MediaCard` 追加 `double rating`（评分角标，`CardBadges.cs:120-143`）、`bool watched`（已看眼睛，`:103-117`）、
    `int year`（卡片副标题，`HomePage.xaml.cs:738-761`）；`badge` 注释明确为**最高分辨率** `4K/1080P/720P`（`CardBadges.cs:147-171`）。
  - `MediaDetail` 追加 `std::string type`（`TV`/`Movie`/`Episode`，决定是否取季集，`DetailPage.xaml.cs:350`）、
    `int runtimeMinutes`（`:814-818`）、`std::string contentRating`（`:820-821`）、`std::vector<std::string> resolutions`（`:823-836`）。
  - `PlayUrl` 追加 `int64_t startMs`（续播起点，C# `play/info` 的 `ts`，`PlayerPage.xaml.cs:282-302`）——
    否则「继续观看」只能从 0 起播；调用方把它传给 `IPlaybackBridge::OpenAsync` 的 `startMs`。
  - 新增 `UserInfo{username, admin}`。
  - 新增方法（接口末尾）：`GetServerConfigAsync(host, cb(ApiResult, serverName))`（`GET /sys/config`，`ServerAddPage.xaml.cs:305-321`）、
    `GetFavoriteSumAsync(cb(ApiResult, int))`、`GetFavoriteListAsync(type, page, pageSize, CardsCallback)`（`FnApiClient.cs:521-539`）、
    `GetUserInfoAsync(cb(ApiResult, UserInfo))`（`FnApiClient.cs:319-329`）、`GetActorListAsync(guid, PersonsCallback)`（`FnApiClient.cs:631`）。
    **`GetServerConfigAsync` 与 `GetServerVersionAsync` 是两件事**（后者是登录协议版本，`FnApiClient.cs:275`），不可互相替代。
  - P1 三项全部采纳（无重复能力：收藏总数是计数、收藏列表是分页卡片、账号信息是 username/admin、演职员是人员列表）。
  - 规格 §5 屏依赖表同步：Login（`GetServerConfigAsync`）、Home（收藏两项 + 卡片角标字段）、
    Detail（`GetActorListAsync` + 信息行字段）、Account（`GetUserInfoAsync`）。

- **2026-11-30（t88）`ScreenContext` 追加 `IPosterLoader& posters`**（**additive**，不改其它任何契约）
  - 背景：t84（`131116c`）已实现海报门面 `IPosterLoader`（URL → 取字节 → 解码 → LRU、3 线程、inflight 去重、Cancel），
    并经 `IUiServices::Posters()` 暴露；但 `ScreenContext` 里没有它，屏只能退回 `images`/`bitmaps` 原语自己拼，门面等于白做。
  - 改动：`UiHost.h` 增加 `#include "ui/contracts/IPosterLoader.h"`，`ScreenContext` 在 `bitmaps` 与 `draw` 之间追加
    `IPosterLoader& posters;`（引用成员，位置即构造顺序）。**其它成员与语义不变**。
  - 影响（**必须同步**）：`ScreenContext` 是聚合体，唯一构造点是 `ui/host/UiHostImpl.cpp:230-232` 的 braced init，
    需在 `services.Bitmaps()` 与 `*m_proxy` 之间补一个 `services.Posters()`。**该文件属 host owner（t68）范围，本任务未改。**
  - 使用约定：卡片/详情**优先** `posters`；只有海报门面不覆盖的场景（任意图片）才退回 `images + bitmaps`。

- **2026-11-30（t91）**BREAKING**：`ScreenContext` 改为持有 `IUiServices& services`，删掉 5 个逐项服务门面引用**
  - 删除成员：`IImageDecoder& images`、`IBitmapFactory& bitmaps`、`IPosterLoader& posters`、
    `IServerDiscovery& discovery`、`IQrEncoder& qr`；新增 `IUiServices& services`（放在 `textInput` 与 `draw` 之间）。
    保留**非服务门面**的域引用：`vod` / `session` / `servers` / `accounts` / `search` / `playback` / `textInput` / `draw`。
  - **为什么现在做**：一天之内 `ScreenContext` 因为「逐个列服务门面」补了 **3 次**缺口——
    `IPosterLoader`（t88）、`IServerDiscovery` 与 `IQrEncoder`（t79 期间授权）。再加门面就要同时改契约 + 改 host 装配 +
    全员知会，成本远超收益。收口成 `IUiServices&` 之后，**services 新增门面只需改 `IUiServices`**，`ScreenContext` 与 host 不再变。
  - 使用方式：`ctx.services.Images()` / `.Bitmaps()` / `.Posters()` / `.Qr()` / `.Discovery()`（只多一次解引用）。
  - 受影响并已同步的点：`ui/host/UiHostImpl.cpp`（聚合初始化从 10 个实参减到 9 个）、
    `ui/screens/{Home,Detail,Login,ServerList}Screen.cpp`（4 处调用改走 `ctx.services.*`）。
    framework selfcheck 的 `StubServices` 已实现全部 `IUiServices`，无需改动。
  - 迁移指引：旧写法 `ctx.posters` → `ctx.services.Posters()`；`ctx.images` → `ctx.services.Images()`；
    `ctx.bitmaps` → `ctx.services.Bitmaps()`；`ctx.qr` → `ctx.services.Qr()`；`ctx.discovery` → `ctx.services.Discovery()`。

- **2026-11-30（t93）additive：新增 `IAssetLoader`（包内静态资源门面），挂到 `IUiServices::Assets()`**
  - 新增文件 `IAssetLoader.h`：`bool Read(name, std::string& out)`（字体/JSON 等原始字节）、
    `std::shared_ptr<IBitmap> LoadBitmap(name)`（PNG → 解码 → `IBitmapFactory` 上传 → 缓存）、
    `NullAssetLoader`（`Read` 恒 false / `LoadBitmap` 恒 nullptr，供旧 mock 兜底）、工厂 `CreateAssetLoader(IBitmapFactory&)`。
  - `IUiServices` 追加 `virtual IAssetLoader& Assets()`，**默认返回 `NullAssetLoader`**（与 `Posters()` 同一兼容策略，
    不破坏既有实现者）；生产实现由 services 覆盖（t94）。
  - **路径约定**：屏只认**资源名**（`Assets/fn/logo.png`，正斜杠、相对包根），实现侧映射到 `ms-appx:///Assets/...`；
    **屏不得自己拼 `InstalledLocation` 路径**（t79 的占位就是这么来的）。失败行为：`Read=false` / `LoadBitmap=nullptr`，
    不抛异常，屏画占位。同步接口、只用于包内小资源（图标/logo/插画；网络图走 `IPosterLoader`）。
  - 消费方：`logo.png` / `qr_hint.png` / `qr_logo.png` / `server_icon.png` 等（t79 缺口 ②）。

- **2026-11-30（t93）additive：`EpisodeItem` 追加 `std::string posterUrl`**
  - 依据：C# `EpisodeListPage` 的选集卡有海报/剧照；契约缺字段时屏只能占位（t79 缺口 ③）。
  - 语义：**完整 URL**（交给 `IPosterLoader` 取图），**不是**资源名（资源名走 `IAssetLoader`）；为空时屏画占位。

- **2026-11-30（t68 输入映射）`Key` 增加 `Tab = 70`**（additive；captain 授权）
  - 原因：键盘/自动化通道（t78 实测：`/ext/remoteinput` 的 `0x01` 是 KeyboardKeyCodes）需要 Tab 做焦点序兜底；
    `Enter`/`Escape`/`Backspace`/方向键已有枚举值，不新增。
  - **既有数值一个不动**（日志与自动化脚本按数值解析）；`Tab` 固定 70，不得重编号。实现方：host 输入映射 + `FocusManager::MoveTab`。

- **2026-11-30（t84）海报门面 + 账号簿 token 重载**（两条 additive；captain 授权实现方直接改）
  - 新增 `IPosterLoader.h`：`Request(url, maxWidth, maxHeight, cb(shared_ptr<IBitmap>)) -> Token`
    + `Cancel(Token)` + `GetStats() -> Stats{cached, bytes, evictions}`。语义：屏幕层只认它，
    不碰 Http / WebP 解码 / 纹理上传；回调在工作线程（UI 侧自行回投），`Cancel` 之后不得再回调；
    同一 URL 并发请求合并为一次取图+解码。附 `NullPosterLoader`（空实现）仅用于旧 mock 的兼容默认值。
  - `IUiServices` 追加 `virtual IPosterLoader& Posters()`：默认返回 `NullPosterLoader`（兼容旧实现者），
    services 的生产实现覆盖为真实门面。这是 additive，但**屏幕要显示海报就必须由 services 覆盖**。
  - `IAccountBook` 追加 `void Add(host, user, token)` 重载（旧 `Add(host, user)` 保留不动）；
    默认实现退回旧接口（丢弃 token），services 实现会把 token 写入 `known_accounts`，
    供切账号时恢复该账号登录态。
  - 影响：`services` 的 `UiServicesImpl` 必须实现 `Posters()`；其余 `IUiServices`/`IAccountBook`
    实现者**不改也能编译**（默认实现兜底），但海报/账号 token 功能需要按新接口接线。
  - 缓存策略沿用 t67 实测：≤96 张或 ≤192 MB（先到先限）、LRU 淘汰、并发 3、同 URL inflight 去重。


- **2026-11-30（t79）ScreenContext 增 `IServerDiscovery` / `IQrEncoder`（additive；captain 授权）**
  - `UiHost.h::ScreenContext` 末尾追加 `IServerDiscovery& discovery`、`IQrEncoder& qr`；
    `UiHostImpl` 聚合初始化末尾依次传 `services.Discovery()`、`services.Qr()`。
  - 背景：t67 的 mDNS 与 QR 实现一直在 services，但屏拿不到 `IUiServices`，登录屏无法自动发现服务器、
    也无法把 `QrTicket.qrText` 编成模块矩阵（t79 验收第 1/5 条）。
  - 影响：host 聚合初始化多两个成员（顺序必须与声明一致）；屏只读引用，发现回调在工作线程。
  - 备注：这是 `ScreenContext` 逐个补门面的第三次（posters → discovery → qr）；t91 将收口为 `IUiServices&`。

## MediaStreams / GetMediaStreamsAsync（详情页下半部分）

- 新增 `struct MediaStreams`：视频 codec/resolution/color_range/bps/bit_depth、默认音轨的
  language/codec/audio_type/sample_rate、默认字幕 language/codec、counts、files[0] 的
  path/size/create_time/timestamp。
- 新增 `IVodApi::GetMediaStreamsAsync(guid, StreamsCallback)`，对应
  `GET /v/api/v1/stream/list/<guid>`。

## MediaCard.progressPercent（续播进度）

- `MediaCard` 追加 `int progressPercent = 0`（0-100）：官方 `item_movies_play.xml`
  卡片底部 6 高的续播进度条，非续播卡为 0。

- **2026-12-05（t115 M5）`IPlaybackBridge` 追加 `LoadSubtitleFile`（additive，纯虚）**
  - 动机：外挂字幕（UI 从 `/subtitle/download` 下到 `LocalState/sub-<guid>.<format>`）需要交给播放层解析。
  - 签名：`virtual bool LoadSubtitleFile(std::string const& path) = 0;`
    · `path` 是**绝对路径**（UWP `ApplicationData.Current().LocalFolder().Path` 下的文件），不是 URI。
    · 异步：返回 true = 已受理（内部投 worker 线程解析）；真正加载结果经日志/状态体现。
  - 轨道编号约定（与 `SelectSubtitle` 配合）：内嵌轨 `>= 0`（demux uniqueId）、关闭 `-1`、外挂轨从 `-2` 起。
  - 实现方：`kodi/bridge/UiPlaybackBridge.cpp`（投 worker → `CVideoPlayer::LoadSubtitleFile`）；
    桌面自测桩（`ui/framework/selfcheck/NullPlaybackBridge.cpp`、`ui/selfcheck/screens/ScreensSelfCheck.cpp`）同步补。

- **2026-12-09（字幕调整对齐）`IPlaybackBridge::SetSubtitleStyle` 语义补全（注释级，签名不变）**
  - 单位写明：`fontScale` = 百分比（90/100/125/150/200）；`marginV` = **1080 画布像素**（官方 dp 直接抄）；
    `offsetMs` = 毫秒，正 = 字幕延后。
  - 换算责任写死：播放层样式刻度是 720（libass `MarginV = margin * PlayResY/720`，PlayResY 恒 1080），
    **1080→720 由实现换算**（`UiPlaybackBridge` 内 `(marginV*2+1)/3`），调用方不要自己换。
  - 行为补全：值被缓存 → 换档/换集重开播放后自动重放（`DoOpen` 置 pending，渲染线程下发），
    UI 不必重新下发；可重复调用、幂等。未起播时不再是 no-op（记值待生效）。

- **2026-12-10 `IPlaybackBridge::Pause` 改幂等语义 + 追加 `SetBackgroundPaused(bool)`（additive，带默认实现）**
  - `Pause()`：**幂等**（已在暂停则 no-op），不再是「暂停/继续切换」。全仓只有两处调用
    （`UiHostImpl::SetWindowActive`、`PlayerScreen::TogglePause`），语义都是「暂停」，没有调用方依赖切换。
    `CVideoPlayer::Pause()` 本身是对切（`GetNewSpeed()==0 ? SetSpeed(1) : SetSpeed(0)`），
    桥实现必须改走 `SetSpeed(0)`。
  - 新增 `virtual void SetBackgroundPaused(bool paused) {}`：窗口失活/激活的系统暂停。`true` 只在
    「此刻确实在播」时记一笔并暂停，`false` 只恢复这一笔（用户自己暂停的保持暂停）。
    **判断在哪条线程做是契约的一部分**：实现必须在与 `Pause()` 相同的串行队列上判断 ——
    在 UI 线程读 `Info().state` 会拿到陈旧快照，把用户刚按下的暂停判成在播，回前台再恢复，撤销用户的暂停。
  - 默认空实现：只做 UI 的桩（`NullPlaybackBridge`）不用改；`FakePlaybackBridge` 实现了记账语义以便断言。
  - 宿主 `UiHostImpl::SetWindowActive` 不再读 `Info()`、不再自己记 `m_systemPaused`，只投这一个入口。

- **2026-12-10（二次修正）`IPlaybackBridge::SetBackgroundPaused(false)` 不再恢复播放**
  - 上一版按「回前台只恢复这一笔」实现（`SetSpeed(m_userSpeed)`）。实机反馈：切到别的应用再切回来，
    画面自己跑起来不是期望行为。
  - 现语义：`true` 记一笔并暂停，`false` **只清记账、保持暂停**；恢复统一由用户按 A
    （`PlayerScreen::TogglePause` → `Resume()`）触发。
  - 连带改动：播放屏在「状态刚从非 Paused 变成 Paused 且不是用户按出来的」时补点亮中央暂停图标
    （`Frame` 里的 `m_lastState` 判据），否则回前台是一片暂停但无提示的画面。

- **2026-12-11 `IPosterLoader` 注释补全：inflight 去重与缓存键都含目标尺寸（注释级，签名不变）**
  - 头注释原文只写「同一 URL 的并发请求合并」，与实现（2026-12-11 `fix(服务)` 起缓存键与
    inflight 键都是 `URL + 目标尺寸`）不一致；本版把契约写死：**同 URL 且同尺寸**才合并，
    同 URL 不同尺寸是不同缓存项与去重项，语义对齐官方 Glide 的 `EngineKey`。
  - 实现方影响：无（`PosterLoaderImpl` 已按此实现）。新增自测用例覆盖「卡住首个解码时
    不同尺寸各自起解码」，防止只改缓存键、忘记 inflight 的半修复。
- **2026-12-13 登录收尾对齐官方（行为补全，签名不变）**
  - 官方三条登录路径（密码 / 扫码轮询 / 扫码一次性 payload）共用同一收尾：先落 token，
    再 `GET /v/api/v1/user/info` 取服务端规范用户名，然后写账号簿记。
  - `LoginAsync` / `PollQrLoginAsync`（`Success`）/ `LoginByQrAsync` 现按此顺序执行：
    用户名以服务端为准；`/user/info` 失败（断网等）时**不阻断登录**，保留占位名、不写簿记。
  - 账号簿记（`known_accounts`）在登录成功时写入 `host|user|token|admin`，此前生产代码
    没有任何写入点（「切换到该账号」因此永远缺 token）。
  - 登录收尾里的 `/user/info` 按「抑制 token 失效」发送：刚签发的 token 撞上 -2 时不得
    触发回登录屏、把刚建立的登录态清掉。
  - `QrLoginStatus::Confirmed` 注释写明用户名可能退回占位符；文档里的轮询间隔 1.5 s 改为 1.0 s
    （对齐官方 `Handler.postDelayed(1000)`）。
  - 实现方影响：`ui/services/VodApi.*`；两个 fake（`ScreensSelfCheck.cpp` 的 `FakeVod`、
    `FrameworkSelfCheck.cpp` 的 `StubVodApi`）无需改动（fake 自己管会话，不模拟收尾）。

- **2026-12-14 `StreamOption` 追加 `isBitmap`（additive）**
  - 官方 `SubtitleStream.isPgs()` 是两个条件任一：`codec_name == "hdmv_pgs_subtitle"` 或 `is_bitmap==1`。
    `stream/list` 的字幕列此前只带了 `codecName`，没有 `is_bitmap`，播放页因此推不出图像轨，
    `SubtitleTrack.isPgs` 恒 false（调整页/偏移/长按删除的门控全部失效）。
  - 新增 `bool isBitmap = false`，`VodApi` 在 `stream/list` 的 subtitleOptions 映射里填；
    播放页按与 `MapSubtitleTrack` 同一式子派生 `SubtitleTrack.isPgs`。
  - 实现方影响：`ui/services/VodApi.*`、`ui/screens/PlayerScreen.*`；自测桩用默认值即可，不用改。

- **2026-12-14 `IPlaybackObserver` 追加 `OnSubtitleError(int, std::string const&)`（additive，默认空实现）**
  - 字幕轨打不开（`SelectSubtitle` 找不到 uniqueId、`LoadSubtitleFile` 解析失败、播放线程里
    `OpenStream` 失败）此前只写 `playback.log`，UI 无从得知，于是「勾选态亮着、画面没有字幕」。
    Kodi 上游 `SetSubtitle` 是 void、失败完全静默，没有可借用的失败语义 —— 这个回执是移植加项。
  - 默认空实现，`NullPlaybackBridge` 与各自测桩不需要改；`UiPlaybackBridge` 在失败路径上调用。
  - 调用方（`PlayerScreen`）收到后回滚选中态与进度上报 guid，并 toast。

- **2026-12-14 `MediaDetail` 追加 `watchedSec` / `durationSec`（additive）**
  - 详情页主按钮的「播放 / 继续播放」文案要判进度（官方 `C2638wb0.e()`），而 `MediaDetail`
    只有 `watched`（布尔）没有进度秒数；此前电影一律显示「播放」。
  - 字段来自同一次 `GET /item/{guid}` 的 `watched_ts` / `duration`，不新增请求。
    `MediaItem` 同步加 `watchedTs`（`ModelMapper` 负责填）。
  - 判据是**百分比严格落在 1%~99%**，不是 `watched_ts > 0`：刚开头几个镜头与已看完都不算续播。
  - 返回详情页时按官方 `T9.y → e0` 重拉一次 `item/{guid}`，只覆盖这两个字段与 `watched`，
    轨列表/演职员/滚动位置不动。
  - 实现方影响：`ui/services/VodApi.*`、`ui/screens/DetailScreen.*`、`ui/screens/DetailCommon.h`；
    自测桩用默认值即可。

- **2026-12-14 `MediaStreams` 追加 `videoDurationSec`（additive）**
  - 详情接口 `GET /item/{guid}` 的 `duration` 恒为 0（实测《蜘蛛侠》`watched_ts=682, duration=0`），
    总时长只在 `stream/list` 的 `video_streams[].duration` 里。官方详情页用视频流时长覆盖
    `ItemDetailModel.duration`（`C2107qN.java:408`：`duration = selectVideo.getDuration()`），
    「继续播放」判据才拿得到总时长。
  - 我们的 #46 实现原样用了详情接口的 0，导致判据恒 false、按钮一直显示「播放」。
    现在 `VodApi` 映射 `videoDurationSec`，详情页在 `LoadStreams` 回包时补 `durationSec`。
  - `RefreshResumeProgress` 不再无条件用详情回包的 `durationSec` 覆盖（会把补好的时长冲回 0），
    只在回包非 0 时覆盖。
  - 实现方影响：`ui/services/VodApi.*`、`ui/screens/DetailScreen.*`；自测桩填 `videoDurationSec`。

- **2026-12-14 字幕失败回执补请求序号；`SelectSubtitle` / `LoadSubtitleFile` 增带 token 重载（additive）**
  - 问题：`OnSubtitleError(int index, ...)` 里的 `index` 是 demux uniqueId（内嵌轨号）或固定 `-2`（外挂轨），
    而调用方 `PlayerScreen` 的选中态是列表下标，两者不是同一编号；拿 `index` 判「回执是否过期」
    既会丢弃内置轨的失败回滚，也会让迟到的外挂 `-2` 覆盖用户已改选的新轨。
  - 新增 `IPlaybackObserver::OnSubtitleErrorWithToken(int token, int index, std::string const&)`
    （默认实现转发到旧的 `OnSubtitleError`，旧实现方不用改）；`SelectSubtitle(int, int token)` 与
    `LoadSubtitleFile(path, int token)` 带 token 重载（默认实现忽略 token 调旧版）。
    `UiPlaybackBridge` 实现带 token 版本并原样回传；`PlayerScreen` 用自增序号 `m_subtitlePendingToken`
    丢弃过期回执，不再拿 `index` 与列表下标比较。
  - 实现方影响：仅 `kodi/bridge/UiPlaybackBridge.cpp` 需要实现带 token 重载；`NullPlaybackBridge` 与
    自测假桥沿用默认实现即可（假桥实现了带 token 版本以锁定回执路径）。
- 2026-12-15 | **`IPlaybackBridge::OpenAsync` 追加带 `subtitleVisible` 的 6 参重载**（additive、默认转发到旧的 5 参纯虚实现，旧实现方无需改动）；**`IWatchedState` 追加 `SetProgress(guid, watchedSec)` / `Progress(guid)`**（additive、带默认实现，默认 no-op / -1）。前者让「关闭字幕」与「选外挂轨重开」能显式传隐藏语义（旧实现把两者都编码成 `subtitleStream=-1` + 默认显示，重开后默认内嵌字幕会重新出现）；后者让播放页退出时把最终进度乐观写入本次会话覆盖，详情页返回刷新以覆盖为准、GET 回包只作校正（旧实现在最后一次 `play/record` 落库前返回的 GET 会用旧 `watched_ts` 覆盖按钮文案） | ui / bridge / screens | 兼容（新增带默认实现的重载/方法）

- **2026-12-16 字幕控制面统一命令入口（additive，默认转发旧接口）**
  - 新增 `SubtitleCommandKind` / `SubtitleCommand` 与 `IPlaybackBridge::ApplySubtitle(const SubtitleCommand&)`：
    一次命令表达完整的关闭、内嵌选轨、外挂加载或 Auto 兜底，带 `(sessionId, seq, token)`。
    播放层把一次命令当作整体执行并在实际生效/失败后经 `OnSubtitleApplied` / `OnSubtitleErrorWithToken`
    回报 token；UI 不再把「先 SelectSubtitle(-1) 再 LoadSubtitleFile」拆成两条可被重排的命令。
  - 新增 `IPlaybackBridge::SetPlaybackSession(uint64_t)` 与 `IPlaybackObserver::OnPlaybackReady(uint64_t)`：
    每次实际 OpenFile 都有新的播放会话代号；AVStarted 就绪回执带代号，旧会话的迟到就绪不会让新会话
    提前开字幕。`OnPlaybackReady` 默认转发旧 `OnAVStarted`，旧自测桩无需改动。
  - `ApplySubtitle` 默认实现按旧接口逐项转发，供旧假桥/Null 桥过渡；生产桥 `UiPlaybackBridge` 覆写为
    外挂先在 worker 上准备解析器、再投播放线程安装，所有流状态仍只在播放线程修改。
  - 实现方影响：`ui/contracts/IPlaybackBridge.h`、`kodi/bridge/UiPlaybackBridge.cpp`、
    `kodi/player/VideoPlayer.*`、`kodi/player/VideoPlayerSubtitle.*`、`ui/screens/PlayerScreen.cpp`。

- **2026-12-16 字幕控制面改为会话所有权 + 最新意图栅栏（破坏性：只保留新入口）**
  - `IPlaybackBridge::BeginPlaybackSession()` 由桥分配并立即激活全进程唯一的会话号，
    `OpenAsync` 接收该会话号。旧的 `SetPlaybackSession` 与 `SelectSubtitle` /
    `SetSubtitleVisible` / `LoadSubtitleFile` 接口删除：字幕只能走 `SupersedeSubtitle`
    与 `ApplySubtitle`，不能再绕过会话/意图校验。
  - `SubtitleCommand::token` 改为 64 位 `opId`，`OnSubtitleApplied` /
    `OnSubtitleErrorWithToken` 带 `(sessionId, opId)`；新增
    `OnSubtitleEffectiveChanged(sessionId, index)` 报告操作尚未终结时的真实来源变化
    （重建 HLS 源先撤下旧源）。`OnPlaybackReady` 保持不变。
  - 当前意图撤销旧 pending；桥 worker 准备完旧外挂后若已过期只能丢弃，播放线程只保留
    一条最新暂存命令并再次校验栅栏；被取代的旧操作若已真实生效，成功后只同步 actual
    applied 供当前操作失败时回退，不能完成新操作。
  - `Applied` 语义：播放层已真正采用请求来源。HLS 每次显式选轨重建源，必须等后台新
    `subtitle.m3u8` 解析成功才回执；加载失败回错误。`OpenHlsSubtitle` 返回不代表完成。
  - 实现方影响：`ui/contracts/IPlaybackBridge.h`、`ui/services/SubtitleCoordinator.*`、
    `kodi/bridge/UiPlaybackBridge.cpp`、`kodi/bridge/PlayerEventRelay.h`、
    `kodi/player/IVideoPlayer.h`、`kodi/player/SubtitleIntentGate.h`、
    `kodi/player/VideoPlayer.*`、`kodi/player/VideoPlayerSubtitle.*`、
    `kodi/player/subtitles/hls/HlsSubtitleSource.*`、`ui/screens/PlayerScreen.cpp` 及自测桥。

- **2026-12-16 字幕回执语义补充：pending 先行显示、Auto 不写合成流轨号（无签名变化）**
  - 界面勾选与显隐按 `pendingTarget` 先行显示（`SubtitleDisplayIndex` / `SubtitleDisplayVisible`），
    失败回执或迟到的 Applied 再回滚/提交到 `applied`；`applied` 与播放记录仍只在
    `OnSubtitleApplied` 之后更新。上文「收到 Applied 前不把新轨标为可见」的表述按此更正。
  - Auto 兜底命中 HLS 合成旁路流时，`OnSubtitleApplied` 带回的 index 是 demux 内部号
    （`9000+`），不是服务端轨号：UI 找不到同号列表轨时保持 `Auto`，不把它写成
    `Embedded{guid="", streamId=9000}`，重开/换档继续由 Auto 动态兜底。
  - 实现方影响：仅 `ui/screens/PlayerScreen.cpp`（`ResolveActualSubtitleTarget`）与屏幕自检；
    契约签名不变。

- **2026-12-20 输入通道说明更正（无签名变化，issue #73）**：上文 t68「自动化只能注入键盘通道」一句作废——`/ext/remoteinput` 的 `0x01`（KeyboardKeyCodes）同时接收键盘 VK 与手柄键 `VK_GAMEPAD_*`（`0xC3`–`0xDA`），2026-12-20 实机验证（X/B/长按 A/方向键均原样到达）。`Key::Tab` 仍保留，行为与数值不变。

- **2026-12-25（HLS 分片 410 → 链接失效错误页，issue #107）`IPlaybackObserver::OnError` 的 code 约定（无签名变化）**
  - `OnError(code, message)` 的 `code`：>0 = 播放层收到的 HTTP 致命状态码（410 = 链接失效；其它 4xx 归 404，
    与官方 `IjkVideoView` 同口径），-1 = 其它错误。`PlayerScreen` 据此给错误页文案：410 →「链接失效」、
    其它 4xx →「无效的操作」（官方 `VideoErrorType`：`HTTP_ERROR_LINK_INVALID(410, media_error_link_failure)` /
    `HTTP_ERROR_LINK_FAILURE(404, trim_error_invalid_operation)`）；错误页「重试」重新 `play/info`，若出错时
    停在转码档则按原档重建 `play/play` 会话。实现方：`kodi/bridge/UiPlaybackBridge`（`PlayerEventRelay`
    的 `onError(code)` → `NotifyError(code, "http")`）、`ui/screens/PlayerScreen`；假桥/桩不改也能编译。
- **2027-01-02 音频直通与图像显示档位（#142 S5b、#143 S5，`IPlaybackBridge` 签名变更）**
  - `IPlaybackBridge` 新增纯虚 `SetAudioPassthroughMode(int officialValue)`：官方 `PlayerAudioPassSwitchModel`
    三档（0 关闭默认 / 1 自动 / 2 强制开启；其它值按 0）。实现点：`kodi/bridge/UiPlaybackBridge`（写
    `CActiveAE::SetGlobalPassthroughMode` 并记日志）、`ui/framework/selfcheck/NullPlaybackBridge`、
    `ui/selfcheck/screens/ScreensSelfCheck` 假桥。该功能也记在 `kodi/contracts/CHANGELOG.md`（本文件按
    「UI 侧契约改动记这里」补记）。
  - `SetVideoDisplayMode(int)` 取值域 0..2 扩为 0..3：新增 `3 = 杜比视界`（官方 `PlayerVideoDisplaySwitchModel`：
    0 自动 / 1 SDR / 2 HDR / 3 杜比视界）；透传链：`UiPlaybackBridge` → `kodi/render/WinSystem` 的
    `SetVideoDisplayMode`（存 `g_videoDisplayMode`，并同步 `CProcessInfo::SetDolbyVisionRpuAllowed`：仅 0/3 档
    且系统 DV effect 可用时允许 DV RPU 导出）。
