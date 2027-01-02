// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers filesystem/FileCache.cpp（GPL-2.0-or-later），归类 b。
//
// 补丁（相对 Kodi，逐条）：
//   1. 头文件 include 改 `kodi/filesystem/...` / `kodi/platform/...`；删掉 TARGET_POSIX 的
//      platform/posix 分支。
//   2. `m_source` 是注入的 `std::unique_ptr<IFile>`（构造传入）而不是 `CFile m_source`：
//      `m_source.Open(url.Get(), flags)` → `m_source->Open(url)`；其余 `m_source.X` → `m_source->X`。
//      Kodi 的 `Open` 里 `m_source.IoControl(IOControl::SET_CACHE, this)` 与
//      `IoControl(IOControl::SET_RETRY, &retry)` 只在 CurlFile 有意义，适配器忽略，保留调用。
//   3. 配置从 `CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(...)`
//      换成 `m_config`（FileCacheConfig，默认值照 Kodi）；删除 `if (!settings) return` 两处。
//   4. `CFile::DetermineChunkSize(src, req)` → 内联等价式 `src > 1 ? src : req`（CFile.cpp:436-441）。
//   5. `GetLastError()`：21.1 时日志里写 `0`（适配器不提供）；22.0 起按上游恢复真实
//      `GetLastError()`/`SetLastError()`（见补丁 10，编解码侧没走这条路也没关系）。
//   6. `Exists/Stat` 删掉（对应 IFile 切片已裁掉 CURL/__stat64 形态）。
//   7. `GetProperty`: `m_source.GetImplementation()` → `m_source.get()`。
//   8. 新增 `Abort()`。
//   9. #99 方案 2 + 并发：`memorySizeMB==0` 时缓存策略改为自研 `CBlockFileCache`（单文件 +
//      1 MB 块位图 + N 下载器，见 BlockFileCache.h）。`Process()` 是 Kodi 的顺序填充循环，
//      块缓存由它自己的下载线程填充，所以 `Process()` 对块缓存改为「等停止」；`Read/Seek`
//      仍走 Kodi 原逻辑（块缓存的 ReadFromCache/WaitForData/Seek 按 CCacheStrategy 契约实现）。
//      新增 `StartBlockFill()` 把 primary + 额外下载器源交给块缓存。
//  10. 22.0 对齐（#138 S4c）：
//      · `IOCTRL_*` / `EIoControl` → `IOControl::*`（enum class，IFileTypes.h）；
//      · 源 seek 失败状态机（上游 22.0 FileCache.cpp）：Process 在 sourceSeekFailed 时不再
//        给 m_seekEnded 后就当无事发生，而是把 `m_sourcePositionValid=false`、缓存 `EndOfInput()`，
//        等下一次 seek 事件（此时 `!m_sourcePositionValid` 会无条件重试源 seek）；Read/Seek 在
//        源位置不可信时返回 -1 并 `SetLastError(m_seekError ?: EIO)`；Seek 发出请求前清
//        `m_seekEnded`/`m_nSeekResult=-1`/`m_seekError=0`，回来后核对结果；
//      · 22.0 去掉了 Process/Seek 里多余的 `m_seekEvent.Reset()`（CEvent Wait 自动复位已消费信号）；
//      · 未跟：`unique_lock<CCriticalSection>` → CTAD（无语义变化，同 S2 决定）；
//        `IFileCacheSource` 抽象（本工程 m_source 本来就是注入的 std::unique_ptr<IFile>，等价）。
// 其余语句序列与 Kodi 22.0 一致（`kodi-port-diff --file filesystem/FileCache.cpp` 可复核）。

#include "kodi/filesystem/FileCache.h"

#include "kodi/filesystem/BlockFileCache.h"
#include "kodi/filesystem/CircularCache.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/TimeUtils.h"

#include <windows.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <inttypes.h>
#include <memory>
#include <mutex>

using namespace XFILE;

class CWriteRate
{
public:
  CWriteRate() : m_stamp(std::chrono::steady_clock::now()), m_time(std::chrono::milliseconds(0))
  {
    m_pos = 0;
    m_size = 0;
  }

  void Reset(int64_t pos, bool bResetAll = true)
  {
    m_stamp = std::chrono::steady_clock::now();
    m_pos = pos;

    if (bResetAll)
    {
      m_size = 0;
      m_time = std::chrono::milliseconds(0);
    }
  }

  uint32_t Rate(int64_t pos, uint32_t time_bias = 0)
  {
    auto ts = std::chrono::steady_clock::now();

    m_size += (pos - m_pos);
    m_time += std::chrono::duration_cast<std::chrono::milliseconds>(ts - m_stamp);
    m_pos = pos;
    m_stamp = ts;

    if (m_time == std::chrono::milliseconds(0))
      return 0;

    return static_cast<uint32_t>(1000 * (m_size / (m_time.count() + time_bias)));
  }

private:
  std::chrono::time_point<std::chrono::steady_clock> m_stamp;
  int64_t m_pos;
  std::chrono::milliseconds m_time;
  int64_t m_size;
};

// 对应 CFile::DetermineChunkSize（File.cpp:436-441）
static int DetermineChunkSize(const int srcChunkSize, const int reqChunkSize)
{
  // Determine cache chunk size: if source chunk size is bigger than 1
  // use source chunk size else use requested chunk size
  return (srcChunkSize > 1 ? srcChunkSize : reqChunkSize);
}

CFileCache::CFileCache(const unsigned int flags, std::unique_ptr<IFile> source,
                       const FileCacheConfig& config, ExtraSourceFactory extraSourceFactory)
  : CThread("FileCache"),
    m_source(std::move(source)),
    m_extraSourceFactory(std::move(extraSourceFactory)),
    m_config(config),
    m_fileSize(0),
    m_flags(flags)
{
}

CFileCache::~CFileCache()
{
  Close();
}

IFile* CFileCache::GetFileImp()
{
  return m_source.get();
}

bool CFileCache::Open(const std::string& url)
{
  Close();

  std::unique_lock<CCriticalSection> lock(m_sync);

  m_sourcePath = url;

  CLog::LogF(LOGDEBUG, "CFileCache::{} - <{}> opening", __FUNCTION__, m_sourcePath);

  if (!m_source)
  {
    CLog::LogF(LOGERROR, "CFileCache::{} - no source injected", __FUNCTION__);
    Close();
    return false;
  }

  // Opening the source file.
  // The READ_NO_CACHE and READ_NO_BUFFER flags are required to avoid create other intances of
  // FileCache or StreamBuffer since CFile::Open is called again in loop
  if (!m_source->Open(url))
  {
    CLog::LogF(LOGERROR, "CFileCache::{} - <{}> failed to open", __FUNCTION__, m_sourcePath);
    Close();
    return false;
  }

  const unsigned int cacheMemSize = m_config.memorySizeMB * 1024 * 1024;

  m_source->IoControl(IOControl::SET_CACHE, this);

  bool retry = false;
  m_source->IoControl(IOControl::SET_RETRY, &retry); // We already handle retrying ourselves

  // check if source can seek
  m_seekPossible = m_source->IoControl(IOControl::SEEK_POSSIBLE, NULL);

  // Determine the best chunk size we can use
  m_chunkSize = DetermineChunkSize(m_source->GetChunkSize(), m_config.chunkSize);
  CLog::LogF(LOGDEBUG, "CFileCache::{} - <{}> source chunk size is {}, setting cache chunk size to {}",
             __FUNCTION__, m_sourcePath, m_source->GetChunkSize(), m_chunkSize);

  m_fileSize = m_source->GetLength();

  if (!m_pCache)
  {
    if (cacheMemSize == 0)
    {
      // Use cache on disk（#99 方案 2 + 并发：目录来自 FileCacheConfig::diskCacheDir，UWP 用
      // LocalCacheFolder；容量上限 diskCacheMaxBytes 默认 1 GB —— Xbox 本地盘实测约 3.8 GB 就
      // ERROR_DISK_FULL）。块缓存：单文件 + 1 MB 块位图 + N 下载器（见 BlockFileCache.h）。
      if (m_config.diskCacheDir.empty())
      {
        CLog::LogF(LOGERROR, "CFileCache::{} - memorySizeMB=0 but diskCacheDir is empty", __FUNCTION__);
        Close();
        return false;
      }
      auto blockCache =
          std::make_unique<CBlockFileCache>(m_config.diskCacheDir, m_config.diskCacheMaxBytes,
                                            m_config.blockSize);
      m_blockCache = blockCache.get();
      m_pCache = std::move(blockCache);
      m_forwardCacheSize = 0;
      m_maxForward = m_fileSize;
    }
    else
    {
      size_t cacheSize;
      if (m_fileSize > 0 && m_fileSize < cacheMemSize && !(m_flags & READ_AUDIO_VIDEO))
      {
        // Cap cache size by filesize, but not for audio/video files as those may grow.
        // We don't need to take into account READ_MULTI_STREAM here as that's only used for audio/video
        cacheSize = m_fileSize;

        // Cap chunk size by cache size
        if (m_chunkSize > cacheSize)
          m_chunkSize = cacheSize;
      }
      else
      {
        cacheSize = cacheMemSize;

        // NOTE: READ_MULTI_STREAM is only used with READ_AUDIO_VIDEO
        if (m_flags & READ_MULTI_STREAM)
        {
          // READ_MULTI_STREAM requires double buffering, so use half the amount of memory for each buffer
          cacheSize /= 2;
        }

        // Make sure cache can at least hold 2 chunks
        if (cacheSize < m_chunkSize * 2)
          cacheSize = m_chunkSize * 2;
      }

      if (m_flags & READ_MULTI_STREAM)
        CLog::LogF(LOGDEBUG, "CFileCache::{} - <{}> using double memory cache each sized {} bytes",
                   __FUNCTION__, m_sourcePath, cacheSize);
      else
        CLog::LogF(LOGDEBUG, "CFileCache::{} - <{}> using single memory cache sized {} bytes",
                   __FUNCTION__, m_sourcePath, cacheSize);

      const size_t back = cacheSize / 4;
      const size_t front = cacheSize - back;

      m_pCache = std::make_unique<CCircularCache>(front, back);
      m_forwardCacheSize = front;
      m_maxForward = m_forwardCacheSize;
    }

    if (m_flags & READ_MULTI_STREAM)
    {
      // If READ_MULTI_STREAM flag is set: Double buffering is required
      m_pCache = std::make_unique<CDoubleCache>(m_pCache.release());
    }
  }

  // open cache strategy
  if (!m_pCache || m_pCache->Open() != CACHE_RC_OK)
  {
    CLog::LogF(LOGERROR, "CFileCache::{} - <{}> failed to open cache", __FUNCTION__, m_sourcePath);
    Close();
    return false;
  }

  m_readPos = 0;
  m_writePos = 0;
  m_writeRate = 1024 * 1024;
  m_writeRateActual = 0;
  m_writeRateLowSpeed = 0;
  m_bFilling = true;
  m_sourcePositionValid = true;
  m_seekEvent.Reset();
  m_seekEnded.Reset();

  CThread::Create(false);

  if (m_blockCache)
    StartBlockFill();

  return true;
}

void CFileCache::Process()
{
  if (!m_pCache)
  {
    CLog::LogF(LOGERROR, "CFileCache::{} - <{}> sanity failed. no cache strategy", __FUNCTION__,
               m_sourcePath);
    return;
  }

  // #99 方案 2 + 并发（补丁 9）：块缓存的填充由它自己的 N 个下载线程做（StartBlockFill），
  // 这条 Kodi 顺序填充线程只负责等停止与响应 seek 事件（块缓存的 Seek 对越界目标返回钳位值，
  // CFileCache::Seek 会发 seek 事件走这里）；Read/Seek 的等待与状态仍走本类的原逻辑。
  if (m_blockCache)
  {
    while (!m_bStop)
    {
      if (m_seekEvent.Wait(100ms))
      {
        m_seekEvent.Reset();
        m_pCache->Reset(m_seekPos);
        m_readPos = m_seekPos;
        m_nSeekResult = m_seekPos;
        m_seekEnded.Set();
      }
    }
    return;
  }

  // create our read buffer
  std::unique_ptr<char[]> buffer(new char[m_chunkSize]);
  if (buffer == nullptr)
  {
    CLog::LogF(LOGERROR, "CFileCache::{} - <{}> failed to allocate read buffer", __FUNCTION__,
               m_sourcePath);
    return;
  }

  float readFactor = m_config.readFactor / 100.0f;

  const bool useAdaptativeReadFactor = (readFactor < 1.0f);

  CWriteRate limiter;
  CWriteRate average;

  while (!m_bStop)
  {
    // 22.0：源位置不可信（上次源 seek 失败）时不更新长度、也不等超时，阻塞等 seek 事件重试。
    bool seekRequested = false;
    if (m_sourcePositionValid)
    {
      // Update filesize
      m_fileSize = m_source->GetLength();
      seekRequested = m_seekEvent.Wait(0ms);
    }
    else
    {
      if (!m_seekEvent.Wait() || m_bStop)
        break;
      seekRequested = true;
    }

    // check for seek events
    if (seekRequested)
    {
      const int64_t cacheMaxPos = m_pCache->CachedDataEndPosIfSeekTo(m_seekPos);
      const bool cacheReachEOF = (cacheMaxPos == m_fileSize);

      bool sourceSeekFailed = false;
      if (!cacheReachEOF || !m_sourcePositionValid)
      {
        const int64_t sourceSeekResult = m_source->Seek(cacheMaxPos, SEEK_SET);
        const DWORD sourceSeekError = GetLastError();
        if (sourceSeekResult != cacheMaxPos)
        {
          CLog::LogF(LOGERROR, "CFileCache::{} - <{}> error {} seeking. Seek returned {}", __FUNCTION__,
                     m_sourcePath,
                     sourceSeekError != 0 ? sourceSeekError : static_cast<DWORD>(EIO),
                     sourceSeekResult);
          m_nSeekResult = -1;
          m_seekError = sourceSeekError != 0 ? sourceSeekError : static_cast<DWORD>(EIO);
          m_seekPossible = m_source->IoControl(IOControl::SEEK_POSSIBLE, NULL);
          sourceSeekFailed = true;
          m_sourcePositionValid = false;

          if (m_pCache->Seek(m_readPos) != m_readPos)
          {
            const bool completeReset = m_pCache->Reset(m_readPos);
            m_writePos = m_pCache->CachedDataEndPos();
            average.Reset(m_writePos, completeReset); // Can only recalculate new average from scratch after a full reset (empty cache)
            limiter.Reset(m_writePos);
            if (completeReset)
            {
              m_bFilling = true;
              m_writeRateLowSpeed = 0;
            }
          }
          m_pCache->EndOfInput();
        }
      }

      if (!sourceSeekFailed)
      {
        m_pCache->ClearEndOfInput();
        const bool bCompleteReset = m_pCache->Reset(m_seekPos);
        m_readPos = m_seekPos;
        m_writePos = m_pCache->CachedDataEndPos();
        assert(m_writePos == cacheMaxPos);
        average.Reset(m_writePos, bCompleteReset); // Can only recalculate new average from scratch after a full reset (empty cache)
        limiter.Reset(m_writePos);
        m_nSeekResult = m_seekPos;
        m_seekError = 0;
        m_sourcePositionValid = true;
        if (bCompleteReset)
        {
          CLog::LogF(LOGDEBUG, "CFileCache::{} - <{}> cache completely reset for seek to position {}",
                     __FUNCTION__, m_sourcePath, m_seekPos);
          m_bFilling = true;
          m_writeRateLowSpeed = 0;
        }
      }

      m_seekEnded.Set();
      if (sourceSeekFailed)
        continue;
    }

    // variable read factor based on cache level
    if (useAdaptativeReadFactor)
    {
      // cache level [0.0 - 1.0]
      const double level = static_cast<double>(m_writePos - m_readPos) / m_maxForward;
      readFactor = static_cast<float>(level * -2.5 + 4.0); // read factor [4.0x - 1.5x]
    }

    while (m_writeRate)
    {
      if (m_writePos - m_readPos < m_writeRate * readFactor)
      {
        limiter.Reset(m_writePos);
        break;
      }

      if (limiter.Rate(m_writePos) < m_writeRate * readFactor)
        break;

      if (m_seekEvent.Wait(m_processWait))
      {
        if (!m_bStop)
          m_seekEvent.Set();
        break;
      }
    }

    const int64_t maxWrite = m_pCache->GetMaxWriteSize(m_chunkSize);
    int64_t maxSourceRead = m_chunkSize;
    // Cap source read size by space available between current write position and EOF
    if (m_fileSize != 0)
      maxSourceRead = std::min(maxSourceRead, m_fileSize - m_writePos);

    /* Only read from source if there's enough write space in the cache
     * else we may keep disposing data and seeking back on (slow) source
     */
    if (maxWrite < maxSourceRead)
    {
      // Wait until sufficient cache write space is available
      m_pCache->m_space.Wait(5ms);
      continue;
    }

    ssize_t iRead = 0;
    if (maxSourceRead > 0)
      iRead = m_source->Read(buffer.get(), maxSourceRead);
    if (iRead <= 0)
    {
      // Check for actual EOF and retry as long as we still have data in our cache
      if (m_writePos < m_fileSize && m_pCache->WaitForData(0, 0ms) > 0)
      {
        CLog::LogF(LOGWARNING, "CFileCache::{} - <{}> source read returned {}! Will retry", __FUNCTION__,
                   m_sourcePath, iRead);

        // Wait a bit:
        if (m_seekEvent.Wait(2000ms))
        {
          if (!m_bStop)
            m_seekEvent.Set(); // hack so that later we realize seek is needed
        }

        // and retry:
        continue; // while (!m_bStop)
      }
      else
      {
        if (iRead < 0)
          CLog::LogF(LOGERROR, "{} - <{}> source read failed with {}!", __FUNCTION__, m_sourcePath,
                     iRead);
        else if (m_fileSize == 0)
          CLog::LogF(LOGDEBUG, "CFileCache::{} - <{}> source read didn't return any data! Hit eof(?)",
                     __FUNCTION__, m_sourcePath);
        else if (m_writePos < m_fileSize)
          CLog::LogF(LOGERROR, "CFileCache::{} - <{}> source read didn't return any data before eof!",
                     __FUNCTION__, m_sourcePath);
        else
          CLog::LogF(LOGDEBUG, "CFileCache::{} - <{}> source read hit eof", __FUNCTION__, m_sourcePath);

        m_pCache->EndOfInput();

        // 22.0：不再用 AbortableWait，直接等 seek 事件并查 m_bStop（StopThread 会 Set seek 事件）
        if (!m_bStop && m_seekEvent.Wait() && !m_bStop)
        {
          m_pCache->ClearEndOfInput();
          m_seekEvent.Set(); // hack so that later we realize seek is needed
        }
        else
          break; // while (!m_bStop)
      }
    }

    int iTotalWrite = 0;
    while (!m_bStop && (iTotalWrite < iRead))
    {
      int iWrite = 0;
      iWrite = m_pCache->WriteToCache(buffer.get() + iTotalWrite, iRead - iTotalWrite);

      // write should always work. all handling of buffering and errors should be
      // done inside the cache strategy. only if unrecoverable error happened, WriteToCache would return error and we break.
      if (iWrite < 0)
      {
        CLog::LogF(LOGERROR, "CFileCache::{} - <{}> error writing to cache", __FUNCTION__, m_sourcePath);
        m_bStop = true;
        break;
      }
      else if (iWrite == 0)
      {
        m_pCache->m_space.Wait(5ms);
      }

      iTotalWrite += iWrite;

      // check if seek was asked. otherwise if cache is full we'll freeze.
      if (m_seekEvent.Wait(0ms))
      {
        if (!m_bStop)
          m_seekEvent.Set(); // make sure we get the seek event later.
        break;
      }
    }

    m_writePos += iTotalWrite;

    // under estimate write rate by a second, to
    // avoid uncertainty at start of caching
    m_writeRateActual = average.Rate(m_writePos, 1000);

    /* NOTE: We can only reliably test for low speed condition, when the cache is *really*
     * filling. This is because as soon as it's full the average-
     * rate will become approximately the current-rate which can flag false
     * low read-rate conditions.
     */
    if (m_bFilling && m_forwardCacheSize != 0)
    {
      const int64_t forward = m_pCache->WaitForData(0, 0ms);
      if (forward + m_chunkSize >= m_forwardCacheSize)
      {
        if (m_writeRateActual < m_writeRate)
          m_writeRateLowSpeed = m_writeRateActual;

        m_bFilling = false;
      }
    }
  }
}

bool CFileCache::StartBlockFill()
{
  if (!m_blockCache || !m_source)
    return false;

  std::vector<std::unique_ptr<IFile>> extra;
  const uint32_t want = std::max<uint32_t>(1, m_config.maxDownloaders);
  for (uint32_t i = 1; i < want && m_extraSourceFactory; ++i)
  {
    std::unique_ptr<IFile> src = m_extraSourceFactory();
    if (!src)
      break; // 拿不到更多连接：就用已有的
    // 额外源的适配器 Open 只是标记「已打开」（Close 时才会转发给内层打断在途读）
    src->Open(m_sourcePath);
    src->IoControl(IOControl::SET_CACHE, this);
    bool retry = false;
    src->IoControl(IOControl::SET_RETRY, &retry);
    extra.push_back(std::move(src));
  }
  m_blockCache->StartFill(m_source.get(), std::move(extra), m_fileSize, m_config.readAheadBytes);
  return true;
}

uint32_t CFileCache::GetDownloaderCount() const
{
  return m_blockCache ? m_blockCache->Downloaders() : 0;
}

void CFileCache::OnExit()
{
  m_bStop = true;

  // make sure cache is set to mark end of file (read may be waiting).
  if (m_pCache)
    m_pCache->EndOfInput();

  // just in case someone's waiting...
  m_seekEnded.Set();
}

bool CFileCache::Exists(const std::string& url)
{
  (void)url;
  return false;
}

ssize_t CFileCache::Read(void* lpBuf, size_t uiBufSize)
{
  std::unique_lock<CCriticalSection> lock(m_sync);
  if (!m_pCache)
  {
    CLog::LogF(LOGERROR, "CFileCache::{} - <{}> sanity failed. no cache strategy!", __FUNCTION__,
               m_sourcePath);
    return -1;
  }
  int64_t iRc;

  if (uiBufSize > SSIZE_MAX)
    uiBufSize = SSIZE_MAX;

retry:
  // attempt to read
  iRc = m_pCache->ReadFromCache((char*)lpBuf, uiBufSize);
  if (iRc > 0)
  {
    m_readPos += iRc;
    return (int)iRc;
  }

  if (iRc == CACHE_RC_WOULD_BLOCK)
  {
    if (!m_sourcePositionValid)
    {
      SetLastError(m_seekError != 0 ? m_seekError : static_cast<uint32_t>(EIO));
      return -1;
    }

    // just wait for some data to show up
    iRc = m_pCache->WaitForData(1, 10s);
    if (iRc > 0)
      goto retry;
    if (!m_sourcePositionValid)
    {
      SetLastError(m_seekError != 0 ? m_seekError : static_cast<uint32_t>(EIO));
      return -1;
    }
  }

  if (iRc == CACHE_RC_TIMEOUT)
  {
    CLog::LogF(LOGWARNING, "CFileCache::{} - <{}> timeout waiting for data", __FUNCTION__,
               m_sourcePath);
    return -1;
  }

  if (iRc == 0)
  {
    if (!m_sourcePositionValid)
    {
      SetLastError(m_seekError != 0 ? m_seekError : static_cast<uint32_t>(EIO));
      return -1;
    }
    return 0;
  }

  // unknown error code
  CLog::LogF(LOGERROR, "CFileCache::{} - <{}> cache strategy returned unknown error code {}",
             __FUNCTION__, m_sourcePath, (int)iRc);
  return -1;
}

int64_t CFileCache::Seek(int64_t iFilePosition, int iWhence)
{
  std::unique_lock<CCriticalSection> lock(m_sync);

  if (!m_pCache)
  {
    CLog::LogF(LOGERROR, "CFileCache::{} - <{}> sanity failed. no cache strategy!", __FUNCTION__,
               m_sourcePath);
    return -1;
  }

  int64_t iCurPos = m_readPos;
  int64_t iTarget = iFilePosition;
  if (iWhence == SEEK_END)
    iTarget = m_fileSize + iTarget;
  else if (iWhence == SEEK_CUR)
    iTarget = iCurPos + iTarget;
  else if (iWhence != SEEK_SET)
    return -1;

  if (iTarget == m_readPos && m_sourcePositionValid)
    return m_readPos;

  // #99 块缓存：Seek 对 [0, 长度] 内总成功（越界钳到长度、负值返回 CACHE_RC_ERROR），
  // 缺块交给下载线程；目标必须落在块缓存自己的钳位值上，不能用「返回值和请求值不等」
  // 走下面向 Process() 发 seek 事件的兜底分支 —— 那条分支在块缓存上只做 Reset + 等数据，
  // 负值还会让两边 m_readPos 分叉。块缓存路径不经过顺序填充线程，源位置恒视为可信。
  if (m_blockCache)
  {
    const int64_t pos = m_pCache->Seek(iTarget);
    if (pos < 0)
      return pos;
    m_readPos = pos;
    return pos;
  }

  const bool sourcePositionInvalid = !m_sourcePositionValid;
  if ((m_nSeekResult = m_pCache->Seek(iTarget)) != iTarget || sourcePositionInvalid)
  {
    if (m_seekPossible == 0)
    {
      if (sourcePositionInvalid && m_nSeekResult == iTarget)
        m_pCache->Seek(m_readPos);
      if (sourcePositionInvalid)
      {
        SetLastError(m_seekError != 0 ? m_seekError : static_cast<uint32_t>(EIO));
        return -1;
      }
      return m_nSeekResult;
    }

    // Never request closer to end than one chunk. Speeds up tag reading
    m_seekPos = std::min(iTarget, std::max((int64_t)0, m_fileSize - m_chunkSize));

    m_nSeekResult = -1;
    m_seekError = 0;
    m_seekEnded.Reset();
    m_seekEvent.Set();
    while (!m_seekEnded.Wait(100ms))
    {
      // SeekEnded will never be set if FileCache thread is not running
      if (!CThread::IsRunning())
        return -1;
    }

    if (m_nSeekResult != m_seekPos)
    {
      SetLastError(m_seekError);
      return -1;
    }

    /* wait for any remaining data */
    if (m_seekPos < iTarget)
    {
      CLog::LogF(LOGDEBUG, "CFileCache::{} - <{}> waiting for position {}", __FUNCTION__,
                 m_sourcePath, iTarget);
      if (m_pCache->WaitForData(static_cast<uint32_t>(iTarget - m_seekPos), 10s) <
          iTarget - m_seekPos)
      {
        CLog::LogF(LOGWARNING, "CFileCache::{} - <{}> failed to get remaining data", __FUNCTION__,
                   m_sourcePath);
        return -1;
      }
      m_pCache->Seek(iTarget);
    }
    m_readPos = iTarget;
  }
  else
    m_readPos = iTarget;

  return iTarget;
}

void CFileCache::Close()
{
  StopThread();

  std::unique_lock<CCriticalSection> lock(m_sync);
  if (m_pCache)
    m_pCache->Close();

  // #99 块缓存：Close 后文件名/槽位/下载器全作废，不能复用；连同 m_pCache 一起释放，
  // 让下次 Open 重新构造（否则 m_blockCache 是非拥有裸指针，悬垂）。
  if (m_blockCache)
  {
    m_pCache.reset();
    m_blockCache = nullptr;
  }

  if (m_source)
    m_source->Close();
}

int64_t CFileCache::GetPosition()
{
  return m_readPos;
}

int64_t CFileCache::GetLength()
{
  // 块缓存：长度可能由下载器读到 EOF 时才知道（HTTP 没给 Content-Length），优先用它
  if (m_blockCache)
  {
    const int64_t size = m_blockCache->FileSize();
    if (size > 0)
      return size;
  }
  return m_fileSize;
}

void CFileCache::StopThread(bool bWait /*= true*/)
{
  m_bStop = true;
  //Process could be waiting for seekEvent
  m_seekEvent.Set();
  CThread::StopThread(bWait);
}

void CFileCache::Abort()
{
  // 新增（见文件头补丁 8）：停线程 + 置 seek 事件。内层源的在途读要由调用方
  // （CCachedInputStream::Abort，经 CHttpFileAdapter::Abort）一并打断 —— IFile 接口
  // 没有 Abort，Kodi 靠 CurlFile 自己的 Close 打断；本工程由适配器提供。
  // 块缓存（补丁 9）：还要通知它停下载器；它自己的额外源由它自己 Close 打断。
  m_bStop = true;
  m_seekEvent.Set();
  if (m_blockCache)
    m_blockCache->Abort();
}

const std::string CFileCache::GetProperty(FileProperty type, const std::string& name) const
{
  if (!m_source)
    return "";

  return m_source->GetProperty(type, name);
}

int CFileCache::IoControl(IOControl request, void* param)
{
  if (request == IOControl::CACHE_STATUS)
  {
    SCacheStatus* status = (SCacheStatus*)param;
    if (m_blockCache)
    {
      // 块缓存：前向水位 = 读指针之后连续已就绪字节；容量 = 预读窗口（官方 50 MB）；
      // 速率 = 下载线程近 500 ms 实测（官方不限速，maxrate 记 0 表示无上限）
      status->maxforward = m_blockCache->MaxForward();
      status->forward = static_cast<uint64_t>(m_pCache->WaitForData(0, 0ms));
      status->maxrate = 0;
      status->currate = m_blockCache->WriteRate();
      status->lowrate = 0;
      return 0;
    }
    status->maxforward = m_maxForward;
    status->forward = m_pCache ? m_pCache->WaitForData(0, 0ms) : 0;
    status->maxrate = m_writeRate;
    status->currate = m_writeRateActual;
    status->lowrate = m_writeRateLowSpeed;
    m_writeRateLowSpeed = 0; // Reset low speed condition
    return 0;
  }

  if (request == IOControl::CACHE_SETRATE)
  {
    m_writeRate = *static_cast<uint32_t*>(param);

    const double mBits = m_writeRate / 1024.0 / 1024.0 * 8.0; // Mbit/s

    // calculates wait time inversely proportional to the bitrate
    // and limited between 30 - 100 ms
    const int wait = std::clamp(static_cast<int>(110.0 - mBits), 30, 100);

    m_processWait = std::chrono::milliseconds(wait);

    CLog::LogF(LOGDEBUG, "CFileCache::IoControl - setting maxRate to {:.2f} Mbit/s with processWait of {} ms",
               mBits, wait);
    return 0;
  }

  if (request == IOControl::SEEK_POSSIBLE)
    return m_seekPossible;

  return -1;
}
