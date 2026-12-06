// SPDX-License-Identifier: AGPL-3.0-or-later
// IImageDecoder 实现。见 ImageDecoderUwp.h。

#include "Log.h"
#include "ui/services/ImageDecoderUwp.h"
#include "ui/services/UwpFactories.h"

#include "ui/services/WebpDecoder.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace ui::services
{

struct ImageDecoderUwp::Pool
{
  struct Job
  {
    std::shared_ptr<const std::string> encoded;
    int maxWidth = 0;
    int maxHeight = 0;
    ui::IImageDecoder::Callback callback;
  };

  std::mutex mutex;
  std::condition_variable condition;
  std::deque<Job> queue;
  std::vector<std::thread> workers;
  bool stopping = false;
};

ImageDecoderUwp::ImageDecoderUwp() : m_pool(std::make_shared<Pool>())
{
  const size_t threadCount = kImageDecodeMaxParallel;
  m_pool->workers.reserve(threadCount);
  auto pool = m_pool;
  for (size_t i = 0; i < threadCount; ++i)
  {
    pool->workers.emplace_back([pool]() {
      for (;;)
      {
        Pool::Job job;
        {
          std::unique_lock<std::mutex> lock(pool->mutex);
          pool->condition.wait(lock,
                              [&pool]() { return pool->stopping || !pool->queue.empty(); });
          if (pool->stopping && pool->queue.empty())
            return;
          job = std::move(pool->queue.front());
          pool->queue.pop_front();
        }

        ui::ImageBuffer image;
        std::string error;
        if (job.encoded && !job.encoded->empty())
        {
          WebpDecoder::Decode(*job.encoded, job.maxWidth, job.maxHeight, image, &error);
          if (!image.bgra || image.width <= 0)
          {
            // 解码失败必须可见：把 error 丢掉后屏上只看到「图没来」，分不清是
            // 拿到的是错误 JSON、字节不全还是像素格式不支持。带上头 16 字节便于区分。
            static std::atomic<int> failures{0};
            const int n = failures.fetch_add(1) + 1;
            if (n <= 10)
            {
              std::string head;
              const size_t take = std::min<size_t>(16, job.encoded->size());
              char hex[4] = {};
              for (size_t i = 0; i < take; ++i)
              {
                std::snprintf(hex, sizeof(hex), "%02x", static_cast<unsigned char>((*job.encoded)[i]));
                head += hex;
              }
              FnTv::Log("图片解码失败（第 %d 次）：%s；%zu 字节，头 %s", n,
                        error.empty() ? "无错误文本" : error.c_str(), job.encoded->size(),
                        head.c_str());
            }
          }
        }

        if (job.callback)
        {
          try
          {
            job.callback(image);
          }
          catch (...)
          {
          }
        }
      }
    });
  }
}

ImageDecoderUwp::~ImageDecoderUwp()
{
  {
    std::lock_guard<std::mutex> lock(m_pool->mutex);
    m_pool->stopping = true;
  }
  m_pool->condition.notify_all();
  for (auto& worker : m_pool->workers)
  {
    if (worker.joinable())
      worker.join();
  }
  // 未开始的任务回一个空结果（屏幕按失败处理，不留悬挂回调）。
  std::deque<Pool::Job> pending;
  {
    std::lock_guard<std::mutex> lock(m_pool->mutex);
    pending.swap(m_pool->queue);
  }
  for (auto& job : pending)
  {
    if (!job.callback)
      continue;
    try
    {
      job.callback(ui::ImageBuffer{});
    }
    catch (...)
    {
    }
  }
}

void ImageDecoderUwp::DecodeAsync(std::shared_ptr<const std::string> encoded, int maxWidth,
                                  int maxHeight, Callback cb)
{
  if (!cb)
    return;
  if (!encoded || encoded->empty())
  {
    cb(ui::ImageBuffer{});
    return;
  }
  {
    std::lock_guard<std::mutex> lock(m_pool->mutex);
    if (!m_pool->stopping)
    {
      m_pool->queue.push_back(Pool::Job{std::move(encoded), maxWidth, maxHeight, std::move(cb)});
      m_pool->condition.notify_one();
      return;
    }
  }
  cb(ui::ImageBuffer{});
}

} // namespace ui::services

namespace ui::services
{

std::unique_ptr<ui::IImageDecoder> CreateImageDecoderUwp()
{
  return std::make_unique<ImageDecoderUwp>();
}

} // namespace ui::services