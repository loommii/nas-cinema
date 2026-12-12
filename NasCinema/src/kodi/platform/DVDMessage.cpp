// SPDX-License-Identifier: GPL-2.0-or-later
// 对应 Kodi xbmc/cores/VideoPlayer/DVDMessage.cpp，归类 b（复制 + 最小补丁）。
//
// 补丁：CDVDMsgGeneralSynchronize 的私有状态收进自己的 Impl（与 Kodi 的 pimpl 布局一致）；
// 同步语义逐条对齐 DVDMessage.cpp:23-87。

#include "kodi/platform/DVDMessage.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/platform/TimeUtils.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>

// ---------------------------------------------------------------- Impl

struct CDVDMsgGeneralSynchronize::Impl
{
  std::mutex mutex;
  std::condition_variable cv;
  unsigned int sources{0};
  unsigned int reached{0};
  XbmcThreads::EndTime<std::chrono::steady_clock> globalTimer{std::chrono::milliseconds(0)};
};

// ---------------------------------------------------------------- GENERAL_SYNCHRONIZE

CDVDMsgGeneralSynchronize::CDVDMsgGeneralSynchronize(std::chrono::milliseconds timeout,
                                                     unsigned int sources)
  : CDVDMsg(GENERAL_SYNCHRONIZE), m_impl(std::make_unique<Impl>())
{
  m_impl->sources = sources;
  m_impl->reached = 0;
  m_impl->globalTimer = XbmcThreads::EndTime<std::chrono::steady_clock>(timeout);
}

CDVDMsgGeneralSynchronize::~CDVDMsgGeneralSynchronize()
{
  m_impl->cv.notify_all(); // 唤醒还在 Wait 的线程
}

bool CDVDMsgGeneralSynchronize::Wait(std::chrono::milliseconds timeout, unsigned int source)
{
  std::unique_lock<std::mutex> lock(m_impl->mutex);

  XbmcThreads::EndTime<std::chrono::steady_clock> timer{timeout};

  m_impl->reached |= (source & m_impl->sources);
  if ((m_impl->sources & SYNCSOURCE_ANY) && source)
    m_impl->reached |= SYNCSOURCE_ANY;

  m_impl->cv.notify_all();

  while (m_impl->reached != m_impl->sources)
  {
    const auto left = std::min(m_impl->globalTimer.GetTimeLeft(), timer.GetTimeLeft());
    m_impl->cv.wait_for(lock, left);

    if (m_impl->globalTimer.IsTimePast())
    {
      CLog::Log(LOGDEBUG, "CDVDMsgGeneralSynchronize - global timeout");
      return true; // 全局超时：当作同步完成（Kodi DVDMessage.cpp:70-74）
    }
    if (timer.IsTimePast())
      return false; // 本次请求超时，调用方应重试
  }
  return true;
}

void CDVDMsgGeneralSynchronize::Wait(std::atomic<bool>& abort, unsigned int source)
{
  while (!Wait(std::chrono::milliseconds(100), source) && !abort)
    ;
}

// ---------------------------------------------------------------- DEMUXER_PACKET

CDVDMsgDemuxerPacket::CDVDMsgDemuxerPacket(DemuxPacket* packet, bool drop)
  : CDVDMsg(DEMUXER_PACKET), m_packet(packet), m_drop(drop)
{
}

CDVDMsgDemuxerPacket::~CDVDMsgDemuxerPacket()
{
  if (m_packet)
    CDVDDemuxUtils::FreeDemuxPacket(m_packet);
}

unsigned int CDVDMsgDemuxerPacket::GetPacketSize()
{
  return m_packet ? static_cast<unsigned int>(m_packet->iSize) : 0u;
}

// ---------------------------------------------------------------- PLAYER_SEEK

CDVDMsgPlayerSeek::CDVDMsgPlayerSeek(const CMode& mode) : CDVDMsg(PLAYER_SEEK), m_mode(mode) {}

CDVDMsgPlayerSeek::~CDVDMsgPlayerSeek() = default;
