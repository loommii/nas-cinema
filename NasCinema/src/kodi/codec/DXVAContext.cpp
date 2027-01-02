// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDCodecs/Video/DXVA.cpp 的 CDecoder 部分（:1150-1790），归类 b。
// 补丁清单见 DXVA.h；surface 池与 CContext 在 DXVA.cpp。

// 22.0 对齐（#138 S3b）：FF_LEVEL_UNKNOWN → AV_LEVEL_UNKNOWN、补 <libavcodec/defs.h>；
// 上游其余 22.0 diff 仅为 unique_lock CTAD 与日志格式化，未跟。
#include "kodi/codec/DXVA.h"

#include "kodi/codec/DVDFactoryCodec.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/platform/SysInfo.h"
#include "kodi/player/ProcessInfo.h"
#include "kodi/render/dx/DeviceResources.h"

// 22.0：AV_PROFILE_* / AV_LEVEL_UNKNOWN 定义处（FFmpeg 9 删除了 FF_* 别名）
extern "C" {
#include <libavcodec/defs.h>
}

#include <algorithm>
#include <chrono>
#include <climits>

using namespace Microsoft::WRL;

namespace DXVA
{
namespace
{
// 4K 解码需要的显存量级（上游 DXVA.cpp:1408 的 LIMIT_VIDEO_MEMORY_4K）
constexpr size_t LIMIT_VIDEO_MEMORY_4K = 3000;
constexpr size_t MB = 1024 * 1024;

// 对应 DXVA.cpp 的 CheckH264L41：Level 4.1 的 DPB 上限是 32768 个宏块
bool CheckH264L41(AVCodecContext* avctx)
{
  const unsigned widthmbs = (avctx->coded_width + 15) / 16;
  const unsigned heightmbs = (avctx->coded_height + 15) / 16;
  const unsigned maxdpbmbs = 32768;
  return static_cast<unsigned>(avctx->refs) * widthmbs * heightmbs <= maxdpbmbs;
}

// 对应 DXVA.cpp:1246-1297 的 CheckCompatibility
bool CheckCompatibility(AVCodecContext* avctx)
{
  if (avctx->codec_id == AV_CODEC_ID_H264 && avctx->level > AV_LEVEL_UNKNOWN &&
      avctx->level > 41 && !CheckH264L41(avctx))
  {
    CLog::Log(LOGWARNING, "DXVA: compatibility check: video exceeds L4.1. DXVA will not be used.");
    return false;
  }
  return true;
}
} // namespace

// 对应 DXVA.cpp:1150-1163
IHardwareDecoder* CDecoder::Create(const CDVDStreamInfo& hint, CProcessInfo& processInfo,
                                   AVPixelFormat fmt)
{
  if (!Supports(fmt))
    return nullptr;

  // 上游还要求 SETTING_VIDEOPLAYER_USEDXVA2 为真；设置页没有「关硬解」的选项，
  // 恒为启用（关硬解走 hints.codecOptions & CODEC_FORCE_SOFTWARE 那条路）。
  return new CDecoder(processInfo);
}

// 对应 DXVA.cpp:1165-1169：注册到硬解工厂
bool CDecoder::Register()
{
  CDVDFactoryCodec::RegisterHWAccel("dxva", Create);
  return true;
}

// 对应 DXVA.cpp:1171-1182
CDecoder::CDecoder(CProcessInfo& processInfo) : m_processInfo(processInfo)
{
  m_avD3D11Context = av_d3d11va_alloc_context();
  m_avD3D11Context->cfg =
      reinterpret_cast<D3D11_VIDEO_DECODER_CONFIG*>(av_mallocz(sizeof(D3D11_VIDEO_DECODER_CONFIG)));
  m_avD3D11Context->surface = reinterpret_cast<ID3D11VideoDecoderOutputView**>(
      av_calloc(32, sizeof(ID3D11VideoDecoderOutputView*)));
}

// 对应 DXVA.cpp:1184-1194（补丁：删 DX::Windowing() 的注册/注销，见 DXVA.h 补丁 1）
CDecoder::~CDecoder()
{
  Close();
  av_freep(&m_avD3D11Context->surface);
  av_freep(&m_avD3D11Context->cfg);
  av_freep(&m_avD3D11Context);
}

// 对应 DXVA.cpp:1160-1181（上游原文：Close 不碰 buffer pool）
//
// 【池的寿命由引用计数决定】上游 Close() 从不 reset m_bufferPool，也从不碰 surface[]：
// 池是 CDecoder 的成员，CDecoder 何时析构由契约的引用计数决定（每个未归还的解码帧
// 各持一份，见 IHardwareDecoder 注释）。帧全部归还前，解码器连同池与 16 张 surface
// 必须活着。提前 reset 池来治 398MB 泄漏会踩空：旧帧还在飞时池已被放掉，归还旧帧
// 就崩（2026-12-03 主机 0xC0000005 的根因之一）。池随解码器一起走。
void CDecoder::Close()
{
  CLog::LogF(LOGDEBUG, "DXVA: Close begin, surface_count={} pool={}",
             m_avD3D11Context ? static_cast<int>(m_avD3D11Context->surface_count) : -1,
             m_bufferPool ? "alive" : "null");

  m_pD3D11Decoder = nullptr;
  m_pD3D11Context = nullptr;

  if (m_videoBuffer)
  {
    m_videoBuffer->Release();
    m_videoBuffer = nullptr;
  }

  m_format = {};

  if (m_dxvaContext)
  {
    auto dxva_context = m_dxvaContext;
    CLog::LogF(LOGINFO, "closing decoder.");
    m_dxvaContext = nullptr;
    dxva_context->Release(this);
  }

  CLog::LogF(LOGDEBUG, "DXVA: Close done");
}

// 对应 DXVA.cpp:1298-1457
bool CDecoder::Open(AVCodecContext* avctx, AVCodecContext* mainctx, enum AVPixelFormat fmt)
{
  if (!CheckCompatibility(avctx))
    return false;

  Close();

  // 补丁：设备从 DeviceResources 注入（DXVA.h 补丁 2）。
  // 解码器与渲染器必须是同一台设备，否则纹理跨设备、零拷贝拿不到。
  ID3D11Device* device = nullptr;
  if (auto* deviceResources = DX::DeviceResources::Get())
    device = deviceResources->GetD3DDevice();

  if (!device)
  {
    CLog::LogF(LOGERROR, "DXVA: no D3D11 device available (DeviceResources not initialized).");
    return false;
  }

  CLog::Log(LOGDEBUG, "DXVA: open decoder.");
  m_dxvaContext = CContext::EnsureContext(this, device);
  if (!m_dxvaContext)
    return false;

  if (!m_dxvaContext->GetFormatAndConfig(avctx, m_format, *m_avD3D11Context->cfg))
  {
    CLog::Log(LOGDEBUG, "DXVA: unable to find an input/output format combination.");
    return false;
  }

  CLog::LogF(LOGDEBUG, "DXVA: selected output format: {}.", static_cast<int>(m_format.OutputFormat));
  CLog::LogF(LOGDEBUG, "DXVA: source requires {} references.", avctx->refs);

  if (m_shared < 6)
    m_shared = 6;

  m_refs = 2 + m_shared; // 1 张在解 + 1 张保险 + 显示用的
  m_surface_alignment = 16;

  const DXGI_ADAPTER_DESC ad = DX::DeviceResources::Get()->GetAdapterDesc();
  const size_t videoMem =
      ad.SharedSystemMemory + ad.DedicatedVideoMemory + ad.DedicatedSystemMemory;
  CLog::LogF(LOGINFO, "Total video memory available is {} MB (dedicated = {} MB, shared = {} MB)",
             videoMem / MB, (ad.DedicatedVideoMemory + ad.DedicatedSystemMemory) / MB,
             ad.SharedSystemMemory / MB);

  switch (avctx->codec_id)
  {
    case AV_CODEC_ID_MPEG2VIDEO:
      // MPEG-2 在某些 Intel GPU 上要 32 对齐，但对 h264 会造成 AMD 上的问题
      m_surface_alignment = 32;
      m_refs += 2;
      break;
    case AV_CODEC_ID_HEVC:
      // HEVC 的 DXVA 规范要求 128 像素对齐，保证所有编码工具都有足够空间
      m_surface_alignment = 128;
      // 驱动可能内部多线程解码。Xbox 上只为 ≤1080p 加 refs（4K 受显存限制，最多 16 张）
      if (CSysInfo::IsXbox())
      {
        if (avctx->width <= 1920)
          m_refs += CServiceBroker::GetCPUInfo()->GetCPUCount() / 2;
      }
      else
      {
        m_refs += CServiceBroker::GetCPUInfo()->GetCPUCount();
      }
      // HEVC 规范最多 8 个唯一参考帧；ffmpeg 在头里没有时可能只报 1
      m_refs += (avctx->refs > 1) ? avctx->refs : 8;
      break;
    case AV_CODEC_ID_H264:
      // H.264 规范最多 16 个唯一参考帧，至少按 8 算（个别码流会更多）
      m_refs += std::max(8, avctx->refs ? avctx->refs : 16);
      break;
    case AV_CODEC_ID_VP9:
      m_refs += 8;
      break;
    case AV_CODEC_ID_AV1:
      // AV1 的 DXVA 规范同样要求 128 像素对齐
      m_surface_alignment = 128;
      m_refs += 8;
      break;
    default:
      m_refs += 2;
      break;
  }

  if (avctx->active_thread_type & FF_THREAD_FRAME)
    m_refs += avctx->thread_count;

  // 任何情况下都把解码 surface 限到 32 张：16 核 / 32 线程的新 CPU 会算出
  // 超过显卡承受能力的数字（上游 DXVA.cpp:1399-1404）
  if (m_refs > 32)
  {
    CLog::LogF(LOGWARNING, "The number of decoder surfaces has been limited from {} to 32.", m_refs);
    m_refs = 32;
  }

  // 4K 且显存不足 ~3000 MB 时降到 16 张（上游 DXVA.cpp:1406-1414）
  if (avctx->width >= 3840 && m_refs > 16 && videoMem < (LIMIT_VIDEO_MEMORY_4K * MB))
  {
    CLog::LogF(LOGWARNING,
               "Current available video memory ({} MB) is insufficient 4K video decoding (DXVA2) "
               "using {} surfaces. Decoder surfaces has been limited to 16.",
               videoMem / MB, m_refs);
    m_refs = 16;
  }

  if (!OpenDecoder())
  {
    m_bufferPool.reset();
    return false;
  }

  // 关键：把 get_buffer2 换成我们自己的，解码输出每一帧都从固定 surface 池里取，
  // 池空时 GetBuffer 返回 -1，ffmpeg 会退回去等下一次调用。
  // 不要绕过池自己建纹理，否则 surface 泄漏、解码器卡在等空 surface。
  avctx->get_buffer2 = FFGetBuffer;
  avctx->hwaccel_context = m_avD3D11Context;
  avctx->slice_flags = SLICE_FLAG_ALLOW_FIELD | SLICE_FLAG_CODED_ORDER;

  mainctx->get_buffer2 = FFGetBuffer;
  mainctx->hwaccel_context = m_avD3D11Context;
  mainctx->slice_flags = SLICE_FLAG_ALLOW_FIELD | SLICE_FLAG_CODED_ORDER;

  std::list<EINTERLACEMETHOD> deintMethods;
  deintMethods.push_back(VS_INTERLACEMETHOD_NONE);
  m_processInfo.UpdateDeinterlacingMethods(deintMethods);
  m_processInfo.SetDeinterlacingMethodDefault(VS_INTERLACEMETHOD_DXVA_AUTO);

  return true;
}

// 对应 DXVA.cpp:1459-1486
CDVDVideoCodec::VCReturn CDecoder::Decode(AVCodecContext* avctx, AVFrame* frame)
{
  const CDVDVideoCodec::VCReturn result = Check(avctx);
  if (result != CDVDVideoCodec::VC_NONE)
    return result;

  if (frame)
  {
    // data[3] 是 ffmpeg 填进来的输出视图；只有它属于我们池里的才算有效帧
    if (m_skipLogCount < 3)
    {
      CLog::LogF(LOGDEBUG, "DXVA: Decode frame data3={} valid={}",
                 static_cast<const void*>(frame->data[3]),
                 m_bufferPool->IsValid(reinterpret_cast<ID3D11View*>(frame->data[3])) ? 1 : 0);
      ++m_skipLogCount;
    }
    if (m_bufferPool->IsValid(reinterpret_cast<ID3D11View*>(frame->data[3])))
    {
      if (m_videoBuffer)
        m_videoBuffer->Release();
      m_videoBuffer = static_cast<CVideoBuffer*>(m_bufferPool->Get());
      if (!m_videoBuffer)
      {
        CLog::Log(LOGERROR, "DXVA: ran out of buffers.");
        return CDVDVideoCodec::VC_ERROR;
      }
      m_videoBuffer->SetRef(frame);
      m_videoBuffer->Initialize(this);
      // 拿到 surface 就是「有一帧可出」，必须返回 VC_PICTURE。
      // 漏掉这一行会一路返回 VC_BUFFER，上层永远取不到帧（实测 300 包 0 帧）。
      return CDVDVideoCodec::VC_PICTURE;
    }

    CLog::Log(LOGWARNING, "DXVA: ignoring invalid surface.");
    return CDVDVideoCodec::VC_BUFFER;
  }

  return CDVDVideoCodec::VC_BUFFER;
}

// 对应 DXVA.cpp:1488-1514
bool CDecoder::GetPicture(AVCodecContext* avctx, VideoPicture* picture)
{
  static_cast<ICallbackHWAccel*>(avctx->opaque)->GetPictureCommon(picture);

  if (picture->videoBuffer)
    picture->videoBuffer->Release();
  picture->videoBuffer = m_videoBuffer;
  m_videoBuffer = nullptr;
  return true;
}

// 对应 DXVA.cpp:1516-1524
void CDecoder::Reset()
{
  if (m_videoBuffer)
  {
    m_videoBuffer->Release();
    m_videoBuffer = nullptr;
  }
}

// 对应 DXVA.cpp:1526-1600（补丁：删 device lost 等待与 DXVA status reporting，
// 前者依赖 ID3DResource 通知链，后者只在桌面 DXVA2 下有效）
//
// t34 补：Kodi :1535-1536 的 `if (!m_dxvaContext->Check()) m_state = DXVA_RESET;`
// 与 :1555-1572 的「m_state != DXVA_OPEN → Reset + Open + 返回 VC_FLUSHED」。
// 我们没有 ID3DResource 通知链可等，不用 m_event.Wait(2000ms)，改成直接判定
// 「上下文设备是否仍是当前设备」：不一致就 Close + VC_FLUSHED，让 ffmpeg 重新
// 送关键帧、下次 Open 用新设备重建。
CDVDVideoCodec::VCReturn CDecoder::Check(AVCodecContext* avctx)
{
  // 可能没有硬解（AMD HD2xxx/HD3xxx 只能开一个解码器，且播放器换了流）
  if (!m_pD3D11Decoder)
    return CDVDVideoCodec::VC_BUFFER;

  // 【t34】设备丢失/重建检测。Check() 内部比对「上下文记的设备」与「当前
  // DeviceResources 给的设备」，并各打一条 INFO（便于主机日志确认是否发生过）。
  if (m_dxvaContext && !m_dxvaContext->Check())
  {
    CLog::LogF(LOGINFO, "DXVA: device lost or recreated, closing decoder for reopen");
    Close();
    // VC_FLUSHED 的语义与 Kodi :1570 一致：解码器状态已丢，ffmpeg 需重新送关键帧
    return CDVDVideoCodec::VC_FLUSHED;
  }

  // 参考帧需求变多时要重建解码器，否则画面会花
  if (avctx->refs > m_refs)
  {
    CLog::LogF(LOGWARNING, "number of required reference frames increased, recreating decoder.");
    Close();
    return CDVDVideoCodec::VC_FLUSHED;
  }

  return CDVDVideoCodec::VC_NONE;
}

// 对应 DXVA.cpp:1602-1640
bool CDecoder::OpenDecoder()
{
  // 【取证】第二次起播卡 304 秒，最后一条日志是 allocating。这里把每段的进出与
  // 耗时都打出来，定位卡在 CreateSurfaces / CreateDecoder 哪一步。
  const auto openStart = std::chrono::steady_clock::now();
  auto msSince = [&openStart] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - openStart)
        .count();
  };
  CLog::LogF(LOGDEBUG, "DXVA: OpenDecoder begin refs={} surfaces={} alignment={}", m_refs,
             m_avD3D11Context->surface_count, m_surface_alignment);

  m_pD3D11Decoder = nullptr;
  m_pD3D11Context = nullptr;
  m_avD3D11Context->decoder = nullptr;
  m_avD3D11Context->video_context = nullptr;

  m_avD3D11Context->surface_count = m_refs;

  if (!m_dxvaContext->CreateSurfaces(m_format, m_avD3D11Context->surface_count, m_surface_alignment,
                                     m_avD3D11Context->surface))
    return false;

  CLog::LogF(LOGDEBUG, "DXVA: CreateSurfaces done, {} ms", msSince());

  if (!m_dxvaContext->CreateDecoder(m_format, *m_avD3D11Context->cfg,
                                    m_pD3D11Decoder.GetAddressOf(),
                                    m_pD3D11Context.GetAddressOf()))
    return false;

  CLog::LogF(LOGDEBUG, "DXVA: CreateDecoder done, {} ms", msSince());

  m_bufferPool = std::make_shared<CVideoBufferPoolD3D11>();
  for (unsigned i = 0; i < m_avD3D11Context->surface_count; i++)
    m_bufferPool->AddView(m_avD3D11Context->surface[i]);

  m_avD3D11Context->decoder = m_pD3D11Decoder.Get();
  m_avD3D11Context->video_context = m_pD3D11Context.Get();

  CLog::LogF(LOGDEBUG, "DXVA: OpenDecoder done, {} ms", msSince());
  return true;
}

// 对应 DXVA.cpp:1655-1660
bool CDecoder::Supports(enum AVPixelFormat fmt)
{
  return fmt == AV_PIX_FMT_D3D11VA_VLD;
}

// 对应 DXVA.cpp:1662-1690
void CDecoder::FFReleaseBuffer(void* opaque, uint8_t* data)
{
  auto decoder = static_cast<CDecoder*>(opaque);
  decoder->ReleaseBuffer(data);
}

void CDecoder::ReleaseBuffer(uint8_t* data)
{
  const auto view = reinterpret_cast<ID3D11VideoDecoderOutputView*>(data);
  if (!m_bufferPool->ReturnView(view))
  {
    CLog::LogF(LOGWARNING, "return of invalid surface.");
  }

  // 对应 DXVA.cpp:1678：每归还一帧就放掉 GetBuffer 里 Acquire 的那一份引用。
  // 归零说明最后一帧也已归还，解码器此时才可以析构（Close 在析构里跑）。
  Release();
}

// 对应 DXVA.cpp:1692-1726
// 【get_buffer2 的语义】ffmpeg 每次要输出缓冲就调这里。我们从视图池取一张
// 未占用的 surface，把视图指针塞进 data[0]/data[3]，并挂一个 AVBufferRef 让
// ffmpeg 用完时回调 FFReleaseBuffer 归还。池空 = 返回 -1，ffmpeg 会退回来等。
int CDecoder::FFGetBuffer(AVCodecContext* avctx, AVFrame* pic, int flags)
{
  auto* cb = static_cast<ICallbackHWAccel*>(avctx->opaque);
  auto decoder = dynamic_cast<CDecoder*>(cb->GetHWAccel());

  if (!decoder)
    return -1;

  return decoder->GetBuffer(avctx, pic);
}

int CDecoder::GetBuffer(AVCodecContext* avctx, AVFrame* pic)
{
  if (!m_pD3D11Decoder)
    return -1;

  ID3D11View* view = m_bufferPool->GetView();
  if (view == nullptr)
  {
    CLog::LogF(LOGERROR, "no surface available.");
    return -1;
  }

  // 【为什么要这条日志】get_buffer2 没被调用 = ffmpeg 没用我们的硬解，
  // 表现是 surface 池一直是满的、一帧不出，从现象很难反推。只打前 3 次。
  if (m_getBufferCount < 3)
  {
    CLog::LogF(LOGDEBUG, "DXVA: GetBuffer called (#{}), view={}", m_getBufferCount + 1,
               static_cast<const void*>(view));
    ++m_getBufferCount;
  }

  for (unsigned i = 0; i < 4; i++)
  {
    pic->data[i] = nullptr;
    pic->linesize[i] = 0;
  }

  pic->data[0] = reinterpret_cast<uint8_t*>(view);
  pic->data[3] = reinterpret_cast<uint8_t*>(view);
  AVBufferRef* buffer = av_buffer_create(pic->data[3], 0, CDecoder::FFReleaseBuffer, this, 0);
  if (!buffer)
  {
    CLog::LogF(LOGERROR, "error creating buffer.");
    return -1;
  }
  pic->buf[0] = buffer;

  // 对应 DXVA.cpp:1722：这帧持有解码器的一份引用，ffmpeg 释放 AVBufferRef 时
  // 经 FFReleaseBuffer → ReleaseBuffer 归还。seek/重开解码器时渲染队列里可能
  // 还有旧帧，没有这份计数，旧 CDecoder 会被提前析构，旧帧归还时踩空。
  Acquire();

  return 0;
}

// 对应 DXVA.cpp:1727-1730：报给渲染器的「可同时存在的共享 surface 数」，
// 渲染缓冲数由此封顶
unsigned CDecoder::GetAllowedReferences()
{
  return m_shared;
}

size_t CDecoder::GetPoolUsedCount() const
{
  return m_bufferPool ? m_bufferPool->UsedCount() : 0;
}
} // namespace DXVA
