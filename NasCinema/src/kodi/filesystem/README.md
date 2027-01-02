# 文件系统缓存层（src/kodi/filesystem/，issue #99）

按需移植 Kodi 的 **FileCache 缓存三件套**（2.0.0 起基线 22.0rc2-Piers，原 21.1-Omega；不移植 VFS 整层：`CFile`/`FileFactory`/`CurlFile`/
`URL`/`URIUtils` 都不在，原因见 #99 方案评论）；磁盘缓存是 #99 方案 2 + 并发的**自研块缓存**。

**2.0.0 起基线为 Kodi 22.0rc2-Piers（#138 S4c）**：`IFileTypes.h` 的枚举改名（`enum class IOControl` /
`FileProperty` / `CacheBufferMode`，删 `READ_CHUNKED`）、`FileCache` 的源 seek 失败状态机
（`m_seekError` / `m_sourcePositionValid`，Read/Seek 在源 seek 失败后返回 -1 + `SetLastError`）、
`IoControl` 新签名已对齐；细节见 `tmp/issue138/PROGRESS.md` S4c 小节。

| Kodi 源 | 本目录 | 移植类别 | 说明 |
|---|---|---|---|
| `filesystem/CacheStrategy.{h,cpp}` | 同名 | b | `CCacheStrategy` + `CDoubleCache` 原样移植；`CSimpleFileCache`（Kodi 的单线程顺序写磁盘缓存）**不移植**，磁盘实现改为 `CBlockFileCache` |
| `filesystem/CircularCache.{h,cpp}` | 同名 | b | 内存环形缓冲（front/back）；Open/Close 去掉 `#ifdef TARGET_WINDOWS` 的 FileMapping 分支，统一 `new/delete[]`（UWP AppContainer 不用 WOW 映射） |
| `filesystem/FileCache.{h,cpp}` | 同名 | b | 后台线程填充 + 水位/限速/seek 协作；`m_source` 由 `CFile` 改为注入的 `std::unique_ptr<IFile>`，配置由 `CSettings` 改为 `FileCacheConfig`。磁盘块缓存路径（补丁 9）：`Process()` 只等停止/seek 事件，填充由块缓存自己的下载线程做 |
| `filesystem/IFile.h`、`IFileTypes.h` | 最小切片 | b | 只留缓存层用到的接口/枚举（`Open/Seek` 的 `CURL` 改成 `std::string`） |
| — | `BlockFileCache.{h,cpp}` | c（自研） | **#99 方案 2 + 并发**：单文件 + 1 MB 块位图 + N 个并发下载器 + 预读窗口（见下） |

## 磁盘块缓存 `CBlockFileCache`（#99 方案 2 + 并发）

- **单文件**：`LocalCacheFolder\player_cache\filecache-<nonce>.cache`，关流即删；文件大小恒为上限
  （环形槽位：槽号 = 媒体块号 % 槽数，槽数 = 上限 / 块大小，1 GB → 1024 槽）。
- **块位图**：每槽记 `{媒体块号, Empty/Writing/Ready, 已就绪字节数, 代数}`；写入者凭代数识别
  「槽已被重新分配」。写过的旧块可被覆盖 = 窗口滑动（对应官方的 BLOCK_LRU 淘汰）。
- **并发下载器**：每个下载器一条独立 `IFile` 源（独立 HTTP 连接），按 RANGED 顺序从读指针所在块
  向前领取缺块（对应官方 `fillMode=RANGED`）。`StartBlockFill()` 在 `CFileCache::Open` 末尾启动。
- **预读窗口**：只领取 `[读指针, 读指针 + 预读窗口)` 内的块；窗口满了下载器睡眠，读指针前移 / seek
  唤醒。不限速（官方 `sn0.J0(0) = 0`）。

### 并发参数（照官方 APK fncache；出处 `tmp/参考项目/_jadx`）

| 参数 | 值 | 官方出处 |
|---|---|---|
| 块大小 | **1 MB** | 自选值（官方 `toString` 的 `cacheFileMaxSizeBytes=1048576` 是写死串，native 落盘块为 10 MB 段；1 MB 是为 50 MB 窗口下的淘汰粒度与内存预算选的） |
| 并发下载器 | **2** | `C0857bv.d`：DEFAULT / NET_DISK profile = 2（CONSERVATIVE = 1） |
| 预读窗口 | **50 MB** | `C0857bv.f`：`prefetchSizeBytes=52428800` |
| 填充模式 | RANGED | `C0857bv`：`fillMode=Da0.RANGED`（视频非 music） |
| 预读限速 | 不限（0） | `sn0.J0(0)=0`（`0`=不限，`<0`→8 MB，其余钳 8–32 MB） |
| 磁盘容量 | **1 GB**（用户拍板） | 官方向来按可用空间/2 钳 1–4 GB（`FnCacheVideoPlayCacheManager.resolveUrl` 的 `jMin`），
我们取 1 GB 固定值（Xbox 本地盘实测约 3.8 GB 就 ERROR_DISK_FULL，无官方配额 API） |

（官方还有 `evictionMode=BLOCK_LRU`、`missStrategy=Ea0.k`、`wholeTaskFullFillDelayMs=0`、
`Aa0` 预留 100 MB 等；单文件环形槽位下前两者天然成立，后两者不适用。）

## 适配层（src/kodi/input/，自研 c 类）

- `CHttpFileAdapter`：`XFILE::IFile` → `CHttpInputStream`（`Read/Seek/GetLength/GetChunkSize/
  IoControl(IOControl::SEEK_POSSIBLE)`；`Abort()` 直通）。
- `CCachedInputStream`：`IInputStream` → `CFileCache` + `CHttpFileAdapter`；`Open()` 建缓存并启动
  填充线程/下载器，`Read/Seek` 只读缓存；`Abort()/Close()` 先打断内层读再 join（不重演 22:23 的
  CloseFile 卡死）；`CreateNested()` 透传内层（HLS 子流不缓存）。磁盘块缓存路径下用
  `HttpOptions::deferFirstFill` 给第 2..N 个下载器各建一条独立 `CHttpInputStream`（不发探测 Range）。
- 接线：`UiPlaybackBridge::createInputStream`（#99 起 HTTP 输入套缓存，`.m3u8` 跳过）；
  `IInputStream::GetCacheStatus/SetReadRate`（additive，见 `contracts/CHANGELOG.md`）供
  `CVideoPlayer::GetCachingTimes` / `OpenDemuxStream` 使用（Kodi 原样）。

## 自测

`selfcheck/run-selfcheck.cmd`：内存假源驱动 `CFileCache`——全量读、seek（缓存内/外/远处已滑出块）、
`IOControl::CACHE_STATUS/CACHE_SETRATE`、源 seek 失败 → Seek 返回 -1 且源恢复后重试成功、Abort 后 `StopThread` 不死锁；磁盘块缓存另测 2 下载器都在读源、
缓存文件大小 ≤ 上限（环形槽位）、Close 后删除。覆盖「链路能跑」，不证明「与 Kodi 一致」；
与 Kodi 的一致性靠 `tools/kodi-port-diff.js --file filesystem/*.cpp`（不含 BlockFileCache）。

## 结论性事实（换人接手先看）

- 默认配置照 Kodi 21.1 `system/settings/settings.xml`（filecache；22.0 对这三项默认值无变化）：内存 20 MB（front 3/4 + back 1/4）、
  readFactor=400（固定 4.0x；自适应是选项 0，Kodi 默认不用）、chunk 128 KB（源 `GetChunkSize()` 更大时取源的，
  所以 HTTP 输入的 256 KB 优先）。
- **#99 方案 2 + 并发（2026-12-24 拍板）**：`UiPlaybackBridge` 传 `FileCacheConfig{memorySizeMB=0,
  diskCacheDir=LocalCacheFolder\player_cache, diskCacheMaxBytes=1 GB}` → 走 `CBlockFileCache`；
  拿不到 `LocalCacheFolder` 时回落内存默认（20 MB，无并发）。依据见 #99 调研评论
  （LocalCacheFolder 持久不被清、无官方配额、Xbox 本地盘实测 ~3.8 GB 就 ERROR_DISK_FULL）。
- `CFileCache::Open` 传的 url 只用于日志（`m_sourcePath`），`CCachedInputStream` 传脱敏 URL（直连 query 有 token）。
- 缓存变不出带宽：源速 < 码率时缓冲依旧会被耗尽（见 #99 卡顿数据）。并发对夸克直连实测 ~1.3–2.4×（不是 4×）。
- 磁盘缓存是会话级：关流即删，不跨会话命中（官方 fncache 有持久 meta 复用；我们暂不做）。
