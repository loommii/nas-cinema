// SPDX-License-Identifier: AGPL-3.0-or-later
// 块级磁盘缓存（issue #99 方案 2 + 并发；自研 c 类，不是 Kodi 移植）。设计说明见 BlockFileCache.h。

#include "kodi/filesystem/BlockFileCache.h"

#include "kodi/platform/KodiLog.h"

#include <windows.h>

#include <algorithm>
#include <chrono>

using namespace XFILE;

using namespace std::chrono_literals;

namespace
{
// 同一块下载失败的重试上限（退避后重新领取源）；超过才放弃该块
constexpr int kMaxBlockRetries = 4;

std::wstring ToWidePath(std::string const& utf8)
{
  if (utf8.empty())
    return std::wstring();
  const int needed = ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()),
                                           nullptr, 0);
  if (needed <= 0)
    return std::wstring();
  std::wstring out(static_cast<size_t>(needed), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), out.data(), needed);
  return out;
}

// 未加锁的底层 IO：OVERLAPPED 偏移（AppContainer 里 SetFilePointerEx 被裁掉，见 FileInputStream.cpp）
bool FileReadAt(HANDLE h, int64_t offset, void* buf, DWORD want, DWORD& got)
{
  OVERLAPPED ov = {};
  ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFF);
  ov.OffsetHigh = static_cast<DWORD>((offset >> 32) & 0xFFFFFFFF);
  got = 0;
  return ::ReadFile(h, buf, want, &got, &ov) != FALSE;
}

bool FileWriteAt(HANDLE h, int64_t offset, void const* buf, DWORD want, DWORD& wrote)
{
  OVERLAPPED ov = {};
  ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFF);
  ov.OffsetHigh = static_cast<DWORD>((offset >> 32) & 0xFFFFFFFF);
  wrote = 0;
  return ::WriteFile(h, buf, want, &wrote, &ov) != FALSE;
}
} // namespace

CBlockFileCache::CBlockFileCache(std::string dir, uint64_t maxBytes, uint32_t blockSize)
  : m_dir(std::move(dir)),
    m_maxBytes(maxBytes ? maxBytes : kDefaultMaxBytes),
    m_blockSize(blockSize ? blockSize : kDefaultBlockSize)
{
  // 槽数 = 容量 / 块大小（1 GB → 1024 槽）；至少 2 槽
  m_numSlots = static_cast<uint32_t>(std::max<uint64_t>(2, m_maxBytes / m_blockSize));
  m_maxBytes = static_cast<uint64_t>(m_numSlots) * m_blockSize;
  m_slots.resize(m_numSlots);
}

CBlockFileCache::~CBlockFileCache()
{
  Close();
}

int CBlockFileCache::Open()
{
  Close();

  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_slots.assign(m_numSlots, Slot{});
    m_fileSize = -1;
    m_readPos = 0;
    m_aborted = false;
    m_stop = false;
    m_failed = false;
    m_running = false;
    m_blockFailures.clear();
    m_primary = nullptr;
    m_ownedSources.clear();
    m_workerSources.clear();
  }
  m_writeRate.store(0, std::memory_order_relaxed);
  m_rateStamp = std::chrono::steady_clock::now();
  m_ratePeriodBytes = 0;

  // 清掉上一次播放崩溃/被杀留下的残留文件（同目录 filecache-*.cache）。单播放器，
  // 同一时刻只有本实例在用这个目录；不清的话 Xbox 本地盘（实测 ~3.8 GB 满）会被残留吃满。
  {
    const std::wstring dirPattern = ToWidePath(m_dir) + L"\\filecache-*.cache";
    WIN32_FIND_DATAW fd = {};
    HANDLE find = ::FindFirstFileW(dirPattern.c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE)
    {
      do
      {
        const std::wstring stale = ToWidePath(m_dir) + L"\\" + fd.cFileName;
        ::DeleteFileW(stale.c_str());
      } while (::FindNextFileW(find, &fd));
      ::FindClose(find);
    }
  }

  const unsigned long long nonce =
      ::GetTickCount64() ^
      (static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(this)) << 13);
  m_filename = m_dir;
  if (!m_filename.empty() && m_filename.back() != '\\' && m_filename.back() != '/')
    m_filename += '\\';
  m_filename += "filecache-" + std::to_string(nonce) + ".cache";

  const std::wstring wide = ToWidePath(m_filename);
  if (wide.empty())
  {
    CLog::LogF(LOGERROR, "CBlockFileCache::{} - bad cache path", __FUNCTION__);
    m_filename.clear();
    return CACHE_RC_ERROR;
  }

  CREATEFILE2_EXTENDED_PARAMETERS ext = {};
  ext.dwSize = sizeof(ext);
  ext.dwFileAttributes = FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_NORMAL;
  HANDLE h = ::CreateFile2(wide.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, CREATE_ALWAYS,
                           &ext);
  if (h == INVALID_HANDLE_VALUE)
  {
    const DWORD err = ::GetLastError();
    CLog::LogF(LOGERROR, "CBlockFileCache::{} - Failed to create cache file \"{}\" ({})", __FUNCTION__,
               m_filename, static_cast<int>(err));
    m_filename.clear();
    return CACHE_RC_ERROR;
  }
  m_handle = h;

  CLog::LogF(LOGDEBUG,
             "CBlockFileCache::{} - using disk cache file {} maxBytes={} blockSize={} slots={}",
             __FUNCTION__, m_filename, m_maxBytes, m_blockSize, m_numSlots);
  return CACHE_RC_OK;
}

void CBlockFileCache::StopLocked()
{
  m_stop = true;
  m_aborted = true;
  m_cv.notify_all();
}

void CBlockFileCache::Abort()
{
  // 置停止位 + notify。在途的源读由调用方打断：primary 归 CFileCache（CFileCache::Abort
  // 经 CHttpFileAdapter::Abort 打断），自有源归本类（交给其 Close()，CHttpInputStream 的
  // Close 会取消在途操作）。这里不持锁调 Close：Close 可能等 WinRT 收尾。
  std::vector<IFile*> toClose;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    StopLocked();
    for (auto& src : m_ownedSources)
      toClose.push_back(src.get());
  }
  for (IFile* src : toClose)
    src->Close();
}

void CBlockFileCache::Close()
{
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    StopLocked();
  }
  // 打断自有源的在途读，再 join 下载器
  {
    std::vector<IFile*> toClose;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      for (auto& src : m_ownedSources)
        toClose.push_back(src.get());
    }
    for (IFile* src : toClose)
      src->Close();
  }
  std::vector<std::thread> workers;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    workers.swap(m_workers);
  }
  for (auto& t : workers)
  {
    if (t.joinable())
      t.join();
  }

  std::lock_guard<std::mutex> lock(m_mutex);
  m_ownedSources.clear();
  m_workerSources.clear();
  m_primary = nullptr;
  m_running = false;
  if (m_handle)
  {
    ::CloseHandle(static_cast<HANDLE>(m_handle));
    m_handle = nullptr;
  }
  if (!m_filename.empty())
  {
    const std::wstring wide = ToWidePath(m_filename);
    if (!wide.empty() && !::DeleteFileW(wide.c_str()))
    {
      CLog::LogF(LOGWARNING, "CBlockFileCache::{} - Failed to delete cache file \"{}\" ({})",
                 __FUNCTION__, m_filename, static_cast<int>(::GetLastError()));
    }
    m_filename.clear();
  }
}

bool CBlockFileCache::IsStopped()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_stop || m_aborted;
}

int64_t CBlockFileCache::FileSize() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_fileSize;
}

uint32_t CBlockFileCache::Downloaders() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return static_cast<uint32_t>(m_workers.size());
}

uint64_t CBlockFileCache::MaxForward() const
{
  // 预读窗口（官方 prefetchSizeBytes=50 MB），不能超过环形容量
  return std::min<uint64_t>(m_readAheadBytes, m_maxBytes);
}

void CBlockFileCache::AccountBytesLocked(size_t len)
{
  m_ratePeriodBytes += len;
  const auto now = std::chrono::steady_clock::now();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_rateStamp).count();
  if (ms >= 500)
  {
    m_writeRate.store(static_cast<uint32_t>(m_ratePeriodBytes * 1000 / static_cast<uint64_t>(ms)),
                      std::memory_order_relaxed);
    m_rateStamp = now;
    m_ratePeriodBytes = 0;
  }
}

int64_t CBlockFileCache::BlockEndLocked(int64_t block) const
{
  const int64_t blockStart = block * m_blockSize;
  int64_t end = blockStart + m_blockSize;
  if (m_fileSize > 0)
    end = std::min<int64_t>(end, m_fileSize);
  return end;
}

bool CBlockFileCache::IsCachedLocked(int64_t pos) const
{
  if (pos < m_readPos || pos >= m_readPos + static_cast<int64_t>(m_maxBytes))
    return false;
  const int64_t block = pos / m_blockSize;
  const Slot& slot = m_slots[static_cast<size_t>(block % m_numSlots)];
  if (slot.block != block)
    return false;
  return pos - block * m_blockSize < slot.bytesReady;
}

int64_t CBlockFileCache::ForwardBytesLocked(int64_t pos) const
{
  if (pos < m_readPos)
    return 0;
  const int64_t limit = m_readPos + static_cast<int64_t>(m_maxBytes);
  int64_t end = pos;
  while (end < limit)
  {
    // 已到文件末尾（长度已知）：到此为止。必须显式判断：末块不足一个块大小时
    // blockEnd == end，不 break 会在同一块上原地转圈（2026-12-24 实机卡死取证）。
    if (m_fileSize > 0 && end >= m_fileSize)
      break;
    const int64_t block = end / m_blockSize;
    const Slot& slot = m_slots[static_cast<size_t>(block % m_numSlots)];
    if (slot.block != block || slot.state == SlotState::Empty)
      break;
    const int64_t blockEnd = BlockEndLocked(block);
    if (blockEnd <= end)
      break;
    if (slot.state == SlotState::Ready)
    {
      if (slot.bytesReady < static_cast<uint32_t>(blockEnd - block * m_blockSize))
      {
        // 末块 EOF 提前结束：就绪到 bytesReady 为止，之后是文件末尾
        end = block * m_blockSize + slot.bytesReady;
        break;
      }
      end = blockEnd;
      continue;
    }
    // Writing：已落盘前缀可读
    const int64_t readyEnd = std::min<int64_t>(blockEnd, block * m_blockSize + slot.bytesReady);
    if (readyEnd > end)
      end = readyEnd;
    break;
  }
  return end - pos;
}

int64_t CBlockFileCache::EndIfSeekToLocked(int64_t pos) const
{
  return pos + ForwardBytesLocked(pos);
}

int64_t CBlockFileCache::CachedDataEndPosIfSeekTo(int64_t iFilePosition)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return EndIfSeekToLocked(iFilePosition);
}

int64_t CBlockFileCache::CachedDataStartPos()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_readPos;
}

int64_t CBlockFileCache::CachedDataEndPos()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_readPos + ForwardBytesLocked(m_readPos);
}

bool CBlockFileCache::IsCachedPosition(int64_t iFilePosition)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return IsCachedLocked(iFilePosition);
}

size_t CBlockFileCache::GetMaxWriteSize(const size_t& iRequestSize)
{
  return iRequestSize; // 顺序写路径不用（写入走下载器）
}

int CBlockFileCache::WriteToCache(const char* /*pBuffer*/, size_t /*iSize*/)
{
  return CACHE_RC_ERROR; // 顺序写路径不用
}

int CBlockFileCache::ReadFromCache(char* pBuffer, size_t iMaxSize)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!m_handle)
    return CACHE_RC_ERROR;
  if (iMaxSize == 0)
    return 0;
  if (m_stop || m_aborted)
    return 0; // 关闭/中止：按 EOF 收敛

  const int64_t pos = m_readPos;
  if (m_fileSize > 0 && pos >= m_fileSize)
    return 0; // 已到末尾
  if (m_failed)
    return 0; // 写盘失败：按 EOF 收敛

  const int64_t block = pos / m_blockSize;
  const Slot& slot = m_slots[static_cast<size_t>(block % m_numSlots)];
  if (slot.block != block || slot.bytesReady <= static_cast<uint32_t>(pos - block * m_blockSize))
  {
    if (BlockGaveUpLocked(block))
      return 0; // 该块重试耗尽：按 EOF 收敛（不无限等）
    return CACHE_RC_WOULD_BLOCK;
  }
  const uint32_t inBlock = static_cast<uint32_t>(pos - block * m_blockSize);
  const uint32_t avail = slot.bytesReady - inBlock;
  const size_t want = std::min<size_t>(iMaxSize, avail);
  // 环形槽位布局：文件内偏移 = 槽号 × 块大小 + 块内偏移（文件大小恒为上限）
  const int64_t fileOffset = static_cast<int64_t>(block % m_numSlots) * m_blockSize + inBlock;

  // 持锁读：块可能被其它下载器重新分配、偏移被覆盖（≤1 MB/次，读方本来就是瓶颈）
  DWORD got = 0;
  if (!FileReadAt(static_cast<HANDLE>(m_handle), fileOffset, pBuffer, static_cast<DWORD>(want), got))
  {
    CLog::LogF(LOGERROR, "CBlockFileCache::{} - <{}> Failed to read from cache at {} ({})",
               __FUNCTION__, m_filename, fileOffset, static_cast<int>(::GetLastError()));
    return CACHE_RC_ERROR;
  }
  if (got == 0)
    return CACHE_RC_WOULD_BLOCK;
  m_readPos += static_cast<int64_t>(got);
  return static_cast<int>(got);
}

int64_t CBlockFileCache::WaitForData(uint32_t iMinAvail, std::chrono::milliseconds timeout)
{
  std::unique_lock<std::mutex> lock(m_mutex);
  if (timeout.count() == 0)
    return ForwardBytesLocked(m_readPos); // 非阻塞查询（IoControl 状态用）
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (true)
  {
    const int64_t avail = ForwardBytesLocked(m_readPos);
    if (avail >= static_cast<int64_t>(iMinAvail) && avail > 0)
      return avail;
    // 中止 / 停止 / 文件末尾 / 写盘失败 / 当前块失败 → 返回现有量（Read 侧会返回 0 = EOF）
    if (m_aborted || m_stop || m_failed)
      return avail;
    if (m_fileSize > 0 && m_readPos + avail >= m_fileSize)
      return avail;
    const int64_t block = m_readPos / m_blockSize;
    if (BlockGaveUpLocked(block))
      return avail;
    if (std::chrono::steady_clock::now() >= deadline)
      return avail > 0 ? avail : CACHE_RC_TIMEOUT;

    // 短轮询：下载器写块过程中 notify，前缀可读也要及时被读到
    m_cv.wait_for(lock, 20ms);
  }
}

int64_t CBlockFileCache::Seek(int64_t iFilePosition)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (iFilePosition < 0)
  {
    m_cv.notify_all();
    return CACHE_RC_ERROR;
  }
  if (m_fileSize > 0 && iFilePosition > m_fileSize)
    iFilePosition = m_fileSize;
  m_readPos = iFilePosition;
  // 用户主动 seek 是「重试」意图：清掉放弃/重试表，失败块重新给下载器机会
  // （否则某一处 4 次失败后，seek 回来仍直接按 EOF 收敛）。
  m_blockFailures.clear();
  m_cv.notify_all(); // 读指针变了：窗口重新规划
  return iFilePosition;
}

bool CBlockFileCache::Reset(int64_t iSourcePosition)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (iSourcePosition < 0)
  {
    m_cv.notify_all();
    return false;
  }
  m_readPos = iSourcePosition;
  m_cv.notify_all();
  return false; // 不清已缓存块：它们仍按块号命中
}

CCacheStrategy* CBlockFileCache::CreateNew()
{
  return new CBlockFileCache(m_dir, m_maxBytes, m_blockSize);
}

void CBlockFileCache::StartFill(IFile* primary, std::vector<std::unique_ptr<IFile>> extraSources,
                                int64_t fileSize, uint64_t readAheadBytes)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_running || m_stop)
    return;
  m_primary = primary;
  if (fileSize > 0)
    m_fileSize = fileSize;
  m_readAheadBytes = readAheadBytes ? readAheadBytes : kDefaultReadAheadBytes;

  m_workerSources.clear();
  m_workerSources.push_back(primary);
  for (auto& src : extraSources)
  {
    if (src)
      m_workerSources.push_back(src.get());
  }
  m_ownedSources = std::move(extraSources);
  m_running = true;

  for (size_t i = 0; i < m_workerSources.size(); ++i)
  {
    IFile* stream = m_workerSources[i];
    m_workers.emplace_back([this, stream] { DownloaderLoop(stream); });
  }
  CLog::LogF(LOGDEBUG, "CBlockFileCache::{} - started {} downloaders (readAhead={})", __FUNCTION__,
             static_cast<int>(m_workerSources.size()), readAheadBytes);
}

bool CBlockFileCache::ClaimBlockLocked(int64_t& block, uint64_t& gen)
{
  if (m_stop || m_aborted || m_failed)
    return false;

  // 预读窗口：[readPos, readPos + readAhead)，不超过环形容量；未定长时按窗口走
  const int64_t windowEnd = m_readPos + static_cast<int64_t>(MaxForward());
  const int64_t limit = (m_fileSize > 0) ? std::min<int64_t>(windowEnd, m_fileSize) : windowEnd;
  const int64_t startBlock = m_readPos / m_blockSize;
  const int64_t endBlock = (limit + m_blockSize - 1) / m_blockSize;

  // 窗口内块数不超过槽数：保证窗口内的块各占唯一槽，不会覆盖还没读的块
  // （读指针未按块对齐时窗口可能多跨 1 块，按块向下对齐）。
  int64_t lastBlock = std::min<int64_t>(endBlock, startBlock + static_cast<int64_t>(m_numSlots));

  for (int64_t b = startBlock; b < lastBlock; ++b)
  {
    const auto failure = m_blockFailures.find(b);
    if (failure != m_blockFailures.end())
    {
      if (failure->second.count >= kMaxBlockRetries)
        continue; // 重试耗尽：放弃该块（读侧按 EOF 收敛）
      if (std::chrono::steady_clock::now() < failure->second.retryAfter)
        continue; // 退避中
    }
    Slot& slot = m_slots[static_cast<size_t>(b % m_numSlots)];
    if (slot.block == b && (slot.state == SlotState::Ready || slot.state == SlotState::Writing))
      continue; // 已在缓存或正在下载
    if (slot.state == SlotState::Writing)
      continue; // 槽正被另一块写（同余块碰撞）：等它收尾再重试
    // 该槽空闲，或被旧块占着（Ready/Empty）→ 重新分配给块 b（窗口滑动 / 对应 BLOCK_LRU）
    slot.block = b;
    slot.state = SlotState::Writing;
    slot.bytesReady = 0;
    ++slot.gen;
    block = b;
    gen = slot.gen;
    return true;
  }
  return false;
}

void CBlockFileCache::FinishBlockLocked(int64_t block, uint64_t gen, bool ok, uint32_t bytes,
                                        bool hitEof)
{
  Slot& slot = m_slots[static_cast<size_t>(block % m_numSlots)];
  if (slot.block != block || slot.gen != gen)
    return; // 已被别的下载器重新分配

  if (ok)
  {
    slot.state = SlotState::Ready;
    slot.bytesReady = bytes;
    m_blockFailures.erase(block);
    if (hitEof)
    {
      slot.block = block;
      m_fileSize = block * m_blockSize + bytes;
    }
  }
  else
  {
    // 失败：块作废、进重试表（退避 300 ms × 次数，封顶 2 s）；重试到 kMaxBlockRetries 次还
    // 失败读侧才按 EOF 收敛。一次 403 就永久判死会让整段播放提前结束（2026-12-24 实测）。
    BlockFailure& failure = m_blockFailures[block];
    ++failure.count;
    const auto backoff = std::min<int>(2000, 300 * failure.count);
    failure.retryAfter = std::chrono::steady_clock::now() + std::chrono::milliseconds(backoff);
    slot.block = -1;
    slot.state = SlotState::Empty;
    slot.bytesReady = 0;
  }
  m_cv.notify_all();
}

bool CBlockFileCache::BlockGaveUpLocked(int64_t block) const
{
  const auto it = m_blockFailures.find(block);
  return it != m_blockFailures.end() && it->second.count >= kMaxBlockRetries;
}

bool CBlockFileCache::WriteBlockData(int64_t block, uint64_t gen, uint32_t offsetInBlock,
                                     const char* data, size_t len)
{
  HANDLE h = nullptr;
  int64_t fileOffset = 0;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stop || m_aborted)
      return false;
    Slot& slot = m_slots[static_cast<size_t>(block % m_numSlots)];
    if (slot.block != block || slot.gen != gen || slot.state != SlotState::Writing)
      return false; // 已被弃用
    h = static_cast<HANDLE>(m_handle);
    // 环形槽位布局：文件内偏移 = 槽号 × 块大小 + 块内偏移
    fileOffset = static_cast<int64_t>(block % m_numSlots) * m_blockSize + offsetInBlock;
  }

  DWORD wrote = 0;
  if (!h || !FileWriteAt(h, fileOffset, data, static_cast<DWORD>(len), wrote) || wrote != len)
  {
    CLog::LogF(LOGERROR, "CBlockFileCache::{} - <{}> Failed to write to cache at {} ({})",
               __FUNCTION__, m_filename, fileOffset, static_cast<int>(::GetLastError()));
    std::lock_guard<std::mutex> lock(m_mutex);
    m_failed = true; // 写盘失败（含磁盘满）：停全部下载器，读侧按已有数据/EOF 收敛
    m_cv.notify_all();
    return false;
  }

  std::lock_guard<std::mutex> lock(m_mutex);
  Slot& slot = m_slots[static_cast<size_t>(block % m_numSlots)];
  if (slot.block != block || slot.gen != gen || slot.state != SlotState::Writing)
    return false;
  slot.bytesReady = std::max(slot.bytesReady, offsetInBlock + static_cast<uint32_t>(wrote));
  AccountBytesLocked(wrote);
  m_cv.notify_all(); // 读侧：已落盘前缀可读
  return true;
}

void CBlockFileCache::DownloadBlock(IFile* stream, std::vector<char>& buffer, int64_t block,
                                    uint64_t gen)
{
  const int64_t blockStart = block * m_blockSize;
  int64_t blockEnd = blockStart + m_blockSize;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_fileSize > 0)
      blockEnd = std::min<int64_t>(blockEnd, m_fileSize);
  }
  const int64_t wantTotal = blockEnd - blockStart;
  if (wantTotal <= 0)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    FinishBlockLocked(block, gen, true, 0, false);
    return;
  }

  if (stream->Seek(blockStart, SEEK_SET) != blockStart)
  {
    CLog::LogF(LOGERROR, "CBlockFileCache::{} - <{}> source seek to {} failed", __FUNCTION__,
               m_filename, blockStart);
    std::lock_guard<std::mutex> lock(m_mutex);
    FinishBlockLocked(block, gen, false, 0, false);
    return;
  }

  uint32_t done = 0;
  bool hitEof = false;
  while (done < wantTotal)
  {
    if (IsStopped())
      return; // 关闭/中止：块留在 Writing，不再收尾（Close 后整个对象作废）
    const size_t want = std::min<size_t>(buffer.size(), static_cast<size_t>(wantTotal - done));
    const ssize_t got = stream->Read(buffer.data(), want);
    if (got < 0)
    {
      if (IsStopped())
        return;
      CLog::LogF(LOGERROR, "CBlockFileCache::{} - <{}> source read failed at {}", __FUNCTION__,
                 m_filename, blockStart + done);
      std::lock_guard<std::mutex> lock(m_mutex);
      FinishBlockLocked(block, gen, false, 0, false);
      return;
    }
    if (got == 0)
    {
      hitEof = true;
      break;
    }
    if (!WriteBlockData(block, gen, done, buffer.data(), static_cast<size_t>(got)))
      return;
    done += static_cast<uint32_t>(got);
  }

  std::lock_guard<std::mutex> lock(m_mutex);
  FinishBlockLocked(block, gen, true, done, hitEof);
}

void CBlockFileCache::DownloaderLoop(IFile* stream)
{
  std::vector<char> buffer(static_cast<size_t>(m_blockSize));

  while (true)
  {
    int64_t block = -1;
    uint64_t gen = 0;
    {
      std::unique_lock<std::mutex> lock(m_mutex);
      if (!ClaimBlockLocked(block, gen))
      {
        if (m_stop || m_aborted || m_failed)
          break;
        // 窗口内已无缺块：等读指针前移 / seek 唤醒（也等 50 ms 兜底）
        m_cv.wait_for(lock, 50ms);
        continue;
      }
    }
    DownloadBlock(stream, buffer, block, gen);
  }
}
