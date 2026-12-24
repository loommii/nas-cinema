# 契约变更记录（append-only）

格式：`日期 | 变更 | 影响模块 | 是否兼容`

- 2026-11-29 | 初版契约建立（10 个头 + README）：`PlaybackTypes.h`、`Platform.h`、`VideoBuffer.h`、`VideoPicture.h`、`DemuxPacket.h`、`Demuxer.h`、`Clock.h`、`VideoCodec.h`、`VideoRenderer.h`、`Audio.h` | demux / codec / render / player / audio / platform | —（初版）
- 2026-11-29 | `VideoPicture` 从 `VideoBuffer.h` 拆出为独立头，与 Kodi 的分头方式一致 | codec / render / buffer | 兼容（include 路径变化：改用 `VideoPicture.h`）
- 2026-11-29 | 新增 `HDR_STATUS`（对应 Kodi `xbmc/HDRStatus.h`），`IWindowSystem::ToggleHDR()` 返回它 | render | 兼容（新增类型）
- 2026-11-29 | **给 `CCriticalSection` 加 `std::recursive_mutex m_mutex`、给 `CSingleLock`/`CSingleExit` 加 `CCriticalSection& m_cs`**，声明随之改为内联成员（`lock/unlock/try_lock` 仍由平台层实现）。原因：锁是每帧上百次进出的原语，走外部状态表代价不可接受 | platform / 全部 | 兼容（只加私有成员与 include `<mutex>`）
- 2026-11-29 | **给 `XbmcThreads::EndTime` 加 `std::chrono::steady_clock::time_point m_expiry` + `~EndTime() = default`**。原因：`EndTime` 每帧都新建（`RenderManager.cpp:115`），外部表会无限增长 | platform / render / player | 兼容（只加私有成员与析构）
- 2026-11-29 | README 更正分工：decode = demux+input+codec+buffer；render = render 与 render/dx；player-audio = player+clock+audio（原写「demux / codec+render / player+audio」与 t3 起的实际分工不符） | — | 文档
- 2026-11-29 | **`CEvent`/`CEventGroup`/`CThread`/`CDVDMessageQueue`/`CDVDMsgGeneralSynchronize` 改为 pimpl**：新增 `struct Impl` 前置声明 + `std::unique_ptr<Impl> m_impl`，并 `= delete` 拷贝/移动构造与赋值；`CEvent` 增加 `friend class CEventGroup`（事件组要读同伴状态，与 Kodi 的 friend 一致）；`CEvent` 增私有 `WaitImpl`/`IsSignaled`，`CEventGroup` 增私有 `WaitImpl`，`CThread` 增私有 `SleepImpl`（模板成员需要调用点在同一头里）。公共签名与语义不变。删除 `platform/StateStore.h`（按地址索引的全局状态表） | platform / render / player / decode | 兼容（只加私有成员；顺手修掉「隐式可拷贝导致状态错位」的坑）
- 2026-11-29 | **`IRenderMsg` 从 `src/kodi/render/RenderManager.h` 原样移入 `VideoRenderer.h`**（签名一字未改：`VideoParamsChange`/`UpdateClockSync`/`UpdateRenderInfo`/`UpdateRenderBuffers`/`UpdateGuiRender`/`UpdateVideoRender`/`GetVideoSettings`）。对应 Kodi `VideoRenderers/RenderManager.h` 的 IRenderMsg；`CRenderManager(IClock&, IRenderMsg*)` 的指针可空不变 | render / player | 兼容（类型从 render 头移到契约头，include 契约即可）
- 2026-11-29 | **给 `CAEChannelInfo` 加成员 `m_channelCount`、`m_channels[AE_CH_MAX]`**（接口签名不动，`Count/Reset/operator[]/==/!=` 的实现放 `audio/AudioFormat.cpp`）。原因：它按值存在于 `AEAudioFormat::m_channelLayout` 与 `DVDAudioFrame::format` 里并被反复拷贝，外部状态表在拷贝后失效（`Count()` 变 0、`==` 恒真），音频链无法工作。`CAEStreamInfo::GetDuration()` 按 0 返回（不做 RAW 直通，不需要采样率） | codec / audio / player | 兼容（只加公开数据成员，与 Kodi 的 `CAEChannelInfo` 一样是「数据 + 内联访问」结构）
- 2026-11-29 | **`CDVDMsg::Message` 数值按 Kodi 对齐**（`DVDMessage.h:24-69`）：每个成员显式写值，未移植的成员以占位注释保留其数值（1007 `GENERAL_GUI_ACTION`、1009-1015 `PLAYER_SET_*`、1017 `PLAYER_SEEK_CHAPTER`、1020 `PLAYER_OPENFILE`、1025 `PLAYER_FRAME_ADVANCE`、1031-1032 `SUBTITLE_*`）。修正前 `GENERAL_EOF` 是 1007（Kodi 1008），其后全部偏移 1；这是 `contracts/README` 规则 5 的硬要求（消息号进日志、要与 Kodi 日志对照） | player / decode / platform | 兼容（只把隐式值写成显式 + 补占位注释）
- 2026-11-29 | **补 `CDVDMsg::PLAYER_REPORT_STATE = 1024`**（Kodi 同值）：流线程用它回答 `PLAYER_REQUEST_STATE`（seek/flush 后恢复同步的兜底）。此前 player 模块在 `IVideoPlayer.h` 里自造了 `MSG_PLAYER_REPORT_STATE`，可换回本枚举 | player | 兼容（新增枚举值，数值与 Kodi 一致）
- 2026-11-29 | **`XbmcThreads::EndTime` 补默认构造与 `Set(duration)`**（Kodi `threads/SystemClock.h:40-80` 同语义）：默认构造 = 等待 0、**构造出来即到期**；`Set` 以当前时刻重新计时；`IsTimePast`/`GetTimeLeft`/`SetExpired` 不变。此前 player/render 只能 `EndTime(0ms)` 初始化 + 整体赋值 | platform / player / render | 兼容（只加成员函数）
- 2026-11-29 | **`CDVDStreamInfo` 补 `operator==` / `operator!=` / `operator=`**（`DVDStreamInfo.h:102-113`，纯内联转发到既有 `Equal/Assign`；注意 `Equal` 非 const，运算符也非 const，与 Kodi 一致）。此前移植代码里的 `hint != hint2` / `hint = x` 都要改写成 `Equal/Assign` | player / decode | 兼容（新增运算符）
- 2026-11-29 | **`CDemuxStream` 补 `StreamFlags flags`**（`DVDDemux.h:111`），并新增 `enum StreamFlags`（`Interface/StreamInfo.h:18-31`，数值与 Kodi 相同，含 `FLAG_STILL_IMAGES = 0x100000`）。t4 的 `DVDStreamInfo.cpp` 要从 `AV_DISPOSITION_*` 映射过来赋值 | decode / player | 兼容（新增字段与枚举）
- 2026-11-29 | README「实现归属」表补一行：`CRect::Intersect/Union/GetQuad` 的实现已在 `src/kodi/render/Geometry.cpp`（t6，render 模块），不要再写第二份 | render / platform | 文档
- 2026-11-29 | **`CVideoSettings` 默认值逐字段对齐 Kodi `VideoSettings.cpp:15-46`**（t16 审计）：`m_ToneMapMethod` 由 0(OFF) 改为 **REINHARD(1)**（原来 HDR 片源在 SDR 屏上不做色调映射，高光死白）；`m_InterlaceMethod` 0→`VS_INTERLACEMETHOD_AUTO`、`m_ScalingMethod` 0→`VS_SCALINGMETHOD_LINEAR`、`m_ToneMapParam` 默认 `"1.0"`；类型对齐 Kodi：`m_StereoInvert` int→bool、`m_CenterMixLevel` float→int；补齐 Kodi 有而契约缺的 13 个字段（`m_AudioStream=-1`、`m_VolumeAmplification`、`m_SubtitleStream=-1`、`m_SubtitleDelay`、`m_subtitleVerticalPosition(_Save)`、`m_SubtitleOn=true`、`m_Gamma=20`、`m_NoiseReduction`、`m_PostProcess=false`、`m_Sharpness`、`m_AudioDelay`、`m_ResumeTime`、`m_VideoStream=-1`）。新增嵌套 `CVideoSettings::ETONEMAPMETHOD`（与 Kodi 值相同；因 render 的 OutputShader.h 仍自带一份全局同名枚举，暂嵌在结构体内避免重名）。**两处遗留偏离**：`m_ToneMapParam` 仍是 `std::string`（Kodi 是 float）、`m_ToneMapMethod` 仍是 int（Kodi 是枚举类型）——改类型属破坏性变更，需 render/player 同时改 | render / player / codec | 兼容（默认值/新增字段；两处类型沿 Kodi 对齐且现有调用点无需改）
- 2026-11-29 | **`IHardwareVideoBuffer` 从 `src/kodi/render/dx/DecoderBuffer.h` 原样移入 `VideoBuffer.h`**（`GetResource(ID3D11Resource**)` / `GetIdx()` / `GetDXGIFormat()` 三方法，签名未改）；`render/dx/DecoderBuffer.h` 改为一行转发 include，保持 include 路径兼容（decode 侧可能已 include 它）。对应 Kodi `DVDCodecs/Video/DXVA.h` 里 `CVideoBuffer` 的 GetResource/GetIdx/format | render / decode | 兼容（类型从 render 头移到契约头）
- 2026-11-30 | **`CLog` 增加 `template<typename... Args> static void Log(int, const char*, Args&&...)` 重载**（t25）。原因：Kodi 21.1 的 `CLog::Log` **本身就是 fmt（`{}`）模板**（`utils/log.h:89-96`），移植过来的模块都按 Kodi 原文写 `CLog::Log(LOGDEBUG, "… {}", v)`；而契约里只有 printf 版，于是主机日志满屏 `{}` 占位（`AddStream ID: {}` 42 条、`probing detected format [{}]`）。**只加不改**：printf 版保留（无参数调用仍走它），带参数调用由重载决议选模板版 | 全部模块 / platform | 兼容（新增重载；各模块日志调用一行都不用改）
- 2026-11-30 | **`VideoPicture::pts` / `dts` 的默认值由 `0.0` 改为 `static_cast<double>(DVD_NOPTS_VALUE)`**（t29，对齐 Kodi `VideoPicture::Reset()`：`DVDVideoCodec.cpp:35-36`）。原因：默认 0.0 会让「pts 与 dts 都无效」的判断（`player/VideoPlayerVideo.cpp:688`）永远不成立，落到「pts 无效就用 dts」（`:694`）→ 每帧 `pts=0`（t26 定位）。其余字段逐个对照 `Reset()` 后本就一致（`iFlags/iRepeatPicture/iDuration/iFrameType/color_*/colorBits/qp_table/qstride/qscale_type/pict_type/hdrType/元数据开关/iWidth/iHeight/iDisplayWidth/iDisplayHeight`）。**字段顺序、类型、语义均未变**，只是初始值更严格 | decode / player / render | 兼容（默认值修正；解码层 t28 起都显式写 dts，无调用点依赖旧的 0.0 默认）

- 2026-12-03 | **`IHardwareDecoder` 补回上游 `IDVDResourceCounted` 引用计数语义**（`Acquire()`/`Release()`，初始 1 份，归零才 delete；对应 Kodi `DVDResource.h:14-37`）。原因：移植时漏搬这层生命周期保护，`SetHardware`/`Dispose` 直接 delete 解码器，而 seek 重建解码器时渲染队列里的旧帧仍持有 `AVBufferRef{opaque=CDecoder*}`，旧帧归还时踩到已析构对象 → 主机稳定 0xC0000005（2026-12-03 日志，栈：FrameMove → ReleasePicture → FFReleaseBuffer → ReturnView → CCriticalSection::lock）。同时 DXVA `GetBuffer`/`ReleaseBuffer` 按 `DXVA.cpp:1722/1678` 各记一账；`DXVA::CDecoder::Close()` 还原成上游「不碰 buffer pool」 | codec / contracts | 兼容（新增基类成员；`delete m_pHardware` 三处改 `Release()`）

## IWindowSystem 只读查询（t83，additive）

`VideoRenderer.h` 的 `IWindowSystem` 追加两个 **const** 方法（不改任何既有签名）：

```cpp
virtual double GetCurrentRefreshRate() const = 0;  // Hz；取不到返回 0
virtual bool IsHdrOutputActive() const = 0;        // 当前是否真的以 HDR10(EOTF2084) 输出
```

动机：播放桥要给 UI 上报 `refreshHz` / `hdr`，此前只能保守返回 `0` / `false`；
桥不该 `dynamic_cast` 到 `CWinSystemUWP` 取具体类（分层 + 换窗口系统就断）。
`IsHdrOutputActive()` 与既有 `IsHDROutput()` **同源**（都是 DeviceResources 的实际输出状态），
区别只是 const —— 保留 `IsHDROutput()` 不动，避免影响既有调用点。

- 2026-12-04 | **`IAudioSink` 追加两个带默认实现的虚函数**：`virtual double GetAtempoTempo() { return 1.0; }`（当前 atempo 变速比，诊断/自测用）与 `virtual void SetSpeed(float speed) {}`（用户选的倍速，1.0 = 原速）。动机：倍速播放要把「用户选的倍速」作为**独立于 rr 纠偏**的一条通道交给音频引擎（atempo 保持音调），而 `IAudioSink` 此前只有 `SetResampleMode`/`SetSyncErrorCorrection`。两者都有默认实现，既有实现类与调用点无需改动 | audio / player / bridge | 兼容（新增虚函数，均带默认实现）
- 2026-12-04 | **`IInputStream` 追加三个带默认实现的虚函数**：`CreateNested(absoluteUrl)`（为一个绝对子 URL 新建一条未 Open 的输入流，nullptr = 不支持）与 `SupportsNested()`。动机：HLS 解复用器（ffmpeg `hls.c`）自己打开子播放列表 / 分片 / init 段 / 密钥，这些 URL 同样要每请求签 Authx；解封装器把 `AVFormatContext::io_open`/`io_close2` 落到输入层，而不是 ffmpeg 自带的 http 协议。默认实现返回「不支持」，既有实现类（含自测桩）无需改动；解封装器仅在 `iformat == hls` 且输入不支持时拒绝该流，非 HLS 路径零变化 | input / demux | 兼容（新增虚函数，均带默认实现）
- 2026-12-04 | **`PlayerFactories::createDemuxer` 增加第二个参数**：`createDemuxer(input, onOpening)`，`onOpening(IDemuxer*)` 是「调 `Open()` **之前**」的登记回调（可为空）。动机：HLS 的 `Open()` 会同步拉子播放列表（`NestedIoOpen` → HTTP，最长 20 s 读超时 + 30 s 重试预算），这期间 `CloseFile` 只看 `m_pDemuxer` 拿到的是空指针，abort 传不到这条正在打开的解封装器，它的嵌套子流没人打断 → 播放线程卡在 `Open()` 里，`CloseFile` 永远等不到线程退出（t109 实机：切档后卡在「waiting for threads to exit」，下一次 Open 排不上）。`CVideoPlayer` 用 `m_openingDemuxer`（atomic 指针）接住它，`CloseFile` 里与 `m_pDemuxer` 一并 Abort。**破坏性（仅工厂签名）**：三个实现点（`App.cpp`、`bridge/UiPlaybackBridge.cpp`、`player/selfcheck/PlayerSelfCheck.cpp`）已同步改；忽略第二参数的实现照旧工作 | player / bridge / App | 破坏性（函数对象签名变化；行为无变化）
- 2026-12-04 | **`IInputStream::Read` 返回 0 在 AVIO 回调里必须翻译成 `AVERROR_EOF`**（不是契约签名变化，是**回调语义的硬约束**，写进契约记录以免再犯）。ffmpeg 的 `fill_buffer` 只在 `read_packet` 返回 `AVERROR_EOF` 时置 `eof_reached`；返回 0 会落进「正常读到 0 字节」分支（`buf_end` 不动、`eof_reached` 不置位），使 `parse_playlist` 的 `while (!avio_feof(in))` 无限空转。实机表现：HLS 主清单读完后再无任何请求、静默卡 30 秒后超时（t110）。`CDVDDemuxFFmpeg::NestedIoRead` 已按此修正；主输入的 `dvd_file_read` 本来就是对的 | demux / input | 兼容（仅回调内部返回值语义；`IInputStream::Read` 契约本身不变，仍以 0 表示 EOF）
- 2026-12-04 | **`CVideoPlayer::m_playSpeed` 由 `int` 改为 `std::atomic<int>`**（代码评审 P0-4）。桥的 worker 线程写（SetSpeed/SetPlaySpeed），UI 线程读（`GetSpeed()` / `IsPaused()`）。此前是普通 int，跨线程读写是未定义行为。公开签名（`GetSpeed()` / `IsPaused()`）不变；`m_playSpeed` 的 30 处内部读改写无需修改（atomic 支持隐式 load/store）。`m_streamPlayerSpeed` 仍为普通 int —— 它只在播放线程读写 | player / bridge | 兼容（私有成员类型，公开接口不变）
- 2026-12-04 | **新增 `kodi/bridge/PlayerEventRelay.h`**（非契约，但属于跨模块可测性设施）：把 `IPlayerCallback` → 桥回调的中继从 `UiPlaybackBridge.cpp` 的匿名命名空间抽出成模板类。动机：`OnPlayBackEnded` → `IPlaybackObserver::OnEnded()` 的接线此前只存在于依赖 winrt 的桥里，桌面自测编不进来，屏幕自测用假桥直接调 `OnEnded()`，于是「生产路径从不调用 OnEnded」在自测里不可见（评审 P0-2）。模板化让桥用 `ui::PlaybackState`、自测用本地枚举，本头不 include 任何 ui 契约 | bridge / player(selfcheck) | 兼容（新增头；桥的 `BridgeCallback` 改为该模板的别名）

## IRenderManager 追加 AddOverlay（t115 M3，additive）

`VideoRenderer.h` 的 `IRenderManager` 追加一个纯虚方法（不改任何既有签名）：

```cpp
virtual void AddOverlay(std::shared_ptr<class CDVDOverlay> o, double pts) = 0;
```

动机：字幕链路（M2）已把 overlay 产出到 `CDVDOverlayContainer`，但渲染端（M3）需要
「按帧把当前该显示的 overlay 送进渲染队列」的入口 —— Kodi 用
`CRenderManager::AddOverlay`（RenderManager.cpp:1049-1059），视频流线程在 `OutputPicture`
前调用（VideoPlayerVideo.cpp:803-844）。此前契约里没有这个方法，`ProcessOverlays` 只能是空实现。

- 调用方：`CVideoPlayerVideo::ProcessOverlays`（视频流线程）。
- 实现方：`CRenderManager`（新增 `m_overlays` 成员 + 缓冲下标）。
- **纯虚**：实现者需补实现（目前只有 `CRenderManager`；自测桩若有 `IRenderManager` 实现也需补）。
- 语义：pts 是该 overlay 的**绝对** PTS（Kodi 的 `pts - m_iSubtitleDelay` 在调用前已算好）。

- 2026-12-05 | **`CDVDMsg::PLAYER_SET_AUDIOSTREAM = 1009` 由占位注释转为真实枚举值**（Kodi `DVDMessage.h:39` 同值）；**`CDVDMsgPlayerSeek::CMode` 新增 `bool trickplay{false}`**（Kodi `DVDMessage.h:203`）。动机：播放页音频切换。trickplay 语义照 Kodi `VideoPlayer.cpp:2668-2673 / 2731-2734`：换轨后的「静默 seek」不 `SetCaching(CACHESTATE_FLUSH)`、不置 `SeekFinished/SetStateSeeking`，否则切音轨会弹一次 buffering 转圈。调用方：`CVideoPlayer::SelectAudioStream` → `HandleMessages` 的 `PLAYER_SET_AUDIOSTREAM` 分支（关流 → 开流 → trickplay seek 回位）。 | player / platform | 兼容（新增枚举值 + 结构体新增带默认值的字段；现有 `CMode` 初始化点不受影响）
- 2026-12-10 | **`IRenderManager::SetSubtitleStyle` / `CVideoPlayer::SetSubtitleStyle` 的 `marginV` 入参单位由「1080 画布像素」改为「Kodi 720 样式刻度」**（函数签名不变，**语义变**）。原因：渲染侧 `CSubtitleRenderer::ApplyStyle` 按 Kodi 语义做 `MarginV = marginV × PlayResY/720`，而本工程 PlayResY 恒 1080 —— 直接传 1080 像素会被放大 1.5 倍（默认 30 → 45px）。换算移到调用方：`UiPlaybackBridge::ApplyPendingSubtitleStyle` 用 `(px×2+1)/3` 四舍五入。**实现方不需要改**，只有直接调 `SetSubtitleStyle` 并以为传 px 的调用方要改；UI 侧 `IPlaybackBridge::SetSubtitleStyle` 的入参仍是 1080 画布像素，不受影响 | render / player / bridge | 兼容（无签名变化；调用点仅桥一处，已同步）
- 2026-12-15 | **`StreamFlags` 追加 `FLAG_WEBVTT_DATA_PACKETS = 0x200000`**（对应 Kodi 提交 `e902da5fb0` 的 `StreamInfo.h`）。ffmpeg 的 webvtt demuxer 产出的包是「纯 cue 文本」数据包：不带 `WEBVTT` 签名、不带时间行与 settings，时间只体现在包的 `dts/duration` 上。demux 对 `AV_CODEC_ID_WEBVTT` 流置该位，`COverlayCodecWebVTT` 据此走 `CWebVTTHandler::InitDecoderCue(dts, dts+duration)` 而不是解析文本里的时间行。同时 `CDemuxStream::flags` 改为「`pStream->disposition` 按位或」，不再整体覆盖 —— 否则 disposition 里不存在的 `FLAG_WEBVTT_DATA_PACKETS` 会被清零 | demux / player | 兼容（新增枚举值，按位或语义）
- 2026-12-15 | **`IDemuxer` 追加 `GetHlsSubtitlePlaylistUrl(int uniqueId) const`**（additive、默认返回空串）。HLS 主清单的字幕 rendition 被剥离后，`DVDDemuxFFmpeg` 会合成一条无包的 `STREAM_SUBTITLE` 占位流（uniqueId ≥ 9000）；播放层按该 uniqueId 拿到 `subtitle.m3u8` 绝对地址，开 HLS 字幕旁路独立取 `.vtt`（issue #48）。既有实现（含自测桩）无需改动 | demux / player | 兼容（新增虚函数，带默认实现）
- 2026-12-15 | **`IDemuxer` 追加 `GetStartTimeUs() const`**（additive、默认返回 0）。HLS 字幕旁路的 `X-TIMESTAMP-MAP` 要按与 FFmpeg hls 补丁 `nearest_period` 一致的规则做 33 位时钟展开，再减去容器起始 PTS（与 `ConvertTimestamp` 减掉的 `start_time` 同值，播放时钟从片内 0 开始）；`DVDDemuxFFmpeg` 返回 `m_startTime * DVD_TIME_BASE`（mpegts）或 `AVFormatContext::start_time`。既有实现（含自测桩）无需改动 | demux / player | 兼容（新增虚函数，带默认实现）

- 2026-12-23 | **`IDemuxer` 追加 `GetContainerFormat()`（additive、带默认实现返回空串）**：返回解封装器探测到的容器名（ffmpeg `iformat->name`，可能逗号分隔别名），供播放信息面板判断 STRM 是否 HLS（issue #95/#98）。实现方：`CDVDDemuxFFmpeg` 已覆写；旧实现者不改也能编译 | player / demux | 兼容（新增带默认实现的虚函数）
- 2026-12-24 | **`IInputStream` 追加 `GetCacheStatus(XFILE::SCacheStatus*)` 与 `SetReadRate(uint32_t)`**（additive、均带默认实现：返回 false / no-op；`Demuxer.h` 新增 include `kodi/filesystem/IFileTypes.h`）。动机：#99 移植 Kodi `CFileCache` 后，`CVideoPlayer` 按 Kodi `GetCachingTimes`（VideoPlayer.cpp:1802-1854）/ `OpenDemuxStream`（:855-858）消费输入流缓存状态与源码率限速。实现方：`CCachedInputStream`（#99）；其余输入与自测桩不改 | input / player / demux | 兼容（新增带默认实现的虚函数）
