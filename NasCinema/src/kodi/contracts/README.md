# 播放层共享契约（只有声明，没有实现）

三位工程师并行开工时，**唯一的交界处就是这里**。实际分工（t3 起生效）：

- **decode-engineer**：`demux/` + `input/` + `codec/` + `buffer/`
- **render-engineer**：`render/`（含 `render/dx/`、`DeviceResources`、窗口系统）
- **player-audio-engineer**：`player/` + `clock/` + `audio/`

平台层（`platform/`）已由 t3 落地，三人共用，不再各自实现。
规则很短，违反任何一条都会在合并时爆炸。

## 一、这是「唯一一份定义」

契约里出现的类/结构体，**头文件只有这一份**：

| 类型 | 唯一声明 | 实现（.cpp）归谁 |
|---|---|---|
| `CVideoBuffer`、`IVideoBufferPool`、`CVideoBufferPoolTyped<T>`、`CVideoBufferManager` | `VideoBuffer.h` | buffer 模块（`src/kodi/buffer/VideoBuffer.cpp`） |
| `VideoPicture`、`DVP_FLAG_*` | `VideoPicture.h` | buffer/codec 模块共用（`src/kodi/buffer/VideoPicture.cpp`） |
| `DemuxPacket`、`CDemuxStream*`、`CDVDStreamInfo` | `DemuxPacket.h` | demux 模块（`src/kodi/demux/`） |
| `IClock`、`IVideoReferenceClock` | `Clock.h` | clock 模块（`src/kodi/clock/`） |
| `IVideoCodec`、`IHardwareDecoder`、`IAudioCodec` | `VideoCodec.h` | codec 模块（`src/kodi/codec/`） |
| `IRenderer`、`IRenderManager`、`IWindowSystem`、`IGraphicContext`、`IRenderBuffer` | `VideoRenderer.h` | render 模块（`src/kodi/render/`） |
| `IAudioSink`、`IAudioEngine`、`IAudioDeviceSink`、`DVDAudioFrame`、`AEAudioFormat` | `Audio.h` | audio 模块（`src/kodi/audio/`） |
| `CThread`、`CEvent`、`CCriticalSection`、`CLog`、`CDVDMsg*`、`CDVDMessageQueue` | `Platform.h` | platform 模块（`src/kodi/platform/`） |
| 时间常量、`CRect/CPoint`、枚举、`CRenderInfo`、`CVideoSettings`、`RESOLUTION_INFO`、`HDR_STATUS` | `PlaybackTypes.h` | platform 模块；其中 **`CRect::Intersect/Union/GetQuad` 的实现已由 render 写入 `src/kodi/render/Geometry.cpp`**（t6），别再写第二份 |

**禁止**在模块目录里再放一份同名头（`CVideoBuffer`、`VideoPicture`、`DemuxPacket` 尤其常见）。
从 Kodi 复制文件时，凡是这些类型的原始头（`Buffers/VideoBuffer.h`、`Interface/DemuxPacket.h`、
`DVDCodecs/Video/DVDVideoCodec.h` 的 `VideoPicture` 段）**只取其中不属于契约的部分**（例如 `CDVDCodecOptions`）。

## 二、接口签名与 Kodi 对齐

- 每个接口成员在注释里标了对应的 Kodi 文件:行。移植 `.cpp` 时**不改调用方的名字与参数**。
- 偏离 Kodi 的地方必须写一行注释「偏离：……」+ 原因。目前已存在的偏离只有三处：
  1. `DemuxPacket` 不继承 addon ABI 的 `DEMUX_PACKET`（不移植插件体系），字段名不变。
  2. `CDemuxStream::extraData` / `CDVDStreamInfo::extradata` 用 `shared_ptr<uint8_t[]>` 代替 Kodi 的 `FFmpegExtraData`（少一层 AVBufferRef 包装）。
  3. `CVideoSettings`、`CDVDStreamInfo` 只保留用到的字段。
- 契约里的枚举是**子集**（只列 Windows/DXVA 路径用到的值）；追加值时必须与 Kodi 的枚举值**数值相同**，
  因为 `EINTERLACEMETHOD`、`RenderMethod`、`HDR_TYPE` 的数值会进日志、也会被比较。

## 三、三个必须遵守的运行时约定

1. **`VideoPicture::videoBuffer` 的所有权**：`GetPicture` 返回后归 video 线程；
   经 `IRenderManager::AddVideoPicture` → `IRenderBuffer::AppendPicture`（`Acquire`）→
   `ReleaseBuffer` 归还。任何一方长期持有会让解码 surface 池耗尽（表现：解码停住、画面卡死）。
2. **`IInputStream::Read/Seek` 的签名责任**：fnOS 每个 HTTP 请求都要一份 `Authx`
   （nonce+timestamp+sign）。签名只能做在 read/seek 里，不能一次性塞进 header。
   这一层是 demux 与「网络层」的唯一边界。
3. **时钟只有一份**：`IClock` 由 player 模块持有并注入给视频/音频/渲染三方；
   不允许各模块自己攒「墙钟 + pts 锚点」（`NasCinema/src/FFmpegPlayer.h` 旧实现就是反例）。

## 四、变更流程

- 契约是对外承诺：改签名 = 通知另外两位 + 记录到 `CHANGELOG.md`（append-only）。
- 只加字段/加成员（不影响既有调用）算兼容变更，仍需记一行。
- 编译验证：契约必须能单独通过 `cl /Zs`（每个契约头都不依赖 winrt/D3D，可单 TU 编过）。

## 五、许可证

移植自 Kodi 的声明保留其 SPDX 文件头（`GPL-2.0-or-later`）；2.0.0 起基线为 Kodi 22.0rc2-Piers（原 21.1-Omega，#138）。
