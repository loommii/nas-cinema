// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDCodecs/Video/DXVA.cpp 的缓冲与池部分（:700-1130），归类 b。
// 补丁清单见 DXVA.h。本文件只放 CVideoBuffer / CVideoBufferPoolD3D11 / CContext；
// CDecoder 在 DXVA.cpp 的第二个编译单元 DXVAContext.cpp 里（上游 59 KB 拆两半）。

// 22.0 对齐（#138 S3b）：FF_PROFILE_* → AV_PROFILE_*、补 <libavcodec/defs.h>（FFmpeg 9 删除了 FF_ 别名）；
// 上游其余 22.0 diff 只是 unique_lock CTAD 与 CWIN32Util::FormatHRESULT 日志格式化，前者未跟，后者我们没有 WIN32Util。
#include "kodi/codec/DXVA.h"

#include "kodi/platform/KodiLog.h"
// t34：CContext::Check 要读「当前设备」来比对上下文绑定的设备
#include "kodi/render/dx/DeviceResources.h"

// 22.0：AV_PROFILE_* / AV_LEVEL_UNKNOWN 定义处（FFmpeg 9 删除了 FF_* 别名）
extern "C" {
#include <libavcodec/defs.h>
}

#include <algorithm>
#include <chrono>
#include <cstring>

using namespace Microsoft::WRL;

namespace DXVA
{
namespace
{
// 对应上游 DXVA.cpp:145-150 的 render_targets_dxgi。
//
// 顺序必须与 Kodi 一致：NV12 在前（上游注释「Preferred targets must be first」）。
// 8bit 源优先 NV12（1.5 字节/像素），10bit 源由下面的 bHighBits 判定跳过 NV12
// 走 P010/P016（3 字节/像素）。把 P010 放最前会让 8bit 源也用 10bit surface：
// 4K 下显存翻倍，且渲染侧会走 10bit 输出路径，与 Kodi 行为不一致（t5 第一版）。
const DXGI_FORMAT render_targets_dxgi[] = {DXGI_FORMAT_NV12, DXGI_FORMAT_P010, DXGI_FORMAT_P016,
                                           DXGI_FORMAT_UNKNOWN};

// 对应上游 dxva2_modes 里我们支持的编码。上游表含全部 DXVA2 GUID（约 40 条，
// 其中大部分 profiles=nullptr 的是 MOCOMP/IDCT/POSTPROC 老接口，我们用不到）。
// 这里保留 VLD 类且能在 D3D11VA 旧 API 路径上工作的那些，见头文件补丁 6。
struct dxva2_mode_t
{
  const char* name;
  const GUID* guid;
  AVCodecID codec;
  const int* profiles;
};

// ---------------------------------------------------------------- GUID
// 值与 Windows SDK d3d11.h:10032-10077 的 D3D11_DECODER_PROFILE_* 一致。
// 不用 SDK 宏是因为部分 GUID（Intel 的 H264_E）只在 dxva.h 里以 DEFINE_GUID 形式出现，
// 而 DEFINE_GUID 需要 initguid.h 配合，会在多个编译单元里产生重复定义。

// MPEG2（Kodi: D3D11_DECODER_PROFILE_MPEG2_VLD / MPEG2and1_VLD）
const GUID DXVA2_ModeMPEG2_VLD_GUID = {
    0xee27417f, 0x5e28, 0x4e65, {0xbe, 0xea, 0x1d, 0x26, 0xb5, 0x08, 0xad, 0xc9}};
const GUID DXVA2_ModeMPEG2and1_VLD_GUID = {
    0x86695f12, 0x340e, 0x4f04, {0x9f, 0xd3, 0x92, 0x53, 0xdd, 0x32, 0x74, 0x60}};

// H.264（Kodi 的 5 条 VLD 变体，全部用 PROFILES_H264_HIGH；顺序即优先级）
const GUID DXVA2_ModeH264_VLD_FGT_GUID = {
    0x1b81be69, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
const GUID DXVA2_ModeH264_VLD_NoFGT_GUID = {
    0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
const GUID DXVA2_Intel_ModeH264_E_GUID = {
    0x604f8e68, 0x4951, 0x4c54, {0x88, 0xfe, 0xab, 0xd2, 0x5c, 0x15, 0xb3, 0xd6}};
const GUID DXVA2_ModeH264_VLD_WithFMOASO_NoFGT_GUID = {
    0xd5f04ff9, 0x3418, 0x45d8, {0x95, 0x61, 0x32, 0xa7, 0x6a, 0xae, 0x2d, 0xdd}};
const GUID DXVA2_ModeH264_VLD_NoFGT_Flash_GUID = {
    0x4245f676, 0x2bbc, 0x4166, {0xa0, 0xbb, 0x54, 0xe7, 0xb8, 0x49, 0xc3, 0x80}};

// VC-1（Kodi 对 VC1/WMV3 用 profiles=nullptr，即不按 profile 过滤）
const GUID DXVA2_ModeVC1_VLD_GUID = {
    0x1b81bea3, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
const GUID DXVA2_ModeVC1_D2010_GUID = {
    0x1b81bea4, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};

// HEVC
const GUID DXVA2_ModeHEVC_VLD_Main_GUID = {
    0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};
const GUID DXVA2_ModeHEVC_VLD_Main10_GUID = {
    0x107af0e0, 0xef1a, 0x4d19, {0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13}};

// VP9
const GUID DXVA2_ModeVP9_VLD_Profile0_GUID = {
    0x463707f8, 0xa1d0, 0x4585, {0x87, 0x6d, 0x83, 0xaa, 0x6d, 0x60, 0xb8, 0x9e}};
const GUID DXVA2_ModeVP9_VLD_10bit_Profile2_GUID = {
    0xa4c749ef, 0x6ecf, 0x48aa, {0x84, 0x48, 0x50, 0xa7, 0xa1, 0x16, 0x5f, 0xf7}};

// AV1（Kodi 有 Profile0/1/2 三条，与 SDK 一致）
const GUID DXVA2_ModeAV1_VLD_Profile0_GUID = {
    0xb8be4ccb, 0xcf53, 0x46ba, {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}};
const GUID DXVA2_ModeAV1_VLD_Profile1_GUID = {
    0x6936ff0f, 0x45b1, 0x4163, {0x9c, 0xc1, 0x64, 0x6e, 0xf6, 0x94, 0x61, 0x08}};
const GUID DXVA2_ModeAV1_VLD_Profile2_GUID = {
    0x0c5f2aa1, 0xe541, 0x4089, {0xbb, 0x7b, 0x98, 0x11, 0x0a, 0x19, 0xd7, 0xc8}};

// ---------------------------------------------------------------- profile 表
// 逐条对齐上游 DXVA.cpp:70-87 的 PROFILES_* 数组。每个 GUID 用自己那张表，
// 不能合并：HEVC Main/Main10 与 VP9 P0/P2 各合成一张的话，
// 「Main10 的流能匹配到 Main 的 GUID」「VP9 10bit 能匹配到 8bit 的 GUID」，
// 虽然会被 CheckVideoDecoderFormat 兜住，但顺序与判据都与 Kodi 不一致（t5）。
const int PROFILES_MPEG2_SIMPLE[] = {AV_PROFILE_MPEG2_SIMPLE, AV_PROFILE_UNKNOWN};
const int PROFILES_MPEG2_MAIN[] = {AV_PROFILE_MPEG2_SIMPLE, AV_PROFILE_MPEG2_MAIN,
                                   AV_PROFILE_UNKNOWN};
// 【t19 修复】原表漏了 AV_PROFILE_H264_CONSTRAINED_BASELINE（值 578），
// 它不在 BASELINE(66) 的数值范围内（CONSTRAINED_BASELINE = 66|128 = 578），
// Constrained Baseline 的片源（直播/低延迟/手机拍摄/Web 转码常见）会被拒，
// 表现为 `Unsupported profile 578` 后永久软解。同时删掉上游没有的 H264_EXTENDED。
const int PROFILES_H264_HIGH[] = {AV_PROFILE_H264_BASELINE, AV_PROFILE_H264_CONSTRAINED_BASELINE,
                                  AV_PROFILE_H264_MAIN, AV_PROFILE_H264_HIGH, AV_PROFILE_UNKNOWN};
const int PROFILES_HEVC_MAIN[] = {AV_PROFILE_HEVC_MAIN, AV_PROFILE_UNKNOWN};
const int PROFILES_HEVC_MAIN10[] = {AV_PROFILE_HEVC_MAIN, AV_PROFILE_HEVC_MAIN_10,
                                    AV_PROFILE_UNKNOWN};
const int PROFILES_VP9_0[] = {AV_PROFILE_VP9_0, AV_PROFILE_UNKNOWN};
const int PROFILES_VP9_10_2[] = {AV_PROFILE_VP9_2, AV_PROFILE_UNKNOWN};
const int PROFILES_AV1_MAIN[] = {AV_PROFILE_AV1_MAIN, AV_PROFILE_UNKNOWN};
const int PROFILES_AV1_HIGH[] = {AV_PROFILE_AV1_HIGH, AV_PROFILE_UNKNOWN};
const int PROFILES_AV1_PROFESSIONAL[] = {AV_PROFILE_AV1_PROFESSIONAL, AV_PROFILE_UNKNOWN};

// 顺序即优先级（上游注释「XXX Preferred modes must come first」）。
// 保留顺序：MPEG2 → H.264（FGT/Intel/NoFGT/FMO-ASO/Flash）→ VC-1 → HEVC(Main/Main10) → VP9 → AV1。
const dxva2_mode_t dxva2_modes[] = {
    {"MPEG2 variable-length decoder", &DXVA2_ModeMPEG2_VLD_GUID, AV_CODEC_ID_MPEG2VIDEO,
     PROFILES_MPEG2_MAIN},
    {"MPEG1/2 variable-length decoder", &DXVA2_ModeMPEG2and1_VLD_GUID, AV_CODEC_ID_MPEG2VIDEO,
     PROFILES_MPEG2_MAIN},

    {"H.264 variable-length decoder, film grain technology", &DXVA2_ModeH264_VLD_FGT_GUID,
     AV_CODEC_ID_H264, PROFILES_H264_HIGH},
    {"H.264 variable-length decoder, no film grain technology (Intel ClearVideo)",
     &DXVA2_Intel_ModeH264_E_GUID, AV_CODEC_ID_H264, PROFILES_H264_HIGH},
    {"H.264 variable-length decoder, no film grain technology", &DXVA2_ModeH264_VLD_NoFGT_GUID,
     AV_CODEC_ID_H264, PROFILES_H264_HIGH},
    {"H.264 variable-length decoder, no film grain technology, FMO/ASO",
     &DXVA2_ModeH264_VLD_WithFMOASO_NoFGT_GUID, AV_CODEC_ID_H264, PROFILES_H264_HIGH},
    {"H.264 variable-length decoder, no film grain technology, Flash",
     &DXVA2_ModeH264_VLD_NoFGT_Flash_GUID, AV_CODEC_ID_H264, PROFILES_H264_HIGH},

    {"VC-1 variable-length decoder", &DXVA2_ModeVC1_VLD_GUID, AV_CODEC_ID_VC1, nullptr},
    {"VC-1 variable-length decoder", &DXVA2_ModeVC1_VLD_GUID, AV_CODEC_ID_WMV3, nullptr},
    {"VC-1 variable-length decoder 2010", &DXVA2_ModeVC1_D2010_GUID, AV_CODEC_ID_VC1, nullptr},
    {"VC-1 variable-length decoder 2010", &DXVA2_ModeVC1_D2010_GUID, AV_CODEC_ID_WMV3, nullptr},

    {"HEVC variable-length decoder, main", &DXVA2_ModeHEVC_VLD_Main_GUID, AV_CODEC_ID_HEVC,
     PROFILES_HEVC_MAIN},
    {"HEVC variable-length decoder, main10", &DXVA2_ModeHEVC_VLD_Main10_GUID, AV_CODEC_ID_HEVC,
     PROFILES_HEVC_MAIN10},

    {"VP9 variable-length decoder, Profile 0", &DXVA2_ModeVP9_VLD_Profile0_GUID, AV_CODEC_ID_VP9,
     PROFILES_VP9_0},
    {"VP9 variable-length decoder, 10bit, profile 2",
     &DXVA2_ModeVP9_VLD_10bit_Profile2_GUID, AV_CODEC_ID_VP9, PROFILES_VP9_10_2},

    {"AV1 Profile 0 (main)", &DXVA2_ModeAV1_VLD_Profile0_GUID, AV_CODEC_ID_AV1, PROFILES_AV1_MAIN},
    {"AV1 Profile 1 (high)", &DXVA2_ModeAV1_VLD_Profile1_GUID, AV_CODEC_ID_AV1, PROFILES_AV1_HIGH},
    {"AV1 Profile 2 (professional)", &DXVA2_ModeAV1_VLD_Profile2_GUID, AV_CODEC_ID_AV1,
     PROFILES_AV1_PROFESSIONAL},

    {nullptr, nullptr, AV_CODEC_ID_NONE, nullptr},
};
} // namespace

// ---------------------------------------------------------------- CVideoBuffer

// 对应 DXVA.cpp:744-753
CVideoBuffer::CVideoBuffer(int id) : ::CVideoBuffer(id)
{
  m_pixFormat = AV_PIX_FMT_D3D11VA_VLD;
  m_pFrame = av_frame_alloc();
}

CVideoBuffer::~CVideoBuffer()
{
  av_frame_free(&m_pFrame);
}

// 对应 DXVA.cpp:757-762：surface 的尺寸按 alignment 向上对齐
// （HEVC 要 128 对齐，见 DXVA.cpp:1362-1364）
void CVideoBuffer::Initialize(CDecoder* decoder)
{
  width = FFALIGN(decoder->m_format.SampleWidth, decoder->m_surface_alignment);
  height = FFALIGN(decoder->m_format.SampleHeight, decoder->m_surface_alignment);
  format = decoder->m_format.OutputFormat;
}

// 对应 DXVA.cpp:764-772
HRESULT CVideoBuffer::GetResource(ID3D11Resource** ppResource)
{
  if (!view)
    return E_NOT_SET;

  view->GetResource(ppResource);
  return S_OK;
}

// 对应 DXVA.cpp:774-783：从输出视图的描述里取数组切片下标。
// 这是纹理数组切片语义的落点 —— 渲染器按 (resource, idx) 直接引用解码结果，
// 不做拷贝，所以 idx 必须与 ffmpeg 交来的 view 一致。
unsigned CVideoBuffer::GetIdx()
{
  D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC vpivd = {};
  ComPtr<ID3D11VideoDecoderOutputView> pView =
      reinterpret_cast<ID3D11VideoDecoderOutputView*>(view);
  pView->GetDesc(&vpivd);

  return vpivd.Texture2D.ArraySlice;
}

// 对应 DXVA.cpp:785-793
void CVideoBuffer::SetRef(AVFrame* frame)
{
  av_frame_unref(m_pFrame);
  av_frame_ref(m_pFrame, frame);
  view = reinterpret_cast<ID3D11View*>(frame->data[3]);
}

void CVideoBuffer::Unref()
{
  view = nullptr;
  av_frame_unref(m_pFrame);
}

// ---------------------------------------------------------------- CVideoBufferPoolD3D11

// 对应 DXVA.cpp:1011-1105 的 CVideoBufferPool（上游用 CVideoBufferPoolTyped<T> 派生）
CVideoBufferPoolD3D11::~CVideoBufferPoolD3D11()
{
  CLog::LogF(LOGDEBUG, "destructing buffer pool.");
  Reset();
}

::CVideoBuffer* CVideoBufferPoolD3D11::Get()
{
  std::unique_lock<CCriticalSection> lock(m_section);

  CVideoBuffer* retPic = nullptr;
  if (!m_freeOut.empty())
  {
    const size_t idx = m_freeOut.front();
    m_freeOut.pop_front();
    retPic = m_out[idx];
  }
  else
  {
    const size_t idx = m_out.size();
    retPic = new CVideoBuffer(static_cast<int>(idx));
    m_out.push_back(retPic);
  }

  retPic->Acquire(GetPtr());
  return retPic;
}

void CVideoBufferPoolD3D11::Return(int id)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  auto buf = m_out[id];
  buf->Unref();

  m_freeOut.push_back(static_cast<size_t>(id));
}

void CVideoBufferPoolD3D11::AddView(ID3D11View* view)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  const size_t idx = m_views.size();
  m_views.push_back(view);
  m_freeViews.push_back(idx);
}

bool CVideoBufferPoolD3D11::IsValid(ID3D11View* view)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  return std::find(m_views.begin(), m_views.end(), view) != m_views.end();
}

bool CVideoBufferPoolD3D11::ReturnView(ID3D11View* view)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  const auto it = std::find(m_views.begin(), m_views.end(), view);
  if (it == m_views.end())
    return false;

  const size_t idx = it - m_views.begin();
  m_freeViews.push_back(idx);
  return true;
}

ID3D11View* CVideoBufferPoolD3D11::GetView()
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (!m_freeViews.empty())
  {
    const size_t idx = m_freeViews.front();
    m_freeViews.pop_front();
    return m_views[idx];
  }
  return nullptr;
}

// 对应 DXVA.cpp:1063-1080：析构时释放视图与缓冲。
// 纹理本身不释放：纹理由 CContext 的 surface 数组持有，
// 这里只释放我们自己 CreateVideoDecoderOutputView 出来的视图。
void CVideoBufferPoolD3D11::Reset()
{
  std::unique_lock<CCriticalSection> lock(m_section);

  for (auto v : m_views)
    if (v)
      v->Release();

  for (auto buf : m_out)
    delete buf;

  m_views.clear();
  m_freeViews.clear();
  m_out.clear();
  m_freeOut.clear();
}

size_t CVideoBufferPoolD3D11::Size()
{
  std::unique_lock<CCriticalSection> lock(m_section);
  return m_views.size();
}

bool CVideoBufferPoolD3D11::HasFree()
{
  std::unique_lock<CCriticalSection> lock(m_section);
  return !m_freeViews.empty();
}

size_t CVideoBufferPoolD3D11::UsedCount()
{
  std::unique_lock<CCriticalSection> lock(m_section);
  // 口径：被占用的 surface = 视图池里已借出未归还的（m_views.size() - m_freeViews.size()）。
  // 不是 m_out - m_freeOut：后者数的是 CVideoBuffer 包装对象，一帧走完就归还，
  // 恒等于 0，看不出 surface 是否泄漏（实测采样全 0，掩盖了真实占用）。
  return m_views.size() - m_freeViews.size();
}

// ---------------------------------------------------------------- CContext

CContext::weak_ptr CContext::m_context;
CCriticalSection CContext::m_section;

CContext::~CContext()
{
  Close();
}

void CContext::Release(CDecoder* decoder)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  const auto it = std::find(m_decoders.begin(), m_decoders.end(), decoder);
  if (it != m_decoders.end())
    m_decoders.erase(it);
}

void CContext::Close()
{
  CLog::Log(LOGINFO, "DXVA: closing decoder context.");
  DestroyContext();
}

// 对应 DXVA.cpp:262-300。
// 补丁：device 由调用方注入；不再创建解码专用设备（上游为了跨设备共享，
// 我们同设备零拷贝，省掉这一层 —— 见 DXVA.h 补丁 3）。
CContext::shared_ptr CContext::EnsureContext(CDecoder* decoder, ID3D11Device* device)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  auto context = m_context.lock();
  if (context)
  {
    if (!context->IsValidDecoder(decoder))
      context->m_decoders.push_back(decoder);
    return context;
  }

  context.reset(new CContext());
  if (!context->CreateContext(device))
    return shared_ptr();

  m_context = context;
  return EnsureContext(decoder, device);
}

bool CContext::CreateContext(ID3D11Device* device)
{
  if (!device)
  {
    CLog::LogF(LOGERROR, "DXVA: no D3D11 device injected.");
    return false;
  }

  ComPtr<ID3D11DeviceContext> pD3DDeviceContext;
  device->GetImmediateContext(&pD3DDeviceContext);

  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&m_pD3D11Device))) ||
      FAILED(pD3DDeviceContext.As(&m_pD3D11Context)))
  {
    CLog::LogF(LOGWARNING, "failed to get Video Device and Context.");
    return false;
  }

  // 同一台设备既解码又渲染：必须开多线程保护，否则两个线程同时提交命令会撞车。
  // 上游只在非共享时开（DXVA.cpp:365-371），我们恒为同设备，所以恒开。
  ComPtr<ID3D11Multithread> multithread;
  if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&multithread))))
    multithread->SetMultithreadProtected(1);

  // 记住设备（不持有引用，只做指针比较 —— 见头文件里 m_device 的说明）
  m_device = device;

  QueryCaps();
  return true;
}

void CContext::DestroyContext()
{
  delete[] m_input_list;
  m_input_list = nullptr;
  m_input_count = 0;
  m_pD3D11Device = nullptr;
  m_pD3D11Context = nullptr;
  m_device = nullptr;
}

// 对应 DXVA.cpp:424-444
void CContext::QueryCaps()
{
  m_input_count = m_pD3D11Device->GetVideoDecoderProfileCount();

  delete[] m_input_list;
  m_input_list = new GUID[m_input_count];
  for (unsigned i = 0; i < m_input_count; i++)
  {
    if (FAILED(m_pD3D11Device->GetVideoDecoderProfile(i, &m_input_list[i])))
    {
      CLog::Log(LOGINFO, "DXVA: failed getting video decoder profile");
      m_input_count = i;
      return;
    }
  }
  CLog::LogF(LOGDEBUG, "DXVA: {} decoder profiles available.", m_input_count);
}

bool CContext::IsValidDecoder(CDecoder* decoder)
{
  return std::find(m_decoders.begin(), m_decoders.end(), decoder) != m_decoders.end();
}

// 对应 Kodi DXVA.cpp:1535-1536 的 `if (!m_dxvaContext->Check()) m_state = DXVA_RESET;`
// 所依赖的判据（t34 补）。Kodi 这里比的是 adapter LUID（它可能用独立解码设备）；
// 我们恒为同设备，指针比较就够：同一设备恒等，设备重建后必然不等。
bool CContext::Check() const
{
  if (!m_device || !m_pD3D11Device)
    return false;

  // 取当前设备。DX::DeviceResources 未注册时（自测/早期启动）无法判定，
  // 按有效处理 —— 此时也还没有解码器在用这个上下文。
  ID3D11Device* current = nullptr;
  if (auto* deviceResources = DX::DeviceResources::Get())
    current = deviceResources->GetD3DDevice();

  if (!current)
    return true;

  if (current != m_device)
  {
    // 设备换了：上下文里的 ID3D11VideoDevice/Context 绑在旧设备上，已失效
    CLog::LogF(LOGINFO, "DXVA: context device changed ({} -> {}), context invalid",
               static_cast<const void*>(m_device), static_cast<const void*>(current));
    return false;
  }

  return true;
}

// 对应 Kodi DXVA.cpp:1555-1572 的 `m_dxvaContext->Reset()`。
// Kodi 会「若仍是同一 adapter 则保留上下文，否则 Destroy + Create」；我们没有
// 独立设备路径，等价做法是设备变了就销毁资源（下次 EnsureContext 会重建），
// 没变就什么都不做。
bool CContext::Reset()
{
  if (Check())
  {
    CLog::LogF(LOGDEBUG, "DXVA: context device unchanged ({}), reuse", 
               static_cast<const void*>(m_device));
    return true;
  }

  CLog::LogF(LOGINFO, "DXVA: resetting context after device change");
  DestroyContext();
  return true;
}

// 对应 DXVA.cpp:446-517
bool CContext::GetFormatAndConfig(AVCodecContext* avctx, D3D11_VIDEO_DECODER_DESC& format,
                                  D3D11_VIDEO_DECODER_CONFIG& config) const
{
  format.OutputFormat = DXGI_FORMAT_UNKNOWN;

  // 按预定义模式表找第一个「设备支持 + profile 匹配」的组合
  for (const dxva2_mode_t& mode : dxva2_modes)
  {
    if (!mode.name)
      break;
    if (mode.codec != avctx->codec_id)
      continue;

    bool supported = false;
    for (unsigned i = 0; i < m_input_count && !supported; i++)
      supported = IsEqualGUID(m_input_list[i], *mode.guid) != 0;
    if (!supported)
      continue;

    // profile 过滤
    if (mode.profiles != nullptr && avctx->profile != AV_PROFILE_UNKNOWN)
    {
      bool profileOk = false;
      for (const int* pProfile = &mode.profiles[0]; *pProfile != AV_PROFILE_UNKNOWN; ++pProfile)
      {
        if (*pProfile == avctx->profile)
        {
          profileOk = true;
          break;
        }
      }
      if (!profileOk)
      {
        CLog::LogF(LOGDEBUG, "DXVA: Unsupported profile {} for {}.", avctx->profile, mode.name);
        continue;
      }
    }

    for (unsigned j = 0; render_targets_dxgi[j] != DXGI_FORMAT_UNKNOWN; ++j)
    {
      // 10bit 源必须拿到 10bit 输出格式，否则色彩精度在解码出口就丢了
      const bool bHighBits =
          (avctx->codec_id == AV_CODEC_ID_HEVC &&
           (avctx->sw_pix_fmt == AV_PIX_FMT_YUV420P10 ||
            avctx->profile == AV_PROFILE_HEVC_MAIN_10)) ||
          (avctx->codec_id == AV_CODEC_ID_VP9 &&
           (avctx->sw_pix_fmt == AV_PIX_FMT_YUV420P10 || avctx->profile == AV_PROFILE_VP9_2)) ||
          (avctx->codec_id == AV_CODEC_ID_AV1 && avctx->sw_pix_fmt == AV_PIX_FMT_YUV420P10);

      if (bHighBits && render_targets_dxgi[j] < DXGI_FORMAT_P010)
        continue;

      BOOL format_supported = FALSE;
      const HRESULT res = m_pD3D11Device->CheckVideoDecoderFormat(mode.guid, render_targets_dxgi[j],
                                                                 &format_supported);
      if (FAILED(res) || !format_supported)
        continue;

      D3D11_VIDEO_DECODER_DESC checkFormat = {*mode.guid,
                                              static_cast<UINT>(avctx->coded_width),
                                              static_cast<UINT>(avctx->coded_height),
                                              render_targets_dxgi[j]};
      if (!GetConfig(checkFormat, config))
        continue;

      format.Guid = *mode.guid;
      format.OutputFormat = render_targets_dxgi[j];
      format.SampleWidth = avctx->coded_width;
      format.SampleHeight = avctx->coded_height;

      CLog::LogF(LOGDEBUG, "DXVA: selected '{}' with output format {}.", mode.name,
                 static_cast<int>(format.OutputFormat));
      return true;
    }
  }

  return false;
}

// 对应 DXVA.cpp:519-566
bool CContext::GetConfig(const D3D11_VIDEO_DECODER_DESC& format,
                         D3D11_VIDEO_DECODER_CONFIG& config) const
{
  UINT cfg_count = 0;
  if (FAILED(m_pD3D11Device->GetVideoDecoderConfigCount(&format, &cfg_count)))
  {
    CLog::LogF(LOGINFO, "failed getting decoder configuration count.");
    return false;
  }
  if (!cfg_count)
  {
    CLog::LogF(LOGINFO, "no decoder configuration possible for {}x{} ({}).", format.SampleWidth,
               format.SampleHeight, static_cast<int>(format.OutputFormat));
    return false;
  }

  config = {};
  const unsigned bitstream = 2; // ConfigBitstreamRaw=2：Poulsbo 必需，NVIDIA 上跳帧更稳
  for (unsigned i = 0; i < cfg_count; i++)
  {
    D3D11_VIDEO_DECODER_CONFIG pConfig = {};
    if (FAILED(m_pD3D11Device->GetVideoDecoderConfig(&format, i, &pConfig)))
      return false;

    if (config.ConfigBitstreamRaw == 0 && pConfig.ConfigBitstreamRaw != 0)
      config = pConfig;
    if (config.ConfigBitstreamRaw != bitstream && pConfig.ConfigBitstreamRaw == bitstream)
      config = pConfig;
  }

  if (!config.ConfigBitstreamRaw)
  {
    CLog::Log(LOGDEBUG, "DXVA: failed to find a raw input bitstream.");
    return false;
  }

  return true;
}

// 对应 DXVA.cpp:568-645（补丁：删 trueShared 分支，恒为同设备）
bool CContext::CreateSurfaces(const D3D11_VIDEO_DECODER_DESC& format, uint32_t count,
                              uint32_t alignment, ID3D11VideoDecoderOutputView** surfaces) const
{
  ComPtr<ID3D11Device> pD3DDevice;
  m_pD3D11Context->GetDevice(&pD3DDevice);

  // HEVC 要 128 像素对齐、MPEG2 要 32（见 DXVA.cpp:1355-1370 的 alignment 选择）
  CD3D11_TEXTURE2D_DESC texDesc(format.OutputFormat, FFALIGN(format.SampleWidth, alignment),
                                FFALIGN(format.SampleHeight, alignment), count, 1,
                                D3D11_BIND_DECODER);

  UINT supported = 0;
  if (SUCCEEDED(pD3DDevice->CheckFormatSupport(format.OutputFormat, &supported)) &&
      (supported & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE))
  {
    texDesc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
  }

  CLog::LogF(LOGDEBUG, "DXVA: allocating {} surfaces with format {}.", count,
             static_cast<int>(format.OutputFormat));

  // 【取证】第二次起播曾卡在这里 304 秒（主机日志最后一条是 allocating，之后
  // 视频线程零日志）。带耗时的日志用来定位卡在 CreateTexture2D / CreateView /
  // ClearView 哪一步、第几张，再决定要不要改释放逻辑。
  const auto surfStart = std::chrono::steady_clock::now();
  auto msSince = [&surfStart] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - surfStart)
        .count();
  };

  CLog::LogF(LOGDEBUG, "DXVA: CreateTexture2D begin {}x{} array={} mips={}",
             static_cast<int>(texDesc.Width), static_cast<int>(texDesc.Height),
             static_cast<int>(texDesc.ArraySize), static_cast<int>(texDesc.MipLevels));

  ComPtr<ID3D11Texture2D> texture;
  const HRESULT texHr = pD3DDevice->CreateTexture2D(&texDesc, nullptr, texture.GetAddressOf());
  CLog::LogF(LOGDEBUG, "DXVA: CreateTexture2D done hr=0x{:08x} ptr={} took {} ms",
             static_cast<unsigned>(texHr), static_cast<const void*>(texture.Get()), msSince());

  if (FAILED(texHr))
  {
    CLog::LogF(LOGERROR, "failed creating decoder texture array.");
    return false;
  }

  D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC vdovDesc = {format.Guid, D3D11_VDOV_DIMENSION_TEXTURE2D,
                                                   {0}};
  // YUV 格式下 ClearView 不转换颜色，直接按 UINT 写：{0,127,127,255} 才是黑
  const float clearColor[] = {0.f, 127.f, 127.f, 255.f};

  ComPtr<ID3D11DeviceContext> pD3DDeviceContext;
  pD3DDevice->GetImmediateContext(&pD3DDeviceContext);
  ComPtr<ID3D11DeviceContext1> pD3DContext1;
  pD3DDeviceContext.As(&pD3DContext1);

  for (uint32_t i = 0; i < count; ++i)
  {
    vdovDesc.Texture2D.ArraySlice = D3D11CalcSubresource(0, i, texDesc.MipLevels);

    // 每张都打：16 行不算多，卡住时能直接看出停在第几张
    const auto viewStart = std::chrono::steady_clock::now();
    const HRESULT hr = m_pD3D11Device->CreateVideoDecoderOutputView(texture.Get(), &vdovDesc,
                                                                   &surfaces[i]);
    const auto viewMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - viewStart)
                            .count();

    if (FAILED(hr))
    {
      CLog::LogF(LOGERROR, "failed creating surfaces (index {}, hr=0x{:08x}, {} ms).", i,
                 static_cast<unsigned>(hr), viewMs);
      return false;
    }

    if (pD3DContext1)
    {
      // ClearView 只对第 1 张打前后两行：若卡就卡在第一次
      if (i == 0)
        CLog::LogF(LOGDEBUG, "DXVA: ClearView[0] begin (total {} ms)", msSince());
      pD3DContext1->ClearView(surfaces[i], clearColor, nullptr, 0);
      if (i == 0)
        CLog::LogF(LOGDEBUG, "DXVA: ClearView[0] done (total {} ms)", msSince());
    }

    CLog::LogF(LOGDEBUG, "DXVA: surface[{}] hr=0x{:08x} ptr={} view={} ms total={} ms", i,
               static_cast<unsigned>(hr), static_cast<const void*>(surfaces[i]), viewMs,
               msSince());
  }

  CLog::LogF(LOGDEBUG, "DXVA: created {} surface views in {} ms.", count, msSince());

  return true;
}

// 对应 DXVA.cpp:647-... 的 CreateDecoder
bool CContext::CreateDecoder(const D3D11_VIDEO_DECODER_DESC& format,
                             const D3D11_VIDEO_DECODER_CONFIG& config, ID3D11VideoDecoder** decoder,
                             ID3D11VideoContext** context)
{
  const HRESULT hr = m_pD3D11Device->CreateVideoDecoder(&format, &config, decoder);
  if (FAILED(hr))
  {
    // 这里失败意味着「格式/配置协商过但实际建不出来」，是最难从现象反推的失败点
    // （表现为解码器一帧都不出）。把 hr 打出来，配合上面的 selected format 一起看。
    CLog::LogF(LOGERROR, "DXVA: failed creating decoder, hr=0x{:x}", static_cast<unsigned>(hr));
    return false;
  }

  m_pD3D11Context.CopyTo(context);
  return true;
}
} // namespace DXVA
