// SPDX-License-Identifier: AGPL-3.0-or-later
// UWP HTTP 客户端实现。见 HttpClientUwp.h。

#include "ui/services/HttpClientUwp.h"
#include "ui/services/UwpFactories.h"

#include <windows.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.Headers.h>
#include <winrt/Windows.Web.Http.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ui::services
{
namespace
{

using winrt::Windows::Foundation::AsyncStatus;
using winrt::Windows::Web::Http::HttpClient;
using winrt::Windows::Web::Http::HttpMethod;
using winrt::Windows::Web::Http::HttpRequestMessage;
using winrt::Windows::Web::Http::HttpResponseMessage;
using winrt::Windows::Web::Http::HttpStringContent;
using winrt::Windows::Storage::Streams::UnicodeEncoding;

std::string HresultText(winrt::hresult_error const& error)
{
  std::string text = winrt::to_string(error.message());
  if (text.empty())
    text = "HRESULT";
  return text;
}

} // namespace

struct HttpClientUwp::State
{
  std::mutex mutex;
  std::atomic<uint64_t> nextId{1};
  std::atomic<bool> stopping{false};
  std::unordered_map<uint64_t, std::shared_ptr<std::atomic<bool>>> cancelFlags;
  HttpClient client{nullptr};
};

HttpClientUwp::HttpClientUwp() : m_state(std::make_shared<State>())
{
  // UI 线程上创建（App 启动时）；HttpClient 是 agile 对象，可在工作线程使用。
  m_state->client = HttpClient();
}

HttpClientUwp::~HttpClientUwp()
{
  m_state->stopping = true;
  {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    for (auto& entry : m_state->cancelFlags)
      entry.second->store(true);
  }
  std::vector<std::future<void>> workers;
  {
    std::lock_guard<std::mutex> lock(m_workersMutex);
    workers.swap(m_workers);
  }
  for (auto& worker : workers)
  {
    if (worker.valid())
      worker.wait();
  }
  m_state->client.Close();}

void HttpClientUwp::ReapFinished()
{
  std::vector<std::future<void>> finished;
  {
    std::lock_guard<std::mutex> lock(m_workersMutex);
    for (auto it = m_workers.begin(); it != m_workers.end();)
    {
      if (it->valid() && it->wait_for(std::chrono::seconds(0)) == std::future_status::ready)
      {
        finished.push_back(std::move(*it));
        it = m_workers.erase(it);
      }
      else
      {
        ++it;
      }
    }
  }
  // 已完成的 future 在锁外取结果，避免 get() 里的清理动作再回到锁上。
  for (auto& worker : finished)
  {
    try
    {
      worker.get();
    }
    catch (...)
    {
    }
  }
}

uint64_t HttpClientUwp::SendAsync(ui::HttpRequest const& req, Callback cb)
{
  ReapFinished();

  const uint64_t id = m_state->nextId.fetch_add(1);
  auto cancelled = std::make_shared<std::atomic<bool>>(false);
  {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    m_state->cancelFlags.emplace(id, cancelled);
  }

  auto state = m_state;
  auto worker = std::async(std::launch::async, [state, id, cancelled, req,
                                                cb = std::move(cb)]() mutable {
    // 工作线程必须先初始化套间（MTA）。主线程已是 STA，重复初始化会返回
    // RPC_E_CHANGED_MODE —— 忽略即可。
    try
    {
      winrt::init_apartment(winrt::apartment_type::multi_threaded);
    }
    catch (...)
    {
    }

    ui::HttpResponse result;
    try
    {
      if (state->stopping.load())
      {
        result.error = "客户端已关闭";
      }
      else
      {
        HttpMethod method{winrt::to_hstring(req.method.empty() ? "GET" : req.method)};
        winrt::Windows::Foundation::Uri uri{winrt::to_hstring(req.url)};
        HttpRequestMessage message{method, uri};
        if (!req.body.empty())
        {
          message.Content(HttpStringContent(winrt::to_hstring(req.body), UnicodeEncoding::Utf8,
                                            L"application/json"));
        }
        for (auto const& header : req.headers)
        {
          message.Headers().TryAppendWithoutValidation(winrt::to_hstring(header.first),
                                                       winrt::to_hstring(header.second));
        }

        auto operation = state->client.SendRequestAsync(message);
        const auto start = std::chrono::steady_clock::now();
        const int timeoutMs = req.timeoutMs > 0 ? req.timeoutMs : 15000;
        bool timedOut = false;
        while (operation.Status() == AsyncStatus::Started)
        {
          if (state->stopping.load() || cancelled->load())
            operation.Cancel();
          if (std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - start)
                  .count() > timeoutMs)
          {
            timedOut = true;
            operation.Cancel();
          }
          ::Sleep(5);
        }

          if (operation.Status() == AsyncStatus::Completed)
        {
          HttpResponseMessage response = operation.GetResults();
          result.transportOk = true;
          result.status = static_cast<int>(response.StatusCode());
          // 必须按字节读正文：ReadAsStringAsync 会按 HTTP charset 解码（服务端对
          // image/webp 不带 charset 时按 latin-1 处理），再 to_string 编成 UTF-8，
          // 于是 0xFC 变成 C3 BC —— 图片被撑大（9,988 → 15,068 字节）且 RIFF 头全错，
          // 解码器报 "Invalid data found"。JSON 全在 ASCII 范围内，所以只有图片坏。
          auto buffer = response.Content().ReadAsBufferAsync().get();
          std::vector<uint8_t> raw(buffer.Length());
          if (!raw.empty())
          {
            winrt::Windows::Storage::Streams::DataReader reader =
                winrt::Windows::Storage::Streams::DataReader::FromBuffer(buffer);
            reader.ReadBytes(raw);
          }
          result.body.assign(reinterpret_cast<char const*>(raw.data()), raw.size());
        }
        else if (timedOut)
        {
          result.error = "请求超时（" + std::to_string(timeoutMs) + " ms）";
        }
        else if (cancelled->load())
        {
          result.error = "已取消";
        }
        else
        {
          result.error = "请求失败（异步状态 " +
                         std::to_string(static_cast<int>(operation.Status())) + "）";
        }
      }
    }
    catch (winrt::hresult_error const& error)
    {
      result.transportOk = false;
      result.error = HresultText(error);
    }
    catch (std::exception const& error)
    {
      result.transportOk = false;
      result.error = error.what();
    }
    catch (...)
    {
      result.transportOk = false;
      result.error = "未知异常";
    }

    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->cancelFlags.erase(id);
    }
    if (cb)
    {
      try
      {
        cb(std::move(result));
      }
      catch (...)
      {
      }
    }
  });
  {
    std::lock_guard<std::mutex> lock(m_workersMutex);
    m_workers.push_back(std::move(worker));
  }
  return id;
}

void HttpClientUwp::Cancel(uint64_t id)
{
  std::lock_guard<std::mutex> lock(m_state->mutex);
  auto it = m_state->cancelFlags.find(id);
  if (it != m_state->cancelFlags.end())
    it->second->store(true);
}

} // namespace ui::services

namespace ui::services
{

std::unique_ptr<ui::IHttpClient> CreateHttpClientUwp()
{
  return std::make_unique<HttpClientUwp>();
}

} // namespace ui::services