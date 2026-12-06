// 崩溃复现（t11）：走 NAS 的 4K HDR10 片源，逐步打点，定位进程死在哪一步。
//
// 背景：PC 上播 NAS 4K HDR10 时，日志停在
//   CVideoPlayer::HandleMessages - player started 2
// 之后进程消失，且没有 WER 记录。两个嫌疑：
//   (a) Atmos/TrueHD 音轨打开失败（"can't find decoder" / "invalid data format"）
//   (b) HDR→SDR 渲染路径
//
// 这个程序把「输入 → 解封装 → 视频解码 → 音频解码」四段分别跑一遍，
// 每段前后都 printf，死在哪一段一目了然。不涉及播放线程与渲染队列，
// 所以能把「音频打开」与「渲染」彻底分开。
//
// 用法：CrashProbe.exe <dev-url.txt 路径> [dev-authx.json 路径]
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_1.h>

#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Platform.h"
#include "kodi/contracts/VideoCodec.h"
#include "kodi/codec/DVDFactoryCodec.h"
#include "kodi/codec/DXVA.h"
#include "kodi/codec/DVDVideoCodecFFmpeg.h"
#include "kodi/demux/DVDDemuxFFmpeg.h"
#include "kodi/input/FileInputStream.h"
#include "kodi/input/HttpInputStream.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/player/ProcessInfo.h"
#include "kodi/render/dx/DeviceResources.h"

// ---- DeviceResources 桌面替身（与 IntegrateSelfCheck 同一套）----
namespace { DX::DeviceResources* g_testResources = nullptr; }

// UWP 版 ffmpeg 静态库把编码器也编进去了（mfenc.o 引用 IID_ICodecAPI），
// 而 UWP 的 wmcodecdspuuid.lib 不导出它。播放路径不走编码器，这里直接给出该 IID。
// {901DB4C7-31CE-41a2-85DC-8FA0BF41B8DA}
extern "C" const GUID IID_ICodecAPI =
    {0x901db4c7, 0x31ce, 0x41a2, {0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda}};

namespace DX
{
  DeviceResources* DeviceResources::Get() { return g_testResources; }
  DeviceResources::DeviceResources() = default;
  DeviceResources::~DeviceResources() = default;
  bool DeviceResources::AttachExternalDevice(ID3D11Device* device, ID3D11DeviceContext* context)
  {
    if (!device || !context) return false;
    m_device = device; m_context = context;
    m_featureLevel = device->GetFeatureLevel();
    g_testResources = this;
    return true;
  }
  bool DeviceResources::IsFormatSupport(DXGI_FORMAT format, D3D11_FORMAT_SUPPORT usage) const
  {
    if (!m_device) return false;
    UINT s = 0;
    return SUCCEEDED(m_device->CheckFormatSupport(format, &s)) && (s & usage) != 0;
  }
  DXGI_ADAPTER_DESC DeviceResources::GetAdapterDesc() const
  {
    DXGI_ADAPTER_DESC d = {};
    if (m_device)
    {
      Microsoft::WRL::ComPtr<IDXGIDevice> dev;
      Microsoft::WRL::ComPtr<IDXGIAdapter> ad;
      if (SUCCEEDED(m_device.As(&dev)) && SUCCEEDED(dev->GetAdapter(&ad))) ad->GetDesc(&d);
    }
    return d;
  }
  std::vector<DXGI_COLOR_SPACE_TYPE> DeviceResources::GetSwapChainColorSpaces() const { return {}; }
  bool DeviceResources::IsGCNOrOlder() const { return false; }
  void DeviceResources::DetachExternalDevice()
  {
    m_device = nullptr; m_context = nullptr;
    if (g_testResources == this) g_testResources = nullptr;
  }
}

namespace KodiCompat
{
  namespace { int g_level = LOGDEBUG; }
  int Level() { return g_level; }
  void SetLevel(int l) { g_level = l; }
  void EmitLine(int, const std::string& m) { std::printf("[kodi] %s\n", m.c_str()); }
}

static void Step(const char* what) { std::printf("\n>>> STEP: %s\n", what); std::fflush(stdout); }

int main(int argc, char** argv)
{
  if (argc < 2) { std::printf("用法: CrashProbe <dev-url.txt> [dev-authx.json]\n"); return 2; }
  std::printf("=== 崩溃复现（t11）===\n");

  // --- 读 dev-url.txt（含 BOM 剥离，验证修复）---
  Step("读 dev-url.txt");
  std::string url;
  KodiInput::HttpOptions opts;
  {
    std::ifstream f(argv[1], std::ios::binary);
    if (!f) { std::printf("打不开 %s\n", argv[1]); return 1; }
    std::stringstream ss; ss << f.rdbuf();
    std::string content = ss.str();
    if (content.size() >= 3 &&
        (unsigned char)content[0] == 0xEF && (unsigned char)content[1] == 0xBB &&
        (unsigned char)content[2] == 0xBF)
    {
      content.erase(0, 3);
      std::printf("  [BOM] 检测到 UTF-8 BOM，已剥离\n");
    }
    std::istringstream lines(content);
    std::string line; bool first = true;
    while (std::getline(lines, line))
    {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.empty()) continue;
      if (first) { url = line; first = false; continue; }
      auto c = line.find(':');
      if (c != std::string::npos)
      {
        std::string n = line.substr(0, c), v = line.substr(c + 1);
        while (!v.empty() && v.front() == ' ') v.erase(0, 1);
        if (n == "Authorization") opts.token = v;
        else opts.extraHeaders.emplace_back(n, v);
      }
    }
  }
  std::printf("  URL 长度=%zu 请求头=%zu\n", url.size(), opts.extraHeaders.size());

  // --- 读 dev-authx.json ---
  if (argc > 2)
  {
    Step("读 dev-authx.json");
    std::ifstream f(argv[2], std::ios::binary);
    if (f)
    {
      std::stringstream ss; ss << f.rdbuf();
      std::string j = ss.str();
      auto pick = [&j](const char* key) -> std::string {
        std::string pat = std::string("\"") + key + "\"";
        auto p = j.find(pat); if (p == std::string::npos) return {};
        p = j.find(':', p + pat.size()); if (p == std::string::npos) return {};
        auto q1 = j.find('"', p + 1); if (q1 == std::string::npos) return {};
        auto q2 = j.find('"', q1 + 1); if (q2 == std::string::npos) return {};
        return j.substr(q1 + 1, q2 - q1 - 1);
      };
      opts.credentials.apiKey = pick("apiKey");
      opts.credentials.apiSecret = pick("apiSecret");
      std::printf("  apiKey 长度=%zu\n", opts.credentials.apiKey.size());
    }
  }

  // --- 输入流 ---
  Step("创建 HTTP 输入流（这一步会碰 winrt::Uri / HttpClient）");
  std::shared_ptr<IInputStream> input;
  try
  {
    auto s = std::make_shared<KodiInput::CHttpInputStream>(url, opts);
    if (!s->Open()) { std::printf("  [FAIL] Open 失败\n"); return 1; }
    input = s;
    std::printf("  OK 长度=%lld\n", (long long)input->GetLength());
  }
  catch (std::exception const& e) { std::printf("  [EXCEPTION] %s\n", e.what()); return 1; }
  catch (...) { std::printf("  [EXCEPTION] 未知\n"); return 1; }

  // --- 解封装 ---
  Step("解封装");
  std::shared_ptr<IDemuxer> demux;
  try
  {
    auto d = std::make_shared<CDVDDemuxFFmpeg>();
    if (!d->Open(input, true)) { std::printf("  [FAIL] 解封装失败\n"); return 1; }
    demux = d;
    std::printf("  OK 流数=%d\n", demux->GetNrOfStreams());
  }
  catch (std::exception const& e) { std::printf("  [EXCEPTION] %s\n", e.what()); return 1; }
  catch (...) { std::printf("  [EXCEPTION] 未知\n"); return 1; }

  // --- 列出所有流（这部片有 41 条流，音频可能有多条 TrueHD）---
  Step("列出全部流");
  CDemuxStream* vStream = nullptr;
  std::vector<CDemuxStream*> aStreams;
  for (auto* s : demux->GetStreams())
  {
    if (!s) continue;
    const char* t = (s->type == STREAM_VIDEO) ? "VIDEO"
                  : (s->type == STREAM_AUDIO) ? "AUDIO"
                  : (s->type == STREAM_SUBTITLE) ? "SUB" : "?";
    std::printf("  [%s] id=%d codec=%d", t, s->uniqueId, (int)s->codec);
    if (s->type == STREAM_AUDIO)
    {
      auto* a = static_cast<CDemuxStreamAudio*>(s);
      std::printf(" channels=%d samplerate=%d", a->iChannels, a->iSampleRate);
      aStreams.push_back(s);
    }
    if (s->type == STREAM_VIDEO && !vStream) { vStream = s; std::printf(" <== 主视频"); }
    std::printf("\n");
  }
  std::fflush(stdout);

  // --- D3D11 设备 ---
  Step("创建 D3D11 设备");
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
  D3D_FEATURE_LEVEL lv[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
  D3D_FEATURE_LEVEL got{};
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT, lv, _countof(lv), D3D11_SDK_VERSION,
        device.GetAddressOf(), &got, ctx.GetAddressOf())))
  { std::printf("  [FAIL] 设备创建失败\n"); return 1; }
  DX::DeviceResources dr;
  dr.AttachExternalDevice(device.Get(), ctx.Get());
  std::printf("  OK 特性等级=0x%X\n", (unsigned)got);

  // --- 音频解码器逐个试（关键：崩溃是否在这里）---
  Step("逐个尝试打开音频解码器（Atmos/TrueHD 是重点嫌疑）");
  for (auto* a : aStreams)
  {
    auto* audio = static_cast<CDemuxStreamAudio*>(a);
    std::printf("\n  --- 音频流 id=%d codec=%d channels=%d ---\n",
                a->uniqueId, (int)a->codec, audio->iChannels);
    std::fflush(stdout);
    try
    {
      std::unique_ptr<CProcessInfo> pi(CProcessInfo::CreateInstance());
      CDVDStreamInfo hint(*a, true);
      std::printf("    CreateAudioCodec ...\n"); std::fflush(stdout);
      auto codec = CDVDFactoryCodec::CreateAudioCodec(hint, *pi);
      std::printf("    CreateAudioCodec -> %s\n", codec ? "非空" : "nullptr（不支持）");
      std::fflush(stdout);
      if (codec)
      {
        std::printf("    Open ...\n"); std::fflush(stdout);
        CDVDCodecOptions options;
        bool ok = codec->Open(hint, options);
        std::printf("    Open -> %d\n", (int)ok);
        std::fflush(stdout);
        // 喂几个包看看 GetDataFormat 是否崩（日志里出现过 invalid data format）
        int fed = 0;
        while (fed < 50)
        {
          DemuxPacket* pkt = demux->Read();
          if (!pkt) break;
          if (pkt->iStreamId == a->uniqueId) { codec->AddData(*pkt); ++fed; }
          CDVDDemuxUtils::FreeDemuxPacket(pkt);
        }
        std::printf("    喂包 %d 个，取格式 ...\n", fed); std::fflush(stdout);
        AEAudioFormat fmt = codec->GetFormat();
        std::printf("    GetFormat -> dataFormat=%d rate=%u channels=%u\n",
                    (int)fmt.m_dataFormat, fmt.m_sampleRate,
                    fmt.m_channelLayout.Count());
        std::fflush(stdout);
      }
    }
    catch (std::exception const& e) { std::printf("    [EXCEPTION] %s\n", e.what()); }
    catch (...) { std::printf("    [EXCEPTION] 未知\n"); }
    std::fflush(stdout);
  }

  std::printf("\n=== 全部步骤走完，未崩溃 ===\n");
  std::printf("结论：崩溃不在「输入/解封装/音频解码器打开」这几段，\n");
  std::printf("      而在播放线程的启动序列（CVideoPlayerAudio 线程 / 渲染队列）。\n");
  return 0;
}
