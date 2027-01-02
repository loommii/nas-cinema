// SPDX-License-Identifier: AGPL-3.0-or-later
// 块级磁盘缓存（issue #99 方案 2 + 并发；自研 c 类，不是 Kodi 移植）。
//
// Kodi 的 CSimpleFileCache 是单线程顺序写（write 指针只增不减）、没有块位图，多个下载器没法
// 并行写同一文件的不同区间；方案 2 要的是「单文件 + 块位图 + N 个下载器」，所以单独做一个。
//
// 结构（并发参数参考官方 APK fncache，出处 tmp/参考项目/_jadx，见 #99 评论）：
//   · 单文件 filecache-<nonce>.cache，目录由调用方给（UWP 是 LocalCacheFolder\player_cache），
//     关流删除；容量上限 1 GB（Xbox 本地盘实测约 3.8 GB 就 ERROR_DISK_FULL，官方无配额 API）。
//   · 固定块 1 MB（自选值：官方 `cacheFileMaxSizeBytes=1048576` 只是 toString 里的写死串，
//     native 落盘块是 10 MB 段；这里取 1 MB 是为了 50 MB 窗口下的淘汰粒度与内存预算）；
//     **环形槽位布局**：槽号 = 媒体块号 %
//     槽数，槽数 = 上限 / 块大小（1 GB → 1024 槽），文件内偏移 = 槽号 × 块大小 + 块内偏移
//     （文件大小恒为 上限；旧块被覆盖即窗口滑动，对应官方 BLOCK_LRU）。每槽只记「持有的
//     媒体块 + Empty/Writing/Ready + 已就绪字节数 + 代数」（块位图）。
//   · 2 个下载线程（官方 DEFAULT/NET_DISK profile 的 maxConcurrentDownloaders=2；
//     CONSERVATIVE 才是 1），按 RANGED 顺序（从读指针所在块向前）领取缺块，各自用独立的
//     IFile 源按偏移下载整块（每个源对应一条独立 HTTP 连接）。
//   · 预读窗口 50 MB（官方 prefetchSizeBytes=52428800）：只领取窗口内的块，窗口满了下载器
//     等待；读指针前移 / seek 时唤醒。官方对播放流不限速（sn0.J0(0)=0），这里同样不限速。
//
// 与 Kodi CFileCache 的协作约定（FileCache.cpp 里按动态类型分派）：
//   · 顺序写接口（GetMaxWriteSize / WriteToCache）不用：写入走私有下载线程；
//   · ReadFromCache 只读已就绪的块、不阻塞（未就绪返回 CACHE_RC_WOULD_BLOCK），等待由
//     WaitForData 做（最长 10 s，超时返回 CACHE_RC_TIMEOUT；中止后返回 0 按 EOF 收敛）；
//   · Seek 在 [0, 长度] 内总是成功：不向源登记 seek，缺的块交给下载器。
#pragma once

#include "kodi/filesystem/CacheStrategy.h"
#include "kodi/filesystem/IFile.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace XFILE
{

class CBlockFileCache : public CCacheStrategy
{
public:
  static constexpr uint64_t kDefaultMaxBytes = 1024ull * 1024 * 1024;      // 1 GB（拍板值）
  static constexpr uint32_t kDefaultBlockSize = 1024 * 1024;                // 自选 1 MB 块（非官方出处）
  static constexpr uint32_t kDefaultDownloaders = 2;                        // 官方 maxConcurrentDownloaders
  static constexpr uint64_t kDefaultReadAheadBytes = 50ull * 1024 * 1024;   // 官方 prefetchSizeBytes

  // dir：缓存目录（UTF-8，需已存在）；maxBytes：容量上限（0 = 默认 1 GB）；
  // blockSize：块大小（0 = 默认 1 MB）
  CBlockFileCache(std::string dir, uint64_t maxBytes, uint32_t blockSize);
  ~CBlockFileCache() override;

  // ---- CCacheStrategy：只实现读侧与状态，顺序写接口不用 ----
  int Open() override;
  void Close() override;

  size_t GetMaxWriteSize(const size_t& iRequestSize) override;
  int WriteToCache(const char* pBuffer, size_t iSize) override;
  int ReadFromCache(char* pBuffer, size_t iMaxSize) override;
  int64_t WaitForData(uint32_t iMinAvail, std::chrono::milliseconds timeout) override;

  int64_t Seek(int64_t iFilePosition) override;
  bool Reset(int64_t iSourcePosition) override;

  int64_t CachedDataEndPosIfSeekTo(int64_t iFilePosition) override;
  int64_t CachedDataStartPos() override;
  int64_t CachedDataEndPos() override;
  bool IsCachedPosition(int64_t iFilePosition) override;

  CCacheStrategy* CreateNew() override;

  // ---- 方案 2 + 并发：启动下载器 ----
  // primary：第一个下载器用的源（由 CFileCache 持有，已 Open）；extraSources：第 2..N 个
  // 下载器各自的独立源（CBlockFileCache 接管所有权；为空 → 单下载器）。
  // fileSize：源长度（-1 = 未知，下载器读到 EOF 时确定）。必须在 Open() 之后调用一次。
  void StartFill(IFile* primary, std::vector<std::unique_ptr<IFile>> extraSources, int64_t fileSize,
                 uint64_t readAheadBytes);
  // 置停止位并关闭自有源（打断其上的在途读；primary 由调用方 CFileCache::Abort 打断）。
  // 不 join；Close() 负责 join。可从任意线程调用。
  void Abort();

  int64_t FileSize() const;
  uint32_t WriteRate() const { return m_writeRate.load(std::memory_order_relaxed); }
  uint32_t Downloaders() const;
  // SCacheStatus::maxforward 用：预读窗口，不超过环形容量
  uint64_t MaxForward() const;

private:
  enum class SlotState : uint8_t
  {
    Empty,
    Writing,
    Ready,
  };
  struct Slot
  {
    int64_t block{-1};      // 该槽当前对应的媒体块号（-1 = 空）
    SlotState state{SlotState::Empty};
    uint32_t bytesReady{0}; // 有效字节数（Ready 时才有意义；末块可能小于块大小）
    uint64_t gen{0};        // 分配代数：每次重分配 +1，旧写入者凭代数识别自己被弃用
  };

  // 以下 *Locked 都要求调用方已持有 m_mutex
  int64_t BlockEndLocked(int64_t block) const;
  bool ClaimBlockLocked(int64_t& block, uint64_t& gen);
  bool BlockGaveUpLocked(int64_t block) const;
  int64_t ForwardBytesLocked(int64_t pos) const;
  bool IsCachedLocked(int64_t pos) const;
  int64_t EndIfSeekToLocked(int64_t pos) const;
  void FinishBlockLocked(int64_t block, uint64_t gen, bool ok, uint32_t bytes, bool hitEof);
  void AccountBytesLocked(size_t len);
  void StopLocked();

  void DownloaderLoop(IFile* stream);
  void DownloadBlock(IFile* stream, std::vector<char>& buffer, int64_t block, uint64_t gen);
  bool WriteBlockData(int64_t block, uint64_t gen, uint32_t offsetInBlock, const char* data, size_t len);
  bool IsStopped();

  std::string m_dir;
  std::string m_filename; // 完整 UTF-8 路径
  uint64_t m_maxBytes;
  uint32_t m_blockSize;
  uint32_t m_numSlots;
  uint64_t m_readAheadBytes{kDefaultReadAheadBytes};
  void* m_handle{nullptr}; // HANDLE（头文件里避免 include windows.h）

  mutable std::mutex m_mutex;
  std::condition_variable m_cv;
  std::vector<Slot> m_slots;
  int64_t m_fileSize{-1};
  int64_t m_readPos{0};
  bool m_aborted{false};
  bool m_stop{false};
  bool m_failed{false};
  bool m_running{false};
  // 块下载失败的重试表：同一块失败后隔一段时间再领（2026-12-24 实测：media/range 偶发
  // 403 一次就把块永久判死 → ffmpeg 读到 0 字节即 EOF）；达到上限才放弃（读侧按 EOF 收敛）。
  struct BlockFailure
  {
    int count{0};
    std::chrono::steady_clock::time_point retryAfter{};
  };
  std::map<int64_t, BlockFailure> m_blockFailures;

  IFile* m_primary{nullptr};
  std::vector<std::unique_ptr<IFile>> m_ownedSources;
  std::vector<IFile*> m_workerSources;
  std::vector<std::thread> m_workers;

  // 速率统计（SCacheStatus::currate）：每 ≥500 ms 刷新一次「本周期字节 / 周期时长」
  std::atomic<uint32_t> m_writeRate{0};
  std::chrono::steady_clock::time_point m_rateStamp{};
  uint64_t m_ratePeriodBytes{0};
};

} // namespace XFILE
