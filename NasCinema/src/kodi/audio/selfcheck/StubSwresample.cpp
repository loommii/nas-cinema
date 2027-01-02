// SPDX-License-Identifier: GPL-2.0-or-later
//
// 桌面自测专用的 swresample 替身（线性插值）。只在 FNT_AUDIO_SELFCHECK_MAIN 下编译。
//
// 背景：UWP 版的 ffmpeg 静态库（tmp/ffmpeg-uwp-9.0.2/lib/*.lib）针对 UWP CRT 编，
// 链进桌面控制台程序会缺一堆 __imp_* / BCrypt* 符号（本机没有桌面版 ffmpeg SDK）。
// 所以自测里用一个只做「线性插值 + rr 变步长」的替身占据 swr_* 符号：
//   · 验证的是时序（AE 供给、sink 延迟、SyncStream、CalcResampleRatio 的 rr 生效），
//     不是音频质量——质量由 UWP 构建里真正的 libswresample 负责。
//   · 只支持「输入输出声道数相同」，与自测素材（mono 44.1k → mono 48k）相符。

#ifdef FNT_AUDIO_SELFCHECK_MAIN

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavfilter/avfilter.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libavutil/rational.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

// AEResampler.cpp 只用 SwrContext*，所以替身结构体可以完全自定义
struct SwrContext
{
  int inRate{0};
  int outRate{0};
  int inChannels{0};
  int outChannels{0};
  double pos{0.0};         // 相对 pending 缓冲的浮点位置（帧）
  double compFactor{1.0};  // swr_set_compensation 得到的 rr
  // 上一轮没渲染完的输入（交织）。必须留：真实 swr 是「吃多少存多少」的，
  // 不留就会每轮丢掉约 3% 的输入（实测「已播内容比 pts 标签慢」→ 音画偏差随时间爬升 +120 ms）。
  std::vector<float> pending;
};

extern "C" {

int swr_alloc_set_opts2(SwrContext** ps,
                        const AVChannelLayout* outLayout,
                        enum AVSampleFormat outFmt,
                        int outSampleRate,
                        const AVChannelLayout* inLayout,
                        enum AVSampleFormat inFmt,
                        int inSampleRate,
                        int /*logOffset*/,
                        void* /*logCtx*/)
{
  if (!ps || !outLayout || !inLayout)
    return -1;

  // 替身只支持 float 交织；声道数可以不同（真实 swr 做标准下混，替身做等权混音——自测只关心帧数与时序）
  if (outFmt != AV_SAMPLE_FMT_FLT || inFmt != AV_SAMPLE_FMT_FLT)
    return -1;

  auto* ctx = new SwrContext();
  ctx->inRate = inSampleRate;
  ctx->outRate = outSampleRate;
  ctx->inChannels = static_cast<int>(inLayout->nb_channels);
  ctx->outChannels = static_cast<int>(outLayout->nb_channels);
  ctx->pending.clear();
  *ps = ctx;
  return 0;
}

int swr_init(SwrContext* ctx)
{
  return ctx && ctx->inRate > 0 && ctx->outRate > 0 ? 0 : -1;
}

void swr_free(SwrContext** ps)
{
  if (ps)
  {
    delete *ps;
    *ps = nullptr;
  }
}

int swr_set_compensation(SwrContext* ctx, int sampleDelta, int compensationDistance)
{
  if (!ctx)
    return -1;
  if (compensationDistance == 0)
  {
    ctx->compFactor = 1.0;
    return 0;
  }
  // Kodi 的 delta/distance 比例就是 rr−1（见 AEResampleFFMPEG.cpp:195-200）
  ctx->compFactor = 1.0 + static_cast<double>(sampleDelta) / compensationDistance;
  return 0;
}

// 与 FFmpeg 9 头一致：out 是 uint8_t* const*、in 是 const uint8_t* const*（6.1.1 的旧签名
// 在 C++ 下会与头里的 extern "C" 声明冲突 C2733）。
int swr_convert(SwrContext* ctx,
                uint8_t* const* out,
                int outCount,
                const uint8_t* const* in,
                int inCount)
{
  if (!ctx || !out || !out[0] || outCount <= 0)
    return -1;

  if (!in || !in[0] || inCount <= 0)
    return 0;

  const int inCh = ctx->inChannels;
  const int outCh = ctx->outChannels;
  const float* src = reinterpret_cast<const float*>(in[0]);
  float* dst = reinterpret_cast<float*>(out[0]);

  // 本轮可用的输入 = 上轮剩下的 + 新来的（按输入声道交织）
  std::vector<float> buf = ctx->pending;
  buf.insert(buf.end(), src, src + static_cast<size_t>(inCount) * inCh);
  const int total = static_cast<int>(buf.size() / inCh);

  // 每产出一个输出帧，输入位置前进多少帧（rr > 1 → 步长更小 → 输出更多 → 播得更快）
  const double step = (static_cast<double>(ctx->inRate) / ctx->outRate) / ctx->compFactor;

  int produced = 0;
  while (produced < outCount && ctx->pos < total - 1)
  {
    const int i0 = static_cast<int>(ctx->pos);
    const double frac = ctx->pos - i0;

    for (int c = 0; c < outCh; c++)
    {
      if (outCh == inCh)
      {
        const float a = buf[static_cast<size_t>(i0) * inCh + c];
        const float b = buf[static_cast<size_t>(i0 + 1) * inCh + c];
        dst[static_cast<size_t>(produced) * outCh + c] = static_cast<float>(a * (1.0 - frac) + b * frac);
      }
      else
      {
        // 声道数变化（典型：6ch → 立体声设备）：等权混音，只要帧数对
        float a = 0.0f;
        float b = 0.0f;
        for (int k = 0; k < inCh; k++)
        {
          a += buf[static_cast<size_t>(i0) * inCh + k];
          b += buf[static_cast<size_t>(i0 + 1) * inCh + k];
        }
        a /= static_cast<float>(inCh);
        b /= static_cast<float>(inCh);
        dst[static_cast<size_t>(produced) * outCh + c] = static_cast<float>(a * (1.0 - frac) + b * frac);
      }
    }

    produced++;
    ctx->pos += step;
  }

  // 还没渲染的输入留到下一轮（不丢），pos 转成相对新 pending 的位置
  int consumed = static_cast<int>(std::floor(std::min(ctx->pos, static_cast<double>(total))));
  consumed = std::max(0, std::min(consumed, total));
  ctx->pending.assign(buf.begin() + static_cast<size_t>(consumed) * inCh, buf.end());
  ctx->pos -= consumed;
  if (ctx->pos < 0.0)
    ctx->pos = 0.0;

  return produced;
}


int swr_get_out_samples(SwrContext* ctx, int inSamples)
{
  if (!ctx || inSamples < 0)
    return -1;

  // 上界：按速率比与 rr 缩放后再给一点余量（真实 swr 也返回上界语义）
  const double rate = static_cast<double>(ctx->outRate) / std::max(1, ctx->inRate);
  const double scaled = static_cast<double>(inSamples) * rate * ctx->compFactor;
  return static_cast<int>(scaled) + 64;
}

int64_t swr_get_delay(SwrContext* ctx, int64_t /*base*/)
{
  if (!ctx)
    return 0;
  // 压着没渲染的输入帧数（与真实 swr 的语义一致，供 GetStreamBufferedTime 记账）
  return static_cast<int64_t>(ctx->pending.size() / std::max(1, ctx->inChannels));
}

int av_opt_set_double(void* /*obj*/, const char* /*name*/, double /*val*/, int /*searchFlags*/)
{
  return 0; // 替身没有可配项
}

// av_channel_layout_default/uninit 由 libavutil 提供——桌面自测也不链 ffmpeg，这里给最小实现
void av_channel_layout_default(AVChannelLayout* layout, int nbChannels)
{
  if (!layout)
    return;
  std::memset(layout, 0, sizeof(*layout));
  layout->order = AV_CHANNEL_ORDER_UNSPEC;
  layout->nb_channels = nbChannels;
}

void av_channel_layout_uninit(AVChannelLayout* /*layout*/)
{
}

// #142 S4b：AEUtil::GetAVChannelIndex（被 CAESinkWASAPI/AEUtil 链入桌面自测）要用这两个；
// 桌面不链 libavutil，给最小实现（NATIVE 顺序 + mask 置位顺序）。
int av_channel_layout_from_mask(AVChannelLayout* layout, uint64_t mask)
{
  if (!layout)
    return -22; // AVERROR(EINVAL)
  std::memset(layout, 0, sizeof(*layout));
  layout->order = AV_CHANNEL_ORDER_NATIVE;
  layout->u.mask = mask;
  layout->nb_channels = 0;
  for (uint64_t m = mask; m; m &= m - 1)
    layout->nb_channels++;
  return 0;
}

int av_channel_layout_index_from_channel(const AVChannelLayout* layout, enum AVChannel channel)
{
  if (!layout || channel == AV_CHAN_NONE || channel < 0 || channel >= 64)
    return -1;
  const uint64_t bit = 1ULL << static_cast<unsigned>(channel);
  if (!(layout->u.mask & bit))
    return -1;
  int index = 0;
  for (uint64_t m = layout->u.mask & (bit - 1); m; m &= m - 1)
    index++;
  return index;
}

// DemuxPacketUtils.cpp（platform 层）会用到这两个；自测的包不带 side data，运行时不会真调
AVPacket* av_packet_alloc(void)
{
  return nullptr;
}

void av_packet_free(AVPacket** pkt)
{
  if (pkt)
    *pkt = nullptr;
}
}


// ---------------------------------------------------------------------------
// avfilter / av_frame 的极简替身（t110：atempo 滤镜引入后自测也要能链）
// ---------------------------------------------------------------------------
// 自测只需要「atempo 走不通时退回 swr」这条路径：SetTempo 建图失败 → ApplyResampleRatio
// 回退到 swr 全量补偿。这里让 avfilter_get_by_name 恒返回 nullptr，从而不依赖真滤镜。
extern "C" {

// 图永远建不起来（下面 avfilter_get_by_name 恒 nullptr），帧对象也就永远不会被用；
// 返回 nullptr 即可，不需要真 AVFrame 的完整定义。
struct AVFrame;
AVFrame* av_frame_alloc(void)
{
  return nullptr;
}

void av_frame_free(AVFrame** frame)
{
  if (frame) *frame = nullptr;
}

void av_frame_unref(AVFrame* /*frame*/) {}

const AVFilter* avfilter_get_by_name(const char* /*name*/)
{
  return nullptr;  // 强制 CAETempoFilter::CreateGraph 失败 → 回退 swr 路径
}

AVFilterGraph* avfilter_graph_alloc(void)
{
  return nullptr;
}

void avfilter_graph_free(AVFilterGraph** graph)
{
  if (graph) *graph = nullptr;
}

int av_channel_layout_copy(AVChannelLayout* dst, const AVChannelLayout* src)
{
  if (dst && src) *dst = *src;
  return 0;
}

int av_get_bytes_per_sample(AVSampleFormat fmt)
{
  switch (fmt)
  {
    case AV_SAMPLE_FMT_U8: return 1;
    case AV_SAMPLE_FMT_S16: return 2;
    case AV_SAMPLE_FMT_S32:
    case AV_SAMPLE_FMT_FLT: return 4;
    case AV_SAMPLE_FMT_DBL: return 8;
    default: return 0;
  }
}

int avcodec_fill_audio_frame(AVFrame* /*frame*/, int /*nb_channels*/, AVSampleFormat /*sample_fmt*/,
                             const unsigned char* /*buf*/, int /*buf_size*/, int /*align*/)
{
  return -1;  // 图建不起来，永远不会走到这里
}

// 图建不起来（avfilter_get_by_name 恒 nullptr），下面这些在运行时不会真被调到；
// 只需要满足链接。语义按「失败」返回。
const char* av_get_sample_fmt_name(enum AVSampleFormat /*fmt*/) { return "flt"; }
int avfilter_link(AVFilterContext* /*src*/, unsigned /*srcpad*/, AVFilterContext* /*dst*/,
                  unsigned /*dstpad*/)
{
  return -1;
}
int avfilter_init_str(AVFilterContext* /*ctx*/, const char* /*args*/) { return -1; }
AVFilterContext* avfilter_graph_alloc_filter(AVFilterGraph* /*graph*/, const AVFilter* /*filter*/,
                                             const char* /*name*/)
{
  return nullptr;
}
int avfilter_graph_create_filter(AVFilterContext** filt, const AVFilter* /*filter*/,
                                  const char* /*name*/, const char* /*args*/, void* /*opaque*/,
                                  AVFilterGraph* /*graph*/)
{
  if (filt) *filt = nullptr;
  return -1;
}
int avfilter_graph_config(AVFilterGraph* /*graph*/, void* /*opaque*/) { return -1; }
int av_buffersink_get_frame(AVFilterContext* /*ctx*/, AVFrame* /*frame*/) { return -1; }
int av_buffersrc_write_frame(AVFilterContext* /*ctx*/, const AVFrame* /*frame*/) { return -1; }

} // extern "C"

#endif // FNT_AUDIO_SELFCHECK_MAIN
