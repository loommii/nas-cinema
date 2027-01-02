// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega filesystem/CacheStrategy.h（GPL-2.0-or-later），归类 b。
//
// 剪裁 / 适配（逐条）：
//   1. `#include "threads/Event.h"` → `"kodi/platform/Event.h"`（平台层同名转发头）。
//   2. 磁盘缓存 `CSimpleFileCache` 未移植：Kodi 原版依赖 `special://temp/filecacheNNN.cache` +
//      `CWin32File`/`CPosixFile`，而 #99 方案 2 + 并发需要块位图与 N 个下载器，不是 Kodi 的顺序写。
//      磁盘实现改为自研的 `CBlockFileCache`（BlockFileCache.h/.cpp，AGPL-3.0-or-later）。
//   3. `CDoubleCache` 原样保留（对应 Kodi 的 READ_MULTI_STREAM 双缓冲；本工程暂不启用）。
//   4. 22.0 对齐（#138 S4c）：上游 CacheStrategy.h 的 diff 只是去掉 `CSimpleFileCache` 三个位置字段的
//      `volatile`（本工程未移植 `CSimpleFileCache`，磁盘缓存是自研 `CBlockFileCache`），
//      `CCacheStrategy`/`CDoubleCache` 接口无变化；CacheStrategy.cpp 无 diff。
#pragma once

#include "kodi/platform/Event.h"

#include <stdint.h>

#include <chrono>
#include <string>

namespace XFILE
{

#define CACHE_RC_OK 0
#define CACHE_RC_ERROR -1
#define CACHE_RC_WOULD_BLOCK -2
#define CACHE_RC_TIMEOUT -3

class IFile; // forward declaration

class CCacheStrategy
{
public:
  virtual ~CCacheStrategy();

  virtual int Open() = 0;
  virtual void Close() = 0;

  virtual size_t GetMaxWriteSize(const size_t& iRequestSize) = 0;
  virtual int WriteToCache(const char* pBuffer, size_t iSize) = 0;
  virtual int ReadFromCache(char* pBuffer, size_t iMaxSize) = 0;
  virtual int64_t WaitForData(uint32_t iMinAvail, std::chrono::milliseconds timeout) = 0;

  virtual int64_t Seek(int64_t iFilePosition) = 0;

  /*!
   \brief Reset cache position
   \param iSourcePosition position to reset to
   \return Whether a full reset was performed, or not (e.g. only cache swap)
   \sa CCacheStrategy
   */
  virtual bool Reset(int64_t iSourcePosition) = 0;

  virtual void EndOfInput(); // mark the end of the input stream so that Read will know when to return EOF
  virtual bool IsEndOfInput();
  virtual void ClearEndOfInput();

  virtual int64_t CachedDataEndPosIfSeekTo(int64_t iFilePosition) = 0;
  virtual int64_t CachedDataStartPos() = 0;
  virtual int64_t CachedDataEndPos() = 0;
  virtual bool IsCachedPosition(int64_t iFilePosition) = 0;

  virtual CCacheStrategy* CreateNew() = 0;

  CEvent m_space;

protected:
  bool m_bEndOfInput = false;
};

class CDoubleCache : public CCacheStrategy
{
public:
  explicit CDoubleCache(CCacheStrategy* impl);
  ~CDoubleCache() override;

  int Open() override;
  void Close() override;

  size_t GetMaxWriteSize(const size_t& iRequestSize) override;
  int WriteToCache(const char* pBuffer, size_t iSize) override;
  int ReadFromCache(char* pBuffer, size_t iMaxSize) override;
  int64_t WaitForData(uint32_t iMinAvail, std::chrono::milliseconds timeout) override;

  int64_t Seek(int64_t iFilePosition) override;
  bool Reset(int64_t iSourcePosition) override;
  void EndOfInput() override;
  bool IsEndOfInput() override;
  void ClearEndOfInput() override;

  int64_t CachedDataEndPosIfSeekTo(int64_t iFilePosition) override;
  int64_t CachedDataStartPos() override;
  int64_t CachedDataEndPos() override;
  bool IsCachedPosition(int64_t iFilePosition) override;

  CCacheStrategy* CreateNew() override;

protected:
  CCacheStrategy* m_pCache;
  CCacheStrategy* m_pCacheOld;
};

} // namespace XFILE
