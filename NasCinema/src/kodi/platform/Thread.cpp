// SPDX-License-Identifier: GPL-2.0-or-later
// 对应 Kodi xbmc/threads/Thread.h:44-119 + Thread.cpp，归类 b（复制 + 最小补丁）。
//
// 补丁：用 std::thread 取代 Kodi 的 CThreadLifetime/平台线程实现；停止与可打断睡眠用 CEvent。
// 状态收在 CThread::Impl 里（对象不可拷贝/移动，线程句柄不会被复制成两份）。
// 语义对齐点：
//   · Create() 起来的线程按 OnStartup → Process → OnExit 顺序执行
//   · StopThread(true) 等线程真正退出；bAutoDelete 时线程自己 delete（Kodi 默认 false）
//   · Sleep(>10ms) 在自身线程上可被 StopThread 打断（Thread.h:54-61）

#include "kodi/platform/Thread.h"

#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace
{
thread_local CThread* t_current = nullptr;
} // namespace

struct CThread::Impl
{
  std::thread thread;
  std::mutex mutex; // 保护 running
  std::condition_variable cv;
  bool running{false};
  bool autoDelete{false};
  CEvent stopEvent; // 对应 Kodi CThread::m_StopEvent
};

namespace KodiCompat
{
CThread* CurrentCompatThread()
{
  return t_current;
}
} // namespace KodiCompat

CThread::CThread(const char* /*ThreadName*/) : m_bStop(false), m_impl(std::make_unique<Impl>()) {}

CThread::CThread(IRunnable* /*pRunnable*/, const char* /*ThreadName*/)
  : m_bStop(false), m_impl(std::make_unique<Impl>())
{
  // 播放层只用「子类 + Process()」这一种形态；IRunnable 形态留着接口不实现（Kodi 播放层也没有
  // 使用者）。真要用了在这里补 Action()。
}

CThread::~CThread()
{
  StopThread(true);

  // autoDelete 场景：析构发生在工作线程自己身上，此时不能 join 自己
  if (m_impl->thread.joinable())
    m_impl->thread.detach();
}

void CThread::Create(bool bAutoDelete)
{
  m_bStop = false;

  {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->running)
      return;
    m_impl->running = true;
    m_impl->autoDelete = bAutoDelete;
  }

  m_impl->stopEvent.Reset();

  // 上一次 Process/OnExit 已结束但没人 join 的线程句柄仍 joinable：直接赋新值会触发
  // std::terminate（issue #95：打开失败后重试崩在 ucrtbase abort 0xc0000409）。
  // 先 join 把它收掉，再起新线程。
  if (m_impl->thread.joinable())
    m_impl->thread.join();

  CThread* self = this;
  m_impl->thread = std::thread([self] {
    t_current = self;
    self->OnStartup();
    self->Process();
    self->OnExit();

    bool autoDeleteNow = false;
    {
      std::lock_guard<std::mutex> lock(self->m_impl->mutex);
      self->m_impl->running = false;
      autoDeleteNow = self->m_impl->autoDelete;
    }
    self->m_impl->cv.notify_all();
    t_current = nullptr;

    if (autoDeleteNow)
    {
      self->m_impl->thread.detach(); // 自己删自己之前必须先脱离句柄
      delete self;                   // Kodi 的 bAutoDelete 语义
    }
  });
}

void CThread::StopThread(bool bWait)
{
  m_bStop = true;
  m_impl->stopEvent.Set(); // 先唤醒可打断睡眠与 AbortableWait

  if (IsCurrentThread())
    return; // 不能 join 自己

  if (bWait && m_impl->thread.joinable())
    m_impl->thread.join();
}

bool CThread::IsRunning() const
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  return m_impl->running;
}

bool CThread::IsCurrentThread() const
{
  return t_current == this;
}

bool CThread::Join(std::chrono::milliseconds duration)
{
  std::unique_lock<std::mutex> lock(m_impl->mutex);

  if (!m_impl->running)
    return true;

  if (duration.count() < 0)
  {
    m_impl->cv.wait(lock, [this] { return !m_impl->running; });
    return true;
  }
  return m_impl->cv.wait_for(lock, duration, [this] { return !m_impl->running; });
}

std::thread::id CThread::GetCurrentThreadId()
{
  return std::this_thread::get_id();
}

void CThread::Process()
{
  // 默认实现为空：子类覆盖
}

bool CThread::SleepImpl(std::chrono::milliseconds duration)
{
  if (duration > std::chrono::milliseconds(10) && IsCurrentThread())
    return m_impl->stopEvent.Wait(duration); // 可被 StopThread 打断

  std::this_thread::sleep_for(duration);
  return false;
}

CThread::WaitResponse CThread::AbortableWait(CEvent& event, std::chrono::milliseconds duration)
{
  CEventGroup group{&event, &m_impl->stopEvent};
  CEvent* result = duration.count() < 0 ? group.wait() : group.wait(duration);

  if (result == &event)
    return WAIT_SIGNALED;
  if (result == nullptr)
    return WAIT_TIMEDOUT;
  return WAIT_INTERRUPTED;
}
