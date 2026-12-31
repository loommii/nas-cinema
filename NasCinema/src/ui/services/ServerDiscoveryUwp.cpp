// SPDX-License-Identifier: AGPL-3.0-or-later
// IServerDiscovery 实现：往 224.0.0.251:5353 发 mDNS PTR 查询（QU 位）并收应答。
//
// 微软 UWP 没有可用的 mDNS 浏览 API：DnssdServiceWatcher 官方标注不支持，DnssdServiceInstance
// 只能注册本机服务（issue #133）。唯一受支持路线是 DatagramSocket 自建报文，报文构造/解析
// 在 Mdns.h（可自测）。绑临时端口 + QU 位让 NAS 单播回包（实测 QU=0 收不到）。

#include "ui/contracts/IUiServices.h"
#include "ui/services/Mdns.h"
#include "ui/services/UwpFactories.h"

#include "Log.h"

#include <windows.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Networking.Sockets.h>
#include <winrt/Windows.Networking.h>
#include <winrt/Windows.Storage.Streams.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace ui::services
{
namespace
{

using winrt::Windows::Networking::HostName;
using winrt::Windows::Networking::Sockets::DatagramSocket;
using winrt::Windows::Networking::Sockets::DatagramSocketMessageReceivedEventArgs;
using winrt::Windows::Storage::Streams::DataWriter;

class ServerDiscoveryUwp final : public ui::IServerDiscovery
{
public:
  ServerDiscoveryUwp() = default;
  ~ServerDiscoveryUwp() override
  {
    m_stopping = true;
    std::vector<std::future<void>> workers;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      workers.swap(m_workers);
    }
    for (auto& worker : workers)
    {
      if (worker.valid())
        worker.wait();
    }
  }

  void DiscoverAsync(int timeoutMs, Callback cb) override
  {
    if (!cb)
      return;
    const int budget = timeoutMs > 0 ? timeoutMs : 4000;
    // 每轮扫描独立的取消令牌：Cancel() 只停当前这一轮，旧 worker 不会被下一轮扫描复位复活。
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    std::lock_guard<std::mutex> stateLock(m_mutex);
    m_activeCancel = cancel;
    m_workers.push_back(std::async(std::launch::async, [this, budget, cancel, cb = std::move(cb)]() mutable {
      try
      {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
      }
      catch (...)
      {
      }

      // 启动前就被取消（例如快速重进列表）：不再绑 socket/发包，也不回调。
      std::mutex foundMutex;
      std::vector<ui::DiscoveredServer> found;
      const auto stopped = [this, cancel]() { return m_stopping.load() || cancel->load(); };
      if (stopped())
      {
        FnTv::Log("mDNS：扫描已取消，不再回调");
        return;
      }
      {
        DatagramSocket socket;
        try
        {
          socket.MessageReceived(
              [&foundMutex, &found](DatagramSocket const&,
                                    DatagramSocketMessageReceivedEventArgs const& args) {
                try
                {
                  auto reader = args.GetDataReader();
                  const uint32_t length = reader.UnconsumedBufferLength();
                  if (length == 0 || length > 4096)
                    return;
                  std::vector<uint8_t> bytes(length);
                  reader.ReadBytes(bytes);
                  const std::string view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                  auto servers = ParseMdnsResponse(view);
                  std::lock_guard<std::mutex> lock(foundMutex);
                  for (auto& server : servers)
                    found.push_back(std::move(server));
                }
                catch (...)
                {
                }
              });

          socket.BindServiceNameAsync(L"0").get();
          socket.JoinMulticastGroup(HostName(winrt::to_hstring(kMdnsGroup)));

          const auto sendQuery = [&socket]() {
            const auto query = BuildMdnsPtrQuery();
            DataWriter writer;
            writer.WriteBytes(query);
            auto output = socket.GetOutputStreamAsync(HostName(winrt::to_hstring(kMdnsGroup)),
                                                      winrt::to_hstring(kMdnsPort))
                              .get();
            output.WriteAsync(writer.DetachBuffer()).get();
            output.FlushAsync().get();
          };

          sendQuery();
          FnTv::Log("mDNS：已发送 PTR 查询（QU，%s:%u，预算 %d ms）", kMdnsGroup,
                    static_cast<unsigned>(kMdnsPort), budget);

          const auto start = std::chrono::steady_clock::now();
          auto foundAt = start;
          bool hasFound = false;
          bool retried = false;
          while (!stopped())
          {
            const auto now = std::chrono::steady_clock::now();
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
            if (elapsed >= budget)
              break;

            {
              std::lock_guard<std::mutex> lock(foundMutex);
              if (!found.empty() && !hasFound)
              {
                hasFound = true;
                foundAt = now;
                FnTv::Log("mDNS：首个应答到达（%d ms）", static_cast<int>(elapsed));
              }
            }
            // 收到第一台后再宽限 400ms 等其他设备，避免白等满整个预算。
            if (hasFound &&
                std::chrono::duration_cast<std::chrono::milliseconds>(now - foundAt).count() >= 400)
              break;
            // UDP 可能丢包：1.2 秒还没应答就重发一次查询。
            if (!hasFound && !retried && elapsed >= 1200)
            {
              retried = true;
              try
              {
                sendQuery();
                FnTv::Log("mDNS：1200ms 无应答，重发查询");
              }
              catch (...)
              {
              }
            }
            ::Sleep(50);
          }
          socket.Close();
        }
        catch (...)
        {
          // 能力未声明 / 组播被策略拦 / 端口被占用：按「没扫到」处理，页面静默退化。
          try
          {
            socket.Close();
          }
          catch (...)
          {
          }
        }
      }

      // 取消（离屏）后不再回调：契约写明取消即关 socket、不再回调，调用方不必再做存活校验。
      if (stopped())
      {
        FnTv::Log("mDNS：扫描已取消，不再回调");
        return;
      }

      // 按 host+port 去重（同一台服务器可能回多个应答）。
      std::vector<ui::DiscoveredServer> unique;
      std::set<std::pair<std::string, uint16_t>> seen;
      {
        std::lock_guard<std::mutex> lock(foundMutex);
        for (auto& server : found)
        {
          if (seen.emplace(server.host, server.port).second)
            unique.push_back(std::move(server));
        }
      }
      FnTv::Log("mDNS：扫描结束，去重后 %zu 台", unique.size());
      try
      {
        cb(std::move(unique));
      }
      catch (...)
      {
      }
    }));
  }

  void Cancel() override
  {
    std::shared_ptr<std::atomic<bool>> cancel;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      cancel.swap(m_activeCancel);
    }
    if (cancel)
      cancel->store(true);
  }

private:
  std::atomic<bool> m_stopping{false};
  std::mutex m_mutex;
  std::shared_ptr<std::atomic<bool>> m_activeCancel;
  std::vector<std::future<void>> m_workers;
};

} // namespace
} // namespace ui::services

namespace ui::services
{

std::unique_ptr<ui::IServerDiscovery> CreateServerDiscoveryUwp()
{
  return std::make_unique<ServerDiscoveryUwp>();
}

} // namespace ui::services
