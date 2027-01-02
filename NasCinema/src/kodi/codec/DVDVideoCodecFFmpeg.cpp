// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodecFFmpeg.cpp（40 KB），归类 b。
// 补丁清单见 DVDVideoCodecFFmpeg.h。
//
// 拆成两个编译单元：本文件 = 软解缓冲池、Open/Dispose、AddData、GetPicture 主循环；
// DVDVideoCodecFFmpegPicture.cpp = GetPictureCommon / SetPictureParams / 丢帧统计。

#include "kodi/codec/DVDVideoCodecFFmpeg.h"

#include "kodi/codec/DolbyVisionRpu.h"
#include "kodi/codec/DVDFactoryCodec.h"
#include "kodi/platform/CriticalSection.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/platform/StringUtils.h"
#include "kodi/player/ProcessInfo.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <utility>

extern "C" {
#include <libavcodec/defs.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}

namespace
{
// 对应上游 DVDVideoCodecFFmpeg.cpp:56-63 的 EFilterFlags
enum EFilterFlags
{
  FILTER_NONE = 0x0,
  FILTER_DEINTERLACE_BWDIF = 0x1,
  FILTER_DEINTERLACE_ANY = 0xf,
  FILTER_DEINTERLACE_FLAGGED = 0x10,
  FILTER_DEINTERLACE_HALFED = 0x20,
  FILTER_ROTATE = 0x40,
};
} // namespace

// ---------------------------------------------------------------- 软解缓冲池
// 对应 DVDVideoCodecFFmpeg.cpp:69-181 的 CVideoBufferFFmpeg / CVideoBufferPoolFFmpeg。
// 声明在头文件里（两个编译单元都要用），实现放这里。

CVideoBufferFFmpeg::CVideoBufferFFmpeg(int id) : CVideoBuffer(id)
{
  m_pFrame = av_frame_alloc();
}

CVideoBufferFFmpeg::~CVideoBufferFFmpeg()
{
  av_frame_free(&m_pFrame);
}

void CVideoBufferFFmpeg::GetPlanes(uint8_t* (&planes)[YuvImage::MAX_PLANES])
{
  planes[0] = m_pFrame->data[0];
  planes[1] = m_pFrame->data[1];
  planes[2] = m_pFrame->data[2];
}

void CVideoBufferFFmpeg::GetStrides(int (&strides)[YuvImage::MAX_PLANES])
{
  strides[0] = m_pFrame->linesize[0];
  strides[1] = m_pFrame->linesize[1];
  strides[2] = m_pFrame->linesize[2];
}

void CVideoBufferFFmpeg::SetRef(AVFrame* frame)
{
  av_frame_unref(m_pFrame);
  av_frame_move_ref(m_pFrame, frame);
  m_pixFormat = static_cast<AVPixelFormat>(m_pFrame->format);
}

void CVideoBufferFFmpeg::Unref()
{
  av_frame_unref(m_pFrame);
}

CVideoBufferPoolFFmpeg::~CVideoBufferPoolFFmpeg()
{
  for (auto buf : m_all)
    delete buf;
}

CVideoBuffer* CVideoBufferPoolFFmpeg::Get()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  CVideoBufferFFmpeg* buf = nullptr;
  if (!m_free.empty())
  {
    const int idx = m_free.front();
    m_free.pop_front();
    m_used.push_back(idx);
    buf = m_all[idx];
  }
  else
  {
    const int id = static_cast<int>(m_all.size());
    buf = new CVideoBufferFFmpeg(id);
    m_all.push_back(buf);
    m_used.push_back(id);
  }

  buf->Acquire(GetPtr());
  return buf;
}

void CVideoBufferPoolFFmpeg::Return(int id)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  m_all[id]->Unref();
  auto it = m_used.begin();
  while (it != m_used.end())
  {
    if (*it == id)
    {
      m_used.erase(it);
      break;
    }
    ++it;
  }
  m_free.push_back(id);
}

size_t CVideoBufferPoolFFmpeg::UsedCount()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  return m_used.size();
}

// ---------------------------------------------------------------- CDropControl
// 对应 DVDVideoCodecFFmpeg.cpp:196-246
// 对应 Kodi DVDVideoCodecFFmpeg.cpp:191-245（t44 对齐）。
//
// 给「迟到帧」判定提供「一帧本该多长」的基准 m_diffPTS，是 player 侧
// CalcDropRequirement 的第一层：基准偏了，丢帧判定整体就偏。判据逐条对齐上游：
//   1. INIT 阶段累加时 pts 与 lastPTS 都要有效；只查 pts 会把 lastPTS 为 NOPTS
//      时的垃圾差值累进去。
//   2. 求均值门槛是 count > 10；门槛太低时前几帧的间隔里混着首帧的 NOPTS 跳过，
//      基准抖动大。
//   3. 求完均值要 m_diffPTS > 0 才进 VALID。diffPTS=0 会让后面的比较恒不成立，
//      丢帧检测静默失效。
//   4. VALID 下的判据是 |Δ − diffPTS| > diffPTS × 0.2，双向偏离；只判
//      「间隔 > 2 倍」是单向且阈值宽松得多。
//   5. 连续 5 次偏离要 Reset(true) 重算基准；只累加不重置，基准一旦错就一直错。
// Reset(bool init)：init=true 回 INIT 重算，init=false 只在当前不是 VALID 时重置。
CDVDVideoCodecFFmpeg::CDropControl::CDropControl()
{
  Reset(true);
}

void CDVDVideoCodecFFmpeg::CDropControl::Reset(bool init)
{
  m_lastPTS = AV_NOPTS_VALUE;

  if (init || m_state != VALID)
  {
    m_count = 0;
    m_diffPTS = 0;
    m_state = INIT;
  }
}

void CDVDVideoCodecFFmpeg::CDropControl::Process(int64_t pts, bool drop)
{
  if (m_state == INIT)
  {
    if (pts != AV_NOPTS_VALUE && m_lastPTS != AV_NOPTS_VALUE)
    {
      m_diffPTS += pts - m_lastPTS;
      m_count++;
    }
    if (m_count > 10)
    {
      m_diffPTS = m_diffPTS / m_count;
      if (m_diffPTS > 0)
      {
        CLog::LogF(LOGINFO, "CDVDVideoCodecFFmpeg::CDropControl: calculated diff time: {}",
                  m_diffPTS);
        m_state = CDropControl::VALID;
        m_count = 0;
      }
    }
  }
  else if (m_state == VALID && !drop)
  {
    if (std::abs(pts - m_lastPTS - m_diffPTS) > m_diffPTS * 0.2)
    {
      m_count++;
      if (m_count > 5)
      {
        CLog::LogF(LOGINFO, "CDVDVideoCodecFFmpeg::CDropControl: lost diff");
        Reset(true);
      }
    }
    else
    {
      m_count = 0;
    }
  }
  m_lastPTS = pts;
}

// ---------------------------------------------------------------- GetFormat

// 对应 DVDVideoCodecFFmpeg.cpp:247-306
// 硬解协商：ffmpeg 给出候选像素格式清单，按顺序问注册的硬解工厂。
// 只有单线程硬解模式（STATE_HW_SINGLE）才允许硬解，帧级多线程与硬解互斥。
enum AVPixelFormat CDVDVideoCodecFFmpeg::GetFormat(struct AVCodecContext* avctx,
                                                   const AVPixelFormat* fmt)
{
  auto* cb = static_cast<ICallbackHWAccel*>(avctx->opaque);
  auto* ctx = dynamic_cast<CDVDVideoCodecFFmpeg*>(cb);

  if (!ctx)
    return avcodec_default_get_format(avctx, fmt);

  const char* pixFmtName = av_get_pix_fmt_name(*fmt);

  ctx->m_processInfo.SetVideoDimensions(avctx->coded_width, avctx->coded_height);

  // 帧线程开着时不允许硬解；VC1 的 profile 会先被报成 UNKNOWN，跳过这一次
  if (ctx->m_decoderState != STATE_HW_SINGLE ||
      (avctx->codec_id == AV_CODEC_ID_VC1 && avctx->profile == AV_PROFILE_UNKNOWN))
  {
    const AVPixelFormat defaultFmt = avcodec_default_get_format(avctx, fmt);
    pixFmtName = av_get_pix_fmt_name(defaultFmt);
    ctx->m_processInfo.SetVideoPixelFormat(pixFmtName ? pixFmtName : "");
    ctx->m_processInfo.SetSwDeinterlacingMethods();
    return defaultFmt;
  }

  // 硬解被取消：恢复 ffmpeg 默认取缓冲
  if (ctx->HasHardware())
  {
    ctx->SetHardware(nullptr);
    avctx->get_buffer2 = avcodec_default_get_buffer2;
    avctx->slice_flags = 0;
    av_buffer_unref(&avctx->hw_frames_ctx);
  }

  const AVPixelFormat* cur = fmt;
  while (*cur != AV_PIX_FMT_NONE)
  {
    pixFmtName = av_get_pix_fmt_name(*cur);

    IHardwareDecoder* pDecoder =
        CDVDFactoryCodec::CreateVideoCodecHWAccel(ctx->m_hints, ctx->m_processInfo, *cur);
    if (pDecoder)
    {
      if (pDecoder->Open(avctx, ctx->m_pCodecContext, *cur))
      {
        ctx->m_processInfo.SetVideoPixelFormat(pixFmtName ? pixFmtName : "");
        ctx->SetHardware(pDecoder);
        return *cur;
      }
      pDecoder->Release();
    }
    cur++;
  }

  ctx->m_processInfo.SetVideoPixelFormat(pixFmtName ? pixFmtName : "");
  ctx->m_decoderState = STATE_HW_FAILED;
  return avcodec_default_get_format(avctx, fmt);
}

// ---------------------------------------------------------------- 生命周期

// 诊断/自测：把硬解状态机的枚举翻成可读名字（日志与断言都用它）
const char* CDVDVideoCodecFFmpeg::DecoderStateName(EDecoderState state)
{
  switch (state)
  {
    case STATE_NONE:
      return "NONE";
    case STATE_HW_SINGLE:
      return "HW_SINGLE";
    case STATE_SW_SINGLE:
      return "SW_SINGLE";
    case STATE_SW_MULTI:
      return "SW_MULTI";
    case STATE_HW_FAILED:
      return "HW_FAILED";
  }
  return "?";
}

// 对应 DVDVideoCodecFFmpeg.cpp:308-316
CDVDVideoCodecFFmpeg::CDVDVideoCodecFFmpeg(CProcessInfo& processInfo)
  : m_videoBufferPool(std::make_shared<CVideoBufferPoolFFmpeg>()), m_processInfo(processInfo)
{
  m_decoderState = STATE_NONE;
}

CDVDVideoCodecFFmpeg::~CDVDVideoCodecFFmpeg()
{
  Dispose();
}

// 对应 DVDVideoCodecFFmpeg.cpp:318-337
void CDVDVideoCodecFFmpeg::Dispose()
{
  av_frame_free(&m_pFrame);
  av_frame_free(&m_pDecodedFrame);
  av_frame_free(&m_pFilterFrame);
  avcodec_free_context(&m_pCodecContext);

  if (m_pHardware)
  {
    m_pHardware->Release();
    m_pHardware = nullptr;
  }

  FilterClose();
}

// 对应 DVDVideoCodecFFmpeg.cpp:485-539
void CDVDVideoCodecFFmpeg::SetFilters()
{
  // 让解码器侧做去隔行（软解路径；硬解不走 filter）
  EINTERLACEMETHOD mInt =
      static_cast<EINTERLACEMETHOD>(m_processInfo.GetVideoSettings().m_InterlaceMethod);

  if (!m_processInfo.Supports(mInt))
    mInt = m_processInfo.GetFallbackDeintMethod();

  unsigned int filters = 0;

  if (mInt != VS_INTERLACEMETHOD_NONE && m_interlaced)
  {
    if (mInt == VS_INTERLACEMETHOD_DEINTERLACE)
      filters = FILTER_DEINTERLACE_ANY;
    else if (mInt == VS_INTERLACEMETHOD_DEINTERLACE_HALF)
      filters = FILTER_DEINTERLACE_ANY | FILTER_DEINTERLACE_HALFED;

    if (filters)
      filters |= FILTER_DEINTERLACE_FLAGGED;
  }

  if (m_codecControlFlags & DVD_CODEC_CTRL_ROTATE)
    filters |= FILTER_ROTATE;

  m_filters_next.clear();

  if (filters & FILTER_ROTATE)
  {
    switch (m_iOrientation)
    {
      case 90:
        m_filters_next += "transpose=1";
        break;
      case 180:
        m_filters_next += "vflip,hflip";
        break;
      case 270:
        m_filters_next += "transpose=2";
        break;
      default:
        break;
    }
  }

  if (filters & FILTER_DEINTERLACE_BWDIF)
  {
    if (filters & FILTER_DEINTERLACE_HALFED)
      m_filters_next = "bwdif=0:-1";
    else
      m_filters_next = "bwdif=1:-1";

    if (filters & FILTER_DEINTERLACE_FLAGGED)
      m_filters_next += ":1";
  }
}

// 对应 DVDVideoCodecFFmpeg.cpp:1165-1278
int CDVDVideoCodecFFmpeg::FilterOpen(const std::string& filters, bool scale)
{
  int result;

  if (m_pFilterGraph)
    FilterClose();

  if (filters.empty() && !scale)
    return 0;

  if (m_pHardware)
  {
    CLog::Log(LOGWARNING, "CDVDVideoCodecFFmpeg::FilterOpen - skipped opening filters on hardware decode");
    return 0;
  }

  if (!(m_pFilterGraph = avfilter_graph_alloc()))
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecFFmpeg::FilterOpen - unable to alloc filter graph");
    return -1;
  }

  const AVFilter* srcFilter = avfilter_get_by_name("buffer");
  const AVFilter* outFilter = avfilter_get_by_name("buffersink");

  std::string args = StringUtils::Format(
      "video_size={}x{}:pix_fmt={}:time_base={}/{}:pixel_aspect={}/{}", m_pCodecContext->width,
      m_pCodecContext->height, m_pCodecContext->pix_fmt,
      m_pCodecContext->time_base.num ? m_pCodecContext->time_base.num : 1,
      m_pCodecContext->time_base.num ? m_pCodecContext->time_base.den : 1,
      m_pCodecContext->sample_aspect_ratio.num != 0 ? m_pCodecContext->sample_aspect_ratio.num : 1,
      m_pCodecContext->sample_aspect_ratio.num != 0 ? m_pCodecContext->sample_aspect_ratio.den : 1);

  // 22.0：先建 out 并设好像素格式再建 src（上游 :1322-1356）。
  // 注：上游那行 `if ((result = avfilter_init_str(...) < 0))` 括号写错（result 会变成 0/1），
  // 这里按本意写成 `(result = ...) < 0`。
  if (!((m_pFilterOut = avfilter_graph_alloc_filter(m_pFilterGraph, outFilter, "out"))))
  {
    CLog::LogF(LOGERROR, "unable to alloc filter out");
    return -1;
  }

#if LIBAVFILTER_BUILD >= AV_VERSION_INT(10, 6, 100)
  if ((result = av_opt_set_array(m_pFilterOut, "pixel_formats", AV_OPT_SEARCH_CHILDREN, 0,
                                 m_formats.size(), AV_OPT_TYPE_PIXEL_FMT, m_formats.data())) < 0)
#else
  if ((result = av_opt_set_int_list(m_pFilterOut, "pix_fmts", m_formats.data(), AV_PIX_FMT_NONE,
                                    AV_OPT_SEARCH_CHILDREN)) < 0)
#endif
  {
    CLog::LogF(LOGERROR, "failed setting pix formats");
    return result;
  }

  if ((result = avfilter_init_str(m_pFilterOut, nullptr)) < 0)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecFFmpeg::FilterOpen - avfilter_init_str: out");
    avfilter_free(m_pFilterOut);
    return result;
  }

  if ((result = avfilter_graph_create_filter(&m_pFilterIn, srcFilter, "src", args.c_str(), NULL,
                                             m_pFilterGraph)) < 0)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecFFmpeg::FilterOpen - avfilter_graph_create_filter: src");
    return result;
  }

  if (!filters.empty())
  {
    AVFilterInOut* outputs = avfilter_inout_alloc();
    AVFilterInOut* inputs = avfilter_inout_alloc();

    outputs->name = av_strdup("in");
    outputs->filter_ctx = m_pFilterIn;
    outputs->pad_idx = 0;
    outputs->next = nullptr;

    inputs->name = av_strdup("out");
    inputs->filter_ctx = m_pFilterOut;
    inputs->pad_idx = 0;
    inputs->next = nullptr;

    result = avfilter_graph_parse_ptr(m_pFilterGraph, m_filters.c_str(), &inputs, &outputs, NULL);
    avfilter_inout_free(&outputs);
    avfilter_inout_free(&inputs);

    if (result < 0)
    {
      CLog::Log(LOGERROR, "CDVDVideoCodecFFmpeg::FilterOpen - avfilter_graph_parse");
      return result;
    }

    if (filters.compare(0, 5, "bwdif") == 0)
      m_processInfo.SetVideoDeintMethod(filters);
    else
      m_processInfo.SetVideoDeintMethod("none");
  }
  else
  {
    if ((result = avfilter_link(m_pFilterIn, 0, m_pFilterOut, 0)) < 0)
    {
      CLog::Log(LOGERROR, "CDVDVideoCodecFFmpeg::FilterOpen - avfilter_link");
      return result;
    }

    m_processInfo.SetVideoDeintMethod("none");
  }

  if ((result = avfilter_graph_config(m_pFilterGraph, nullptr)) < 0)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecFFmpeg::FilterOpen - avfilter_graph_config");
    return result;
  }

  if (CLog::IsLogLevelLogged(LOGDEBUG))
  {
    char* graphDump = avfilter_graph_dump(m_pFilterGraph, nullptr);
    if (graphDump)
    {
      CLog::Log(LOGDEBUG, "CDVDVideoCodecFFmpeg::FilterOpen - Final filter graph:\n{}", graphDump);
      av_freep(&graphDump);
    }
  }

  m_filterEof = false;
  return result;
}

// 对应 DVDVideoCodecFFmpeg.cpp:1280-1291
void CDVDVideoCodecFFmpeg::FilterClose()
{
  if (m_pFilterGraph)
  {
    CLog::Log(LOGDEBUG, "CDVDVideoCodecFFmpeg::FilterClose - Freeing filter graph");
    avfilter_graph_free(&m_pFilterGraph);

    // 随 avfilter_graph_free 一起释放
    m_pFilterIn = nullptr;
    m_pFilterOut = nullptr;
  }
}

// 对应 DVDVideoCodecFFmpeg.cpp:1293-1328（补丁：signalEof 与 DRAIN 解耦，见头文件）
CDVDVideoCodec::VCReturn CDVDVideoCodecFFmpeg::FilterProcess(AVFrame* frame, bool signalEof)
{
  int result;

  if (frame || signalEof)
  {
    result = av_buffersrc_add_frame(m_pFilterIn, frame);
    if (result < 0)
    {
      CLog::Log(LOGERROR, "CDVDVideoCodecFFmpeg::FilterProcess - av_buffersrc_add_frame");
      return CDVDVideoCodec::VC_ERROR;
    }
  }

  result = av_buffersink_get_frame(m_pFilterOut, m_pFilterFrame);

  if (result == AVERROR(EAGAIN))
    return CDVDVideoCodec::VC_BUFFER;
  else if (result == AVERROR_EOF)
  {
    result = av_buffersink_get_frame(m_pFilterOut, m_pFilterFrame);
    m_filterEof = true;
    if (result < 0)
      return CDVDVideoCodec::VC_BUFFER;
  }
  else if (result < 0)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecFFmpeg::FilterProcess - av_buffersink_get_frame");
    return CDVDVideoCodec::VC_ERROR;
  }

  av_frame_unref(m_pFrame);
  av_frame_move_ref(m_pFrame, m_pFilterFrame);

  return CDVDVideoCodec::VC_PICTURE;
}

// 对应 DVDVideoCodecFFmpeg.cpp:344-484
bool CDVDVideoCodecFFmpeg::Open(CDVDStreamInfo& hints, const CDVDCodecOptions& options)
{
  m_hints = hints;
  m_options = options;

  // 22.0：Dolby Vision RPU 导出开关（上游 :342-346）。只在 ProcessInfo 放行时导出
  // （本仓自 #143 起由 WinSystem 按「图像显示」档（0 自动 / 3 杜比视界）与系统 DV effect 可用性
  // 注入 WantsDolbyVisionRpu，见 player/ProcessInfo.h 与 render/WinSystem.cpp；未启用时为 false）。
  const int doviProfile = hints.dovi.dv_profile;
  m_exportDoviRpu =
      (doviProfile == 5 || doviProfile == 7 || doviProfile == 8 || doviProfile == 10) &&
      m_processInfo.WantsDolbyVisionRpu();
  m_av1DoviRpus.clear();

  const AVCodec* pCodec = nullptr;

  m_iOrientation = hints.orientation;

  m_formats.clear();
  m_formats = m_processInfo.GetPixFormats();
#if LIBAVFILTER_BUILD < AV_VERSION_INT(10, 6, 100)
  m_formats.push_back(AV_PIX_FMT_NONE); // ffmpeg 要一个 AV_PIX_FMT_NONE 结尾的清单
#endif
  m_processInfo.SetSwDeinterlacingMethods();
  m_processInfo.SetVideoInterlaced(false);

  // AV1 的 libdav1d 是独立解码器，avcodec_find_decoder 会先找到它；
  // 要拿硬解得按 "av1" 名字找（上游 :350-358）
  if (hints.codec == AV_CODEC_ID_AV1 && m_decoderState != STATE_HW_FAILED &&
      !(hints.codecOptions & CODEC_FORCE_SOFTWARE))
    pCodec = avcodec_find_decoder_by_name("av1");

  if (!pCodec)
    pCodec = avcodec_find_decoder(hints.codec);

  if (pCodec == nullptr)
  {
    CLog::LogF(LOGDEBUG, "CDVDVideoCodecFFmpeg::Open() Unable to find codec {}",
               static_cast<int>(hints.codec));
    return false;
  }

  CLog::LogF(LOGINFO, "CDVDVideoCodecFFmpeg::Open() Using codec: {}",
             pCodec->long_name ? pCodec->long_name : pCodec->name);

  m_pCodecContext = avcodec_alloc_context3(pCodec);
  if (!m_pCodecContext)
    return false;

  m_pCodecContext->opaque = static_cast<ICallbackHWAccel*>(this);
  m_pCodecContext->debug = 0;
  m_pCodecContext->workaround_bugs = FF_BUG_AUTODETECT;
  m_pCodecContext->get_format = GetFormat;
  // 契约的 CDVDStreamInfo 没有 codec_tag（偏离说明），不设

  // libavcodec 60 起 reordered_opaque 用 AV_CODEC_FLAG_COPY_OPAQUE 的语义
  m_pCodecContext->flags = AV_CODEC_FLAG_COPY_OPAQUE;

  // 线程模型（上游 :377-399）：第一次尝试单线程硬解；失败后重开走多线程软解
  if (!(hints.codecOptions & CODEC_FORCE_SOFTWARE))
  {
    if (m_decoderState == STATE_NONE)
    {
      m_decoderState = STATE_HW_SINGLE;
    }
    else
    {
      int num_threads = CServiceBroker::GetCPUInfo()->GetCPUCount() * 3 / 2;
      num_threads = std::max(1, std::min(num_threads, 16));
      m_pCodecContext->thread_count = num_threads;
      m_decoderState = STATE_SW_MULTI;
      CLog::LogF(LOGDEBUG, "CDVDVideoCodecFFmpeg - open frame threaded with {} threads",
                 num_threads);
    }
  }
  else
  {
    m_decoderState = STATE_SW_SINGLE;
  }

  // 不设这两项时某些编码器会失败
  m_pCodecContext->coded_height = hints.height;
  m_pCodecContext->coded_width = hints.width;
  m_pCodecContext->bits_per_coded_sample = hints.bitsperpixel;
  m_pCodecContext->bits_per_raw_sample = hints.bitdepth;

  if (hints.extradata && hints.extradataSize > 0)
  {
    // 多留 AV_INPUT_BUFFER_PADDING_SIZE 并清零：解码器的 SIMD 读会越界
    m_pCodecContext->extradata = static_cast<uint8_t*>(
        av_mallocz(static_cast<size_t>(hints.extradataSize) + AV_INPUT_BUFFER_PADDING_SIZE));
    if (m_pCodecContext->extradata)
    {
      m_pCodecContext->extradata_size = hints.extradataSize;
      memcpy(m_pCodecContext->extradata, hints.extradata.get(),
             static_cast<size_t>(hints.extradataSize));
    }
  }

  // advancedsettings 的 skip_loop_filter 覆盖（上游 :437-442）
  const int iSkipLoopFilter =
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_iSkipLoopFilter;
  if (iSkipLoopFilter != 0)
    m_pCodecContext->skip_loop_filter = static_cast<AVDiscard>(iSkipLoopFilter);

  for (const auto& option : options.m_keys)
    av_opt_set(m_pCodecContext, option.m_name.c_str(), option.m_value.c_str(), 0);

  if (avcodec_open2(m_pCodecContext, pCodec, nullptr) < 0)
  {
    CLog::LogF(LOGDEBUG, "CDVDVideoCodecFFmpeg::Open() Unable to open codec");
    avcodec_free_context(&m_pCodecContext);
    return false;
  }

  m_pFrame = av_frame_alloc();
  m_pDecodedFrame = av_frame_alloc();
  if (!m_pFrame || !m_pDecodedFrame)
  {
    av_frame_free(&m_pFrame);
    av_frame_free(&m_pDecodedFrame);
    avcodec_free_context(&m_pCodecContext);
    return false;
  }

  m_pFilterFrame = av_frame_alloc();
  if (!m_pFilterFrame)
  {
    av_frame_free(&m_pFrame);
    av_frame_free(&m_pDecodedFrame);
    avcodec_free_context(&m_pCodecContext);
    return false;
  }

  UpdateName();
  const char* pixFmtName = av_get_pix_fmt_name(m_pCodecContext->pix_fmt);
  m_processInfo.SetVideoDimensions(m_pCodecContext->coded_width, m_pCodecContext->coded_height);
  m_processInfo.SetVideoPixelFormat(pixFmtName ? pixFmtName : "");

  m_dropCtrl.Reset(true);
  m_eof = false;
  return true;
}

// 对应 DVDVideoCodecFFmpeg.cpp:1114-1122
bool CDVDVideoCodecFFmpeg::Reconfigure(CDVDStreamInfo& hints)
{
  // 只有分辨率/编码变了才需要重开；Kodi 的重开语义是「Dispose + Open」
  if (m_hints.width != hints.width || m_hints.height != hints.height ||
      m_hints.codec != hints.codec)
    return false;

  m_hints = hints;
  return true;
}

// 对应 DVDVideoCodecFFmpeg.cpp:530-545
void CDVDVideoCodecFFmpeg::UpdateName()
{
  if (m_pCodecContext->codec->name)
    m_name = std::string("ff-") + m_pCodecContext->codec->name;
  else
    m_name = "ffmpeg";

  if (m_pHardware)
    m_name += "-" + m_pHardware->Name();

  m_processInfo.SetVideoDecoderName(m_name, m_pHardware ? true : false);

  CLog::LogF(LOGDEBUG, "CDVDVideoCodecFFmpeg - Updated codec: {}", m_name);
}

void CDVDVideoCodecFFmpeg::SetHardware(IHardwareDecoder* hardware)
{
  if (m_pHardware)
    m_pHardware->Release();
  m_pHardware = hardware;
  UpdateName();
}

// ---------------------------------------------------------------- AddData

// 对应 DVDVideoCodecFFmpeg.cpp:553-618
bool CDVDVideoCodecFFmpeg::AddData(const DemuxPacket& packet)
{
  if (!m_pCodecContext)
    return true;

  if (!packet.pData)
    return true;

  if (m_eof)
    Reset();

  if (packet.recoveryPoint)
    m_started = true;

  m_dts = packet.dts;

  AVPacket* avpkt = av_packet_alloc();
  if (!avpkt)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecFFmpeg::AddData - av_packet_alloc failed");
    return false;
  }

  // 【不要改这里的单位换算】demux 给的是 DVD_TIME_BASE（微秒），ffmpeg 要 AV_TIME_BASE（也是微秒）
  avpkt->data = packet.pData;
  avpkt->size = packet.iSize;
  avpkt->dts = (packet.dts == DVD_NOPTS_VALUE)
                   ? AV_NOPTS_VALUE
                   : static_cast<int64_t>(packet.dts / DVD_TIME_BASE * AV_TIME_BASE);
  avpkt->pts = (packet.pts == DVD_NOPTS_VALUE)
                   ? AV_NOPTS_VALUE
                   : static_cast<int64_t>(packet.pts / DVD_TIME_BASE * AV_TIME_BASE);
  avpkt->side_data = static_cast<AVPacketSideData*>(packet.pSideData);
  avpkt->side_data_elems = packet.iSideDataElems;

  // 22.0：FFmpeg 不导出 AV1 的 RPU，按包 pts 自己存一份给同 pts 的帧（上游 :630-641）
  if (m_exportDoviRpu && m_hints.codec == AV_CODEC_ID_AV1 && avpkt->pts != AV_NOPTS_VALUE)
  {
    std::vector<uint8_t> rpu = KODI::UTILS::DOLBYVISION::ExtractAv1Rpu(packet.pData, packet.iSize);
    if (!rpu.empty())
    {
      m_av1DoviRpus[avpkt->pts] = std::move(rpu);
      if (m_av1DoviRpus.size() > 64)
        m_av1DoviRpus.erase(m_av1DoviRpus.begin());
    }
  }

  const int ret = avcodec_send_packet(m_pCodecContext, avpkt);

  // 借 ffmpeg 的 side_data 指针，只能解引用不能释放
  av_buffer_unref(&avpkt->buf);
  av_free(avpkt);

  if (ret == AVERROR(EAGAIN))
  {
    return false;
  }
  if (ret)
  {
    // 硬解时 VC_NOBUFFER 是「暂时没有 surface」，不是真错误
    if (m_pHardware)
    {
      if (m_pHardware->Check(m_pCodecContext) == CDVDVideoCodec::VC_NOBUFFER)
        return false;
    }
  }

  m_iLastKeyframe++;
  // 收敛计数封顶，避免没有关键帧的流把内存撑大
  if (m_iLastKeyframe > 300)
    m_iLastKeyframe = 300;

  m_startedInput = true;
  return true;
}

// 对应 DVDVideoCodecFFmpeg.cpp:620-900
CDVDVideoCodec::VCReturn CDVDVideoCodecFFmpeg::GetPicture(VideoPicture* pVideoPicture)
{
  if (!m_startedInput)
    return CDVDVideoCodec::VC_BUFFER;

  if (m_eof)
    return CDVDVideoCodec::VC_EOF;

  // 硬解可能已经有帧在等（上游 :639-656）
  if (m_pHardware)
  {
    int flags = m_codecControlFlags;
    flags &= ~DVD_CODEC_CTRL_DRAIN;
    m_pHardware->SetCodecControl(flags);
    const CDVDVideoCodec::VCReturn ret = m_pHardware->Decode(m_pCodecContext, nullptr);
    if (ret == CDVDVideoCodec::VC_PICTURE)
    {
      if (m_pHardware->GetPicture(m_pCodecContext, pVideoPicture))
      {
        m_hwFailedCount = 0;
        return CDVDVideoCodec::VC_PICTURE;
      }
      return CDVDVideoCodec::VC_ERROR;
    }
    if (ret == CDVDVideoCodec::VC_FATAL)
      return HandleHwFatal();
    if (ret != CDVDVideoCodec::VC_BUFFER)
      return ret;
  }
  else if (m_pFilterGraph && !m_filterEof)
  {
    // 滤镜图里还有上一帧攒下的输出（bwdif 会延迟出帧）；这里只取输出，不关闭输入
    const CDVDVideoCodec::VCReturn ret = FilterProcess(nullptr, false);
    if (ret == CDVDVideoCodec::VC_PICTURE)
    {
      if (!SetPictureParams(pVideoPicture))
        return CDVDVideoCodec::VC_ERROR;
      return CDVDVideoCodec::VC_PICTURE;
    }
    if (ret != CDVDVideoCodec::VC_BUFFER)
      return ret;
  }

  // 排空：送一个空包让解码器吐出缓冲里的帧（上游 :678-692）
  if (m_codecControlFlags & DVD_CODEC_CTRL_DRAIN)
  {
    AVPacket* avpkt = av_packet_alloc();
    if (!avpkt)
    {
      CLog::Log(LOGERROR, "CDVDVideoCodecFFmpeg::GetPicture - av_packet_alloc failed");
      return CDVDVideoCodec::VC_ERROR;
    }
    avpkt->data = nullptr;
    avpkt->size = 0;
    avpkt->dts = AV_NOPTS_VALUE;
    avpkt->pts = AV_NOPTS_VALUE;
    avcodec_send_packet(m_pCodecContext, avpkt);
    av_packet_free(&avpkt);
  }

  const int ret = avcodec_receive_frame(m_pCodecContext, m_pDecodedFrame);

  // 【只在「硬解协商刚失败、还没重开」时要求重开】STATE_HW_FAILED 表示 GetFormat
  // 里所有硬解都打不开，此时要返回 VC_REOPEN 让播放器换软解。Open() 在
  // STATE_HW_FAILED 下走软解分支并把状态改成 STATE_SW_MULTI，重开之后不会再要求
  // 重开；否则死循环，一帧都出不来。
  if (m_decoderState == STATE_HW_FAILED && !m_pHardware)
    return CDVDVideoCodec::VC_REOPEN;

  // 至少按 has_b_frames+2 起步（上游 :718-719）。只在小于时抬升，不会把 AddData
  // 累加的计数压回去，与上游一致。
  if (m_iLastKeyframe < m_pCodecContext->has_b_frames + 2)
    m_iLastKeyframe = m_pCodecContext->has_b_frames + 2;

  if (ret == AVERROR_EOF)
  {
    // 【只在「已经送过 DRAIN」时才算真 EOF】没喂过包、或解码器还在等参考帧时，
    // avcodec_receive_frame 也可能返回 AVERROR_EOF。此时置 m_eof 会让后续所有
    // GetPicture 立刻返回 VC_EOF，一帧都出不来（硬解路径实测如此）。
    // Kodi 的播放线程总在喂满包之后才取帧，碰不到这个序列；我们的调用方可能
    // 先取帧后喂包，这里必须防住。
    if (!(m_codecControlFlags & DVD_CODEC_CTRL_DRAIN))
      return CDVDVideoCodec::VC_BUFFER;

    if (m_pHardware)
    {
      int flags = m_codecControlFlags;
      flags |= DVD_CODEC_CTRL_DRAIN;
      m_pHardware->SetCodecControl(flags);
      if (m_pHardware->Decode(m_pCodecContext, nullptr) == CDVDVideoCodec::VC_PICTURE)
      {
        if (m_pHardware->GetPicture(m_pCodecContext, pVideoPicture))
        {
          m_hwFailedCount = 0;
          return CDVDVideoCodec::VC_PICTURE;
        }
        return CDVDVideoCodec::VC_ERROR;
      }
    }
    else if (m_pFilterGraph && !m_filterEof)
    {
      // 解码器已 EOF，关闭滤镜输入并把图里的剩余帧排空
      const int filterRet = FilterProcess(nullptr, true);
      if (filterRet == CDVDVideoCodec::VC_PICTURE)
      {
        if (!SetPictureParams(pVideoPicture))
          return CDVDVideoCodec::VC_ERROR;
        return CDVDVideoCodec::VC_PICTURE;
      }
      m_eof = true;
      CLog::Log(LOGDEBUG, "CDVDVideoCodecFFmpeg::GetPicture - eof filter");
      return CDVDVideoCodec::VC_EOF;
    }
    m_eof = true;
    CLog::Log(LOGDEBUG, "CDVDVideoCodecFFmpeg::GetPicture - eof");
    return CDVDVideoCodec::VC_EOF;
  }
  if (ret == AVERROR(EAGAIN))
    return CDVDVideoCodec::VC_BUFFER;
  if (ret)
  {
    CLog::LogF(LOGERROR, "{} - avcodec_receive_frame returned failure", __FUNCTION__);
    return CDVDVideoCodec::VC_ERROR;
  }

  // 这里拿到了一帧
  const int64_t framePTS = m_pDecodedFrame->best_effort_timestamp;

  // 【不要在这里更新 m_decoderPts】
  // 它存的是上一次交付给播放器的帧的 pts，唯一用途是让 GetPictureCommon 判断
  // 本帧是否重复帧（Kodi :1132 比较、:1143 赋值，全树只此一处赋值）。
  // 这里提前写成当前帧会让比较变成「当前帧与自己比」、恒真：SetPictureParams
  // 那条路的帧全被判重复（iRepeatPicture=-0.5、pts/dts 置 NOPTS）→ 步长减半
  // → CPtsTracker 定出 2 倍帧率 → 20854→10427→5213 级联。
  // GetCodecStats 读的正是它（最近一帧已交付的 pts），比当前帧更符合解码器进度。

  // 第一层丢帧统计（「提前丢」在解码器侧，这里是计数）
  if (m_pCodecContext->skip_frame > AVDISCARD_DEFAULT)
  {
    if (m_dropCtrl.m_state == CDropControl::VALID && m_dropCtrl.m_lastPTS != AV_NOPTS_VALUE &&
        framePTS != AV_NOPTS_VALUE && framePTS > (m_dropCtrl.m_lastPTS + m_dropCtrl.m_diffPTS * 1.5))
    {
      m_droppedFrames++;
      if (m_interlaced)
        m_droppedFrames++;
    }
  }
  m_dropCtrl.Process(framePTS, m_pCodecContext->skip_frame > AVDISCARD_DEFAULT);

  // 【ffmpeg 6.1 的废弃字段】key_frame / interlaced_frame 在 6.1 标了 deprecated，
  // 替代是 frame->flags 里的 AV_FRAME_FLAG_KEY / AV_FRAME_FLAG_INTERLACED 位。
  // 这里读新 API，判定语义与上游 Kodi 21.1 一致（它在 6.0 上读的是同一份数据）。
  if (m_pDecodedFrame->flags & AV_FRAME_FLAG_KEY)
  {
    m_started = true;
    m_iLastKeyframe = m_pCodecContext->has_b_frames + 2;
  }
  // 22.0：AV1 keyframe-filtering=2 会编出 show_frame=0 的隐藏关键帧（解出来但不输出），
  // 第一帧可见帧是 INTER。解码器只吐出有参考帧的帧，这里信它。
  else if (m_pCodecContext->codec_id == AV_CODEC_ID_AV1 && !m_started)
  {
    m_started = true;
    m_iLastKeyframe = m_pCodecContext->has_b_frames + 2;
  }
  m_interlaced = (m_pDecodedFrame->flags & AV_FRAME_FLAG_INTERLACED) != 0;

  if (!m_processInfo.GetVideoInterlaced() && m_interlaced)
    m_processInfo.SetVideoInterlaced(m_interlaced);

  // 起播前先攒够帧（没有关键帧的流最多等到 300 帧）
  if (!m_started)
  {
    int frames = 300;
    if (m_dropCtrl.m_state == CDropControl::VALID && m_dropCtrl.m_diffPTS > 0)
      frames = static_cast<int>(6000000 / m_dropCtrl.m_diffPTS);
    if (m_iLastKeyframe >= frames && m_pDecodedFrame->pict_type == AV_PICTURE_TYPE_I)
    {
      m_started = true;
    }
    else
    {
      // 诊断：起播门槛未达时记录一次，便于定位「一帧不出」这类问题
      if (m_skipLogCount++ < 3)
      {
        CLog::LogF(LOGDEBUG,
                   "CDVDVideoCodecFFmpeg: waiting for start (lastKeyframe={} frames={} pictType={})",
                   m_iLastKeyframe, frames, static_cast<int>(m_pDecodedFrame->pict_type));
      }
      av_frame_unref(m_pDecodedFrame);
      return CDVDVideoCodec::VC_BUFFER;
    }
  }

  // 硬解：把解码好的帧交给硬解层包装成 surface（上游 :823-853）
  if (m_pHardware)
  {
    av_frame_unref(m_pFrame);
    av_frame_move_ref(m_pFrame, m_pDecodedFrame);
    const CDVDVideoCodec::VCReturn hwRet = m_pHardware->Decode(m_pCodecContext, m_pFrame);
    if (m_skipLogCount < 5)
    {
      CLog::LogF(LOGDEBUG, "CDVDVideoCodecFFmpeg: hw decode ret={} (0=NONE 1=ERROR 3=BUFFER 4=PICTURE)",
                 static_cast<int>(hwRet));
      ++m_skipLogCount;
    }
    if (hwRet == CDVDVideoCodec::VC_FLUSHED)
    {
      Reset();
      return hwRet;
    }
    if (hwRet == CDVDVideoCodec::VC_FATAL)
      return HandleHwFatal();
    if (hwRet == CDVDVideoCodec::VC_PICTURE)
    {
      if (m_pHardware->GetPicture(m_pCodecContext, pVideoPicture))
      {
        m_hwFailedCount = 0;
        return CDVDVideoCodec::VC_PICTURE;
      }
      return CDVDVideoCodec::VC_ERROR;
    }
    return hwRet;
  }

  // 软解：先过滤镜图（去隔行 / 旋转 / 格式转换），上游 :850-899
  SetFilters();

  const bool need_scale = std::find(m_formats.begin(), m_formats.end(),
                                    m_pCodecContext->pix_fmt) == m_formats.end();

  bool need_reopen = false;
  if (m_filters != m_filters_next)
    need_reopen = true;

  if (!m_filters_next.empty() && m_filterEof)
    need_reopen = true;

  if (m_pFilterIn)
  {
    if (m_pFilterIn->outputs[0]->format != m_pCodecContext->pix_fmt ||
        m_pFilterIn->outputs[0]->w != m_pCodecContext->width ||
        m_pFilterIn->outputs[0]->h != m_pCodecContext->height)
      need_reopen = true;
  }

  // 滤镜参数或输入尺寸/格式变了就重建滤镜图
  if (need_reopen || (need_scale && m_pFilterGraph == nullptr))
  {
    m_filters = m_filters_next;

    if (FilterOpen(m_filters, need_scale) < 0)
      FilterClose();
  }

  if (m_pFilterGraph && !m_filterEof)
  {
    const CDVDVideoCodec::VCReturn filterRet = FilterProcess(m_pDecodedFrame, false);
    if (filterRet != CDVDVideoCodec::VC_PICTURE)
      return CDVDVideoCodec::VC_NONE;
  }
  else
  {
    av_frame_unref(m_pFrame);
    av_frame_move_ref(m_pFrame, m_pDecodedFrame);
  }

  if (!SetPictureParams(pVideoPicture))
    return CDVDVideoCodec::VC_ERROR;

  return CDVDVideoCodec::VC_PICTURE;
}

// 对应 DVDVideoCodecFFmpeg.cpp:1364-1394
//
// 【t37】只记 `m_codecControlFlags = flags;` 不够：DROP_ANY（播放跟不上时请求丢帧）
// 必须在解码器侧生效，否则 skip_frame/skip_idct/skip_loop_filter 全是
// AVDISCARD_DEFAULT，解码器照常全解，卡顿时帧只会越积越多。
void CDVDVideoCodecFFmpeg::SetCodecControl(int flags)
{
  m_codecControlFlags = flags;

  if (m_pCodecContext)
  {
    bool bDrop = (flags & DVD_CODEC_CTRL_DROP_ANY) != 0;

    // 【为什么没有「CanSkipDeint 时等待去隔行」分支】
    // Kodi 在 CanSkipDeint() 为真时置 m_requestSkipDeint、取消 bDrop，让硬解先用
    // 「跳过去隔行」代替丢帧，这是 DXVA-HD 交织处理的退路。我们的 DXVA::CDecoder
    // 没有 override CanSkipDeint()（契约默认 false），这条分支恒不成立；
    // m_requestSkipDeint 字段保留（GetPictureCommon 会消费它）。
    // 将来给 DXVA 实现 CanSkipDeint 时要一并补上，否则交织源在丢帧压力下会走硬丢。
    if (bDrop && m_pHardware && m_pHardware->CanSkipDeint())
    {
      m_requestSkipDeint = true;
      bDrop = false;
    }
    else
    {
      m_requestSkipDeint = false;
    }

    const AVDiscard discard = bDrop ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
    m_pCodecContext->skip_frame = discard;
    m_pCodecContext->skip_idct = discard;
    m_pCodecContext->skip_loop_filter = discard;
  }

  if (m_pHardware)
    m_pHardware->SetCodecControl(flags);
}

// 对应 DVDVideoCodecFFmpeg.cpp:985-1010
void CDVDVideoCodecFFmpeg::Reset()
{
  m_started = false;
  m_startedInput = false;
  m_interlaced = false;
  m_decoderPts = DVD_NOPTS_VALUE;
  m_skippedDeint = 0;
  m_droppedFrames = 0;
  m_eof = false;
  m_iLastKeyframe = m_pCodecContext ? m_pCodecContext->has_b_frames : 0;
  if (m_pCodecContext)
    avcodec_flush_buffers(m_pCodecContext);
  av_frame_unref(m_pFrame);

  if (m_pHardware)
    m_pHardware->Reset();

  m_av1DoviRpus.clear();

  m_filters = "";
  FilterClose();
  m_dropCtrl.Reset(false);
}

// 对应 DVDVideoCodecFFmpeg.cpp:1012-1020
void CDVDVideoCodecFFmpeg::Reopen()
{
  Dispose();
  if (!Open(m_hints, m_options))
    Dispose();
}

// 22.0 新增（上游 :1008-1021）：硬解 fatal 不再直接判死（STATE_HW_FAILED），而是计数后
// 回 STATE_NONE 让播放器重开并重新尝试硬解。
CDVDVideoCodec::VCReturn CDVDVideoCodecFFmpeg::HandleHwFatal()
{
  m_hwFailedCount++;
  CLog::Log(LOGWARNING,
            "CDVDVideoCodecFFmpeg::{} - hw decode failure {} (consecutive), retrying hardware",
            __FUNCTION__, m_hwFailedCount);
  m_decoderState = STATE_NONE;
  return CDVDVideoCodec::VC_REOPEN;
}

// 对应 DVDVideoCodecFFmpeg.cpp:1085-1112（收敛计数）
unsigned CDVDVideoCodecFFmpeg::GetConvergeCount()
{
  if (m_dropCtrl.m_state == CDropControl::VALID && m_dropCtrl.m_diffPTS > 0)
    return static_cast<unsigned>(20000000 / m_dropCtrl.m_diffPTS);
  return 0;
}

// 对应 DVDVideoCodecFFmpeg.cpp:1050-1075
unsigned CDVDVideoCodecFFmpeg::GetAllowedReferences()
{
  if (m_pHardware)
    return m_pHardware->GetAllowedReferences();
  return 0;
}

bool CDVDVideoCodecFFmpeg::GetCodecStats(double& pts, int& droppedFrames, int& skippedPics)
{
  // 与 Kodi :1343-1363 逐行一致：这里的计数器是取走即清零的一次性增量。
  // 漏掉清零会让播放控制线程每个包都看到同一个 "dropped: 2"：
  //   · CalcDropRequirement 恒置 DROP_DROPPED → 每个包都 m_ptsTracker.Flush()
  //     → 帧率模式永远认不出来（心跳里 fr 恒 25.000）
  //   · 同一行 WARN/DEBUG 按包刷屏（实测 25 条/秒）
  // 0 用 -1 表达（调用方据此区分「这次没有丢帧」）。
  if (m_decoderPts != DVD_NOPTS_VALUE)
    pts = m_decoderPts;
  else
    pts = m_dts;

  droppedFrames = m_droppedFrames ? m_droppedFrames : -1;
  m_droppedFrames = 0;

  skippedPics = m_skippedDeint ? m_skippedDeint : -1;
  m_skippedDeint = 0;

  return true;
}

size_t CDVDVideoCodecFFmpeg::GetPoolUsedCount() const
{
  return m_videoBufferPool ? m_videoBufferPool->UsedCount() : 0;
}

void CDVDVideoCodecFFmpeg::SetSpeed(int iSpeed)
{
  // 解码器侧不参与倍速：Kodi 在这里动 skip_frame，我们由播放线程按 m_speed 调帧节奏
  // 并交给音频引擎做 atempo 变速，解码器保持全速出帧。
  (void)iSpeed;
}
