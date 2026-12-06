// SPDX-License-Identifier: AGPL-3.0-or-later
// UWP HTTP 客户端（Windows.Web.Http）。见 IUiServices.h 的 IHttpClient 约定。
//
// 实现要点：
//  · 每个请求一条工作线程（屏幕层的请求量是「每屏几次」，不值得引入线程池），
//    回调在工作线程；工作线程启动时初始化 MTA 套间。
//  · 超时与取消靠每 5 ms 轮询 IAsyncOperation::Status()，超时/取消时调用 op.Cancel()
//    （Windows.Web.Http 没有 Timeout 属性，C# 版用的是 System.Net.Http）。
//  · 响应体按字符串读（服务端 JSON 接口都回文本；海报字节由图片链路单独处理）。
#pragma once

#include "ui/contracts/IUiServices.h"

#include <cstdint>
#include <future>
#include <memory>
#include <vector>

namespace ui::services
{

class HttpClientUwp final : public ui::IHttpClient
{
public:
  HttpClientUwp();
  ~HttpClientUwp() override;

  HttpClientUwp(HttpClientUwp const&) = delete;
  HttpClientUwp& operator=(HttpClientUwp const&) = delete;

  uint64_t SendAsync(ui::HttpRequest const& req, Callback cb) override;
  void Cancel(uint64_t id) override;

private:
  struct State;
  void ReapFinished();

  std::shared_ptr<State> m_state;
  // m_workers 会被多个工作线程同时改（海报线程各自 SendAsync）：加锁，否则 ReapFinished
  // 遍历时另一线程 push_back 就撞上 vector 重分配（实测 0xC0000005）。
  std::mutex m_workersMutex;
  std::vector<std::future<void>> m_workers;
};

} // namespace ui::services
