// SPDX-License-Identifier: AGPL-3.0-or-later
// IPosterLoader 实现。见 PosterLoader.h。

#include "Log.h"
#include "ui/services/PosterLoader.h"

#include "ui/services/ImageBlur.h"
#include "ui/services/Stores.h"

#include <algorithm>
#include <cctype>
#include <utility>

namespace ui::services
{
namespace
{

bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix)
{
  if (text.size() < prefix.size())
    return false;
  for (size_t i = 0; i < prefix.size(); ++i)
  {
    if (std::tolower(static_cast<unsigned char>(text[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i])))
      return false;
  }
  return true;
}

bool IsHttpUrl(std::string const& url)
{
  return StartsWithIgnoreCase(url, "http://") || StartsWithIgnoreCase(url, "https://");
}

bool HasPixels(ui::ImageBuffer const& image)
{
  return image.width > 0 && image.height > 0 && image.bgra && !image.bgra->empty();
}

} // namespace

PosterLoaderImpl::PosterLoaderImpl(ui::IHttpClient& http, ui::IImageDecoder& images,
                                   ui::IBitmapFactory& bitmaps, ui::IStorage& storage,
                                   AuthxCredentials credentials, size_t maxParallel,
                                   size_t cacheEntries, size_t cacheBytes)
    : m_http(http),
      m_images(images),
      m_bitmaps(bitmaps),
      m_storage(storage),
      m_authx(std::move(credentials)),
      m_cache(cacheEntries, cacheBytes,
              [](std::shared_ptr<ui::IBitmap> const& bitmap) -> size_t {
                if (!bitmap)
                  return 0;
                return static_cast<size_t>(bitmap->Width()) *
                       static_cast<size_t>(bitmap->Height()) * 4;
              })
{
  const size_t threads = maxParallel == 0 ? 1 : maxParallel;
  m_workers.reserve(threads);
  for (size_t i = 0; i < threads; ++i)
    m_workers.emplace_back([this]() { WorkerMain(); });
}

PosterLoaderImpl::~PosterLoaderImpl()
{
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_stopping)
      m_stopping = true;
  }
  m_condition.notify_all();
  for (auto& worker : m_workers)
  {
    if (worker.joinable())
      worker.join();
  }
  m_workers.clear();

  // 未开始的请求不再回调非空位图（host 正在关闭，屏幕层不应再收到投递）；
  // 未取消的等待者给 nullptr 以便释放。
  std::unordered_map<std::string, std::vector<Waiter>> inflight;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_queue.clear();
    inflight.swap(m_inflight);
  }
  for (auto& entry : inflight)
    Deliver(std::move(entry.second), nullptr);
}

ui::IPosterLoader::Token PosterLoaderImpl::Request(std::string url, int maxWidth, int maxHeight,
                                                   Callback cb)
{
  return RequestImpl(std::move(url), maxWidth, maxHeight, 0, 0, std::move(cb));
}

ui::IPosterLoader::Token PosterLoaderImpl::RequestBlurred(std::string url, int maxWidth,
                                                          int maxHeight, int radius, int sampling,
                                                          Callback cb)
{
  return RequestImpl(std::move(url), maxWidth, maxHeight, radius, std::max(sampling, 1),
                     std::move(cb));
}

ui::IPosterLoader::Token PosterLoaderImpl::RequestImpl(std::string url, int maxWidth, int maxHeight,
                                                       int radius, int sampling, Callback cb)
{
  const Token token = m_nextToken.fetch_add(1);
  if (!cb)
    return token;
  if (url.empty())
  {
    // 空 URL 不排队；按「失败」立即回调（截图/占位场景）。
    cb(nullptr);
    return token;
  }

  // 键含目标尺寸与模糊半径：同 URL 不同 clamp/模糊的请求必须分开去重与缓存（同屏/跨屏都可能出现）。
  const std::string key = CacheKey(url, maxWidth, maxHeight, radius, sampling);

  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stopping)
    {
      cb(nullptr);
      return token;
    }
    m_live.insert(token);
    auto it = m_inflight.find(key);
    if (it != m_inflight.end())
    {
      // 同一键已有在途请求：只挂等待者，不重复取图/解码（缓存命中同理）。
      it->second.push_back(Waiter{token, std::move(cb)});
      return token;
    }

    // 先查缓存（在锁内做，保证与「工作线程刚 Put 完、尚未清 inflight」的窗口不重复起任务）。
    auto hit = m_cache.Get(key);
    m_inflight.emplace(key, std::vector<Waiter>{Waiter{token, std::move(cb)}});
    m_queue.push_back(Job{key, url, maxWidth, maxHeight, radius, sampling, std::move(hit)});
    m_condition.notify_one();
  }
  return token;
}

std::string PosterLoaderImpl::CacheKey(std::string const& url, int maxWidth, int maxHeight,
                                       int radius, int sampling)
{
  std::string key{url};
  key += '@';
  key += std::to_string(maxWidth);
  key += 'x';
  key += std::to_string(maxHeight);
  if (radius > 0)
  {
    key += "b";
    key += std::to_string(radius);
    key += 's';
    key += std::to_string(sampling);
  }
  return key;
}

void PosterLoaderImpl::Cancel(Token token)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_live.erase(token) > 0)
    m_cancelled.insert(token);
}

ui::IPosterLoader::Stats PosterLoaderImpl::GetStats() const
{
  Stats stats;
  stats.cached = m_cache.Count();
  stats.bytes = m_cache.Bytes();
  stats.evictions = m_cache.Evictions();
  return stats;
}

void PosterLoaderImpl::WorkerMain()
{
  for (;;)
  {
    Job job;
    {
      std::unique_lock<std::mutex> lock(m_mutex);
      m_condition.wait(lock, [this]() { return m_stopping || !m_queue.empty(); });
      if (m_stopping && m_queue.empty())
        return;
      job = std::move(m_queue.front());
      m_queue.pop_front();
    }

    std::shared_ptr<ui::IBitmap> bitmap = job.cached;
    if (!bitmap)
    {
      bitmap = Load(job.key, job.url, job.maxWidth, job.maxHeight, job.blurRadius,
                    job.blurSampling);
      if (bitmap)
        m_cache.Put(job.key, bitmap);
    }

    std::vector<Waiter> waiters;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      auto it = m_inflight.find(job.key);
      if (it != m_inflight.end())
      {
        waiters = std::move(it->second);
        m_inflight.erase(it);
      }
    }
    Deliver(std::move(waiters), std::move(bitmap));
  }
}

void PosterLoaderImpl::NoteFailure(char const* stage, std::string const& url,
                                  std::string const& detail)
{
  const int n = m_failLogs.fetch_add(1) + 1;
  if (n > 20)
  {
    if (n == 21) FnTv::Log("海报：失败已超过 20 条，后续只计数不再打印");
    return;
  }
  FnTv::Log("海报：%s 失败（第 %d 次）%s ← %s", stage, n, detail.c_str(), url.c_str());
}

std::shared_ptr<ui::IBitmap> PosterLoaderImpl::Load(std::string const& key, std::string const& url,
                                                    int maxWidth, int maxHeight, int blurRadius,
                                                    int blurSampling)
{
  if (auto hit = m_cache.Get(key))
    return hit;

  std::string bytes;
  std::string why;
  if (!FetchBytes(url, bytes, why))
  {
    NoteFailure("取字节", url, why);
    return nullptr;
  }

  // 模糊变体在「目标尺寸 / sampling」上解码：与官方 Glide「先按 1920×1080 解码再下采样
  // sampling 倍再模糊」等价（WebpDecoder 只缩小不放大，等比）。
  int decodeWidth = maxWidth;
  int decodeHeight = maxHeight;
  if (blurRadius > 0 && blurSampling > 1)
  {
    if (decodeWidth > 0) decodeWidth = std::max(1, decodeWidth / blurSampling);
    if (decodeHeight > 0) decodeHeight = std::max(1, decodeHeight / blurSampling);
  }

  ui::ImageBuffer image;
  if (!DecodeBytes(bytes, decodeWidth, decodeHeight, image, why) || !HasPixels(image))
  {
    NoteFailure("解码", url, why.empty() ? (std::string("解码结果 ")+std::to_string(image.width)+"x"+std::to_string(image.height)) : why);
    return nullptr;
  }
  // 模糊变体：在解码后的小图上做高斯近似（与官方 Glide 的 transformation 同一阶段），
  // 纹理上传拿到的就是模糊后的位图，绘制端零额外开销。
  if (blurRadius > 0) ImageBlur::Blur(image, blurRadius);

  // 纹理由 backend 上传；services 只产出 ImageBuffer。
  auto bitmap = m_bitmaps.CreateFromBgra(image);
  if (!bitmap)
  {
    NoteFailure("上传纹理", url, std::to_string(image.width) + "x" + std::to_string(image.height));
    return nullptr;
  }
  const int ok = m_okLogs.fetch_add(1) + 1;
  if (ok == 1 || ok == 50)
    FnTv::Log("海报：已加载 %d 张，最新 %dx%d（%zu 字节）", ok, image.width, image.height,
              bytes.size());
  return bitmap;
}

bool PosterLoaderImpl::FetchBytes(std::string const& url, std::string& bytes, std::string& why)
{
  struct State
  {
    std::mutex mutex;
    std::condition_variable condition;
    bool done = false;
    ui::HttpResponse response;
  };
  auto state = std::make_shared<State>();
  m_http.SendAsync(BuildRequest(url), [state](ui::HttpResponse&& response) {
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->response = std::move(response);
      state->done = true;
    }
    state->condition.notify_all();
  });

  std::unique_lock<std::mutex> lock(state->mutex);
  state->condition.wait(lock, [&state]() { return state->done; });
  if (!state->response.transportOk)
  {
    why = "网络层失败";
    return false;
  }
  if (state->response.status < 200 || state->response.status >= 300)
  {
    why = "HTTP " + std::to_string(state->response.status);
    return false;
  }
  if (state->response.body.empty())
  {
    why = "响应体为空";
    return false;
  }
  bytes = std::move(state->response.body);
  return true;
}

bool PosterLoaderImpl::DecodeBytes(std::string const& bytes, int maxWidth, int maxHeight,
                                   ui::ImageBuffer& image, std::string& why)
{
  struct State
  {
    std::mutex mutex;
    std::condition_variable condition;
    bool done = false;
    ui::ImageBuffer image;
  };
  auto state = std::make_shared<State>();
  auto encoded = std::make_shared<const std::string>(bytes);
  m_images.DecodeAsync(std::move(encoded), maxWidth, maxHeight,
                       [state](ui::ImageBuffer const& decoded) {
                         {
                           std::lock_guard<std::mutex> lock(state->mutex);
                           state->image = decoded;
                           state->done = true;
                         }
                         state->condition.notify_all();
                       });

  std::unique_lock<std::mutex> lock(state->mutex);
  state->condition.wait(lock, [&state]() { return state->done; });
  image = std::move(state->image);
  if (!HasPixels(image))
  {
    why = "解码器无输出（" + std::to_string(bytes.size()) + " 字节）";
    return false;
  }
  return true;
}

ui::HttpRequest PosterLoaderImpl::BuildRequest(std::string const& url) const
{
  ui::HttpRequest request;
  request.method = "GET";
  request.url = url;
  request.timeoutMs = 20000;
  if (!IsHttpUrl(url))
    return request; // 非 http(s)（如本地测试数据）不附加服务端鉴权头

  // 从完整 URL 里取 path+query 参与 Authx 签名（签名不含 scheme/host）。
  size_t pathStart = std::string::npos;
  const size_t scheme = url.find("://");
  if (scheme != std::string::npos)
    pathStart = url.find('/', scheme + 3);
  const std::string pathAndQuery =
      pathStart == std::string::npos ? std::string("/") : url.substr(pathStart);

  const std::string authx = m_authx.Header(pathAndQuery, std::string());
  if (!authx.empty())
    request.headers.emplace_back("Authx", authx);
  request.headers.emplace_back("Cookie", "mode=relay");
  const std::string token = CurrentToken();
  if (!token.empty())
    request.headers.emplace_back("Authorization", token);
  return request;
}

std::string PosterLoaderImpl::CurrentToken() const
{
  std::string token;
  if (m_storage.GetString(kKeyToken, token))
    return token;
  return std::string();
}

void PosterLoaderImpl::Deliver(std::vector<Waiter> waiters, std::shared_ptr<ui::IBitmap> bitmap)
{
  for (auto& waiter : waiters)
  {
    bool cancelled = false;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      cancelled = m_cancelled.erase(waiter.token) > 0;
      m_live.erase(waiter.token);
    }
    if (cancelled || !waiter.callback)
      continue;
    try
    {
      waiter.callback(bitmap); // 共享给每个等待者；最后一个引用释放后由 backend 回收
    }
    catch (...)
    {
    }
  }
}

} // namespace ui::services
