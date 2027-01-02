# 播放核心（player/）与时钟（clock/）

蓝本：`tmp/参考项目/kodi-xbmc-22.0rc2-Piers`（tag `22.0rc2-Piers`；2.0.0 起基线，原 `kodi-xbmc-21.1-Omega`；#138 S5 已对齐 22.0 的 ProcessInfo/字幕 overlay/VideoPlayer 主循环/字幕解析链）。剪裁了什么、偏离在哪，见各文件头与下文「与 Kodi 的偏离」。

## 一、文件

| 文件 | 归类 | 对应 Kodi | 说明 |
|---|---|---|---|
| `../clock/HostClock.h` | b | `utils/TimeUtils.h` 的 `CurrentHostCounter/Frequency` | QPC。platform 层补上同名函数后可删 |
| `../clock/VideoReferenceClock.*` | b | `VideoReferenceClock.*` | **删 vblank 分支**；刷新率与「用显示时钟」由外部注入 |
| `../clock/DVDClock.*` | a | `DVDClock.*` | 主时钟（`IClock`）。纯数学，未改语义 |
| `IVideoPlayer.h` | a | `IVideoPlayer.h` | 流线程契约 + `IPlayerCallback` + `CPlayerOptions` |
| `PlayerFactory.h` | 新增 | — | 下游四模块的注入点（替代 Kodi 的 `CDVDFactory*` / `new CRenderManager`） |
| `ProcessInfo.h/.cpp` | b | `Process/ProcessInfo.*` | 播放统计/设置视图（codec/render/player 共用） |
| `PTSTracker.h/.cpp` | a | `PTSTracker.*` | pts 差分模式 → 真实帧时长 / VFR 检出 |
| `BitstreamStats.h` | a | `utils/BitstreamStats.*` | 码率估算 |
| `FrameDuration.h` | b | `DVDCodecUtils::NormalizeFrameduration` | 临时放这里（codec 模块未落地时 player 也要用） |
| `VideoPlayerVideo.h/.cpp` | b | `VideoPlayerVideo.*` | 视频流线程：解码、等待、两级丢帧的一级 |
| `VideoPlayer.h/.cpp` | b | `VideoPlayer.*` | 播放控制线程：状态机、消息泵、seek/EOF、起播同步 |
| `selfcheck/PlayerSelfCheck.cpp` | 新增 | — | 桌面自测（UWP 包里是空翻译单元，见文件头） |

## 二、数据流（本模块负责的两段）

```
demux ──DemuxPacket──► CVideoPlayer::Process（ProcessVideoData：检查连续性/时间戳/起播丢弃）
                              │ CDVDMsgDemuxerPacket
                              ▼
                       CVideoPlayerVideo::Process（AddData → GetPicture → CalcDropRequirement）
                              │ VideoPicture
                              ▼
                       IRenderManager::AddVideoPicture（render 模块）
```

时钟只有一份：`CDVDClock`，由 `CVideoPlayer` 持有并经 `PlayerFactories::createRenderManager(IClock&, …)`
与 `createAudioPlayer(IClock&, …)` 注入给渲染与音频。**不许**各模块自己攒墙钟锚点。

## 三、与 Kodi 的偏离（全部）

1. **工厂注入**：`PlayerFactories` 五个 `std::function`（输入/解封装/视频解码/渲染/音频）
   + 一个 `chooseResolution`。理由：四个模块并行落地，直接 `new` 会让「谁先编过」决定全队能否链接。
2. **`CDVDClock::SetRefreshRate(hz, useDisplayAsClock)`**：UWP 没有 vblank 事件源，
   刷新率改由窗口系统的显示模式提供；是否允许变速仍按设置项 `videoplayer.usedisplayasclock`
   （默认 false，与 Kodi 默认一致 → 默认行为是「不微调」，靠 §7.2 的重复/跳帧适配）。
3. **`CDVDStreamInfo` 没有 `operator==/!=/=`**（契约只给 `Clear/Assign/Equal`）：
   移植代码里一律写 `hint.Equal(other, COMPARE_ALL)` / `hint.Assign(...)`。
4. **`CDVDMsgPlayerSeek::CMode` 只有 `time/backward/accurate/sync`**：
   `relative` 由 `SeekTimeRelative` 换算成绝对时间；`restore`（EDL）没有；
   `trickplay` 已补（音轨切换后回位 seek 用）。
5. **`CDVDMsg` 缺 `PLAYER_REPORT_STATE`**：用 `IVideoPlayer.h` 里的
   `MSG_PLAYER_REPORT_STATE`（Kodi 原值 1024）临时替代，契约补齐后换回枚举名。
6. **没有 `CSelectionStreams`**：默认轨按「第一条能开的视频流 + 第一条能开的音频流」，
   `OpenDefaultStreams` 已支持按 `CVideoSettings.m_AudioStream` 指定音轨（两遍选择）。
   语言/声道偏好属 GUI 设置，未接。
7. **没有输入流缓存状态**：`GetCachingTimes` 用「队列里排队的播放时长」当水位
   （Kodi 用 `XFILE::SCacheStatus`）。
8. **没有 `CJobQueue`**：回调在播放线程里同步发（本工程没有 Kodi GUI 线程要保护）。
9. **没有 `CFileItem`/`CBookmark`/`CDataCacheCore`/EDL/章节/DVD 导航/Teletext/RDS/ID3/PVR/CC**。
   字幕与音轨切换已实现（`SelectSubtitleStream` / `SetSubtitleVisible` / `SetSubtitleStyle` /
   `SelectAudioStream`），不在「未做」之列。
10. **`CLog` 没有组件过滤**：像 `CalcDropRequirement - hurry` 这种逐包日志只留判定不留日志，
    否则 `playback.log` 会被写爆。

## 四、链接期依赖（不是本模块的实现）

| 符号 | 归属 | 用途 |
|---|---|---|
| `VideoPicture::{ctor,dtor,Reset,CopyRef,SetParams}` | `src/kodi/buffer/VideoPicture.cpp` | video 线程持有当前帧 |
| `CDVDStreamInfo::{ctor,Clear,Assign,Equal}` | `src/kodi/demux/` | 流提示比较（判断流是否变化） |
| `CVideoBuffer::Release` | `src/kodi/buffer/VideoBuffer.cpp` | 释放上一帧的 surface |
| `CDVDDemuxUtils::Allocate/FreeDemuxPacket` | 已由 `platform/` 提供 | — |
| `av_packet_alloc/free` | ffmpeg 静态库 | `FreeDemuxPacket` 释放 side data 时用 |

在 demux/buffer 落地前，UWP 工程会在**链接**阶段报这几个符号缺失（编译无 error）。
桌面自测用桩绕过（见下）。

## 五、自测（桌面，不依赖 Xbox）

```powershell
# 一次编成控制台程序跑状态机：起播三态 → 出帧 → 时间前进 → 暂停/恢复 → seek → 变速 → EOF → 关掉再开
# 【音频/字幕 TU 与 ffmpeg 库不能省】VideoPlayer.cpp 会 new CVideoPlayerAudio 与 CVideoPlayerSubtitle，
# 链接期需要 ActiveAE/AESinkXAudio/AEResampler/AETempoFilter、overlay/字幕解析链（含 libass）的符号。
# #142 起音频侧还要链入直通链：AEUtil / 打包器（AEPackIEC61937、AEBitstreamPacker、PackerMAT、
# BitstreamReader）/ AESinkWASAPI 与 WinRT 设备工厂（+ SysInfo、windowsapp.lib）。
cl /nologo /std:c++17 /permissive- /utf-8 /EHsc /MD /DNOMINMAX /DFNT_PLAYER_SELFCHECK_MAIN ^
   /I NasCinema\src /I tmp\ffmpeg-uwp-9.0.2\include /I tmp\libass-uwp\include ^
   NasCinema\src\kodi\platform\{CriticalSection,DVDMessage,DVDMessageQueue,DemuxPacketUtils,Event,KodiLog,ServiceBroker,StringUtils,Thread,SysInfo}.cpp ^
   NasCinema\src\kodi\clock\{DVDClock,VideoReferenceClock}.cpp ^
   NasCinema\src\kodi\audio\{AudioFormat,ActiveAE,AESinkXAudio,AEResampler,AETempoFilter,AudioSinkAE,AEUtil,AEPackIEC61937,AEBitstreamPacker,PackerMAT,BitstreamReader,AEDeviceInfo,AESinkFactoryWin,AESinkFactoryWin10,AESinkFactoryWinRT,AESinkWASAPI}.cpp ^
   NasCinema\src\kodi\player\{ProcessInfo,PTSTracker,VideoPlayerVideo,VideoPlayerAudio,VideoPlayerSubtitle,VideoPlayer}.cpp ^
   NasCinema\src\kodi\player\overlay\{DVDOverlayContainer,DVDOverlayCodec,DVDOverlayCodecText,DVDOverlayCodecSSA,DVDOverlayCodecFFmpeg,OverlayCodecWebVTT}.cpp ^
   NasCinema\src\kodi\player\subtitles\{DVDSubtitlesLibass,SubtitlesAdapter,DVDSubtitleTagSami,DVDSubtitleLineCollection,DVDSubtitleStream,CharArrayParser,DVDSubtitleParserSubrip,DVDSubtitleParserSSA,DVDSubtitleParserMicroDVD,DVDSubtitleParserMPL2,DVDSubtitleParserVplayer,DVDSubtitleParserSami,DVDSubtitleParserWebVTT,DVDSubtitleTagMicroDVD,DVDFactorySubtitle}.cpp ^
   NasCinema\src\kodi\player\subtitles\webvtt\WebVTTHandler.cpp ^
   NasCinema\src\kodi\player\subtitles\hls\HlsSubtitleSource.cpp ^
   NasCinema\src\kodi\input\{FileInputStream,Url}.cpp ^
   NasCinema\src\kodi\demux\HlsPlaylistStrip.cpp ^
   NasCinema\src\kodi\player\selfcheck\PlayerSelfCheck.cpp ^
   tmp\libass-uwp\lib\{libass.a,libharfbuzz.a,freetype.lib,libfribidi.a} ^
   tmp\ffmpeg-uwp-9.0.2\lib\{avformat,avcodec,swresample,swscale,avfilter,avutil,avcodec,avformat}.lib ^
   /link /SUBSYSTEM:CONSOLE dwrite.lib xaudio2.lib ole32.lib uuid.lib ws2_32.lib bcrypt.lib secur32.lib crypt32.lib mfplat.lib mfuuid.lib mf.lib strmiids.lib d3d11.lib dxgi.lib d3d12.lib windowsapp.lib
```

> 历史注记：S8 之前 PlayerSelfCheck.cpp 自带 `av_packet_alloc/free` 桩（当时不链 ffmpeg 库），
> 与真实 `avcodec.lib(packet.o)` 撞名 LNK2005；现在链真实 FFmpeg 9.0.2 库，桩已删除（`#138 S8`）。

桩提供：`IInputStream`/`IDemuxer`（按 25fps 供假包，可 seek）/`IVideoCodec`（每包出一帧）/
`IRenderManager`（永远有空缓冲，统计进帧数）/`VideoPicture`/`CDVDStreamInfo`/`FnTv::Log*`。
音频工厂不注入 → 播放器走「没有音频流」分支（此时起播时钟由视频决定）。

最近一次结果：**PASS，49 项断言全过**（2027-01-02，FFmpeg 9.0.2 库；#142 S6 重编复测，含直通链新源文件）。关键证据行：

```
[kodi/DEBUG] VideoPlayer::Sync - Video - pts: 40040.000000, cache: 50000.000000, totalcache: 100000.000000
[kodi/DEBUG] CVideoPlayerVideo - CDVDMsg::GENERAL_RESYNC(-59960.000000)
[PASS] 起播三态走到 SYNC_INSYNC 并回调 OnAVStarted
[PASS] SeekTime(6000) 后播放时间落在 6 s 附近
[PASS] 播到结尾回调 OnPlayBackEnded
[PASS] CloseFile 在 3 秒内返回（队列/线程都被打断）
== PASS (failures=0) ==
```
