// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega filesystem/CacheStrategy.cpp（GPL-2.0-or-later），归类 b。
//
// 补丁（相对 Kodi，逐条）：
//   1. `#include "threads/SystemClock.h"` → `"kodi/platform/TimeUtils.h"`（EndTime 所在）。
//   2. `CSimpleFileCache`（磁盘缓存）不移植：Kodi 原版依赖 `special://temp/filecacheNNN.cache` +
//      CWin32File/CPosixFile，且是单线程顺序写，无块位图/并发下载器。本工程的磁盘缓存改为
//      自研 `CBlockFileCache`（BlockFileCache.h/.cpp，AGPL-3.0-or-later，见 #99 方案 2 + 并发）。
//   3. `fmt::ptr(this)` → `this`（我们的 Format.h 对指针按 `p` 输出，Kodi 用 fmt::ptr 包一层）。
//   4. `CCircularCache` 在 CircularCache.cpp（与 Kodi 同文件拆分）。

#include "kodi/filesystem/CacheStrategy.h"

#include "kodi/platform/KodiLog.h"

#include <algorithm>
#include <cassert>

using namespace XFILE;

using namespace std::chrono_literals;

CCacheStrategy::~CCacheStrategy() = default;

void CCacheStrategy::EndOfInput()
{
  m_bEndOfInput = true;
}

bool CCacheStrategy::IsEndOfInput()
{
  return m_bEndOfInput;
}

void CCacheStrategy::ClearEndOfInput()
{
  m_bEndOfInput = false;
}

// ---------------------------------------------------------------- CDoubleCache（Kodi 原样）

CDoubleCache::CDoubleCache(CCacheStrategy* impl)
{
  assert(NULL != impl);
  m_pCache = impl;
  m_pCacheOld = NULL;
}

CDoubleCache::~CDoubleCache()
{
  delete m_pCache;
  delete m_pCacheOld;
}

int CDoubleCache::Open()
{
  return m_pCache->Open();
}

void CDoubleCache::Close()
{
  m_pCache->Close();
  if (m_pCacheOld)
  {
    delete m_pCacheOld;
    m_pCacheOld = NULL;
  }
}

size_t CDoubleCache::GetMaxWriteSize(const size_t& iRequestSize)
{
  return m_pCache->GetMaxWriteSize(iRequestSize); // NOTE: Check the active cache only
}

int CDoubleCache::WriteToCache(const char* pBuffer, size_t iSize)
{
  return m_pCache->WriteToCache(pBuffer, iSize);
}

int CDoubleCache::ReadFromCache(char* pBuffer, size_t iMaxSize)
{
  return m_pCache->ReadFromCache(pBuffer, iMaxSize);
}

int64_t CDoubleCache::WaitForData(uint32_t iMinAvail, std::chrono::milliseconds timeout)
{
  return m_pCache->WaitForData(iMinAvail, timeout);
}

int64_t CDoubleCache::Seek(int64_t iFilePosition)
{
  /* Check whether position is NOT in our current cache but IS in our old cache.
   * This is faster/more efficient than having to possibly wait for data in the
   * Seek() call below
   */
  if (!m_pCache->IsCachedPosition(iFilePosition) && m_pCacheOld &&
      m_pCacheOld->IsCachedPosition(iFilePosition))
  {
    // Return error to trigger a seek event which will swap the caches:
    return CACHE_RC_ERROR;
  }

  return m_pCache->Seek(iFilePosition); // Normal seek
}

bool CDoubleCache::Reset(int64_t iSourcePosition)
{
  /* Check if we should (not) swap the caches. Note that when both caches have the
   * requested position, we prefer the cache that has the most forward data
   */
  if (m_pCache->IsCachedPosition(iSourcePosition) &&
      (!m_pCacheOld || !m_pCacheOld->IsCachedPosition(iSourcePosition) ||
       m_pCache->CachedDataEndPos() >= m_pCacheOld->CachedDataEndPos()))
  {
    // No swap: Just use current cache
    return m_pCache->Reset(iSourcePosition);
  }

  // Need to swap caches
  CCacheStrategy* pCacheTmp;
  if (!m_pCacheOld)
  {
    pCacheTmp = m_pCache->CreateNew();
    if (pCacheTmp->Open() != CACHE_RC_OK)
    {
      delete pCacheTmp;
      return m_pCache->Reset(iSourcePosition);
    }
  }
  else
  {
    pCacheTmp = m_pCacheOld;
  }

  // Perform actual swap:
  m_pCacheOld = m_pCache;
  m_pCache = pCacheTmp;

  // If new active cache still doesn't have this position, log it
  if (!m_pCache->IsCachedPosition(iSourcePosition))
  {
    CLog::LogF(LOGDEBUG, "CDoubleCache::{} - ({}) Cache miss for {} with new={}-{} and old={}-{}",
               __FUNCTION__, this, iSourcePosition, m_pCache->CachedDataStartPos(),
               m_pCache->CachedDataEndPos(), m_pCacheOld->CachedDataStartPos(),
               m_pCacheOld->CachedDataEndPos());
  }

  return m_pCache->Reset(iSourcePosition);
}

void CDoubleCache::EndOfInput()
{
  m_pCache->EndOfInput();
}

bool CDoubleCache::IsEndOfInput()
{
  return m_pCache->IsEndOfInput();
}

void CDoubleCache::ClearEndOfInput()
{
  m_pCache->ClearEndOfInput();
}

int64_t CDoubleCache::CachedDataStartPos()
{
  return m_pCache->CachedDataStartPos();
}

int64_t CDoubleCache::CachedDataEndPos()
{
  return m_pCache->CachedDataEndPos();
}

int64_t CDoubleCache::CachedDataEndPosIfSeekTo(int64_t iFilePosition)
{
  /* Return the position on source we would end up after a cache-seek(/reset)
   * Note that we select the cache that has the most forward data already cached
   * for this position
   */
  int64_t ret = m_pCache->CachedDataEndPosIfSeekTo(iFilePosition);
  if (m_pCacheOld)
    return std::max(ret, m_pCacheOld->CachedDataEndPosIfSeekTo(iFilePosition));
  return ret;
}

bool CDoubleCache::IsCachedPosition(int64_t iFilePosition)
{
  return m_pCache->IsCachedPosition(iFilePosition) ||
         (m_pCacheOld && m_pCacheOld->IsCachedPosition(iFilePosition));
}

CCacheStrategy* CDoubleCache::CreateNew()
{
  return new CDoubleCache(m_pCache->CreateNew());
}
