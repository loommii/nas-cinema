// SPDX-License-Identifier: AGPL-3.0-or-later
// Kodi 缓存三件套（FileCache/CircularCache/CacheStrategy，issue #99）的桌面自测。
// 用内存假源（IFile）驱动，覆盖：读全量、seek（缓存内/缓存外）、后台预取、EOF、
// Abort+Close 不死锁、SetReadRate 限速、SCacheStatus 字段。
//
// 用法：NasCinema\src\kodi\filesystem\selfcheck\run-selfcheck.cmd
#ifdef FNT_CACHE_SELFCHECK_MAIN

#include "kodi/filesystem/CacheStrategy.h"
#include "kodi/filesystem/CircularCache.h"
#include "kodi/filesystem/FileCache.h"
#include "kodi/filesystem/IFile.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// 桌面自测里 Log.cpp（UWP 版）不能编：它用 winrt 拿 LocalState 路径。这里给同名桩。
namespace FnTv
{
void Log(char const* fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  std::vfprintf(stdout, fmt, args);
  va_end(args);
}

void LogW(std::wstring const& s)
{
  std::wprintf(L"%ls", s.c_str());
}
} // namespace FnTv

namespace
{
std::wstring ToWide(std::string const& utf8)
{
  if (utf8.empty())
    return std::wstring();
  const int needed = ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0)
    return std::wstring();
  std::wstring out(static_cast<size_t>(needed), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), out.data(), needed);
  return out;
}

int g_failures = 0;

void Check(bool condition, const char* what)
{
  std::printf("%s %s\n", condition ? "[PASS]" : "[FAIL]", what);
  if (!condition)
    ++g_failures;
}

// 内存假源：可读、可 seek、可限速（记录每次读的耗时）。
// 共享计数可跨多个实例（并发下载器各一条源），用来验证「多个下载器都真的读了」。
struct SharedReadStats
{
  std::atomic<int> readers{0};    // 实际读过字节的源数（按实例登记）
  std::atomic<int> totalReads{0};
  std::atomic<int> maxConcurrent{0};
  std::atomic<int> active{0};     // 当前正在 Read 的线程数
};

class CMemorySource : public XFILE::IFile
{
public:
  explicit CMemorySource(size_t size, SharedReadStats* stats = nullptr, int readDelayMs = 0)
    : m_data(size), m_stats(stats), m_readDelayMs(readDelayMs)
  {
    for (size_t i = 0; i < size; ++i)
      m_data[i] = static_cast<uint8_t>((i * 31 + 7) & 0xff);
  }

  bool Open(const std::string&) override
  {
    m_pos = 0;
    return true;
  }
  bool Exists(const std::string&) override { return true; }

  ssize_t Read(void* bufPtr, size_t bufSize) override
  {
    ++m_reads;
    if (m_stats)
    {
      const int now = ++m_stats->active;
      int prev = m_stats->maxConcurrent.load();
      while (now > prev && !m_stats->maxConcurrent.compare_exchange_weak(prev, now))
        ;
      if (m_reads == 1)
        ++m_stats->readers;
    }
    struct ActiveGuard
    {
      SharedReadStats* stats;
      ~ActiveGuard()
      {
        if (stats)
          --stats->active;
      }
    } guard{m_stats};
    if (m_readDelayMs > 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(m_readDelayMs));
    if (m_aborted)
      return -1;
    if (m_pos >= static_cast<int64_t>(m_data.size()))
      return 0;
    const size_t n = std::min<size_t>(bufSize, m_data.size() - static_cast<size_t>(m_pos));
    std::memcpy(bufPtr, m_data.data() + m_pos, n);
    m_pos += static_cast<int64_t>(n);
    if (m_stats)
      m_stats->totalReads += static_cast<int>(n);
    return static_cast<ssize_t>(n);
  }

  int64_t Seek(int64_t pos, int whence = 0) override
  {
    int64_t target = pos;
    if (whence == SEEK_CUR)
      target = m_pos + pos;
    else if (whence == SEEK_END)
      target = static_cast<int64_t>(m_data.size()) + pos;
    if (target < 0)
      target = 0;
    if (target > static_cast<int64_t>(m_data.size()))
      target = static_cast<int64_t>(m_data.size());
    m_pos = target;
    return m_pos;
  }

  int64_t GetPosition() override { return m_pos; }
  int64_t GetLength() override { return static_cast<int64_t>(m_data.size()); }
  void Close() override { m_pos = 0; }

  int GetChunkSize() override { return 64 * 1024; }

  int IoControl(XFILE::EIoControl request, void* param) override
  {
    if (request == XFILE::IOCTRL_SEEK_POSSIBLE)
      return 1;
    if (request == XFILE::IOCTRL_CACHE_SETRATE)
    {
      m_rate = *static_cast<uint32_t*>(param);
      return 0;
    }
    return -1;
  }

  void Abort() { m_aborted = true; }
  int Reads() const { return m_reads; }

private:
  std::vector<uint8_t> m_data;
  SharedReadStats* m_stats{nullptr};
  int m_readDelayMs{0};
  int64_t m_pos{0};
  uint32_t m_rate{0};
  std::atomic<bool> m_aborted{false};
  std::atomic<int> m_reads{0};
};
} // namespace

int main()
{
  const size_t kSize = 4 * 1024 * 1024;

  // 1) 全量读取 + 字节一致
  {
    auto src = std::make_unique<CMemorySource>(kSize);
    auto* srcRaw = src.get();
    XFILE::CFileCache cache(XFILE::READ_AUDIO_VIDEO, std::move(src));
    Check(cache.Open("memory://test"), "Open");
    Check(cache.GetLength() == static_cast<int64_t>(kSize), "GetLength");

    std::vector<uint8_t> got(kSize);
    size_t done = 0;
    while (done < kSize)
    {
      const ssize_t n = cache.Read(got.data() + done, kSize - done);
      if (n <= 0)
        break;
      done += static_cast<size_t>(n);
    }
    bool same = done == kSize;
    for (size_t i = 0; same && i < kSize; ++i)
      same = got[i] == static_cast<uint8_t>((i * 31 + 7) & 0xff);
    Check(same, "read all bytes match");
    Check(srcRaw->Reads() > 0, "source was read by background thread");
    cache.Close();
  }

  // 2) Seek：缓存内（回到已缓存区域）+ 缓存外（触发后台 seek）
  {
    auto src = std::make_unique<CMemorySource>(kSize);
    XFILE::CFileCache cache(XFILE::READ_AUDIO_VIDEO, std::move(src));
    Check(cache.Open("memory://seek"), "Open(seek)");
    uint8_t buf[4096];
    for (int i = 0; i < 4; ++i)
    {
      if (cache.Seek(0, SEEK_SET) < 0)
        break;
      const ssize_t n = cache.Read(buf, sizeof(buf));
      if (n <= 0)
        break;
    }
    const int64_t pos = cache.Seek(kSize - 1000, SEEK_SET);
    Check(pos == static_cast<int64_t>(kSize - 1000), "seek to tail");
    const ssize_t n = cache.Read(buf, sizeof(buf));
    Check(n > 0, "read after tail seek");
    cache.Close();
  }

  // 3) 状态查询 + 限速接口
  {
    auto src = std::make_unique<CMemorySource>(kSize);
    XFILE::CFileCache cache(XFILE::READ_AUDIO_VIDEO, std::move(src));
    Check(cache.Open("memory://status"), "Open(status)");
    XFILE::SCacheStatus st{};
    Check(cache.IoControl(XFILE::IOCTRL_CACHE_STATUS, &st) == 0, "cache status IoControl");
    Check(st.maxforward > 0, "maxforward > 0");
    uint32_t rate = 1024 * 1024;
    Check(cache.IoControl(XFILE::IOCTRL_CACHE_SETRATE, &rate) == 0, "set rate IoControl");
    cache.Close();
  }

  // 4) Abort + Close 不能死锁（源卡住时后台线程在 Read 里；Abort 后必须尽快返回）
  {
    auto src = std::make_unique<CMemorySource>(kSize);
    auto* srcRaw = src.get();
    XFILE::CFileCache cache(XFILE::READ_AUDIO_VIDEO, std::move(src));
    Check(cache.Open("memory://abort"), "Open(abort)");
    srcRaw->Abort();
    const auto t0 = std::chrono::steady_clock::now();
    cache.StopThread(true);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    Check(ms < 3000, "StopThread after abort returns quickly");
    cache.Close();
  }

  // 5) 磁盘块缓存（#99 方案 2 + 并发）：CBlockFileCache + 4 MB 上限（4 槽 × 1 MB）+ 2 下载器
  //    用 8 MB 源验证「窗口滑动、旧块被覆盖、读侧不回退」；源比上限大 → 会在槽里绕一圈。
  {
    wchar_t tmpDir[MAX_PATH] = {};
    const DWORD n = ::GetTempPathW(MAX_PATH, tmpDir);
    std::string dir = "tmp\\issue99\\cache-selfcheck";
    if (n > 0 && n < MAX_PATH)
    {
      const int len = ::WideCharToMultiByte(CP_UTF8, 0, tmpDir, -1, nullptr, 0, nullptr, nullptr);
      if (len > 1)
      {
        dir.assign(static_cast<size_t>(len - 1), '\0');
        ::WideCharToMultiByte(CP_UTF8, 0, tmpDir, -1, dir.data(), len, nullptr, nullptr);
        while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/'))
          dir.pop_back();
        dir += "\\fncache-selfcheck";
      }
    }
    const std::wstring wdir = ToWide(dir);
    ::CreateDirectoryW(wdir.c_str(), nullptr);

    const size_t kDiskSize = 8 * 1024 * 1024;
    XFILE::FileCacheConfig cfg;
    cfg.memorySizeMB = 0;                     // → CBlockFileCache
    cfg.diskCacheDir = dir;
    cfg.diskCacheMaxBytes = 4 * 1024 * 1024;  // 4 MB 上限（4 槽 × 1 MB 块）
    cfg.blockSize = 1024 * 1024;              // 自选 1 MB 块（非官方出处）
    cfg.maxDownloaders = 2;                   // 照官方 maxConcurrentDownloaders=2

    SharedReadStats stats;
    auto src = std::make_unique<CMemorySource>(kDiskSize, &stats, 5);
    auto factory = [kDiskSize, &stats]() -> std::unique_ptr<XFILE::IFile> {
      return std::make_unique<CMemorySource>(kDiskSize, &stats, 5);
    };
    XFILE::CFileCache cache(XFILE::READ_AUDIO_VIDEO, std::move(src), cfg, factory);
    Check(cache.Open("disk://test"), "disk Open");
    Check(cache.GetLength() == static_cast<int64_t>(kDiskSize), "disk GetLength");
    Check(cache.GetDownloaderCount() == 2, "disk 2 concurrent downloaders (official maxConcurrentDownloaders)");

    std::vector<uint8_t> got(kDiskSize);
    size_t done = 0;
    while (done < kDiskSize)
    {
      const ssize_t r = cache.Read(got.data() + done, kDiskSize - done);
      if (r <= 0)
        break;
      done += static_cast<size_t>(r);
    }
    bool same = done == kDiskSize;
    for (size_t i = 0; same && i < kDiskSize; ++i)
      same = got[i] == static_cast<uint8_t>((i * 31 + 7) & 0xff);
    Check(same, "disk read all bytes match (window slides 8MB over 4MB)");
    Check(stats.readers.load() == 2, "both downloaders read from source");

    // 磁盘缓存文件在缓存中存在、大小不超过上限、Close 后删除
    WIN32_FIND_DATAW fd = {};
    const std::wstring pattern = wdir + L"\\filecache-*.cache";
    HANDLE hFind = ::FindFirstFileW(pattern.c_str(), &fd);
    Check(hFind != INVALID_HANDLE_VALUE, "disk cache file created in LocalCache dir");
    if (hFind != INVALID_HANDLE_VALUE)
      ::FindClose(hFind);
    const std::wstring cacheFile = wdir + L"\\" + fd.cFileName;
    LARGE_INTEGER fileSize = {};
    HANDLE hFile = ::CreateFileW(cacheFile.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool sizeOk = hFile != INVALID_HANDLE_VALUE && ::GetFileSizeEx(hFile, &fileSize) &&
                        fileSize.QuadPart <= static_cast<LONGLONG>(cfg.diskCacheMaxBytes);
    if (hFile != INVALID_HANDLE_VALUE)
      ::CloseHandle(hFile);
    Check(sizeOk, "disk cache file size <= maxBytes (ring slots)");
    cache.Close();
    hFind = ::FindFirstFileW(pattern.c_str(), &fd);
    Check(hFind == INVALID_HANDLE_VALUE, "disk cache file deleted on Close");
    if (hFind != INVALID_HANDLE_VALUE)
      ::FindClose(hFind);
  }

  // 6) 磁盘块缓存 seek（缓存内）+ 状态接口 + 窗口滑动下 seek 到远处（已覆盖块重新下载）
  {
    const std::wstring wdir2 = ToWide("tmp\\issue99\\cache-selfcheck");
    ::CreateDirectoryW(wdir2.c_str(), nullptr);
    XFILE::FileCacheConfig cfg;
    cfg.memorySizeMB = 0;
    cfg.diskCacheDir = "tmp\\issue99\\cache-selfcheck";
    cfg.diskCacheMaxBytes = 4 * 1024 * 1024; // 4 槽
    cfg.blockSize = 1024 * 1024;
    const size_t kBig = 8 * 1024 * 1024;
    auto factory = [kBig]() -> std::unique_ptr<XFILE::IFile> {
      return std::make_unique<CMemorySource>(kBig);
    };
    auto src = std::make_unique<CMemorySource>(kBig);
    XFILE::CFileCache cache(XFILE::READ_AUDIO_VIDEO, std::move(src), cfg, factory);
    Check(cache.Open("disk://seek"), "disk Open(seek)");
    uint8_t buf[4096];
    const ssize_t r1 = cache.Read(buf, sizeof(buf));
    Check(r1 > 0, "disk read head");
    const int64_t pos = cache.Seek(131072, SEEK_SET);
    Check(pos == 131072, "disk seek back inside cached window");
    const ssize_t r2 = cache.Read(buf, sizeof(buf));
    Check(r2 > 0, "disk read after seek");
    // 跳到远处（已滑出窗口的块）：块缓存按需重新下载，读到的是正确字节
    const int64_t farPos = cache.Seek(7 * 1024 * 1024, SEEK_SET);
    Check(farPos == 7 * 1024 * 1024, "disk seek far (evicted block re-fetched)");
    uint8_t farBuf[4096];
    const ssize_t r3 = cache.Read(farBuf, sizeof(farBuf));
    bool farOk = r3 == static_cast<ssize_t>(sizeof(farBuf));
    for (size_t i = 0; farOk && i < sizeof(farBuf); ++i)
      farOk = farBuf[i] == static_cast<uint8_t>(((7 * 1024 * 1024 + i) * 31 + 7) & 0xff);
    Check(farOk, "disk read after far seek matches source");
    XFILE::SCacheStatus st{};
    Check(cache.IoControl(XFILE::IOCTRL_CACHE_STATUS, &st) == 0, "disk cache status");
    Check(st.maxforward == 4 * 1024 * 1024, "disk maxforward = min(readAhead, maxBytes)");
    cache.Close();
  }

  // 7) 非块对齐的源长度（2026-12-24 实机：末块不足一块大小时 ForwardBytesLocked 原地转圈卡死）
  {
    const std::wstring wdir3 = ToWide("tmp\\issue99\\cache-selfcheck");
    ::CreateDirectoryW(wdir3.c_str(), nullptr);
    XFILE::FileCacheConfig cfg;
    cfg.memorySizeMB = 0;
    cfg.diskCacheDir = "tmp\\issue99\\cache-selfcheck";
    cfg.diskCacheMaxBytes = 4 * 1024 * 1024;
    cfg.blockSize = 1024 * 1024;
    const size_t kOdd = 2 * 1024 * 1024 + 12345; // 末块只有 12345 字节
    auto factory = [kOdd]() -> std::unique_ptr<XFILE::IFile> {
      return std::make_unique<CMemorySource>(kOdd);
    };
    auto src = std::make_unique<CMemorySource>(kOdd);
    XFILE::CFileCache cache(XFILE::READ_AUDIO_VIDEO, std::move(src), cfg, factory);
    Check(cache.Open("disk://odd-eof"), "odd-eof Open");
    std::vector<uint8_t> got(kOdd);
    size_t done = 0;
    while (done < kOdd)
    {
      const ssize_t r = cache.Read(got.data() + done, kOdd - done);
      if (r <= 0)
        break;
      done += static_cast<size_t>(r);
    }
    bool same = done == kOdd;
    for (size_t i = 0; same && i < kOdd; ++i)
      same = got[i] == static_cast<uint8_t>((i * 31 + 7) & 0xff);
    Check(same, "odd-eof read all bytes match (tail block shorter than blockSize)");
    XFILE::SCacheStatus st{};
    Check(cache.IoControl(XFILE::IOCTRL_CACHE_STATUS, &st) == 0, "odd-eof cache status");
    Check(cache.Read(got.data(), 16) == 0, "odd-eof returns 0 at end");
    cache.Close();
  }

  // 8) 瞬时错误重试：源第一次读某块返回 -1（模拟偶发 403/断流），块缓存退避后重试成功，
  //    整段数据仍能读完（2026-12-24 实测：一次 403 就永久判死块会让 ffmpeg 提前 EOF）
  {
    const std::wstring wdir4 = ToWide("tmp\\issue99\\cache-selfcheck");
    ::CreateDirectoryW(wdir4.c_str(), nullptr);
    XFILE::FileCacheConfig cfg;
    cfg.memorySizeMB = 0;
    cfg.diskCacheDir = "tmp\\issue99\\cache-selfcheck";
    cfg.diskCacheMaxBytes = 4 * 1024 * 1024;
    cfg.blockSize = 1024 * 1024;

    class FlakySource : public XFILE::IFile
    {
    public:
      explicit FlakySource(size_t size, std::shared_ptr<std::atomic<int>> failBudget)
        : m_data(size), m_failBudget(std::move(failBudget))
      {
        for (size_t i = 0; i < size; ++i)
          m_data[i] = static_cast<uint8_t>((i * 31 + 7) & 0xff);
      }
      bool Open(const std::string&) override { return true; }
      bool Exists(const std::string&) override { return true; }
      ssize_t Read(void* buf, size_t n) override
      {
        if (m_pos >= 256 * 1024 && m_pos < 512 * 1024)
        {
          int budget = m_failBudget->load();
          while (budget > 0 && !m_failBudget->compare_exchange_weak(budget, budget - 1))
            ;
          if (budget > 0)
            return -1; // 首次失败：模拟瞬时错误
        }
        if (m_pos >= static_cast<int64_t>(m_data.size()))
          return 0;
        const size_t k = std::min<size_t>(n, m_data.size() - static_cast<size_t>(m_pos));
        std::memcpy(buf, m_data.data() + m_pos, k);
        m_pos += static_cast<int64_t>(k);
        return static_cast<ssize_t>(k);
      }
      int64_t Seek(int64_t p, int w = 0) override
      {
        if (w == SEEK_CUR) p = m_pos + p;
        if (w == SEEK_END) p = static_cast<int64_t>(m_data.size()) + p;
        m_pos = std::max<int64_t>(0, std::min<int64_t>(static_cast<int64_t>(m_data.size()), p));
        return m_pos;
      }
      int64_t GetPosition() override { return m_pos; }
      int64_t GetLength() override { return static_cast<int64_t>(m_data.size()); }
      void Close() override {}
      int GetChunkSize() override { return 256 * 1024; }
      int IoControl(XFILE::EIoControl r, void*) override
      {
        return r == XFILE::IOCTRL_SEEK_POSSIBLE ? 1 : -1;
      }

    private:
      std::vector<uint8_t> m_data;
      std::shared_ptr<std::atomic<int>> m_failBudget;
      int64_t m_pos{0};
    };

    const size_t kFlaky = 3 * 1024 * 1024;
    auto budget = std::make_shared<std::atomic<int>>(2);
    auto factory = [kFlaky, budget]() -> std::unique_ptr<XFILE::IFile> {
      return std::make_unique<FlakySource>(kFlaky, budget);
    };
    auto src = std::make_unique<FlakySource>(kFlaky, budget);
    XFILE::CFileCache cache(XFILE::READ_AUDIO_VIDEO, std::move(src), cfg, factory);
    Check(cache.Open("disk://flaky"), "flaky Open");
    std::vector<uint8_t> got(kFlaky);
    size_t done = 0;
    while (done < kFlaky)
    {
      const ssize_t r = cache.Read(got.data() + done, kFlaky - done);
      if (r <= 0)
        break;
      done += static_cast<size_t>(r);
    }
    bool same = done == kFlaky;
    for (size_t i = 0; same && i < kFlaky; ++i)
      same = got[i] == static_cast<uint8_t>((i * 31 + 7) & 0xff);
    Check(same, "flaky: transient source error retried and full data read");
    cache.Close();
  }

  // 9) 块缓存 Seek 边界（review 2026-12-24）：越界钳到长度、负值返回错误码且不破坏读位置；
  //    FileCache::Seek 在块缓存上一律走自己的钳位语义（不再发 seek 事件）。
  {
    const std::wstring wdir5 = ToWide("tmp\\issue99\\cache-selfcheck");
    ::CreateDirectoryW(wdir5.c_str(), nullptr);
    XFILE::FileCacheConfig cfg;
    cfg.memorySizeMB = 0;
    cfg.diskCacheDir = "tmp\\issue99\\cache-selfcheck";
    cfg.diskCacheMaxBytes = 4 * 1024 * 1024;
    cfg.blockSize = 1024 * 1024;
    const size_t kSize5 = 4 * 1024 * 1024;
    auto factory = [kSize5]() -> std::unique_ptr<XFILE::IFile> {
      return std::make_unique<CMemorySource>(kSize5);
    };
    auto src = std::make_unique<CMemorySource>(kSize5);
    XFILE::CFileCache cache(XFILE::READ_AUDIO_VIDEO, std::move(src), cfg, factory);
    Check(cache.Open("disk://seek-bounds"), "seek-bounds Open");
    const int64_t over = cache.Seek(static_cast<int64_t>(kSize5) + 12345, SEEK_SET);
    Check(over == static_cast<int64_t>(kSize5), "seek past EOF clamps to file length");
    const int64_t cur = cache.Seek(0, SEEK_CUR);
    Check(cur == static_cast<int64_t>(kSize5), "seek(0, SEEK_CUR) reports clamped position");
    const int64_t back = cache.Seek(-100, SEEK_SET);
    Check(back < 0, "seek before 0 fails");
    const int64_t still = cache.Seek(0, SEEK_CUR);
    Check(still == static_cast<int64_t>(kSize5), "failed seek leaves position unchanged");
    const int64_t head = cache.Seek(0, SEEK_SET);
    Check(head == 0, "seek back to 0 ok");
    uint8_t b[16];
    Check(cache.Read(b, sizeof(b)) > 0 && b[0] == static_cast<uint8_t>((0 * 31 + 7) & 0xff),
          "read after failed seek still correct");
    cache.Close();
  }

  std::printf("[cache-selfcheck] failures=%d\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}
#endif // FNT_CACHE_SELFCHECK_MAIN
