// SPDX-License-Identifier: AGPL-3.0-or-later
// WebP 解码实现（libavcodec ff_webp_decoder → sws_scale → BGRA）。

#include "ui/services/WebpDecoder.h"

#include <algorithm>
#include <cstring>
#include <memory>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace ui::services
{
namespace
{

struct CodecDeleter
{
  void operator()(AVCodecContext* context) const { avcodec_free_context(&context); }
};
struct PacketDeleter
{
  void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};
struct FrameDeleter
{
  void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
struct SwsDeleter
{
  void operator()(SwsContext* context) const { sws_freeContext(context); }
};

std::string AvError(int code)
{
  char buffer[AV_ERROR_MAX_STRING_SIZE]{};
  av_strerror(code, buffer, sizeof(buffer));
  return buffer;
}

void SetError(std::string* error, std::string message)
{
  if (error)
    *error = std::move(message);
}

} // namespace

bool WebpDecoder::Available()
{
  return avcodec_find_decoder(AV_CODEC_ID_WEBP) != nullptr;
}

bool WebpDecoder::Decode(std::string_view bytes, int maxWidth, int maxHeight, ui::ImageBuffer& out,
                         std::string* error)
{
  out = ui::ImageBuffer{};
  if (bytes.empty())
  {
    SetError(error, "WebP 数据为空");
    return false;
  }

  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_WEBP);
  if (!codec)
  {
    SetError(error, "libavcodec 未编入 WebP 解码器（ff_webp_decoder）");
    return false;
  }

  std::unique_ptr<AVCodecContext, CodecDeleter> context(avcodec_alloc_context3(codec));
  if (!context)
  {
    SetError(error, "avcodec_alloc_context3 失败");
    return false;
  }
  int ret = avcodec_open2(context.get(), codec, nullptr);
  if (ret < 0)
  {
    SetError(error, "avcodec_open2 失败：" + AvError(ret));
    return false;
  }

  std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
  std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
  if (!packet || !frame)
  {
    SetError(error, "AVPacket/AVFrame 分配失败");
    return false;
  }

  ret = av_new_packet(packet.get(), static_cast<int>(bytes.size()));
  if (ret < 0)
  {
    SetError(error, "av_new_packet 失败：" + AvError(ret));
    return false;
  }
  std::memcpy(packet->data, bytes.data(), bytes.size());

  ret = avcodec_send_packet(context.get(), packet.get());
  if (ret < 0)
  {
    SetError(error, "avcodec_send_packet 失败：" + AvError(ret));
    return false;
  }

  // 单帧静态图：送出整包后收第一帧。EAGAIN 表示还要继续收（复用循环覆盖）。
  ret = avcodec_receive_frame(context.get(), frame.get());
  if (ret == AVERROR(EAGAIN))
  {
    ret = avcodec_send_packet(context.get(), nullptr);
    if (ret < 0 && ret != AVERROR_EOF)
    {
      SetError(error, "avcodec_send_packet(flush) 失败：" + AvError(ret));
      return false;
    }
    ret = avcodec_receive_frame(context.get(), frame.get());
  }
  if (ret < 0)
  {
    SetError(error, "avcodec_receive_frame 失败：" + AvError(ret));
    return false;
  }

  const int sourceWidth = frame->width;
  const int sourceHeight = frame->height;
  if (sourceWidth <= 0 || sourceHeight <= 0)
  {
    SetError(error, "解码帧尺寸非法");
    return false;
  }

  // 只缩小、不放大；等比。
  double scale = 1.0;
  if (maxWidth > 0)
    scale = std::min(scale, static_cast<double>(maxWidth) / sourceWidth);
  if (maxHeight > 0)
    scale = std::min(scale, static_cast<double>(maxHeight) / sourceHeight);
  scale = std::min(scale, 1.0);

  const int targetWidth = std::max(1, static_cast<int>(sourceWidth * scale + 0.5));
  const int targetHeight = std::max(1, static_cast<int>(sourceHeight * scale + 0.5));

  std::unique_ptr<SwsContext, SwsDeleter> sws(sws_getContext(
      sourceWidth, sourceHeight, static_cast<AVPixelFormat>(frame->format), targetWidth,
      targetHeight, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr));
  if (!sws)
  {
    SetError(error, "sws_getContext 失败（源格式 " + std::to_string(frame->format) + "）");
    return false;
  }

  out.width = targetWidth;
  out.height = targetHeight;
  out.stride = targetWidth * 4;
  const size_t byteCount = static_cast<size_t>(out.stride) * static_cast<size_t>(targetHeight);
  // 契约要求 shared_ptr<const string> 持有像素（异步解码/跨线程共用，避免悬垂）。
  auto pixels = std::make_shared<std::string>(byteCount, '\0');
  uint8_t* destination[4] = {reinterpret_cast<uint8_t*>(&(*pixels)[0]), nullptr, nullptr,
                             nullptr};
  int destinationLinesize[4] = {out.stride, 0, 0, 0};
  const int scaled = sws_scale(sws.get(), frame->data, frame->linesize, 0, sourceHeight, destination,
                               destinationLinesize);
  if (scaled != targetHeight)
  {
    out = ui::ImageBuffer{};
    SetError(error, "sws_scale 行数不符：" + std::to_string(scaled) + " != " +
                        std::to_string(targetHeight));
    return false;
  }
  out.bgra = std::move(pixels);
  return true;
}

} // namespace ui::services
