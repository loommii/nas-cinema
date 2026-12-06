// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/AudioEngine/Engines/ActiveAE/ActiveAEFilter.cpp
// （GPL-2.0-or-later），归类 b：保留 abuffer→atempo→abuffersink 的图搭建与
// ProcessFilter 的进出语义，删掉 planar/重映射/EOF 重建（本工程不需要）。

#include "kodi/audio/AETempoFilter.h"

#include "kodi/platform/KodiLog.h"

#include <algorithm>
#include <cmath>
#include <cstring>

// 桌面自测（FNT_AUDIO_SELFCHECK_MAIN）用直通替身：这条构建链没有真 libavfilter，
// StubSwresample.cpp 里的 avfilter/AVFrame 桩只是占位符号，把真 AVFrame 当真结构用会踩坏内存
// （帧交替落在 VideoPlayerVideo.obj 的浮点格式化上、栈溢出 0xC00000FD，2026-12-04 定位）。
// 替身语义：IsActive() 恒 false（引擎走「atempo 不可用」回退分支，AudioSelfCheck 的
// 「无 atempo 时倍速回退」断言正是覆盖它），SetTempo 恒成功但不建图。
#ifdef FNT_AUDIO_SELFCHECK_MAIN

CAETempoFilter::~CAETempoFilter() = default;
void CAETempoFilter::Close() {}
bool CAETempoFilter::Initialize(AEDataFormat fmt, unsigned int /*sampleRate*/, unsigned int channels)
{
  m_fmt = fmt;
  m_tempo = 1.0;
  // 直通要按真实帧宽拷贝：float 交织 = channels × 4 字节（与 UWP 侧 av_get_bytes_per_sample 等价）。
  m_frameSize = channels * 4u;
  return true;
}
bool CAETempoFilter::SetTempo(double tempo)
{
  m_tempo = tempo;
  return true;
}
int CAETempoFilter::Process(uint8_t* out, int outMaxFrames, const uint8_t* in, int inFrames)
{
  if (!out || outMaxFrames <= 0 || !in || inFrames <= 0)
    return 0;
  const int take = std::min(outMaxFrames, inFrames);
  const unsigned int frameSize = m_frameSize ? m_frameSize : 1;
  std::memcpy(out, in, static_cast<size_t>(take) * frameSize);
  return take;
}
int CAETempoFilter::GetBufferedFrames() const { return 0; }

#else // 真实现（UWP）

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
}

namespace
{
AVSampleFormat ToPlanarOrPacked(AEDataFormat format)
{
  switch (format)
  {
    case AE_FMT_U8:
      return AV_SAMPLE_FMT_U8;
    case AE_FMT_S16LE:
    case AE_FMT_S16BE:
    case AE_FMT_S16NE:
      return AV_SAMPLE_FMT_S16;
    case AE_FMT_S32LE:
    case AE_FMT_S32BE:
    case AE_FMT_S32NE:
      return AV_SAMPLE_FMT_S32;
    case AE_FMT_FLOAT:
      return AV_SAMPLE_FMT_FLT;
    case AE_FMT_DOUBLE:
      return AV_SAMPLE_FMT_DBL;
    default:
      return AV_SAMPLE_FMT_NONE;
  }
}

// atempo 滤镜的 tempo 范围（ffmpeg 文档：0.5–100；官方 APK 的档位只用到 0.5–2.0）
constexpr double kMinTempo = 0.5;
constexpr double kMaxTempo = 2.0;
} // namespace

CAETempoFilter::~CAETempoFilter()
{
  Close();
}

void CAETempoFilter::Close()
{
  if (m_graph)
  {
    avfilter_graph_free(&m_graph);
    m_graph = nullptr;
    m_src = nullptr;
    m_sink = nullptr;
  }
  if (m_inFrame)
    av_frame_free(&m_inFrame);
  if (m_outFrame)
    av_frame_free(&m_outFrame);
  av_channel_layout_uninit(&m_layout);
  m_pending.clear();
  m_pendingFrames = 0;
  m_pendingOffset = 0;
  m_samplesIn = 0;
  m_samplesOut = 0;
  m_eof = false;
}

bool CAETempoFilter::Initialize(AEDataFormat fmt, unsigned int sampleRate, unsigned int channels)
{
  Close();
  if (ToPlanarOrPacked(fmt) == AV_SAMPLE_FMT_NONE || channels == 0 || sampleRate == 0)
  {
    CLog::LogF(LOGERROR, "CAETempoFilter::Initialize - unsupported format {}", static_cast<int>(fmt));
    return false;
  }
  m_fmt = fmt;
  m_sampleRate = sampleRate;
  m_channels = channels;
  m_frameSize = static_cast<unsigned int>(av_get_bytes_per_sample(ToPlanarOrPacked(fmt)) * channels);
  m_tempo = 1.0;
  return true;
}

bool CAETempoFilter::CreateGraph(double tempo)
{
  m_graph = avfilter_graph_alloc();
  if (!m_graph)
  {
    CLog::LogF(LOGERROR, "CAETempoFilter::CreateGraph - avfilter_graph_alloc failed");
    return false;
  }

  av_channel_layout_default(&m_layout, static_cast<int>(m_channels));

  // abuffer 的 args 与 Kodi 同格式（ActiveAEFilter.cpp:86-94）。
  char args[256] = {};
  std::snprintf(args, sizeof(args),
                "time_base=1/%u:sample_rate=%u:sample_fmt=%s:channel_layout=0x%" PRIx64, m_sampleRate,
                m_sampleRate, av_get_sample_fmt_name(ToPlanarOrPacked(m_fmt)),
                static_cast<uint64_t>(m_layout.u.mask));

  const AVFilter* srcFilter = avfilter_get_by_name("abuffer");
  const AVFilter* outFilter = avfilter_get_by_name("abuffersink");
  const AVFilter* atempoFilter = avfilter_get_by_name("atempo");
  if (!srcFilter || !outFilter || !atempoFilter)
  {
    CLog::LogF(LOGERROR,
               "CAETempoFilter::CreateGraph - avfilter_get_by_name failed（本构建未编入 atempo）");
    return false;
  }

  if (avfilter_graph_create_filter(&m_src, srcFilter, "in", args, nullptr, m_graph) < 0)
  {
    CLog::LogF(LOGERROR, "CAETempoFilter::CreateGraph - create abuffer failed");
    return false;
  }
  if (avfilter_graph_create_filter(&m_sink, outFilter, "out", nullptr, nullptr, m_graph) < 0)
  {
    CLog::LogF(LOGERROR, "CAETempoFilter::CreateGraph - create abuffersink failed");
    return false;
  }

  AVFilterContext* atempo = avfilter_graph_alloc_filter(m_graph, atempoFilter, "atempo");
  if (!atempo)
  {
    CLog::LogF(LOGERROR, "CAETempoFilter::CreateGraph - alloc atempo failed");
    return false;
  }
  char tempoArgs[64] = {};
  std::snprintf(tempoArgs, sizeof(tempoArgs), "tempo=%.4f", tempo);
  if (avfilter_init_str(atempo, tempoArgs) < 0)
  {
    CLog::LogF(LOGERROR, "CAETempoFilter::CreateGraph - init atempo failed");
    return false;
  }

  if (avfilter_link(m_src, 0, atempo, 0) < 0 || avfilter_link(atempo, 0, m_sink, 0) < 0)
  {
    CLog::LogF(LOGERROR, "CAETempoFilter::CreateGraph - link failed");
    return false;
  }
  if (avfilter_graph_config(m_graph, nullptr) < 0)
  {
    CLog::LogF(LOGERROR, "CAETempoFilter::CreateGraph - graph_config failed");
    return false;
  }

  m_inFrame = av_frame_alloc();
  m_outFrame = av_frame_alloc();
  if (!m_inFrame || !m_outFrame)
  {
    CLog::LogF(LOGERROR, "CAETempoFilter::CreateGraph - frame_alloc failed");
    return false;
  }

  m_samplesIn = 0;
  m_samplesOut = 0;
  m_eof = false;
  CLog::LogF(LOGDEBUG, "CAETempoFilter - atempo graph ready (tempo={:.3f}, {} Hz {} ch)", tempo,
             m_sampleRate, m_channels);
  return true;
}

void CAETempoFilter::DrainEof()
{
  if (m_graph)
  {
    avfilter_graph_free(&m_graph);
    m_graph = nullptr;
    m_src = nullptr;
    m_sink = nullptr;
  }
  if (m_inFrame)
    av_frame_free(&m_inFrame);
  if (m_outFrame)
    av_frame_free(&m_outFrame);
  av_channel_layout_uninit(&m_layout);
  m_eof = true;
}

bool CAETempoFilter::SetTempo(double tempo)
{
  tempo = std::clamp(tempo, kMinTempo, kMaxTempo);

  // 1.0（误差内）等价于关闭滤镜：直通最省 CPU，也不引入额外延迟。
  if (std::abs(tempo - 1.0) < 1e-3)
  {
    Close();
    m_tempo = 1.0;
    return true;
  }

  if (m_graph && std::abs(tempo - m_tempo) < 1e-4)
  {
    m_tempo = tempo;
    return true;
  }

  // tempo 变了（或首次建图）：重建。atempo 的 `tempo` 选项只在 init 时生效，
  // 重建比 av_opt_set + 重新 config 简单，语义与上游 ChangeFilter 等价。
  const AEDataFormat fmt = m_fmt;
  const unsigned int rate = m_sampleRate;
  const unsigned int channels = m_channels;
  Close();
  m_fmt = fmt;
  m_sampleRate = rate;
  m_channels = channels;
  m_frameSize = static_cast<unsigned int>(av_get_bytes_per_sample(ToPlanarOrPacked(fmt)) * channels);
  m_tempo = tempo;
  if (!CreateGraph(tempo))
  {
    // 建不起来就退回直通（调用方看到 false 会走 swr 保底，不会静音）
    Close();
    m_tempo = 1.0;
    return false;
  }
  return true;
}

int CAETempoFilter::Process(uint8_t* out, int outMaxFrames, const uint8_t* in, int inFrames)
{
  if (!m_graph || !m_inFrame || !m_outFrame)
    return -1;
  if (outMaxFrames <= 0)
    return 0;

  // 1) 先吐上次没吐完的尾巴。
  if (m_pendingOffset < m_pendingFrames)
  {
    const unsigned int avail = m_pendingFrames - m_pendingOffset;
    const unsigned int take = std::min(static_cast<unsigned int>(outMaxFrames), avail);
    std::memcpy(out,
                m_pending.data() + static_cast<size_t>(m_pendingOffset) * m_frameSize,
                static_cast<size_t>(take) * m_frameSize);
    m_pendingOffset += take;
    if (m_pendingOffset >= m_pendingFrames)
    {
      m_pending.clear();
      m_pendingFrames = 0;
      m_pendingOffset = 0;
    }
    // 有积压时先不喂新输入：滤镜自己的 in-link 也会背压，喂太多只会让延迟变大。
    if (take > 0) return static_cast<int>(take);
  }

  // 2) 喂输入。
  if (in && inFrames > 0)
  {
    av_frame_unref(m_inFrame);
    m_inFrame->format = ToPlanarOrPacked(m_fmt);
    m_inFrame->sample_rate = static_cast<int>(m_sampleRate);
    m_inFrame->nb_samples = inFrames;
    av_channel_layout_uninit(&m_inFrame->ch_layout);
    av_channel_layout_copy(&m_inFrame->ch_layout, &m_layout);
    if (avcodec_fill_audio_frame(m_inFrame, static_cast<int>(m_channels),
                                 ToPlanarOrPacked(m_fmt), in,
                                 inFrames * static_cast<int>(m_frameSize), 1) < 0)
    {
      CLog::LogF(LOGERROR, "CAETempoFilter::Process - fill_audio_frame failed");
      DrainEof();
      return -1;
    }
    m_samplesIn += inFrames;
    if (av_buffersrc_write_frame(m_src, m_inFrame) < 0)
    {
      CLog::LogF(LOGERROR, "CAETempoFilter::Process - buffersrc_write_frame failed");
      DrainEof();
      return -1;
    }
  }

  // 3) 取输出。
  av_frame_unref(m_outFrame);
  const int ret = av_buffersink_get_frame(m_sink, m_outFrame);
  if (ret == AVERROR(EAGAIN))
    return 0;  // 还需要更多输入（WSOLA 窗口未满）
  if (ret == AVERROR_EOF)
  {
    DrainEof();
    return 0;
  }
  if (ret < 0)
  {
    CLog::LogF(LOGERROR, "CAETempoFilter::Process - buffersink_get_frame failed ({})", ret);
    DrainEof();
    return -1;
  }

  const int total = m_outFrame->nb_samples;
  const int take = std::min(outMaxFrames, total);
  // 交织格式只有 data[0] 一路平面（Kodi 的 ProcessFilter 也按 planes=1 走 memcpy）。
  std::memcpy(out, m_outFrame->data[0], static_cast<size_t>(take) * m_frameSize);
  m_samplesOut += take;

  if (take < total)
  {
    // 输出容量不够：剩余样本进 pending，下次先吐。
    m_pending.assign(m_outFrame->data[0] + static_cast<size_t>(take) * m_frameSize,
                     m_outFrame->data[0] + static_cast<size_t>(total) * m_frameSize);
    m_pendingFrames = static_cast<unsigned int>(total - take);
    m_pendingOffset = 0;
  }
  av_frame_unref(m_outFrame);
  return take;
}

int CAETempoFilter::GetBufferedFrames() const
{
  if (!m_graph)
    return 0;
  // 输入缓冲里还压着多少「atempo 输入帧」（Kodi GetBufferedSamples 同式，ActiveAEFilter.cpp:353）。
  // 单位是 atempo 的输入帧，不是媒体帧：调用方要乘 (2−swrRR) 再除 tempo 才是媒体秒。
  // m_pending（输出侧未取走的尾巴）已经离开滤镜，不计入积压。
  const int64_t buffered = m_samplesIn - static_cast<int64_t>(m_samplesOut * m_tempo);
  return buffered > 0 ? static_cast<int>(buffered) : 0;
}

#endif // FNT_AUDIO_SELFCHECK_MAIN
