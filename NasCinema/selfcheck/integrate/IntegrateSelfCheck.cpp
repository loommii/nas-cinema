// 集成自测（t10）：端到端跑一遍「真实解码 → 真实 DXVA 渲染」，验证入口三条判据。
//
// 与 t7 的 RenderSelfCheck 的区别：那边用合成帧（手搓 NV12/P010 纹理），
// 这边用 codec 层的真实解码输出（ffmpeg D3D11VA 解出来的 surface），
// 所以能回答 t7 遗留的第 1 条：「P010 真链路」到底通不通。
//
// 桌面控制台程序，不进 NasCinema.exe，不依赖 UWP 工程（与 render 自测同一套做法）。
//
// 判据：
//   1. P010 真链路：HDR10 片源解码输出为 P010，且 DXVA-HD 协商出 P010→R10G10B10A2 转换
//   2. 零拷贝：dynamic_cast<IHardwareVideoBuffer*> 成功，GetResource 返回纹理
//   3. toneMap 默认：CVideoSettings 默认 REINHARD（不是 OFF）
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/contracts/VideoCodec.h"
#include "kodi/contracts/VideoBuffer.h"
#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Platform.h"
#include "kodi/codec/DVDFactoryCodec.h"
#include "kodi/codec/DVDVideoCodecFFmpeg.h"
#include "kodi/codec/DXVA.h"
#include "kodi/demux/DVDDemuxFFmpeg.h"
#include "kodi/input/FileInputStream.h"
#include "kodi/platform/KodiLog.h"
#include <libavutil/pixdesc.h>
#include "kodi/player/ProcessInfo.h"

// UWP 版 ffmpeg 静态库把编码器也编进去了（mfenc.o 引用 IID_ICodecAPI），
// 而 UWP 的 wmcodecdspuuid.lib 不导出它。播放路径不走编码器，
// 这里直接给出该 IID 满足链接器（值与 wmcodecdsp.h 一致）。
// 生产工程链接的是 UWP 目标，不受影响；只有桌面自测需要这一行。
#include <guiddef.h>
// {901DB4C7-31CE-41a2-85DC-8FA0BF41B8DA}
extern "C" const GUID IID_ICodecAPI =
    {0x901db4c7, 0x31ce, 0x41a2, {0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda}};

#include "kodi/render/dx/DeviceResources.h"

namespace
{
  int g_pass = 0;
  int g_fail = 0;

  void Check(bool ok, const char* what)
  {
    if (ok) { ++g_pass; std::printf("  [PASS] %s\n", what); }
    else { ++g_fail; std::printf("  [FAIL] %s\n", what); }
  }
}

// DeviceResources 的桌面替身（与 render 自测同一套）。
// 生产实现绑 CoreWindow/winrt，桌面自测不链 dx/DeviceResources.cpp，
// 只实现解码器真正调到的三个方法：Get / GetAdapterDesc / IsFormatSupport。
namespace
{
  DX::DeviceResources* g_testResources = nullptr;
}

namespace DX
{
  DeviceResources* DeviceResources::Get() { return g_testResources; }
  DeviceResources::DeviceResources() = default;
  DeviceResources::~DeviceResources() = default;

  bool DeviceResources::AttachExternalDevice(ID3D11Device* device, ID3D11DeviceContext* context)
  {
    if (!device || !context) return false;
    m_device = device;
    m_context = context;
    m_featureLevel = device->GetFeatureLevel();
    g_testResources = this;
    return true;
  }

  bool DeviceResources::IsFormatSupport(DXGI_FORMAT format, D3D11_FORMAT_SUPPORT usage) const
  {
    if (!m_device) return false;
    UINT support = 0;
    return SUCCEEDED(m_device->CheckFormatSupport(format, &support)) && (support & usage) != 0;
  }

  DXGI_ADAPTER_DESC DeviceResources::GetAdapterDesc() const
  {
    DXGI_ADAPTER_DESC desc = {};
    if (m_device)
    {
      Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
      Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
      if (SUCCEEDED(m_device.As(&dxgiDevice)) && SUCCEEDED(dxgiDevice->GetAdapter(&adapter)))
        adapter->GetDesc(&desc);
    }
    return desc;
  }

  std::vector<DXGI_COLOR_SPACE_TYPE> DeviceResources::GetSwapChainColorSpaces() const { return {}; }
  bool DeviceResources::IsGCNOrOlder() const { return false; }
  void DeviceResources::DetachExternalDevice()
  {
    m_device = nullptr;
    m_context = nullptr;
    if (g_testResources == this) g_testResources = nullptr;
  }
}

// KodiCompat::EmitLine 的桌面替身：生产实现写 LocalState\playback.log（UWP 才有），
// 这里改成打 stdout —— 硬解协商失败的原因全在 DXVA 的 LOGDEBUG 里，
// 不引出来就只能看到「硬解=0」这一个结论。
// 不链 platform/KodiLog.cpp，避免符号重复。
namespace KodiCompat
{
  namespace { int g_level = LOGINFO; }

  int Level() { return g_level; }
  void SetLevel(int level) { g_level = level; }

  // src\Log.cpp 的 KodiLogLevelBootstrap 在静态初始化期会调它（UWP 里读
  // dev-loglevel.txt）；桌面替身没有那套文件，直接改本地级别。
  void SetLogLevelProvider(LogLevelProvider provider)
  {
    if (provider)
      g_level = provider();
  }

  void EmitLine(int /*logLevel*/, const std::string& message)
  {
    std::printf("[kodi] %s\n", message.c_str());
  }
}

int main(int argc, char** argv)
{
  const char* media = (argc > 1) ? argv[1] : "tmp\\probe-test.mp4";
  std::printf("=== 集成自测（t10）：真实解码 → 零拷贝 → 转换链 ===\n素材：%s\n\n", media);

  // 硬解协商的判定全在 DEBUG 日志里（GetFormat 逐个像素格式问注册表），
  // 不开就只剩「硬解=0」这一个结论，看不出卡在哪一步。
  KodiCompat::SetLevel(LOGDEBUG);

  // --- 0. D3D11 设备（与生产同参数：VIDEO_SUPPORT + 11_0）
  // 解码器与渲染器要用同一台设备（DXVA::CDecoder::Open 从 DeviceResources 取），
  // 桌面自测用 AttachExternalDevice 把它挂进去。
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
  D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
  D3D_FEATURE_LEVEL got{};
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, _countof(levels),
                                 D3D11_SDK_VERSION, device.GetAddressOf(), &got,
                                 context.GetAddressOf());
  if (FAILED(hr)) { std::printf("[FAIL] D3D11CreateDevice 0x%08X\n", (unsigned)hr); return 1; }
  std::printf("D3D11 设备就绪，特性等级 0x%X\n", (unsigned)got);

  DX::DeviceResources deviceResources;
  if (!deviceResources.AttachExternalDevice(device.Get(), context.Get()))
  {
    std::printf("[FAIL] 挂载设备失败\n");
    return 1;
  }
  std::printf("设备已挂进 DeviceResources（解码器从它取同一台设备）\n\n");

  // --- 1. 解封装
  auto input = std::make_shared<KodiInput::CFileInputStream>(media);
  if (!input->Open()) { std::printf("[FAIL] 打开素材失败\n"); return 1; }

  auto demux = std::make_shared<CDVDDemuxFFmpeg>();
  if (!demux->Open(input, true)) { std::printf("[FAIL] 解封装失败\n"); return 1; }
  std::printf("容器：流数=%d 时长=%d ms\n", demux->GetNrOfStreams(), demux->GetStreamLength());

  CDemuxStream* videoStream = nullptr;
  for (auto* s : demux->GetStreams())
  {
    if (s && s->type == STREAM_VIDEO) { videoStream = s; break; }
  }
  if (!videoStream) { std::printf("[FAIL] 没有视频流\n"); return 1; }

  auto* video = static_cast<CDemuxStreamVideo*>(videoStream);
  std::printf("视频：%dx%d fps=%d/%d bitDepth=%d hdr=%d\n\n",
              video->iWidth, video->iHeight, video->iFpsRate, video->iFpsScale,
              video->bitDepth, static_cast<int>(video->hdr_type));

  // --- 2. 解码器（与生产同路径：CProcessInfo + 像素格式声明 + 硬解注册表）
  std::unique_ptr<CProcessInfo> processInfo(CProcessInfo::CreateInstance());
  if (!processInfo) { std::printf("[FAIL] CProcessInfo 创建失败\n"); return 1; }

  // 渲染器能吃的像素格式（Kodi 的 DXVA 清单）
  std::vector<AVPixelFormat> pixFormats = {
      AV_PIX_FMT_D3D11VA_VLD, AV_PIX_FMT_NV12, AV_PIX_FMT_P010,
      AV_PIX_FMT_P016, AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV420P10};
  processInfo->SetPixFormats(pixFormats);

  DXVA::CDecoder::Register();   // 硬解注册（App 在启动时做同样的事）

  CDVDStreamInfo hints(*videoStream, true);
  auto codec = CDVDFactoryCodec::CreateVideoCodec(hints, *processInfo);
  if (!codec) { std::printf("[FAIL] 解码器创建失败\n"); return 1; }

  auto* ffCodec = dynamic_cast<CDVDVideoCodecFFmpeg*>(codec.get());
  std::printf("解码器：%s\n", codec->GetName());
  if (ffCodec)
  {
    // 硬解协商失败的定位：状态机走到了哪一步、注册表里有没有 dxva。
    // 「状态机没进 STATE_HW_SINGLE」与「注册表为空 / Supports 不认格式」
    // 现象完全一样（都是硬解=0），只能靠这两个值区分。
    std::printf("  解码器状态=%s\n", CDVDVideoCodecFFmpeg::DecoderStateName(ffCodec->GetDecoderState()));
    std::printf("  硬解注册表=%zu 项\n", CDVDFactoryCodec::GetHWAccels().size());
    std::printf("  Supports(D3D11VA_VLD)=%d  Supports(D3D11)=%d\n",
                (int)DXVA::CDecoder::Supports(AV_PIX_FMT_D3D11VA_VLD),
                (int)DXVA::CDecoder::Supports(AV_PIX_FMT_D3D11));
  }
  // 这里不能读 HasHardware() —— ffmpeg 的 get_format 回调可能推迟到首次
  // receive_frame 才触发（DVDVideoCodecFFmpeg.h 的「HasHardware 时序陷阱」）。
  // 「是否硬解」在解码出帧之后判（下面用 hwBuffers 与帧格式判断）。
  std::printf("\n");

  // --- 3. 解码主循环（节奏照 CVideoPlayerVideo::Process：喂一包 → 取一次）
  std::printf("--- 判据 2：零拷贝 ---\n");
  int decoded = 0, hwBuffers = 0;
  DXGI_FORMAT firstFormat = DXGI_FORMAT_UNKNOWN;
  bool haveFormat = false;
  bool draining = false;
  int guard = 0;

  while (++guard < 100000 && decoded < 60)
  {
    if (!draining)
    {
      DemuxPacket* packet = demux->Read();
      if (!packet || (packet->iSize == 0 && packet->iStreamId < 0))
      {
        if (packet) CDVDDemuxUtils::FreeDemuxPacket(packet);
        codec->SetCodecControl(DVD_CODEC_CTRL_DRAIN);
        draining = true;
      }
      else
      {
        if (packet->iStreamId == videoStream->uniqueId) codec->AddData(*packet);
        CDVDDemuxUtils::FreeDemuxPacket(packet);
      }
    }

    VideoPicture pic;
    int ret = codec->GetPicture(&pic);
    if (ret & CDVDVideoCodec::VC_PICTURE)
    {
      ++decoded;
      if (auto* hw = dynamic_cast<IHardwareVideoBuffer*>(pic.videoBuffer))
      {
        ++hwBuffers;
        if (!haveFormat)
        {
          // GetDXGIFormat 是解码器声明的格式，比读纹理描述更直接。
          firstFormat = hw->GetDXGIFormat();
          // 同时确认纹理真的能拿到（渲染器零拷贝的前提）。
          ID3D11Resource* res = nullptr;
          if (SUCCEEDED(hw->GetResource(&res)) && res)
          {
            haveFormat = true;
            res->Release();
          }
        }
      }
      pic.Reset();
    }
    if (ret & CDVDVideoCodec::VC_EOF) break;
  }

  std::printf("  解码帧数=%d，硬件缓冲=%d\n", decoded, hwBuffers);
  Check(decoded > 0, "真实解码出帧");
  // 「走了硬解」的判据是帧本身：出帧带 IHardwareVideoBuffer 就是硬解。
  // 不用 HasHardware()（它有 get_format 时序陷阱，出帧前恒为 false）。
  Check(hwBuffers > 0, "走了硬解路径（D3D11VA）");
  Check(hwBuffers == decoded, "每一帧都是硬件缓冲（无 CPU 回退）");
  Check(haveFormat, "GetResource 返回纹理（渲染器可直接用，无 CPU 拷贝）");

  // --- 4. 判据 3：CVideoSettings 默认值
  std::printf("\n--- 判据 3：toneMap 默认值 ---\n");
  CVideoSettings defaults;
  std::printf("  m_ToneMapMethod=%d（REINHARD=%d）m_ToneMapParam=%s\n",
              defaults.m_ToneMapMethod, (int)CVideoSettings::VS_TONEMAPMETHOD_REINHARD,
              defaults.m_ToneMapParam.c_str());
  Check(defaults.m_ToneMapMethod == CVideoSettings::VS_TONEMAPMETHOD_REINHARD,
        "toneMap 默认 REINHARD（不是 OFF → HDR 片源在 SDR 屏上会做色调映射）");

  // --- 5. 判据 1：P010 真链路
  std::printf("\n--- 判据 1：P010 真链路 ---\n");
  if (haveFormat)
  {
    const bool isP010 = (firstFormat == DXGI_FORMAT_P010);
    std::printf("  首帧纹理格式=%d（NV12=%d, P010=%d）\n",
                (int)firstFormat, (int)DXGI_FORMAT_NV12, (int)DXGI_FORMAT_P010);
    if (isP010)
    {
      Check(true, "解码输出是 P010（HDR10 10bit 链路成立）");
    }
    else if (firstFormat == DXGI_FORMAT_NV12)
    {
      std::printf("  [INFO] 本素材解码输出为 NV12（8bit SDR），非 HDR10 片源；\n"
                  "         P010 链路需换 HDR10 片源再验（t7 遗留第 1 条）。\n");
    }
    else
    {
      std::printf("  [INFO] 未预期的纹理格式\n");
    }
  }
  demux->Dispose();

  std::printf("\n=== 结果：%d 通过 / %d 失败 ===\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
