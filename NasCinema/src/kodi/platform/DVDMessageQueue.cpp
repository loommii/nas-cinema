// SPDX-License-Identifier: GPL-2.0-or-later
// 对应 Kodi xbmc/cores/VideoPlayer/DVDMessageQueue.cpp，归类 b（复制 + 最小补丁）。
//
// 补丁：状态收进 CDVDMessageQueue::Impl（对象不可拷贝/移动，队列不会被复制成两份），锁用 std::mutex。
// 语义逐条对齐 DVDMessageQueue.cpp:20-351：Put 入 front、Get 取 back、优先队列按 priority 插入、
// 水位按字节数（IsDataBased 时）或时间窗（默认 4 秒）。

#include "kodi/platform/DVDMessageQueue.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/platform/TimeUtils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <list>
#include <memory>
#include <mutex>
#include <string>

using namespace std::chrono_literals;

// ---------------------------------------------------------------- Impl

struct CDVDMessageQueue::Impl
{
  struct Item
  {
    std::shared_ptr<CDVDMsg> message;
    int priority{0};
  };

  mutable std::mutex mutex; // 对应 Kodi 的 m_section
  std::list<Item> messages;
  std::list<Item> prioMessages;
  CEvent event; // 对应 m_hEvent。Kodi 建的是手动复位；本项目 CEvent 是自动复位，
                // Reset→Wait / Set 的用法在两种语义下都成立。

  std::string owner;
  bool initialized{false};
  bool abortRequest{false};
  bool drain{false};

  int dataSize{0};
  int maxDataSize{0};
  double timeBack{DVD_NOPTS_VALUE};
  double timeFront{DVD_NOPTS_VALUE};
  double timeSize{1.0 / 4.0}; // 4 秒
};

namespace
{
// 这几个辅助函数用泛型 lambda：CDVDMessageQueue::Impl 是私有嵌套类型，自由函数不能命名它；
// 泛型 lambda 的类型推导发生在成员函数体内，访问规则自然满足（也比把它们塞进契约更干净）。

// Kodi 的 UpdateTimeFront
const auto UpdateTimeFront = [](auto& st) {
  if (st.messages.empty())
    return;
  const auto& item = st.messages.front();
  if (!item.message->IsType(CDVDMsg::DEMUXER_PACKET))
    return;

  auto* packet = std::static_pointer_cast<CDVDMsgDemuxerPacket>(item.message)->GetPacket();
  if (!packet)
    return;

  if (packet->dts != DVD_NOPTS_VALUE)
    st.timeFront = packet->dts;
  else if (packet->pts != DVD_NOPTS_VALUE)
    st.timeFront = packet->pts;

  if (st.timeBack == DVD_NOPTS_VALUE)
    st.timeBack = st.timeFront;
};

// Kodi 的 UpdateTimeBack
const auto UpdateTimeBack = [](auto& st) {
  if (st.messages.empty())
    return;
  const auto& item = st.messages.back();
  if (!item.message->IsType(CDVDMsg::DEMUXER_PACKET))
    return;

  auto* packet = std::static_pointer_cast<CDVDMsgDemuxerPacket>(item.message)->GetPacket();
  if (!packet)
    return;

  if (packet->dts != DVD_NOPTS_VALUE)
    st.timeBack = packet->dts;
  else if (packet->pts != DVD_NOPTS_VALUE)
    st.timeBack = packet->pts;

  if (st.timeFront == DVD_NOPTS_VALUE)
    st.timeFront = st.timeBack;
};

// 与成员函数 CDVDMessageQueue::IsDataBased() 区分开，避免在成员里误解析
const auto IsDataBasedState = [](const auto& st) {
  return st.timeBack == DVD_NOPTS_VALUE || st.timeFront == DVD_NOPTS_VALUE ||
         st.timeFront <= st.timeBack;
};

// Kodi 的私有重载 Put(pMsg, priority, front)
const auto PutImpl = [](auto& st, const std::shared_ptr<CDVDMsg>& pMsg, int priority,
                        bool front) -> MsgQueueReturnCode {
  if (!st.initialized)
  {
    CLog::LogF(LOGWARNING, "CDVDMessageQueue({})::Put MSGQ_NOT_INITIALIZED", st.owner);
    return MSGQ_NOT_INITIALIZED;
  }
  if (!pMsg)
  {
    CLog::LogF(LOGFATAL, "CDVDMessageQueue({})::Put MSGQ_INVALID_MSG", st.owner);
    return MSGQ_INVALID_MSG;
  }

  if (priority > 0)
  {
    int prio = priority;
    if (!front)
      prio++;

    auto it = std::find_if(st.prioMessages.begin(), st.prioMessages.end(),
                           [prio](const auto& item) { return prio <= item.priority; });
    st.prioMessages.insert(it, {pMsg, priority});
  }
  else
  {
    if (st.messages.empty())
    {
      st.dataSize = 0;
      st.timeBack = DVD_NOPTS_VALUE;
      st.timeFront = DVD_NOPTS_VALUE;
    }

    if (front)
      st.messages.push_front({pMsg, priority});
    else
      st.messages.push_back({pMsg, priority});
  }

  if (pMsg->IsType(CDVDMsg::DEMUXER_PACKET) && priority == 0)
  {
    auto* packet = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacket();
    if (packet)
    {
      st.dataSize += packet->iSize;
      if (front)
        UpdateTimeFront(st);
      else
        UpdateTimeBack(st);
    }
  }

  st.event.Set(); // 通知 Get 的等待者
  return MSGQ_OK;
};
} // namespace

CDVDMessageQueue::CDVDMessageQueue(const std::string& owner) : m_impl(std::make_unique<Impl>())
{
  m_impl->owner = owner;
}

CDVDMessageQueue::~CDVDMessageQueue()
{
  Flush(CDVDMsg::NONE); // 与 Kodi 相同：析构时清空残留消息
}

void CDVDMessageQueue::Init()
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);

  m_impl->dataSize = 0;
  m_impl->abortRequest = false;
  m_impl->initialized = true;
  m_impl->timeBack = DVD_NOPTS_VALUE;
  m_impl->timeFront = DVD_NOPTS_VALUE;
  m_impl->drain = false;
}

void CDVDMessageQueue::Flush(CDVDMsg::Message message)
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);

  m_impl->messages.remove_if([message](const Impl::Item& item) {
    return message == CDVDMsg::NONE || item.message->IsType(message);
  });
  m_impl->prioMessages.remove_if([message](const Impl::Item& item) {
    return message == CDVDMsg::NONE || item.message->IsType(message);
  });

  if (message == CDVDMsg::DEMUXER_PACKET || message == CDVDMsg::NONE)
  {
    m_impl->dataSize = 0;
    m_impl->timeBack = DVD_NOPTS_VALUE;
    m_impl->timeFront = DVD_NOPTS_VALUE;
  }
}

void CDVDMessageQueue::Abort()
{
  {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->abortRequest = true;
  }
  m_impl->event.Set(); // 立刻打断 Get 的等待
}

void CDVDMessageQueue::End()
{
  Flush(CDVDMsg::NONE);

  std::lock_guard<std::mutex> lock(m_impl->mutex);
  m_impl->initialized = false;
  m_impl->dataSize = 0;
  m_impl->abortRequest = false;
}

MsgQueueReturnCode CDVDMessageQueue::Put(const std::shared_ptr<CDVDMsg>& pMsg, int priority)
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  return PutImpl(*m_impl, pMsg, priority, true); // Kodi：默认插队首
}

MsgQueueReturnCode CDVDMessageQueue::PutBack(const std::shared_ptr<CDVDMsg>& pMsg, int priority)
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  return PutImpl(*m_impl, pMsg, priority, false);
}

MsgQueueReturnCode CDVDMessageQueue::Get(std::shared_ptr<CDVDMsg>& pMsg,
                                         std::chrono::milliseconds timeout,
                                         int& priority)
{
  std::unique_lock<std::mutex> lock(m_impl->mutex);

  if (!m_impl->initialized)
  {
    CLog::LogF(LOGFATAL, "CDVDMessageQueue({})::Get MSGQ_NOT_INITIALIZED", m_impl->owner);
    return MSGQ_NOT_INITIALIZED;
  }

  while (!m_impl->abortRequest)
  {
    auto& msgs =
        (priority > 0 || !m_impl->prioMessages.empty()) ? m_impl->prioMessages : m_impl->messages;

    if (!msgs.empty() && (msgs.back().priority >= priority || m_impl->drain))
    {
      Impl::Item& item = msgs.back();
      priority = item.priority;

      if (item.message->IsType(CDVDMsg::DEMUXER_PACKET) && item.priority == 0)
      {
        auto* packet = std::static_pointer_cast<CDVDMsgDemuxerPacket>(item.message)->GetPacket();
        if (packet)
          m_impl->dataSize -= packet->iSize;
      }

      pMsg = std::move(item.message);
      msgs.pop_back();
      UpdateTimeBack(*m_impl);
      return MSGQ_OK;
    }

    if (timeout == 0ms)
      return MSGQ_TIMEOUT;

    m_impl->event.Reset();
    lock.unlock();

    const bool signaled = m_impl->event.Wait(timeout); // 有新消息、或被 Abort 的 Set 唤醒

    lock.lock();
    if (!signaled && !m_impl->abortRequest)
      return MSGQ_TIMEOUT;
  }

  return MSGQ_ABORT;
}

MsgQueueReturnCode CDVDMessageQueue::Get(std::shared_ptr<CDVDMsg>& pMsg,
                                         std::chrono::milliseconds timeout)
{
  int priority = 0;
  return Get(pMsg, timeout, priority);
}

int CDVDMessageQueue::GetDataSize() const
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  return m_impl->dataSize;
}

unsigned CDVDMessageQueue::GetPacketCount(CDVDMsg::Message type)
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);

  if (!m_impl->initialized)
    return 0;

  unsigned count = 0;
  for (const auto& item : m_impl->messages)
    if (item.message->IsType(type))
      count++;
  for (const auto& item : m_impl->prioMessages)
    if (item.message->IsType(type))
      count++;
  return count;
}

bool CDVDMessageQueue::ReceivedAbortRequest()
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  return m_impl->abortRequest;
}

void CDVDMessageQueue::WaitUntilEmpty()
{
  {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->drain = true;
  }

  CLog::LogF(LOGINFO, "CDVDMessageQueue({})::WaitUntilEmpty", m_impl->owner);

  auto msg = std::make_shared<CDVDMsgGeneralSynchronize>(40s, SYNCSOURCE_ANY);
  Put(msg);

  std::atomic<bool> abortFlag{false};
  msg->Wait(abortFlag, 0);

  {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->drain = false;
  }
}

bool CDVDMessageQueue::IsFull() const
{
  return GetLevel() == 100;
}

int CDVDMessageQueue::GetLevel(bool dataLevel) const
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);

  if (m_impl->dataSize > m_impl->maxDataSize)
    return 100;
  if (m_impl->dataSize == 0)
    return 0;

  if (IsDataBasedState(*m_impl) || dataLevel)
    return std::min(100, 100 * m_impl->dataSize / std::max(1, m_impl->maxDataSize));

  int level = static_cast<int>(std::min(
      100.0, std::ceil(100.0 * m_impl->timeSize * (m_impl->timeFront - m_impl->timeBack) /
                        DVD_TIME_BASE)));

  // 一堆 NOPTS 包会让时间窗算出来是 0，但队列其实有数据（Kodi 同样兜底成 1）
  if (level == 0 && m_impl->dataSize != 0)
  {
    CLog::Log(LOGDEBUG, "CDVDMessageQueue::GetLevel() - can't determine level");
    return 1;
  }
  return level;
}

void CDVDMessageQueue::SetMaxDataSize(int iMaxDataSize)
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  m_impl->maxDataSize = iMaxDataSize;
}

int CDVDMessageQueue::GetMaxDataSize() const
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  return m_impl->maxDataSize;
}

bool CDVDMessageQueue::IsInited() const
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  return m_impl->initialized;
}

bool CDVDMessageQueue::IsDataBased() const
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  return IsDataBasedState(*m_impl);
}

void CDVDMessageQueue::SetMaxTimeSize(double sec)
{
  // 22.0：去掉旧的 std::max(1.0, sec) clamp
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  m_impl->timeSize = 1.0 / sec;
}

double CDVDMessageQueue::GetMaxTimeSize() const
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  return m_impl->timeSize;
}

double CDVDMessageQueue::GetTimeSize() const
{
  std::lock_guard<std::mutex> lock(m_impl->mutex);
  if (IsDataBasedState(*m_impl))
    return 0.0;
  return (m_impl->timeFront - m_impl->timeBack) / DVD_TIME_BASE;
}
