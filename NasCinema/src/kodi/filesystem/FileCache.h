// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers filesystem/FileCache.h（GPL-2.0-or-later），归类 b。
//
// 补丁（相对 Kodi，逐条）：
//   1. `m_source` 由 `CFile m_source` 改为注入的 `std::unique_ptr<IFile>`（构造时传入）。
//      Kodi 的 CFile 在内部按 URL 建 CurlFile/Win32File…；本工程不做 VFS 整层，输入层是
//      CHttpInputStream —— 由 CHttpFileAdapter 实现 IFile，经构造注入（#99 方案）。
//   2. 配置对象 `FileCacheConfig`（memorySizeMB / readFactor / chunkSize）替代 Kodi 从
//      CServiceBroker/CSettings 读的 filecache.* 设置；默认值照 Kodi（16 MB / 自适应 / 256 KB）。
//   3. 新增 `Abort()`：把中止转发给内层源（同时置线程停止），让 `Close()` 不卡在 `Process()`
//      的 `m_source.Read` 上（2026-12-23 22:23 CloseFile 卡死的教训，docs/reference/28 第五节）。
//   4. `Exists/Stat` 两个依赖 CURL/__stat64 的 IFile 方法不再存在（IFile 切片已裁掉）。
//   5. 22.0 对齐（#138 S4c）：
//      · `IoControl` 参数改 `enum class IOControl`（见 IFileTypes.h）；
//      · 新增 22.0 的「源 seek 失败」显式状态 `m_seekError` / `m_sourcePositionValid`
//        （上游 FileCache.h:113-114：`DWORD m_seekError = 0;`、`std::atomic<bool> m_sourcePositionValid{true};`；
//         这里 m_seekError 用 uint32_t，在 Win32 上与 DWORD 等价）；
//      · 上游 22.0 把 `CFile m_source` 抽成 `IFileCacheSource` 接口（供测试注入假源）；本工程构造本来
//        就注入 `std::unique_ptr<IFile>`（补丁 1），角色等价，不再加一层。
// 其余字段与函数与 Kodi 22.0 一致。
#pragma once

#include "kodi/filesystem/CacheStrategy.h"
#include "kodi/filesystem/IFile.h"
#include "kodi/platform/CriticalSection.h"
#include "kodi/platform/Thread.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>

using namespace std::chrono_literals;

namespace XFILE
{

// Kodi 的 filecache.* 设置的替代（CSettings 不在本工程里）。
// 默认值照 Kodi 21.1 的 system/settings/settings.xml（filecache 分类）：
//   filecache.buffermode=4（NETWORK，http/https 走缓存）
//   filecache.memorysize=20（MB，环形缓冲 front 3/4 + back 1/4）
//   filecache.readfactor=400（固定 4.0x；自适应是选项里的 0，Kodi 默认不用）
//   filecache.chunksize=131072（128 KB；源 GetChunkSize() 更大时取源的，所以 HTTP 的 256 KB 优先）
//
// #99 方案 2 + 并发（2026-12-24 拍板）：memorySizeMB=0 时走磁盘块缓存（`CBlockFileCache`，
// 自研，见 BlockFileCache.h）：单文件 + 1 MB 块位图 + 2 个并发下载器 + 50 MB 预读窗口
// （参数照官方 APK fncache）。磁盘放在 `diskCacheDir`（UWP 传 LocalCacheFolder 下的子目录），
// 容量上限 `diskCacheMaxBytes`（默认 1 GB；Xbox 本地盘实测约 3.8 GB 就 ERROR_DISK_FULL）。
//
// 并发下载器需要多条独立连接：CFileCache 为第 2..N 个下载器调用 `extraSourceFactory`
// （有多个源时才发起并发；只给 1 个源时退化成单下载器）。
struct FileCacheConfig
{
  unsigned int memorySizeMB{20};
  int readFactor{400}; // x100；400 = 4.0x 固定；< 100 为自适应（Kodi 选项 0）
  int chunkSize{128 * 1024};
  // 磁盘缓存目录（UTF-8；memorySizeMB==0 时必填）与容量上限（字节；0 = 不限制）
  std::string diskCacheDir;
  uint64_t diskCacheMaxBytes{1024ull * 1024 * 1024};
  // 块大小（0 = 1 MB；自选值，官方 native 落盘块是 10 MB，见 BlockFileCache.h）
  uint32_t blockSize{0};
  // 并发下载器数（照官方 DEFAULT/NET_DISK profile 的 maxConcurrentDownloaders=2）
  uint32_t maxDownloaders{2};
  // 预读窗口（照官方 prefetchSizeBytes=52428800）
  uint64_t readAheadBytes{50ull * 1024 * 1024};
};

class CBlockFileCache; // forward declaration

class CFileCache : public IFile, public CThread
{
public:
  // 追加下载器源的工厂：第 2..N 个并发下载器各要一条独立连接（每条独立 IFile，已 Open）。
  // 为空或返回空 → 只用一个下载器（primary）。只在磁盘块缓存（memorySizeMB==0）路径使用。
  using ExtraSourceFactory = std::function<std::unique_ptr<IFile>()>;

  // source：内层源（已 open 或未 open 均可 —— Open(url) 时调用 source->Open(url)）
  explicit CFileCache(const unsigned int flags, std::unique_ptr<IFile> source,
                      const FileCacheConfig& config = FileCacheConfig{},
                      ExtraSourceFactory extraSourceFactory = nullptr);
  ~CFileCache() override;

  CFileCache(const CFileCache&) = delete;
  CFileCache& operator=(const CFileCache&) = delete;

  // CThread methods
  void Process() override;
  void OnExit() override;
  void StopThread(bool bWait = true) override;

  // IFile methods
  bool Open(const std::string& url) override;
  void Close() override;
  bool Exists(const std::string& url) override;

  ssize_t Read(void* lpBuf, size_t uiBufSize) override;

  int64_t Seek(int64_t iFilePosition, int iWhence = 0) override;
  int64_t GetPosition() override;
  int64_t GetLength() override;

  int IoControl(IOControl request, void* param) override;

  IFile* GetFileImp();

  const std::string GetProperty(FileProperty type, const std::string& name = "") const override;

  const std::vector<std::string> GetPropertyValues(FileProperty type,
                                                   const std::string& name = "") const override
  {
    return std::vector<std::string>();
  }

  // 打断在途的源读取（CHttpFileAdapter 转发到 CHttpInputStream::Abort）。
  // 不复位内部状态：调用后 Close() 收尾。
  void Abort();

  // 方案 2 + 并发（仅磁盘块缓存路径）：启动块缓存下载器。普通路径返回 false。
  bool StartBlockFill();

  // 诊断（自测用）：磁盘块缓存下载器数（非磁盘缓存路径返回 0）
  uint32_t GetDownloaderCount() const;

private:
  std::unique_ptr<CCacheStrategy> m_pCache;
  CBlockFileCache* m_blockCache{nullptr}; // m_pCache 为块缓存时的非拥有指针
  int m_seekPossible = 0;
  std::unique_ptr<IFile> m_source;
  ExtraSourceFactory m_extraSourceFactory;
  FileCacheConfig m_config;
  std::string m_sourcePath;
  CEvent m_seekEvent;
  CEvent m_seekEnded;
  int64_t m_nSeekResult = 0;
  uint32_t m_seekError = 0;                      // 22.0：源 seek 失败错误码（上游 DWORD m_seekError）
  std::atomic<bool> m_sourcePositionValid{true}; // 22.0：源位置是否可信（seek 失败后置 false）
  int64_t m_seekPos = 0;
  int64_t m_readPos = 0;
  int64_t m_writePos = 0;
  unsigned m_chunkSize = 0;
  uint32_t m_writeRate = 0;
  uint32_t m_writeRateActual = 0;
  uint32_t m_writeRateLowSpeed = 0;
  int64_t m_forwardCacheSize = 0;
  int64_t m_maxForward = 0;
  bool m_bFilling = false;
  std::atomic<int64_t> m_fileSize;
  unsigned int m_flags;
  CCriticalSection m_sync;
  std::chrono::milliseconds m_processWait{100ms};
};

} // namespace XFILE
