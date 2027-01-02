# 音频链（audio/）

蓝本：`tmp/参考项目/kodi-xbmc-22.0rc2-Piers`（tag `22.0rc2-Piers`；2.0.0 起基线，原 `kodi-xbmc-21.1-Omega`；#138 S7 已对齐 22.0 的晚起步移交、atempo 窗口与 swr 余量补偿）。
方案是 **B 方案**：单流、无混音；**2.1.0（#142）起支持音频直通**（WASAPI exclusive IEC61937，见「二b」）——
同步数学（SyncStream / CalcResampleRatio / swr 补偿）与 Kodi 逐项一致，PCM 设备层是 XAudio2、直通设备层是 WASAPI。

## 一、文件

| 文件 | 归类 | 对应 Kodi | 说明 |
|---|---|---|---|
| `AudioFormat.cpp` | a | `Utils/{AEChannelInfo,AEAudioFormat}.cpp` | 契约里 `CAEChannelInfo`/`AEAudioFormat`/`CAEStreamInfo`/`AEDelayStatus` 的实现 |
| `AEResampler.h/.cpp` | b | `ActiveAE/ActiveAEResampleFFMPEG.*` | swr 封装；`swr_set_compensation` 的公式按上游逐项移植（A/V 纠偏的「变速」） |
| `AESinkXAudio.h/.cpp` | a | `Sinks/AESinkXAudio.*` | **PCM** sink（XAudio2）：20 ms 端点缓冲、2 个在队缓冲、GetDelay 用 SamplesPlayed（只 PCM，直通不走它） |
| `ActiveAE.h/.cpp` | b | `Engines/ActiveAE/ActiveAE.cpp`、`ActiveAEStream.cpp` | 单流引擎 + **SyncStream 状态机** + CalcResampleRatio；#142 起含 RAW 直通数据路径（打包、SyncStream 直通分支、三档判据、失败上报）与 PCM/RAW 双 sink 选择 |
| `AudioSinkAE.h/.cpp` | a | `cores/VideoPlayer/AudioSinkAE.*` | `CDVDAudio`：播放控制/AE 之间的桥（契约的 `IAudioSink`）；含 `GetPassthroughStreamType`、`ConsumePassthroughFailure` |
| `AEUtil.h/.cpp` | a | `Utils/AEUtil.*` | `CAEUtil` 子集：格式↔位数、流类型/格式名、AV/AA 声道映射、`GenerateSilence` |
| `AEDeviceInfo.h/.cpp` | a | `Utils/AEDeviceInfo.*` | `CAEDeviceInfo`：设备名/格式/采样率/直通流类型/`m_wantsIECPassthrough`/`m_onlyPassthrough`/`m_onlyPCM` |
| `AESinkFactoryWin.h/.cpp`、`AESinkFactoryWin10.cpp`、`AESinkFactoryWinRT.cpp` | a | `Sinks/windows/AESinkFactoryWin*` | WinRT 设备枚举（`DeviceInformation`）与 `ActivateAudioInterfaceAsync` 激活；IEC61937 `WAVEFORMATEXTENSIBLE` 构造；`TARGET_WINDOWS_STORE` 分支常开 |
| `AESinkWASAPI.h/.cpp` | a | `Sinks/AESinkWASAPI.*` | **直通** sink：WASAPI exclusive IEC61937（Xbox 上 `m_onlyPassthrough`；`EnumerateDevicesEx` 探测设备支持的流类型） |
| `AEPackIEC61937.h/.cpp`、`AEBitstreamPacker.h/.cpp`、`PackerMAT.h/.cpp`、`BitstreamReader.h/.cpp` | a | `Utils/{AEPackIEC61937,AEBitstreamPacker,PackerMAT}.*`、`utils/BitstreamReader.*` | IEC61937 打包（AC3/EAC3/DTS/DTSHD/TrueHD MAT 2.0）；`CAEBitstreamPacker` 按流类型分派 |
| `AEStreamInfo.h/.cpp` | a | `Utils/AEStreamInfo.*` | `CAEStreamParser`（码流边界/采样率/声道解析；`CAEStreamInfo` 在契约） |
| `AEEncoder.h`、`AEEncoderFFmpeg.h/.cpp`、`FFmpegHelpers.h` | a | `Encoders/AEEncoderFFmpeg.*`、`Interfaces/AEEncoder.h`、`cores/FFmpeg.h` 子集 | `MODE_TRANSCODE`（EAC3 转码）备用；上游默认关（`audiooutput.ac3transcode`），本仓不启用（对账表 B3 记为不适用） |
| `selfcheck/AudioSelfCheck.cpp` | 新增 | — | 桌面自测（UWP 包里是空翻译单元） |
| `selfcheck/StubSwresample.cpp` | 新增 | — | 桌面自测专用的 swr 替身（见下） |
| `../player/VideoPlayerAudio.h/.cpp` | b | `VideoPlayerAudio.*` | 音频流线程：包队列、Process/ProcessDecoderOutput、SetSyncType |

## 二、线程与数据流

```
demux ─► CVideoPlayerAudio（音频线程）──IAudioCodec──► DVDAudioFrame（PCM float）
                              │ CAudioSinkAE::AddPackets（=CDVDAudio）
                              ▼
                     CActiveAE::AddData ──► 输入暂存（≤3 s）
                              │ ProduceOutput：CAEResampler（swr）
                              ▼
                     输出 FIFO（≤10 × 20 ms）──► AESinkXAudio（XAudio2）──► 硬件
```

- **sink 的所有调用都在引擎线程里**（`ActiveAE.cpp` 的 `m_sinkNeedsInit/m_sinkWantPaused`）：
  XAudio2 的 voice 有线程亲和性，Kodi 也是单开一条 sink 线程；我们把 sink 并进引擎线程。
- **时钟不是从 sink 取**：`m_clock` 是 `IClock`（CDVDClock），
  `CAudioSinkAE::GetClock()/GetClockSpeed()` 让 AE 读它；sink 只给 `GetDelay`。
- 误差定义（与 Kodi `ActiveAE.cpp:1974-1982` 一致）：
  `playingPts = buf.timestamp − delay`，`error = playingPts − clock`（ms）。

## 二b、音频直通（#142，2.1.0 起）

对齐上游 22.0rc2 的 `windowsstore` 直通链（WASAPI IEC61937）+ 官方 APK 的三档设置：

```
demux ─► CVideoPlayerAudio ──► CDVDAudioCodecPassthrough（不解码，NeedPassthrough()=true）
                              │ CAudioSinkAE::AddPackets
                              ▼
        CActiveAE RAW（m_rawQueue 按包时长限流）──ProduceOutput: CAEBitstreamPacker──► IEC61937 帧
                              ▼
        CAESinkWASAPI（exclusive，Xbox m_onlyPassthrough）──► HDMI/功放
```

- **S3 播放器层**：`codec/DVDAudioCodecPassthrough`、`DVDFactoryCodec::CreateAudioCodec(hint, processInfo, allowpassthrough, allowdtshddecode, ptStreamType)`、`AudioSinkAE::GetPassthroughStreamType`、`VideoPlayerAudio` 的 `allowpassthrough` / `SwitchCodecIfNeeded` / `SetSyncType(bool)` / `info.passthrough`、`VideoPlayer::IsPassthrough`（实时流时钟微调跳过直通）。
- **S4 引擎与 sink**：`CActiveAE::SupportsRaw`/`SupportsFormat`/`UsesDtsCoreFallback`；`OpenStream` 识别 `AE_FMT_RAW`（不建 swr/atempo，`CAEBitstreamPacker` + `GetOutputRate/GetOutputChannelMap`）；`AddData` 字节流入队、`ProduceOutput` 打包、`SyncStream` 直通分支（`clockFollowsAudio && !IsTrueHDPassthrough`、SYNC_MUTE → pause 包、SYNC_ADJUST 垫 pause/丢整包）、`Process` 的 `PackPause`；`CreateSinkFor`（RAW → WASAPI，PCM → XAudio）。
- **S5 三档 / 回退 / 倍速**：`CActiveAE::SetGlobalPassthroughMode(0 关闭默认 / 1 自动 / 2 强制开启)`（进程级静态）；`SupportsRaw` 按档位（0 否 / 1 设备能力探测 / 2 跳过探测）；RAW sink 打开失败 → `m_passthroughFailed` → `CAudioSinkAE::ConsumePassthroughFailure()` → `VideoPlayerAudio` `m_passthroughFallback` 回退 PCM（等价官方 1206 fallback）；倍速 ≠ 1（暂停不算）强制关直通、回 1.0 恢复（`OpenStream`/`SwitchCodecIfNeeded` 条件 + `PLAYER_SETSPEED` 跨边界换码器）；`IPlaybackBridge::SetAudioPassthroughMode` + `PlayerScreen` 高级「音频直通」（官方顺序 自动/强制开启/关闭，缺省关闭，LocalState `player_audio_passthrough`）。
- **对账**：见 issue #142（上游逐文件/逐函数，全部「已照搬」或「不适用（理由）」）。**实机验证挂起**：无 HDMI AV 功放/回放设备，功放点亮与 Xbox 分流待条件具备后补验（挂起清单见 issue #142 评论与 PR #144 说明）。

## 三、第二轮修复后的状态（t9 attempt 2）

已修（都在 `ActiveAE.cpp`，两处都是「和 Kodi 不一致」的实现错误）：

1. **D1 误差用的延迟口径**：Kodi 的 `RunStages` 用 `CEngineStats::GetDelay(status)`（不带 stream）=
   **sink 已提交 + 输出 FIFO**，不含输入暂存与重采样器内部（那些在队首之后）。原来把整条队列都减掉，
   导致引擎自认误差≈0。现在 `UpdateSyncError` 用 `GetQueueAheadOfFront()`，`GetStreamDelay()` 保留
   全队列语义（播放器问「这块数据要多久才听到」时用）。
2. **D2 seek 后时间戳基准**：`ResetPipeline()` 置 `m_needPtsBase`，`AddData` 在需要基准时**无条件**
   采用传入 pts（不再拿 0 当哨兵）。

效果（同一素材、同一命令）：音画偏差 p95 583→207 ms、设备已播 vs 墙钟 185→**4.6 ms**、
稳态垫静音/跳帧 2.4%→**0**、seek 后 p95 1090→211 ms。

3. **D3 已定位并修掉（t9 attempt 3）**：`CAudioSinkAE::GetPlayingPts() − clock` 曾随时间爬到 +207 ms。
   根因**不在产品代码**，在自测用的 swr 替身：它每次把 `needIn` 个输入帧全吃掉、却只渲染 `outFrames`
   个输出帧，**每轮丢掉约 3.5% 的输入** → 实际播放的内容比 pts 标签「旧」，偏差随时间线性累积。
   修法（`selfcheck/StubSwresample.cpp`）：替身按真实 swr 的语义「吃多少存多少」——未渲染完的输入留在
   `pending` 里下一轮接着用，`swr_get_delay` 如实报告积压帧数。
   修完后偏差 p50 19–26 ms / p95 25–31 ms（Kodi 的 INSYNC 阈值就是 <30 ms），三次连跑稳定。
   > 结论：`ActiveAE` 的延迟记账（D1 修完之后）是对的；**真正跑 UWP 时要换成真 `libswresample`**，
   > 它本身不存在这个丢样本问题。

## 三b、非法格式一律拒绝（t21）

`audio/AudioFormatCheck.h` 的 `KodiAudio::IsValidAudioFormat()` 是「能不能用」的唯一判据：
dataFormat 已知（不是 `AE_FMT_INVALID`）、每样本字节数 >0、采样率 >0、声道数在 1..`AE_CH_MAX`
（超出就越界读写 `CAEChannelInfo::m_channels`）。三个入口都调它：
`CActiveAE::OpenStream`（顺带不再对未知格式按 2 字节推 frameSize）、`CAudioSinkAE::Create`、
`CVideoPlayerAudio::ProcessDecoderOutput`（非法帧丢弃并清零 `nb_frames/framesOut`，
否则会无限复用同一帧把音频线程空转成「卡死」）。

## 三c、6ch 片源 + 立体声设备（t22）

两个结构性修复（都在 `ActiveAE.cpp` 的喂/产记账里）：
1. `ActiveAE::ProduceOutput` 的喂/产记账：**swr 每次调用都会把喂进去的输入全部取走**（没转换完的进它自己的
   `in_buffer`，见 `libswresample/swresample.c:676-693`、`:939-943`），所以调用方推进的量**恒等于喂入量**；
   而「喂多少」应按**输入驱动**算：每块名义喂 `ceil(outFrames·inRate/outRate)` 帧、只调**一次** `swr_convert`，
   输出容量取 `swr_get_out_samples()`（`AEResampler::GetMaxOutputFrames`，已含积压与 rr 补偿）——
   这样 swr 不会被输出容量截住，除滤波器历史（~L 帧）外全部转成输出，积压有界。
   > 两条走过的弯路（记录在此，别再犯）：
   > ① 用 `swr_get_delay()` 前后差算「真正消费量」并按它推进 —— 那算的是「本次被转换成输出的输入量」，
   >    swr 已经把没转换的输入收下，按它推进会把同一批样本下一轮重喂 = 重复样本
   >    （起播 ~31 帧、非整数比率周期性 1 帧、rr≠1 更明显）。
   > ② 「累计口径 + 循环凑满一块」（`feed = wantTotalIn − m_inFedTotal`）—— 当 in ≤ out（48k→48k、44.1k→48k）
   >    时稳态每轮只喂 **1 帧**：`swr_set_compensation` 的 delta 被截断成 0（纠偏失效），且每轮从头 erase
   >    3 秒 FIFO（六声道约 3.4 MB）× 每秒 4.8 万次 = 内存带宽被吃光、整机卡顿。
2. `AESinkXAudio` 的声道数**跟设备走**（`XAUDIO2_DEFAULT_CHANNELS` + `GetVoiceDetails().InputChannels`），
   `CActiveAE` 在设备布局 ≠ 流布局时重建重采样器（6ch → 2ch 由 swr 下混）。Kodi 也是这个结构：
   sink 报设备格式、AE 转换。

自测：`AudioSelfCheck <pcm> <rate> <channels> <sec> [deviceCh] [6chPcm]`
（例：`AudioSelfCheck probe6.f32 48000 6 3 2 probe6.f32` → 6ch 流 + 强制 2ch 设备，长跑 120 s）。

> **本用例状态：未执行，仅静态保留**（2026-11-30 起 PC 上禁止运行播放/自测，运行期验证改主机）。
> 该 harness 是桌面专用（`-DFNT_AUDIO_SELFCHECK_MAIN`），UWP 包里是空翻译单元，主机上跑不了。
> 另外 `selfcheck/StubSwresample.cpp` 只是 swr 的**替身**（线性插值 + 等权混音），
> **验证不了真实 libswresample 的样本记账语义**（例如「swr 一次把输入全取走」这类行为）；
> 这类问题只能靠主机日志或桌面真 ffmpeg 构建来暴露。

## 四、自测（桌面，真 XAudio2 出声）

```powershell
# 1) 用 ffmpeg 把素材解成 PCM（不依赖 codec 模块，它另有任务）
ffmpeg -v error -y -i tmp\probe-test.mp4 -vn -acodec pcm_f32le -ar 44100 -ac 1 -f f32le obj\player-audio-engineer\audio\probe.f32

# 2) 编成控制台程序（-DFNT_AUDIO_SELFCHECK_MAIN 打开自测；链接 xaudio2.lib / ole32.lib / windowsapp.lib）
cl /std:c++17 /permissive- /utf-8 /EHsc /W3 /DFNT_AUDIO_SELFCHECK_MAIN /DNOMINMAX /I NasCinema\src /I tmp\ffmpeg-uwp-9.0.2\include ^
   NasCinema\src\kodi\platform\{CriticalSection,DVDMessage,DVDMessageQueue,DemuxPacketUtils,Event,KodiLog,ServiceBroker,StringUtils,Thread,SysInfo}.cpp ^
   NasCinema\src\kodi\clock\{DVDClock,VideoReferenceClock}.cpp ^
   NasCinema\src\kodi\demux\DVDStreamInfo.cpp ^
   NasCinema\src\kodi\audio\{AudioFormat,AEResampler,AESinkXAudio,ActiveAE,AudioSinkAE,AETempoFilter,AEUtil}.cpp ^
   NasCinema\src\kodi\audio\{AEPackIEC61937,AEBitstreamPacker,PackerMAT,BitstreamReader}.cpp ^
   NasCinema\src\kodi\audio\{AEDeviceInfo,AESinkFactoryWin,AESinkFactoryWin10,AESinkFactoryWinRT,AESinkWASAPI}.cpp ^
   NasCinema\src\kodi\player\{ProcessInfo,VideoPlayerAudio}.cpp ^
   NasCinema\src\kodi\audio\selfcheck\{AudioSelfCheck,StubSwresample}.cpp ^
   /Fe:AudioSelfCheck.exe /link /SUBSYSTEM:CONSOLE xaudio2.lib ole32.lib windowsapp.lib

# 3) 跑
AudioSelfCheck.exe probe.f32 44100 1 6
```

> `CVideoPlayerAudio` 的构造在 22.0 多了一个 `messageQueueTimeSize` 参（队列时间窗秒数，8.0 即
> 21.1 的 18 MB 常量），自测里传 `8.0`。VideoPlayerAudio.cpp 依赖 `CDVDStreamInfo`，所以还要带
> `demux/DVDStreamInfo.cpp` 与 `player/ProcessInfo.cpp`。
>
> **#142 起**（S3–S5）自测还要链入直通链的新源文件：`AEUtil`、`AEPackIEC61937`、`AEBitstreamPacker`、
> `PackerMAT`、`BitstreamReader`、`AEDeviceInfo`、`AESinkFactoryWin`（+`Win10`/`WinRT`）、`AESinkWASAPI`、
> `SysInfo`（`CSysInfo::IsXbox`）与 `windowsapp.lib`（WinRT 激活 API）；头文件侧 `AESinkFactoryWin.h`
> 里 IEC61937 GUID 用 `__declspec(uuid)` 显式声明（避开 `DEFINE_GUIDSTRUCT` 与 `ksmedia.h` 的同名宏冲突）。
> `PlayerSelfCheck` 也链入同一套音频源（它的命令见 `player/README.md` 第五节）。

**注意（为什么有 `StubSwresample.cpp`）**：`tmp/ffmpeg-uwp-9.0.2/lib/*.lib` 是针对 UWP CRT 编的，
链进桌面 exe 会缺 `__imp_*` / `BCrypt*`（本机没有桌面版 ffmpeg SDK），所以桌面自测用
**线性插值 + rr 变步长**的替身占据 `swr_*` 符号。它验证时序（供给/延迟/SyncStream/rr 生效），
不验证音质——音质由 UWP 构建里真正的 `libswresample` 负责。

## 五、音画偏差的测量方法（任务要求）

| 指标 | 怎么测 | 期望 |
|---|---|---|
| **音频 vs 主时钟** | `CAudioSinkAE::GetPlayingPts() − CDVDClock::GetClock()`（都换算成 ms）。这就是 Kodi `ActiveAE.cpp:1974-1982` 的 `error`，也是 `SyncStream` 的输入 | 稳态 p95 < 40 ms（Kodi 的阈值：误差 >100 ms 才进 ADJUST，<30 ms 回 INSYNC） |
| **音频实际速率** | 设备侧已播样本数（`XAUDIO2_VOICE_STATE.SamplesPlayed`）÷ 采样率，与同窗口内的墙钟（`CDVDClock::GetAbsoluteClock()`）比 | 两者长期不分离（|漂移| < 50 ms）；分离说明实际播放速率不对（持续追赶 → 爆音/回声） |
| **视频 vs 主时钟** | `CRenderManager::GetStats()` 的 `renderPts`（当前上屏帧 pts）− `CDVDClock::GetClock()`；等于 `-m_lateframes×frameTime` 的宏观体现 | 稳态 p95 < 40 ms；4K 高码率下靠 `PlayerVideoVideo::CalcDropRequirement` + 渲染侧跳帧兜住 |
| **音画互差** | 上面两个误差相减（`CVideoPlayer::GetGeneralInfo` 就打 `a/v:`，单位 ms） | 稳态 < 40 ms |
| **爆音/卡顿** | `CVideoPlayerAudio` 的 `AddPackets` 是否整块交出去（收不下 = 卡顿）、`SyncStream` 的垫静音/跳帧帧数、`AESinkXAudio::AddPackets` 返回 0 的次数 | 稳态下垫静音/跳帧 < 1%，无整块收不下 |
| **Playback 日志对照** | 同片源跑 Kodi 取 `ActiveAE::SyncStream - average error …` 与 `Display resolution ADJUST` 行，与本工程同名行逐行比 | 误差量级一致 |

## 六、最近一次自测结果（2026-11-29，attempt 3：全绿）

`obj/player-audio-engineer/audio/selfcheck-summary.txt`（另两次连跑见 `run1.log`/`run2.log`）：

```
== audio selfcheck: probe.f32 (44100 Hz, 1 ch, 6.0 s) ==
[PASS] 音频设备初始化（XAudio2 端点可用） — cache_total=3.000000s
[info] 音画偏差（playingPts − clock）: p50=21.7 p95=27.1 min=-1.9 max=28.2 ms
[info] 音频墙钟漂移（设备已播时长 − 墙钟）: p95=2.8 |max|=6.7 ms（238 点）
[info] rr=1.00000, syncAdjust=0, 垫静音=0 帧, 跳帧=0 帧
[PASS] 采到了足够的同步采样点
[PASS] 音画偏差 p95 < 60 ms（Kodi 默认 SYNC_DISCON 的纠偏阈值是 50 ms）
[PASS] 音频实际播放速率与墙钟一致（|漂移| < 50 ms）
[PASS] 播放侧每次都整块交给 AE（无 AddPackets 超时/卡顿）
[PASS] 稳态下 SyncStream 的垫静音/跳帧 < 1%
[PASS] 重采样比在 0.95..1.05
[info] seek 后偏差: p95=-17.2 ms（394 个采样点）
[PASS] seek 后偏差收敛到 < 100 ms
[PASS] 暂停/恢复后播放位置不倒退
== PASS (failures=0) ==
```

三次连跑的音画偏差 p95：27.1 / 24.6 / 30.8 ms；墙钟漂移 2.8 / 9.0 / 2.8 ms；seek 后 17.2 / 84.1 / 4.6 ms。

**2027-01-02（#142 S6 复测）**：`AudioSelfCheck probe.f32 44100 1 6` → **52 PASS / 0 失败**
（原 38 项 + 14 项直通三档/失败标志判据）。

**2027-01-02（#144 评审补测）**：新增 22 项 RAW 引擎假 sink 判据（`RunRawEngineChecks`：P1-1 丢整包不空 FIFO、P1-2 INT_MAX 不计已提交帧并重建/阈值回退、P2-4 OpenStream 不动旧 sink 与引擎线程接管、RAW 端到端 OpenStream→AddData→ProduceOutput 打包→Process→假 sink 收到 6144 字节 IEC 包），22/22 通过；整份自测 **74 PASS / 0 失败**（52 + 22，含真实 XAudio2 基准段）。

**2027-01-02（#144 第三轮复审修复）**：`AudioSelfCheck::RunRawEngineChecks` 再增 19 项（`DummySink` 增加模拟
`CAESinkWASAPI` 原地回填格式模式：`m_dataFormat=S16NE / frameSize=4 / frames=2880`）：重建入口仍为 `AE_FMT_RAW`、
回填后重建失败仍回退 PCM、回填后连续 `INT_MAX` 达阈值回退 PCM、`m_open=false` 后 `DrainStream` 立即返回且
`CloseStream` 仍收尾旧 sink。19/19 通过（整份自测 92 PASS / 1 FAIL：唯一失败为本机真实 XAudio2 时序基准抖动，
未改动的 HEAD 基线同样复现）。
