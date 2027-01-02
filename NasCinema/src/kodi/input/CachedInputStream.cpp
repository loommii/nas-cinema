// SPDX-License-Identifier: AGPL-3.0-or-later
// 把 Kodi 的 CFileCache 包成 IInputStream。见 CachedInputStream.h。

#include "kodi/input/CachedInputStream.h"

#include "kodi/input/HttpFileAdapter.h"
#include "kodi/input/Url.h"
#include "kodi/platform/KodiLog.h"

#include <algorithm>

namespace KodiInput
{
CCachedInputStream::CCachedInputStream(std::shared_ptr<CHttpInputStream> inner,
                                       XFILE::FileCacheConfig const& config)
  : m_inner(std::move(inner)), m_config(config)
{
}

CCachedInputStream::~CCachedInputStream()
{
  Close();
}

bool CCachedInputStream::Open()
{
  if (!m_inner)
    return false;

  // IInputStream::Open() 会被调两次：桥工厂里一次、CVideoPlayer::OpenInputStream 里一次
  // （CHttpInputStream::Open 被调两次只是重发探测请求，无副作用）。这里必须幂等：
  // 第二次若重建 CFileCache，旧缓存析构会 Close 掉内层（m_opened=false + abort 粘滞），
  // 新缓存的填充线程立刻读到 0 → EBML header parsing failed（01:24:04 日志）。
  if (m_opened && m_cache)
    return true;

  // 内层在构造后已 Open（探测请求已发）；content-type 借来给 demux 做 format 提示。
  m_content = m_inner->GetContent();

  auto adapter = std::make_unique<CHttpFileAdapter>(m_inner);
  // #99 方案 2 + 并发：第 2..N 个缓存下载器各要一条独立连接（独立 CHttpInputStream）。
  // 只有磁盘块缓存（memorySizeMB==0）才用；HLS 子流不走这里。
  XFILE::CFileCache::ExtraSourceFactory extraFactory;
  if (m_config.memorySizeMB == 0 && m_config.maxDownloaders > 1 && m_inner->IsRangeSupported())
  {
    KodiInput::HttpOptions options = m_inner->GetOptions();
    options.deferFirstFill = true; // 只要连接，不发探测 Range
    const std::string url = m_inner->GetFileName();
    extraFactory = [url, options]() -> std::unique_ptr<XFILE::IFile> {
      auto stream = std::make_shared<CHttpInputStream>(url, options);
      if (!stream->Open())
        return nullptr;
      return std::make_unique<CHttpFileAdapter>(std::move(stream));
    };
  }
  auto cache = std::make_unique<XFILE::CFileCache>(XFILE::READ_AUDIO_VIDEO, std::move(adapter),
                                                   m_config, std::move(extraFactory));
  // m_sourcePath 只用于日志（见 FileCache.cpp），传脱敏 URL：直连外链的 query 里有 token/sign。
  if (!cache->Open(RedactUrl(m_inner->GetFileName())))
  {
    CLog::LogF(LOGERROR, "CCachedInputStream: CFileCache::Open failed");
    // 不调 cache 析构的 Close：那会把内层也 Close 掉；只重置缓存对象。
    return false;
  }
  m_cache = std::move(cache);

  m_blockSize = m_inner->GetBlockSize();
  m_eof = false;
  m_opened = true;
  return true;
}

void CCachedInputStream::Close()
{
  if (m_cache)
  {
    // 先打断后台填充线程卡着的内层读（必须），再 Close() 等 join。
    if (auto* adapter = dynamic_cast<CHttpFileAdapter*>(m_cache->GetFileImp()))
      adapter->Abort();
    else if (m_inner)
      m_inner->Abort();

    m_cache->Close();
    m_cache.reset();
  }
  else if (m_inner)
  {
    m_inner->Close();
  }
  m_opened = false;
}

int CCachedInputStream::Read(uint8_t* buf, int buf_size)
{
  if (!m_cache || !m_opened || !buf || buf_size <= 0)
    return 0;

  const ssize_t got = m_cache->Read(buf, static_cast<size_t>(buf_size));
  if (got <= 0)
  {
    if (got == 0)
      m_eof = true;
    return static_cast<int>(got);
  }
  return static_cast<int>(std::min<ssize_t>(got, buf_size));
}

int64_t CCachedInputStream::Seek(int64_t offset, int whence)
{
  if (whence == DVDSTREAM_SEEK_POSSIBLE)
    return m_inner ? m_inner->Seek(offset, whence) : 0;

  if (!m_cache || !m_opened)
    return -1;

  // GetCachingTimes 每轮/每秒都用 Seek(0, SEEK_CUR) 取当前位置（Kodi 同）；早返回，
  // 不触发下面的 m_eof=false 副作用，也不给块缓存读指针唤醒下载器。
  if (offset == 0 && whence == SEEK_CUR)
    return m_cache->GetPosition();

  const int64_t pos = m_cache->Seek(offset, whence);
  if (pos >= 0)
    m_eof = false;
  return pos;
}

int64_t CCachedInputStream::GetLength()
{
  if (m_cache)
    return m_cache->GetLength();
  return m_inner ? m_inner->GetLength() : -1;
}

std::string CCachedInputStream::GetFileName()
{
  return m_inner ? m_inner->GetFileName() : std::string();
}

void CCachedInputStream::Abort()
{
  if (m_cache)
  {
    if (auto* adapter = dynamic_cast<CHttpFileAdapter*>(m_cache->GetFileImp()))
      adapter->Abort();
    m_cache->Abort();
  }
  if (m_inner)
    m_inner->Abort();
}

bool CCachedInputStream::IsRealtime()
{
  return m_inner ? m_inner->IsRealtime() : false;
}

std::shared_ptr<IInputStream> CCachedInputStream::CreateNested(const std::string& absoluteUrl)
{
  // HLS 子流默认不缓存（见 #99 方案）：透传给内层，子流仍走纯 CHttpInputStream。
  return m_inner ? m_inner->CreateNested(absoluteUrl) : nullptr;
}

bool CCachedInputStream::SupportsNested()
{
  return m_inner && m_inner->SupportsNested();
}

bool CCachedInputStream::GetCacheStatus(XFILE::SCacheStatus* status)
{
  if (!m_cache || !status)
    return false;
  return m_cache->IoControl(XFILE::IOControl::CACHE_STATUS, status) == 0;
}

void CCachedInputStream::SetReadRate(uint32_t rate)
{
  if (!m_cache)
    return;
  // 照 Kodi CDVDInputStreamFile::SetReadRate（DVDInputStreamFile.cpp:161-170）：请求值 +10%
  uint32_t maxrate = static_cast<uint32_t>(1.1 * rate);
  if (m_cache->IoControl(XFILE::IOControl::CACHE_SETRATE, &maxrate) >= 0)
    CLog::LogF(LOGDEBUG, "CCachedInputStream::SetReadRate - set cache throttle rate to {} bytes per second",
               maxrate);
}
} // namespace KodiInput
