// SPDX-License-Identifier: AGPL-3.0-or-later
// IServerDiscovery 实现：往 224.0.0.251:5353 发 mDNS PTR 查询并收应答。
//
// 不用 Windows.Networking.ServiceDiscovery.Dnssd：那套 API 只能注册/发布本机服务，
// 不能浏览（C# 版结论，ServerDiscovery.cs:22-25）。报文构造/解析在 Mdns.h（可自测）。

#include "ui/contracts/IUiServices.h"
#include "ui/services/Mdns.h"
#include "ui/services/UwpFactories.h"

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
    for (auto& worker : m_workers)
    {
      if (worker.valid())
        worker.wait();
    }
  }

  void DiscoverAsync(int timeoutMs, Callback cb) override
  {
    if (!cb)
      return;
    auto stopping = std::make_shared<std::atomic<bool>>(false);
    m_stopping = false;
    const int budget = timeoutMs > 0 ? timeoutMs : 4000;
    std::weak_ptr<std::atomic<bool>> weakStop = stopping;
    m_workers.push_back(std::async(std::launch::async, [this, budget, cb = std::move(cb),
                                                        weakStop]() mutable {
      try
      {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
      }
      catch (...)
      {
      }

      std::mutex foundMutex;
      std::vector<ui::DiscoveredServer> found;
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

          const auto query = BuildMdnsPtrQuery();
          DataWriter writer;
          writer.WriteBytes(query);
          auto output = socket.GetOutputStreamAsync(HostName(winrt::to_hstring(kMdnsGroup)),
                                                   winrt::to_hstring(kMdnsPort))
                            .get();
          output.WriteAsync(writer.DetachBuffer()).get();
          output.FlushAsync().get();

          const auto start = std::chrono::steady_clock::now();
          while (std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - start)
                     .count() < budget)
          {
            if (m_stopping.load())
              break;
            auto stopFlag = weakStop.lock();
            if (stopFlag && stopFlag->load())
              break;
            ::Sleep(50);
          }
          socket.Close();
        }
        catch (...)
        {
          // 能力未声明 / 组播被策略拦 / 端口被占用：按「没扫到」处理（C# 版同）。
          try
          {
            socket.Close();
          }
          catch (...)
          {
          }
        }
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
      try
      {
        cb(std::move(unique));
      }
      catch (...)
      {
      }
    }));
  }

private:
  std::atomic<bool> m_stopping{false};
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
