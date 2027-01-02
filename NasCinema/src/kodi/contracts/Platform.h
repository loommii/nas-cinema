// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。仅声明，无实现。
#pragma once

// 平台兼容层契约：被移植的 Kodi 文件直接 include Kodi 的原路径（如 "threads/Thread.h"、
// "utils/log.h"、"DVDMessage.h"），这些路径由 platform/ 模块用同名转发头兜住本文件的声明。
// 也就是说：本文件定签名，platform/ 定实现，移植文件一行都不用改。
//
// 对应 Kodi：
//   • CThread            threads/Thread.h:44-119, Thread.cpp
//   • CCriticalSection   threads/CriticalSection.h:16-23
//   • CEvent/CEventGroup threads/Event.h:35-160
//   • CLog               utils/log.h
//   • KODI::TIME::Sleep / XbmcThreads::EndTime  utils/TimeUtils.h
//   • CDVDMsg/CDVDMessageQueue  cores/VideoPlayer/DVDMessage.h:20-333, DVDMessageQueue.h:36-116

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "PlaybackTypes.h"

class CVideoPlayerVideo;
class CDVDClock;
class IWindowSystem;
class IRunnable;
struct VideoPicture;
struct DemuxPacket;

// ---------------------------------------------------------------- 环境注入（替代 CServiceBroker）

// 被移植代码里 CServiceBroker::GetXxx() 的落点。platform/ 提供一个进程单例，
// 由 App 在启动时填充；移植文件保持调用 CServiceBroker 的写法不变（见 platform/ServiceBroker.h）。
class IEnvironment
{
public:
  virtual ~IEnvironment() = default;

  virtual IWindowSystem& WinSystem() = 0;
  // 只要播放逻辑读的开关（设置页没有的项给常量即可）
  virtual int GetSettingInt(const char* id) = 0;
  virtual bool GetSettingBool(const char* id) = 0;
  virtual int GetCPUCount() = 0;
};

// 设置项 id（与 Kodi 同名，见 settings/Settings.h）
#define KODI_SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE "videoplayer.adjustrefreshrate"
#define KODI_SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK "videoplayer.usedisplayasclock"
#define KODI_SETTING_VIDEOPLAYER_ERRORINASPECT "videoplayer.errorinaspect"
#define KODI_SETTING_VIDEOPLAYER_STRETCH43 "videoplayer.stretch43"
#define KODI_SETTING_VIDEOPLAYER_RENDERMETHOD "videoplayer.rendermethod"
#define KODI_SETTING_VIDEOSCREEN_WHITELIST "videoscreen.whitelist"
#define KODI_SETTING_VIDEOSCREEN_10BITSURFACES "videoscreen.10bitsurfaces"

// ---------------------------------------------------------------- 线程与同步原语

class CCriticalSection;
class CEvent;

// 对应 threads/CriticalSection.h
// 语义：递归锁（CountingLockable<std::recursive_mutex>），带锁顺序约束。
// 锁是每帧上百次进出的原语，成员必须内联在对象里（不能走 StateStore 的外部表），
// 见 contracts/CHANGELOG.md。
class CCriticalSection
{
public:
  CCriticalSection() = default;
  ~CCriticalSection() = default;

  CCriticalSection(const CCriticalSection&) = delete;
  CCriticalSection& operator=(const CCriticalSection&) = delete;

  void lock();
  void unlock();
  bool try_lock();

private:
  std::recursive_mutex m_mutex;
};

// 对应 threads/CriticalSection.h 的 CSingleLock / CSingleExit
class CSingleLock
{
public:
  explicit CSingleLock(CCriticalSection& cs);
  ~CSingleLock();
  CSingleLock(const CSingleLock&) = delete;
  CSingleLock& operator=(const CSingleLock&) = delete;

private:
  CCriticalSection& m_cs;
};

class CSingleExit
{
public:
  explicit CSingleExit(CCriticalSection& cs);
  ~CSingleExit();
  CSingleExit(const CSingleExit&) = delete;
  CSingleExit& operator=(const CSingleExit&) = delete;

private:
  CCriticalSection& m_cs;
};

// 对应 threads/Event.h:35-160。
// 状态在 Impl 里（pimpl）：对象自己持有 mutex/cv/signaled，不做全局表；不可拷贝/移动
// ——Kodi 的 CEvent 同样不可拷贝，且按值拷贝会得到一个「没有状态」的事件（t14 改造）。
class CEvent
{
public:
  CEvent();
  ~CEvent();

  CEvent(const CEvent&) = delete;
  CEvent& operator=(const CEvent&) = delete;
  CEvent(CEvent&&) = delete;
  CEvent& operator=(CEvent&&) = delete;

  void Set();
  void Reset();
  bool Wait(); // 永远等
  template<typename Rep, typename Period>
  bool Wait(std::chrono::duration<Rep, Period> duration);

private:
  friend class CEventGroup; // 事件组要读同伴的 signaled（Kodi 用 friend class XbmcThreads::CEventGroup）
  bool WaitImpl(std::chrono::milliseconds timeout); // timeout < 0 = 无限
  bool IsSignaled() const;

  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

class CEventGroup
{
public:
  CEventGroup(std::initializer_list<CEvent*> events);
  ~CEventGroup();

  CEventGroup(const CEventGroup&) = delete;
  CEventGroup& operator=(const CEventGroup&) = delete;
  CEventGroup(CEventGroup&&) = delete;
  CEventGroup& operator=(CEventGroup&&) = delete;

  CEvent* wait();
  template<typename Rep, typename Period>
  CEvent* wait(std::chrono::duration<Rep, Period> duration);
  void Set(CEvent* child);

private:
  CEvent* WaitImpl(std::chrono::milliseconds timeout); // timeout < 0 = 无限

  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

// 对应 threads/Thread.h:44-119。
// 移植代码继承它并实现 Process()/OnStartup()/OnExit()；Sleep 的语义要保留：
// >10ms 且在当前线程上等待时，StopThread() 能打断它（Thread.h:54-61）。
// Kodi 22.0 Thread.h:62-65：线程调度任务提示（Windows 实现为默认 no-op，返回 true）
enum class ThreadTask
{
  AUDIO,
};

class CThread
{
protected:
  explicit CThread(const char* ThreadName);

public:
  // 对应 Thread.h:50-51（IRunnable 形态当前不用，接口保留以防后续移植 Kodi 代码）
  CThread(IRunnable* pRunnable, const char* ThreadName);
  virtual ~CThread();

  CThread(const CThread&) = delete;
  CThread& operator=(const CThread&) = delete;
  CThread(CThread&&) = delete;
  CThread& operator=(CThread&&) = delete;

  void Create(bool bAutoDelete = false);
  template<typename Rep, typename Period>
  void Sleep(std::chrono::duration<Rep, Period> duration);
  virtual void StopThread(bool bWait = true);
  bool IsRunning() const;
  bool IsCurrentThread() const;
  bool Join(std::chrono::milliseconds duration);
  static std::thread::id GetCurrentThreadId();
  bool SetTask(const ThreadTask& task); // 22.0 新增（audio 线程调度提示）
  bool RevertTask();                    // 22.0 新增

protected:
  virtual void OnStartup() {}
  virtual void OnExit() {}
  virtual void Process();

  std::atomic<bool> m_bStop;

  enum WaitResponse
  {
    WAIT_INTERRUPTED = -1,
    WAIT_SIGNALED = 0,
    WAIT_TIMEDOUT = 1
  };
  // 可打断等待（Thread.h:100-109）：在 event 与停止事件上二选一唤醒
  WaitResponse AbortableWait(CEvent& event,
                             std::chrono::milliseconds duration = std::chrono::milliseconds(-1));

private:
  bool SleepImpl(std::chrono::milliseconds duration);

  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

// ---------------------------------------------------------------- 时间工具

namespace KODI
{
namespace TIME
{
template<typename Rep, typename Period>
void Sleep(std::chrono::duration<Rep, Period> duration);
}
} // namespace KODI

namespace XbmcThreads
{
// 对应 threads/SystemClock.h:33-91 的 EndTime（老名字 CEndTime 是其前身）。
// RenderManager（RenderManager.cpp:115、:267）与 DVDMessageQueue 都依赖它。
// EndTime 是热路径（每帧等待都建一个），所以到期时间必须是成员而不是外部表，
// 否则按对象地址索引的表会无限增长（t3 实现时发现，见 contracts/CHANGELOG.md）。
template<typename TimeType = std::chrono::steady_clock>
class EndTime
{
public:
  // 与 Kodi 相同（SystemClock.h:40-42）：默认构造 = 等待 0，构造出来就已经到期。
  EndTime() = default;
  explicit EndTime(std::chrono::milliseconds duration);
  ~EndTime() = default;

  bool IsTimePast() const;
  std::chrono::milliseconds GetTimeLeft() const;
  void Set(std::chrono::milliseconds duration); // 以当前时刻重新计时（Kodi SystemClock.h:47-60）
  void SetExpired();

private:
  std::chrono::steady_clock::time_point m_expiry{};
};
} // namespace XbmcThreads

// ---------------------------------------------------------------- 日志

#define LOGNONE (-1)
#define LOGDEBUG 0
#define LOGINFO 1
#define LOGWARNING 2
#define LOGERROR 3
#define LOGFATAL 4
#define LOGSILENT 5

// 对应 utils/log.h。CLog::LogF 是 {} 占位符（Kodi 用 fmt），
// 实现放 platform 的 "utils/log.h" 转发头（vendor fmt 后一行转发）；本契约只锁签名。
class CLog
{
public:
  // printf 风格（`%d/%s/%.3f`…）。无参数的调用走这里。
  static void Log(int logLevel, const char* format, ...);

  // Kodi 21.1 的 CLog::Log 本身就是 fmt（`{}`）模板（utils/log.h:89-96）。
  // 带参数的调用选这个重载（ellipsis 的转换更差）；两种风格由平台层按格式串自动判定，
  // 所以各模块不需要改日志调用（t25）。
  template<typename... Args>
  static void Log(int logLevel, const char* format, Args&&... args);

  template<typename... Args>
  static void LogF(int logLevel, const char* format, Args&&... args);

  static bool IsLogLevelLogged(int logLevel);
};

// ---------------------------------------------------------------- 消息与队列

// 对应 DVDMessage.h:24-69。
// 数值必须与 Kodi 相同（contracts/README 规则 5）：消息号会进日志，也要能和 Kodi 的日志对照。
// 未移植的成员以注释保留其数值，避免以后新增时整体偏移。
class CDVDMsg
{
public:
  enum Message
  {
    NONE = 1000,

    // 全局消息（DVDMessage.h:29-36）
    GENERAL_RESYNC = 1001,
    GENERAL_FLUSH = 1002,  // flush all buffers
    GENERAL_RESET = 1003,  // reset codecs for new data
    GENERAL_PAUSE = 1004,
    GENERAL_STREAMCHANGE = 1005,
    GENERAL_SYNCHRONIZE = 1006,
    // 1007 GENERAL_GUI_ACTION（不移植：没有 GUI 消息队列）
    GENERAL_EOF = 1008,  // eof of stream

    // 播放控制消息（DVDMessage.h:39-56）
    PLAYER_SET_AUDIOSTREAM = 1009,  // 音轨切换
    // 1010 PLAYER_SET_VIDEOSTREAM（不移植：多视频流不做）
    // 1011 PLAYER_SET_SUBTITLESTREAM（字幕轨切换）
    PLAYER_SET_SUBTITLESTREAM = 1011,
    // 1012 PLAYER_SET_SUBTITLESTREAM_VISIBLE（字幕显隐）
    PLAYER_SET_SUBTITLESTREAM_VISIBLE = 1012,
    // 1013 PLAYER_SET_STATE（不移植：断点续播不做）
    // 1014 PLAYER_SET_PROGRAM（不移植：多节目流不做）
    // 1015 PLAYER_SET_UPDATE_STREAM_DETAILS（不移植：媒体库回写不做）
    PLAYER_SEEK = 1016,
    // 1017 PLAYER_SEEK_CHAPTER（不移植：章节不做）
    PLAYER_SETSPEED = 1018,     // set the playback speed
    PLAYER_REQUEST_STATE = 1019,
    // 1020 PLAYER_OPENFILE（不移植：播放中换片直接拒绝）
    PLAYER_STARTED = 1021,      // 子播放器出首帧后发出
    PLAYER_AVCHANGE = 1022,     // 音视频参数变化
    PLAYER_ABORT = 1023,
    PLAYER_REPORT_STATE = 1024, // 流线程回答 PLAYER_REQUEST_STATE
    // 1025 PLAYER_FRAME_ADVANCE（不移植：逐帧属 UI 阶段）
    PLAYER_DISPLAY_RESET = 1026, // 显示重置

    // 解封装消息（DVDMessage.h:59-60）
    DEMUXER_PACKET = 1027,
    DEMUXER_RESET = 1028,

    // 视频消息（DVDMessage.h:63-64）
    VIDEO_SET_ASPECT = 1029,
    VIDEO_DRAIN = 1030,  // 等解码器吐出最后一帧

    // 字幕消息（DVDMessage.h:67-68）
    // 1031 SUBTITLE_CLUTCHANGE（不移植：DVD 导航 SPU 不做）
    // 1032 SUBTITLE_ADDFILE（不移植：外挂字幕走 LoadSubtitleFile，不用这个消息）
  };

  explicit CDVDMsg(Message msg) { m_message = msg; }
  virtual ~CDVDMsg() = default;

  bool IsType(Message msg) { return m_message == msg; }
  Message GetMessageType() { return m_message; }

private:
  Message m_message;
};

// DVDMessage.h:102-105
#define SYNCSOURCE_AUDIO 0x01
#define SYNCSOURCE_VIDEO 0x02
#define SYNCSOURCE_PLAYER 0x04
#define SYNCSOURCE_ANY 0x08

class CDVDMsgGeneralSynchronize : public CDVDMsg
{
public:
  CDVDMsgGeneralSynchronize(std::chrono::milliseconds timeout, unsigned int sources);
  ~CDVDMsgGeneralSynchronize() override;

  CDVDMsgGeneralSynchronize(const CDVDMsgGeneralSynchronize&) = delete;
  CDVDMsgGeneralSynchronize& operator=(const CDVDMsgGeneralSynchronize&) = delete;

  bool Wait(std::chrono::milliseconds ms, unsigned int source);
  void Wait(std::atomic<bool>& abort, unsigned int source);

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

template<typename T>
class CDVDMsgType : public CDVDMsg
{
public:
  CDVDMsgType(Message type, const T& value) : CDVDMsg(type), m_value(value) {}
  operator T() { return m_value; }
  T m_value;
};

typedef CDVDMsgType<bool> CDVDMsgBool;
typedef CDVDMsgType<int> CDVDMsgInt;
typedef CDVDMsgType<double> CDVDMsgDouble;

class CDVDMsgDemuxerPacket : public CDVDMsg
{
public:
  CDVDMsgDemuxerPacket(DemuxPacket* packet, bool drop = false);
  ~CDVDMsgDemuxerPacket() override;
  DemuxPacket* GetPacket() { return m_packet; }
  unsigned int GetPacketSize();
  bool GetPacketDrop() { return m_drop; }
  DemuxPacket* m_packet;
  bool m_drop;
};

class CDVDMsgPlayerSeek : public CDVDMsg
{
public:
  struct CMode
  {
    int64_t time{0};
    bool backward{false};
    bool accurate{true};
    bool sync{true};
    // Kodi DVDMessage.h:203 的 trickplay：换轨/换节目前的「静默 seek」。
    // true 时 seek 处理器不碰缓存状态（不弹 buffering 转圈）、不发 SeekFinished。
    bool trickplay{false};
  };
  explicit CDVDMsgPlayerSeek(const CMode& mode);
  ~CDVDMsgPlayerSeek() override;
  CMode GetMode() const { return m_mode; }

private:
  CMode m_mode;
};

// 起播消息的载荷（VideoPlayerAudio.cpp:567-572 / VideoPlayerVideo.cpp:767-772 用到）
struct SStartMsg
{
  int player{0};       // VideoPlayer_AUDIO / VideoPlayer_VIDEO
  double cachetime{0};
  double cachetotal{0};
  double timestamp{0};
  // 22.0（IVideoPlayer.h:65-66）：视频 worker 仍在起步、稍后会再报一次带时间戳的启动消息
  bool timestampPending{false};
};

// 对应 DVDMessageQueue.h:36-116。所有缓冲上限都是这个类的成员（字节数，不是帧数）。
enum MsgQueueReturnCode
{
  MSGQ_OK = 1,
  MSGQ_TIMEOUT = 0,
  MSGQ_ABORT = -1,
  MSGQ_NOT_INITIALIZED = -2,
  MSGQ_INVALID_MSG = -3,
  MSGQ_OUT_OF_MEMORY = -4
};

#define MSGQ_IS_ERROR(c) (c < 0)

class CDVDMessageQueue
{
public:
  explicit CDVDMessageQueue(const std::string& owner);
  virtual ~CDVDMessageQueue();

  CDVDMessageQueue(const CDVDMessageQueue&) = delete;
  CDVDMessageQueue& operator=(const CDVDMessageQueue&) = delete;
  CDVDMessageQueue(CDVDMessageQueue&&) = delete;
  CDVDMessageQueue& operator=(CDVDMessageQueue&&) = delete;

  void Init();
  void Flush(CDVDMsg::Message message = CDVDMsg::DEMUXER_PACKET);
  void Abort();
  void End();

  MsgQueueReturnCode Put(const std::shared_ptr<CDVDMsg>& pMsg, int priority = 0);
  MsgQueueReturnCode PutBack(const std::shared_ptr<CDVDMsg>& pMsg, int priority = 0);

  MsgQueueReturnCode Get(std::shared_ptr<CDVDMsg>& pMsg, std::chrono::milliseconds timeout);
  MsgQueueReturnCode Get(std::shared_ptr<CDVDMsg>& pMsg,
                         std::chrono::milliseconds timeout,
                         int& priority);

  int GetDataSize() const;
  unsigned GetPacketCount(CDVDMsg::Message type);
  bool ReceivedAbortRequest();
  void WaitUntilEmpty();

  bool IsFull() const;   // GetLevel() == 100
  // 22.0：可强制按数据量算水位（dataLevel=true 时无视 IsDataBased）
  int GetLevel(bool dataLevel = false) const;

  void SetMaxDataSize(int iMaxDataSize); // 视频 128MB / 音频 18MB（各约 8 秒码率）
  int GetMaxDataSize() const;
  void SetMaxTimeSize(double sec); // 22.0 起不再 clamp（原 1/max(1,sec)）
  double GetMaxTimeSize() const;
  double GetTimeSize() const; // 22.0：返回秒（double），原 int 截断已修正
  bool IsInited() const;
  bool IsDataBased() const;

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};
