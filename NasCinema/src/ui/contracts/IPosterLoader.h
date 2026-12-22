// SPDX-License-Identifier: AGPL-3.0-or-later
// 海报加载门面（URL → HTTP 取字节 → WebP 解码 → 上传纹理 → LRU 缓存）。
//
// `IImageDecoder` 只收「已编码字节」，屏幕层拿不到「按 URL 取图」的路径；
// `MediaCard::posterUrl` 返回的是完整 URL，正好由本门面消费。屏幕层只认本接口，
// 不碰 Http / 解码 / 纹理上传细节。
//
// 线程：`Request` 可以在 UI 线程调用；回调在工作线程触发（与 IUiServices 的约定一致），
// 屏幕必须把结果投回 UI 线程（framework 的消息队列），不得在回调里碰 UI 对象。
// 生命周期：`Cancel(token)` 之后该请求不得再回调；同一 URL 且同一目标尺寸的并发请求会合并为
// 一次取图+解码（inflight 去重），所有未取消的等待者都拿到同一张位图。同 URL 不同尺寸是
// 不同的缓存项与去重项（缓存键 = URL + 目标尺寸，对齐官方 Glide 的 EngineKey 语义）。
#pragma once

#include "ui/contracts/UiTypes.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ui
{

class IPosterLoader
{
public:
  using Token = uint64_t;
  using Callback = std::function<void(std::shared_ptr<IBitmap>)>;

  // 统计（t71 验收要贴这些数）；cached = 张数，bytes = 估算的 BGRA 字节数。
  struct Stats
  {
    size_t cached = 0;
    size_t bytes = 0;
    uint64_t evictions = 0;
  };

  virtual ~IPosterLoader() = default;

  // url 是完整地址（如 MediaCard::posterUrl）；maxWidth/maxHeight 为 0 表示解码器原尺寸。
  // 返回的 token 只用于 Cancel。
  virtual Token Request(std::string url, int maxWidth, int maxHeight, Callback cb) = 0;

  // 模糊变体（官方 Glide `BlurTransformation(radius, sampling)`）：先按 maxWidth×maxHeight
  // 等比解码，再下采样 sampling 倍（即官方「1920×1080 目标再除以 sampling」= 640×360 / 192×108），
  // 在小图上做 CPU 高斯近似模糊（RenderScript `ScriptIntrinsicBlur` 的 sigma = 0.4·radius + 0.6）
  // 后上传纹理；绘制端用 centerCrop 放大到全屏。缓存键与 inflight 去重都把 radius/sampling
  // 算进去，与同尺寸的清晰请求互不串用。默认实现转发到 Request（不模糊），只给旧桩用。
  virtual Token RequestBlurred(std::string url, int maxWidth, int maxHeight, int radius,
                               int sampling, Callback cb)
  {
    (void)radius;
    (void)sampling;
    return Request(std::move(url), maxWidth, maxHeight, std::move(cb));
  }

  // 取消一个在途请求；之后该 token 的回调不会再触发（已经回调过的无副作用）。
  virtual void Cancel(Token token) = 0;

  // 线程安全快照。
  virtual Stats GetStats() const = 0;
};

// 兼容用的空实现：给「还没接线」的 IUiServices 实现者（旧 mock/自测桩）当默认值。
// Request 返回 0 且不回调；生产实现必须由 services 覆盖。
class NullPosterLoader final : public IPosterLoader
{
public:
  Token Request(std::string, int, int, Callback) override { return 0; }
  void Cancel(Token) override {}
  Stats GetStats() const override { return Stats{}; }
};

} // namespace ui
