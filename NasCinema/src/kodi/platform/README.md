# Kodi 平台兼容层（src/kodi/platform/）

被移植的 Kodi 播放层代码直接依赖的「平台层子集」。目标不是复刻 Kodi 的 platform，
而是让 `CThread` / `CEvent` / `CDVDMessageQueue` / `CLog` 这些名字在 UWP 上可用，
从而移植文件**一行都不用改**。

## 一、映射表（Kodi → 本目录）

| Kodi 源 | 本目录 | 类 | 说明 |
|---|---|---|---|
| `xbmc/threads/CriticalSection.h:16-23` | `CriticalSection.h` | b | 递归锁 + `CSingleLock`/`CSingleExit`；实现用 `std::recursive_mutex` |
| `xbmc/threads/Condition.h` | `Condition.h` | b | `XbmcThreads::ConditionVariable`，用 `condition_variable_any`（要配递归锁） |
| `xbmc/threads/Event.h:35-239` | `Event.h` / `Event.cpp` | b | `CEvent`（默认自动复位）、`XbmcThreads::CEventGroup`；`CEventAutoReset` 是旧名别名 |
| `xbmc/threads/Thread.h:44-119` | `Thread.h` / `Thread.cpp` | b | 用 `std::thread` 取代 `CThreadLifetime`；`Sleep>10ms` 可被 `StopThread` 打断 |
| `xbmc/utils/TimeUtils.h` | `TimeUtils.h` | b | `KODI::TIME::Sleep` + `XbmcThreads::EndTime`（固定 steady_clock） |
| `xbmc/utils/RefCounted.h`（21.1 已无此类） | `RefCounted.h` | a | 实为 `cores/VideoPlayer/DVDResource.h:14-37` 的 `IDVDResourceCounted<T>`；`CRefCounted` 是别名 |
| `xbmc/utils/log.h` | `KodiLog.h` / `KodiLog.cpp` | c | `CLog::Log`（printf）+ `CLog::LogF`（`{}`，只实现用到的说明符）；输出走已有 `FnTv::LogW`。**文件名不是 `Log.h`**：本工程已有 `src/Log.cpp`，MSVC 按基名命名 obj，两份 `Log.cpp` 会互相覆盖（实测链接期 `FnTv::LogW` 找不到定义） |
| `xbmc/utils/StringUtils.h` | `StringUtils.h` / `.cpp` | b | `Format`（`{}`）/`FormatV`（printf）/`ToLower`/`StartsWith`/`EqualsNoCase` |
| `xbmc/utils/MathUtils.h` | `MathUtils.h` | b | `round_int`/`FloatEquals`/`abs` |
| `xbmc/ServiceBroker.*`、`settings/Settings*.h` | `ServiceBroker.h` / `.cpp` | c | 只替身五个服务：窗口系统、设置、日志、CPU、渲染系统 |
| `cores/VideoPlayer/DVDMessage.h:20-333` | `DVDMessage.h` / `.cpp` | b | `CDVDMsgType<T>` 在契约里；三个非模板消息在这里实现 |
| `cores/VideoPlayer/DVDMessageQueue.h:36-116` | `DVDMessageQueue.h` / `.cpp` | b | 上限按字节数；Put 入队首、Get 取队尾；`Abort()` 能打断等待 |
| `DVDDemuxers/DVDDemuxUtils.cpp:19-87` | `DemuxPacketUtils.cpp` | b | **只有** `AllocateDemuxPacket`/`FreeDemuxPacket`（带 `AV_INPUT_BUFFER_PADDING_SIZE`）；其余工具归 demux 模块 |

内部辅助（不对外）：`Format.h`、`selfcheck/PlatformSelfCheck.cpp`。

## 一之一、日志的两种格式（t25）

移植过来的模块按 Kodi 原文写 `CLog::Log(LOGDEBUG, "… {}", v)`（Kodi 21.1/22.0 的 `CLog::Log` 本身就是
fmt 模板，`utils/log.h:89-96`），我们自己的旧代码写 `%d/%s/%.3f`。平台层两种都支持，**判定在运行时**：

| 格式串形态 | 走哪条 | 说明 |
|---|---|---|
| 含 `{}` 或 `{:…}` | `FormatInto`（fmt 语义子集） | `{}` `{:d}` `{:x}` `{:X}` `{:f}` `{:.3f}` `{: 6.3f}` `{:08X}`；不支持 `{0}` 位置参数、千分位、`{:b}` |
| 无花括号但含 `%` 转换 | `detail::PrintfInto`（printf 子集） | `%d/%i/%u/%o/%x/%X/%c/%s/%f/%e/%g/%p/%%`，flags `-+ 0#`、width、`.precision`、长度修饰忽略并统一按最宽类型传 |
| 都没有 | 原样输出 | 无参数调用直接走 printf 版的 `vsnprintf`（更便宜，不解析格式） |

- 参数多于占位：多余丢弃；占位多于参数：剩下的占位原样留 `{}`（不崩、不断行）。
- 单条正文上限 `KodiCompat::kMaxLogMessage = 2048`，超出截断（与 printf 版缓冲同宽）。
- 行首固定 `[kodi/<LEVEL>] `，正文与 Kodi 原文同形（Kodi 的 `LogF` 宏还会加 `__FUNCTION__: `，我们不加）。
- 级别过滤（`CLog::IsLogLevelLogged`）在格式化**之前**，被过滤的日志零成本（t23 的门控依赖这点）。

自检（改完 Format.h 必做，**不用起应用**）：用 `cl /c` 编一个只含日志调用的 TU，两种风格各写几行即可暴露
编译错误；运行期行为靠主机日志核对（见 t25 交付说明）。

## 一之二、obj 撞名（会直接导致链接失败）

MSVC 的中间文件按**基名**命名。本工程已有 `src/Log.cpp`，所以平台层的日志文件叫 `KodiLog.*`。
同类风险：t6 把 `DeviceResources.cpp` 移进 `src/kodi/render/dx/` 时，必须**同时删除**旧的
`src/DeviceResources.cpp`，否则两个 `DeviceResources.obj` 互相覆盖（症状是链接期出现
「某个函数在 X.obj 中定义 / 找不到定义」）。以后加文件前先 `ls src/*.cpp` 对一眼基名。

## 二、状态放在对象里的 Impl（pimpl）

`CEvent` / `CEventGroup` / `CThread` / `CDVDMessageQueue` / `CDVDMsgGeneralSynchronize` 的状态都在各自的
`struct Impl` 里（Impl 定义在对应 `.cpp`，契约只有前置声明 + `std::unique_ptr<Impl>`）。
这几个类**一律 `= delete` 拷贝与移动**：按值复制一个事件/线程/队列只会得到一个「没有状态」的对象，
而这类 bug 在播放线程里极难定位（Kodi 的对应类同样不可拷贝）。

历史：t3 一开始用「按对象地址索引的全局状态表」（`KodiCompat::CStateStore`）绕开「契约无数据成员」，
t14 按 captain 审核意见改成 pimpl，`StateStore.h` 已删除。`EndTime` 在 t3 就已经是成员方案
（每帧都建，外部表会无限增长），见 `contracts/CHANGELOG.md`。

## 三、include 方式（重要）

`$(ProjectDir)src` 已在工程 include 路径里，所以**现在就能用的写法**是：

```cpp
#include "kodi/platform/Thread.h"      // 本层
#include "kodi/contracts/Platform.h"   // 契约
```

如果希望移植文件保持 Kodi 原样写法（`#include "threads/Thread.h"`、`"utils/log.h"`），
需要再往 `NasCinema.vcxproj` 的 `AdditionalIncludeDirectories` 加一项 `$(ProjectDir)src\kodi\platform`
（一行）。t3 的范围只允许改 vcxproj 的通配项，所以这一行留给落地模块那次改动。

## 四、本层没做（按需再补，别提前写）

- `CThread::GetCurrentThread()`、`SetPriority`：契约未声明；内部有 `KodiCompat::CurrentCompatThread()`。
- `CDVDMessageQueue` 的时间窗 setter（`SetMaxTimeSize`/`GetTimeSize`）：契约未声明。
- `ServiceBroker` 的其余服务（AppMessenger、GUI、Player、DataCacheCore）：播放层目前不用。
- `CAdvancedSettings` 只有 `m_iSkipLoopFilter`、`m_videoAdjustRefreshOverrides`、`GetLatencyTweak`。

## 五、验证

- 编译：随 `NasCinema.vcxproj` 的 `Release|x64` 一起编（`src\kodi\**\*.cpp` 通配收入）。
- 行为：`selfcheck/PlatformSelfCheck.cpp` 里 `KodiCompat::PlatformSelfCheck()` 覆盖
  临界区递归、事件 Set/Wait/超时/自动复位、事件组、线程启停、队列 Put/Get/超时/Abort、
  DemuxPacket 分配释放、引用计数、日志格式化、EndTime、数学工具。
  **不在 App 启动路径上调用**；桌面用同一批源码跑。
