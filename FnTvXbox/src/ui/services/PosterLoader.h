// SPDX-License-Identifier: AGPL-3.0-or-later
// IPosterLoader 的生产实现：URL → IHttpClient 取字节（Authx + token）→ IImageDecoder 解码
// → IBitmapFactory 上传 → LruCache<IBitmap> 缓存。
//
// 沿用 t67 的缓存策略（≤96 张 / ≤192 MB、LRU 淘汰、并发 3、同 URL inflight 去重），
// 但缓存的是 IBitmap（纹理句柄），像素不另占一份内存（本门面的 ImageDecoder 直接解码，
// 不经 ImageLoader 的像素缓存）。
//
// 线程：Request 可在 UI 线程调用；所有回调在固定 3 个工作线程上触发。Cancel 后该 token
// 的回调不再触发（可能已经进入取图/解码，但结果会被丢弃）。
#pragma once

#include "ui/contracts/IPosterLoader.h"
#include "ui/contracts/IUiServices.h"
#include "ui/services/Authx.h"
#include "ui/services/LruCache.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ui::services
{

class PosterLoaderImpl final : public ui::IPosterLoader
{
public:
  PosterLoaderImpl(ui::IHttpClient& http, ui::IImageDecoder& images, ui::IBitmapFactory& bitmaps,
                   ui::IStorage& storage, AuthxCredentials credentials,
                   size_t maxParallel = 3,
                   size_t cacheEntries = 96,
                   size_t cacheBytes = 192ull * 1024 * 1024);
  ~PosterLoaderImpl() override;

  PosterLoaderImpl(PosterLoaderImpl const&) = delete;
  PosterLoaderImpl& operator=(PosterLoaderImpl const&) = delete;

  Token Request(std::string url, int maxWidth, int maxHeight, Callback cb) override;
  void Cancel(Token token) override;
  Stats GetStats() const override;

private:
  struct Waiter
  {
    Token token = 0;
    Callback callback;
  };

  struct Job
  {
    std::string url;
    int maxWidth = 0;
    int maxHeight = 0;
    std::shared_ptr<ui::IBitmap> cached; // 非空 = 缓存命中，直接投递
  };

  // 失败必须可见：整条链路（取字节 → 解码 → 上传）失败时若一声不响，屏上只知道「图没来」，
  // 分不清是没请求、401、解码不支持还是纹理失败。只打印前若干条，避免滚动时刷满日志。
  void NoteFailure(char const* stage, std::string const& url, std::string const& detail);

  void WorkerMain();
  void Deliver(std::vector<Waiter> waiters, std::shared_ptr<ui::IBitmap> bitmap);
  std::shared_ptr<ui::IBitmap> Load(std::string const& url, int maxWidth, int maxHeight);
  bool FetchBytes(std::string const& url, std::string& bytes, std::string& why);
  bool DecodeBytes(std::string const& bytes, int maxWidth, int maxHeight,
                   ui::ImageBuffer& image, std::string& why);
  ui::HttpRequest BuildRequest(std::string const& url) const;
  std::string CurrentToken() const;

  ui::IHttpClient& m_http;
  ui::IImageDecoder& m_images;
  ui::IBitmapFactory& m_bitmaps;
  ui::IStorage& m_storage;
  Authx m_authx;

  LruCache<std::shared_ptr<ui::IBitmap>> m_cache;

  mutable std::mutex m_mutex;
  std::condition_variable m_condition;
  std::deque<Job> m_queue;
  std::unordered_map<std::string, std::vector<Waiter>> m_inflight;
  std::set<Token> m_live;      // 还没投递的 token
  std::set<Token> m_cancelled; // 已取消且尚未清理的 token
  std::vector<std::thread> m_workers;
  std::atomic<Token> m_nextToken{1};
  std::atomic<int> m_failLogs{0};
  std::atomic<int> m_okLogs{0};
  bool m_stopping = false;
};

} // namespace ui::services
