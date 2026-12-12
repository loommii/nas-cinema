// SPDX-License-Identifier: AGPL-3.0-or-later
// IImageDecoder 实现：固定 3 个工作线程跑 libavcodec WebP 解码，回调在工作线程。
//
// 契约的 DecodeAsync 收的是「已编码字节」，不含 URL；按 URL 的拉取与 LRU 缓存由
// PosterLoader 做（纹理句柄 LRU）。早先那套「像素 LRU + 解码线程池」的 ImageCache/ImageLoader
// 没有生产调用点，已删除（代码评审 P1-6）。
#pragma once

#include "ui/contracts/IUiServices.h"

#include <cstddef>
#include <memory>

namespace ui::services
{

// 解码并发上限（线程池大小）。PosterLoader 的默认并发也是 3，两者是独立的上限：
// 前者是同时解码几张，后者是同时取图/解码/上传几个任务。
inline constexpr size_t kImageDecodeMaxParallel = 3;

class ImageDecoderUwp final : public ui::IImageDecoder
{
public:
  ImageDecoderUwp();
  ~ImageDecoderUwp() override;

  ImageDecoderUwp(ImageDecoderUwp const&) = delete;
  ImageDecoderUwp& operator=(ImageDecoderUwp const&) = delete;

  void DecodeAsync(std::shared_ptr<const std::string> encoded, int maxWidth, int maxHeight,
                   Callback cb) override;

private:
  struct Pool;
  std::shared_ptr<Pool> m_pool;
};

} // namespace ui::services
