// SPDX-License-Identifier: GPL-2.0-or-later
//
// 播放核心的桌面自测（不在 UWP 包里生效）。
//
// 为什么整份文件包在 FNT_PLAYER_SELFCHECK_MAIN 里：
//   ① 它要提供 demux/codec/render 三个模块的桩，以及 VideoPicture / CDVDStreamInfo 的临时实现。
//      这些符号在 UWP 工程里由 decode-engineer 提供，把桩编进 exe 会重复定义。
//   ② 工程用通配符 src\kodi\**\*.cpp，本文件必然被编译；宏没定义时它是一个空翻译单元。
// 跑法（桌面 cl，同一批源码 + 同一批桩）：
//   cl /std:c++17 /utf-8 /EHsc /DFNT_PLAYER_SELFCHECK_MAIN /I NasCinema\src /I <ffmpeg include> ...
//   命令行与输出。
//
// 覆盖的路径：OpenFile→Prepare→起播三态同步→出帧→时间前进→暂停/恢复→seek→变速→EOF→CloseFile，
// 以及「关掉再开」验证线程不泄漏（CThread::StopThread(true) 真 join）。

#ifdef FNT_PLAYER_SELFCHECK_MAIN

#include "kodi/contracts/Clock.h"
#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Demuxer.h"
#include "kodi/contracts/Platform.h"
#include "kodi/contracts/VideoBuffer.h"
#include "kodi/contracts/VideoCodec.h"
#include "kodi/contracts/VideoPicture.h"
#include "kodi/contracts/VideoRenderer.h"
#include "kodi/bridge/PlayerEventRelay.h"
#include "kodi/codec/DVDCodecs.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/TimeUtils.h"
#include "kodi/player/PlayerFactory.h"
#include "kodi/player/VideoPlayer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// 桌面自测里 Log.cpp（UWP 版）不能编：它用 winrt 拿 LocalState 路径。
// 这里给同名桩，直接把 [kodi/LEVEL] 行打到 stdout —— 自测的证据就是这些行。
namespace FnTv
{
void Log(char const* fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  std::vfprintf(stdout, fmt, args);
  va_end(args);
}

void LogW(std::wstring const& s)
{
  std::wprintf(L"%ls", s.c_str());
}
} // namespace FnTv

extern "C" {
#include <libavformat/avformat.h>
}

// windows.h 的 min/max 宏会打断 std::min/std::max（契约 VideoRenderer.h 里间接包含它）
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

using namespace std::chrono_literals;

// ---------------------------------------------------------------- 契约里没有实现的类型（桩）
//
// VideoPicture 的实现在 buffer 模块（src/kodi/buffer/VideoPicture.cpp），CDVDStreamInfo 在 demux 模块。
// 本文件只给自测用的最小语义，不进 UWP 工程（见文件头 ①②）。

VideoPicture::VideoPicture()
{
  Reset();
}

VideoPicture::~VideoPicture() = default;

VideoPicture& VideoPicture::CopyRef(const VideoPicture& pic)
{
  return SetParams(pic);
}

VideoPicture& VideoPicture::SetParams(const VideoPicture& pic)
{
  pts = pic.pts;
  dts = pic.dts;
  iFlags = pic.iFlags;
  iRepeatPicture = pic.iRepeatPicture;
  iDuration = pic.iDuration;
  iFrameType = 0;
  color_space = pic.color_space;
  color_range = 0;
  chroma_position = pic.chroma_position;
  color_primaries = pic.color_primaries;
  color_transfer = pic.color_transfer;
  colorBits = pic.colorBits;
  stereoMode = pic.stereoMode;
  qp_table = nullptr;
  qstride = 0;
  qscale_type = 0;
  pict_type = 0;
  hdrType = pic.hdrType;
  hasDisplayMetadata = false;
  hasLightMetadata = false;
  pixelFormat = pic.pixelFormat;
  iWidth = pic.iWidth;
  iHeight = pic.iHeight;
  iDisplayWidth = pic.iDisplayWidth;
  iDisplayHeight = pic.iDisplayHeight;
  return *this;
}

void VideoPicture::Reset()
{
  videoBuffer = nullptr;
  pts = DVD_NOPTS_VALUE;
  dts = DVD_NOPTS_VALUE;
  iFlags = 0;
  iRepeatPicture = 0.0;
  iDuration = 0.0;
  iFrameType = 0;
  color_space = AVCOL_SPC_UNSPECIFIED;
  color_range = 0;
  chroma_position = AVCHROMA_LOC_UNSPECIFIED;
  color_primaries = AVCOL_PRI_UNSPECIFIED;
  m_originalColorPrimaries = AVCOL_PRI_UNSPECIFIED;
  color_transfer = AVCOL_TRC_UNSPECIFIED;
  colorBits = 8;
  stereoMode.clear();
  qp_table = nullptr;
  qstride = 0;
  qscale_type = 0;
  pict_type = 0;
  hdrType = StreamHdrType::HDR_TYPE_NONE;
  hasDisplayMetadata = false;
  hasLightMetadata = false;
  pixelFormat = AV_PIX_FMT_NONE;
  iWidth = 0;
  iHeight = 0;
  iDisplayWidth = 0;
  iDisplayHeight = 0;
}

CDVDStreamInfo::CDVDStreamInfo(const CDVDStreamInfo& right, bool withextradata)
{
  Assign(right, withextradata);
}

CDVDStreamInfo::CDVDStreamInfo(const CDemuxStream& right, bool withextradata)
{
  Assign(right, withextradata);
}

void CDVDStreamInfo::Clear()
{
  codec = AV_CODEC_ID_NONE;
  type = STREAM_NONE;
  uniqueId = 0;
  demuxerId = -1;
  source = STREAM_SOURCE_NONE;
  flags = 0;
  filename.clear();
  dvd = false;
  codecOptions = 0;
  fpsscale = 0;
  fpsrate = 0;
  interlaced = false;
  height = 0;
  width = 0;
  aspect = 0.0;
  vfr = false;
  stills = false;
  level = FF_LEVEL_UNKNOWN;
  profile = FF_PROFILE_UNKNOWN;
  ptsinvalid = false;
  forced_aspect = false;
  orientation = 0;
  bitsperpixel = 0;
  bitdepth = 0;
  hdrType = StreamHdrType::HDR_TYPE_NONE;
  colorSpace = AVCOL_SPC_UNSPECIFIED;
  colorRange = AVCOL_RANGE_UNSPECIFIED;
  colorPrimaries = AVCOL_PRI_UNSPECIFIED;
  colorTransferCharacteristic = AVCOL_TRC_UNSPECIFIED;
  masteringMetadata.reset();
  contentLightMetadata.reset();
  stereo_mode.clear();
  channels = 0;
  samplerate = 0;
  bitrate = 0;
  blockalign = 0;
  bitspersample = 0;
  channellayout = 0;
  extradata.reset();
  extradataSize = 0;
}

void CDVDStreamInfo::Assign(const CDVDStreamInfo& right, bool withextradata)
{
  if (this == &right) return;

  codec = right.codec;
  type = right.type;
  uniqueId = right.uniqueId;
  demuxerId = right.demuxerId;
  source = right.source;
  flags = right.flags;
  filename = right.filename;
  dvd = right.dvd;

  if (withextradata && right.extradata && right.extradataSize > 0)
  {
    extradataSize = right.extradataSize;
    extradata = std::shared_ptr<uint8_t[]>(new uint8_t[static_cast<size_t>(extradataSize)]());
    std::memcpy(extradata.get(), right.extradata.get(), static_cast<size_t>(extradataSize));
  }
  else
  {
    extradata.reset();
    extradataSize = 0;
  }

  fpsscale = right.fpsscale;
  fpsrate = right.fpsrate;
  interlaced = right.interlaced;
  height = right.height;
  width = right.width;
  aspect = right.aspect;
  stills = right.stills;
  level = right.level;
  profile = right.profile;
  ptsinvalid = right.ptsinvalid;
  forced_aspect = right.forced_aspect;
  orientation = right.orientation;
  bitsperpixel = right.bitsperpixel;
  bitdepth = right.bitdepth;
  vfr = right.vfr;
  codecOptions = right.codecOptions;
  hdrType = right.hdrType;
  colorSpace = right.colorSpace;
  colorRange = right.colorRange;
  colorPrimaries = right.colorPrimaries;
  colorTransferCharacteristic = right.colorTransferCharacteristic;
  masteringMetadata = right.masteringMetadata;
  contentLightMetadata = right.contentLightMetadata;
  stereo_mode = right.stereo_mode;

  channels = right.channels;
  samplerate = right.samplerate;
  blockalign = right.blockalign;
  bitrate = right.bitrate;
  bitspersample = right.bitspersample;
  channellayout = right.channellayout;
}

void CDVDStreamInfo::Assign(const CDemuxStream& right, bool withextradata)
{
  Clear();
  codec = right.codec;
  type = right.type;
  uniqueId = right.uniqueId;
  demuxerId = static_cast<int>(right.demuxerId);
  source = right.source;
  if (withextradata && right.extraData && right.extraDataSize > 0)
  {
    extradata = std::shared_ptr<uint8_t[]>(new uint8_t[static_cast<size_t>(right.extraDataSize)]);
    std::memcpy(extradata.get(), right.extraData.get(), static_cast<size_t>(right.extraDataSize));
    extradataSize = right.extraDataSize;
  }

  if (right.type == STREAM_VIDEO)
  {
    const auto& v = static_cast<const CDemuxStreamVideo&>(right);
    fpsscale = v.iFpsScale;
    fpsrate = v.iFpsRate;
    interlaced = v.interlaced;
    height = v.iHeight;
    width = v.iWidth;
    aspect = v.fAspect;
    vfr = v.bVFR;
    forced_aspect = v.bForcedAspect;
    orientation = v.iOrientation;
    bitsperpixel = v.iBitsPerPixel;
    bitdepth = v.bitDepth;
    hdrType = v.hdr_type;
    colorSpace = v.colorSpace;
    colorRange = v.colorRange;
    colorPrimaries = v.colorPrimaries;
    colorTransferCharacteristic = v.colorTransferCharacteristic;
    stereo_mode = v.stereo_mode;
  }
  else if (right.type == STREAM_AUDIO)
  {
    const auto& a = static_cast<const CDemuxStreamAudio&>(right);
    channels = a.iChannels;
    samplerate = a.iSampleRate;
    bitrate = a.iBitRate;
    blockalign = a.iBlockAlign;
    bitspersample = a.iBitsPerSample;
  }
}

bool CDVDStreamInfo::Equal(const CDVDStreamInfo& right, int compare)
{
  if (compare & COMPARE_ID)
  {
    if (uniqueId != right.uniqueId || demuxerId != right.demuxerId || type != right.type ||
        codec != right.codec)
      return false;
  }
  if (compare & COMPARE_EXTRADATA)
  {
    if (extradataSize != right.extradataSize)
      return false;
    if (extradataSize > 0 &&
        std::memcmp(extradata.get(), right.extradata.get(), static_cast<size_t>(extradataSize)) != 0)
      return false;
  }
  return true;
}

bool CDVDStreamInfo::Equal(const CDemuxStream& right, bool withextradata)
{
  CDVDStreamInfo tmp(right, withextradata);
  return Equal(tmp, withextradata ? CDVDStreamInfo::COMPARE_ALL : CDVDStreamInfo::COMPARE_ID);
}

namespace
{
int g_failures = 0;

void Check(bool cond, const char* what)
{
  std::printf("[%s] %s\n", cond ? "PASS" : "FAIL", what);
  if (!cond)
    g_failures++;
}

void CheckNear(double actual, double expected, double tolerance, const char* what)
{
  const bool ok = std::fabs(actual - expected) <= tolerance;
  std::printf("[%s] %s (actual %.1f, expected %.1f +-%.1f)\n", ok ? "PASS" : "FAIL", what, actual,
              expected, tolerance);
  if (!ok)
    g_failures++;
}

// ---------------------------------------------------------------- 桩：输入流 / 解封装

class CStubInputStream : public IInputStream
{
public:
  explicit CStubInputStream(std::string name) : m_name(std::move(name)), m_content("video/mp4") {}

  bool Open() override { return true; }
  void Close() override {}
  int Read(uint8_t* /*buf*/, int /*buf_size*/) override { return 0; }
  int64_t Seek(int64_t offset, int whence) override
  {
    if (whence == SEEK_POSSIBLE)
      return 1;
    return offset;
  }
  int64_t GetLength() override { return 100 * 1024 * 1024; }
  std::string& GetContent() override { return m_content; }
  std::string GetFileName() override { return m_name; }
  bool IsEOF() override { return m_eof; }
  void Abort() override { m_aborted = true; }
  int GetBlockSize() override { return 32 * 1024; }
  bool IsRealtime() override { return false; }

  void SetEof(bool eof) { m_eof = eof; }

private:
  std::string m_name;
  std::string m_content;
  std::atomic<bool> m_eof{false};
  std::atomic<bool> m_aborted{false};
};

// 生成 10 秒 25fps 的假视频包；包长度 8 KB（足够触发队列水位逻辑），pts/dts 步进 40 ms。
class CStubDemuxer : public IDemuxer
{
public:
  explicit CStubDemuxer(std::shared_ptr<IInputStream> input) : m_input(std::move(input))
  {
    m_videoStream.uniqueId = 1;
    m_videoStream.demuxerId = 0;
    m_videoStream.type = STREAM_VIDEO;
    m_videoStream.source = STREAM_SOURCE_DEMUX; // 真实 demux 也这么填；缺它 player 会拒绝开流
    m_videoStream.codec = AV_CODEC_ID_HEVC;
    m_videoStream.iFpsScale = 1000;
    m_videoStream.iFpsRate = 25000;
    m_videoStream.iWidth = 3840;
    m_videoStream.iHeight = 2160;
    m_videoStream.extraData = std::shared_ptr<uint8_t[]>(new uint8_t[16]);
    m_videoStream.extraDataSize = 16;
  }

  bool Open(const std::shared_ptr<IInputStream>& /*input*/, bool /*fileinfo*/) override { return true; }
  void Dispose() override {}
  bool Reset() override { return true; }
  void Flush() override {}
  void Abort() override { m_abort = true; }

  DemuxPacket* Read() override
  {
    if (m_abort)
      return nullptr;

    if (m_index >= kPackets)
    {
      // 播完：让输入流报 EOF，播放控制据此走 EOF 收尾
      if (auto* in = dynamic_cast<CStubInputStream*>(m_input.get()))
        in->SetEof(true);
      return nullptr;
    }

    DemuxPacket* pkt = CDVDDemuxUtils::AllocateDemuxPacket(8192);
    pkt->iStreamId = m_videoStream.uniqueId;
    pkt->demuxerId = m_videoStream.demuxerId;
    pkt->dts = DVD_MSEC_TO_TIME(m_index * 40.0);
    pkt->pts = pkt->dts;
    pkt->duration = DVD_MSEC_TO_TIME(40.0);
    std::memset(pkt->pData, static_cast<int>(m_index & 0xff), 8192);

    m_index++;
    m_lastReadMs = m_index * 40.0;

    // 按 25fps 的真实节奏供包。真实播放里这个节奏来自解码/渲染侧的背压（队列满 → 播放控制
    // sleep 10ms）；我们的桩不产生背压（250 个 8KB 包才 2MB，远不到 128MB 上限），
    // 不限速的话 10 秒片源会在 100ms 内读完，seek/暂停/EOF 全都没机会发生。
    const auto target = m_pacingBase + std::chrono::microseconds(static_cast<int64_t>(m_index * 40000.0));
    const auto now = std::chrono::steady_clock::now();
    if (target > now)
      std::this_thread::sleep_until(target);

    return pkt;
  }

  bool SeekTime(double time, bool /*backwards*/, double* startpts) override
  {
    const double ms = std::max(time, 0.0);
    m_index = static_cast<int64_t>(ms / 40.0);
    m_lastReadMs = ms;
    m_pacingBase = std::chrono::steady_clock::now() -
                   std::chrono::microseconds(static_cast<int64_t>(ms * 1000.0));
    if (startpts)
      *startpts = DVD_MSEC_TO_TIME(ms);
    if (auto* in = dynamic_cast<CStubInputStream*>(m_input.get()))
      in->SetEof(false);
    return true;
  }

  bool SeekByte(int64_t /*pos*/) override { return true; }
  int GetStreamLength() override { return 10000; } // ms
  CDemuxStream* GetStream(int iStreamId) const override
  {
    return iStreamId == m_videoStream.uniqueId ? const_cast<CDemuxStreamVideo*>(&m_videoStream)
                                               : nullptr;
  }
  std::vector<CDemuxStream*> GetStreams() const override
  {
    return {const_cast<CDemuxStreamVideo*>(&m_videoStream)};
  }
  int GetNrOfStreams() const override { return 1; }
  void SetSpeed(int /*iSpeed*/) override {}
  void FillBuffer(bool /*mode*/) override {}
  std::string GetFileName() override { return "stub://movie"; }

  static constexpr int64_t kPackets = 250; // 250 × 40ms = 10s

private:
  std::shared_ptr<IInputStream> m_input;
  CDemuxStreamVideo m_videoStream;
  std::atomic<int64_t> m_index{0};
  std::atomic<bool> m_abort{false};
  double m_lastReadMs{0.0};
  std::chrono::steady_clock::time_point m_pacingBase{std::chrono::steady_clock::now()};
};

// ---------------------------------------------------------------- 桩：解码器

class CStubVideoCodec : public IVideoCodec
{
public:
  bool Open(CDVDStreamInfo& /*hints*/, const CDVDCodecOptions& /*options*/) override { return true; }
  bool AddData(const DemuxPacket& packet) override
  {
    m_pendingPts = packet.pts;
    m_hasFrame = true;
    return true;
  }
  void Reset() override { m_hasFrame = false; }
  CDVDVideoCodec::VCReturn GetPicture(VideoPicture* picture) override
  {
    if (!m_hasFrame)
      return CDVDVideoCodec::VC_BUFFER;

    m_hasFrame = false;
    picture->pts = m_pendingPts;
    picture->dts = m_pendingPts;
    picture->iDuration = DVD_MSEC_TO_TIME(40.0);
    picture->iWidth = 3840;
    picture->iHeight = 2160;
    picture->iDisplayWidth = 3840;
    picture->iDisplayHeight = 2160;
    picture->pixelFormat = AV_PIX_FMT_D3D11;
    picture->iFlags = 0;
    m_decoded++;
    return CDVDVideoCodec::VC_PICTURE;
  }
  void SetSpeed(int /*iSpeed*/) override {}
  const char* GetName() override { return "stub-hevc"; }
  unsigned GetAllowedReferences() override { return 6; }
  void SetCodecControl(int /*flags*/) override {}
  int Decoded() const { return m_decoded; }

private:
  double m_pendingPts{DVD_NOPTS_VALUE};
  bool m_hasFrame{false};
  std::atomic<int> m_decoded{0};
};

// ---------------------------------------------------------------- 桩：渲染器

class CStubRenderManager : public IRenderManager
{
public:
  void PreInit() override {}
  void UnInit() override {}
  bool Configure(const VideoPicture& /*picture*/, float /*fps*/, unsigned int /*orientation*/,
                 int /*buffers*/) override
  {
    m_configureCalls++;
    if (m_failConfigure.load())
      return false;
    m_configured = true;
    return true;
  }
  void SetFailConfigure(bool fail) { m_failConfigure.store(fail); }
  int ConfigureCalls() const { return m_configureCalls.load(); }
  bool IsConfigured() const override { return m_configured; }
  void ShowVideo(bool /*enable*/) override {}
  void FrameMove() override { m_frameMoves++; }
  void Render(bool /*clear*/, uint32_t /*flags*/, uint32_t /*alpha*/, bool /*gui*/) override
  {
    m_renders++;
  }
  bool AddVideoPicture(const VideoPicture& picture, std::atomic<bool>& /*bStop*/,
                       EINTERLACEMETHOD /*deintMethod*/, bool /*wait*/) override
  {
    m_lastPts = picture.pts;
    m_pictures++;
    return true;
  }
  int WaitForBuffer(std::atomic<bool>& /*bStop*/, std::chrono::milliseconds /*timeout*/) override
  {
    return 0; // 永远有空缓冲
  }
  void AddOverlay(std::shared_ptr<CDVDOverlay> /*o*/, double /*pts*/) override {}
  void SetSubtitleStyle(double /*fontScale*/, int /*marginV*/) override {}
  void Flush(bool /*wait*/, bool /*saveBuffers*/) override {}
  void DiscardBuffer() override {}
  void SetVideoSettings(const CVideoSettings& /*settings*/) override {}
  void SetViewMode(int /*viewMode*/) override {}
  void GetVideoRect(CRect& source, CRect& dest, CRect& view) const override
  {
    source.SetRect(0, 0, 3840, 2160);
    dest.SetRect(0, 0, 2560, 1440);
    view.SetRect(0, 0, 2560, 1440);
  }
  float GetAspectRatio() const override { return 16.0f / 9.0f; }
  bool GetStats(int& lateframes, double& pts, int& queued, int& discard) override
  {
    lateframes = 0;
    pts = m_lastPts;
    queued = 0;
    discard = 0;
    return true;
  }
  int GetSkippedFrames() const override { return 0; }
  double GetDelay() const override { return 0.04; }
  bool Supports(ERENDERFEATURE /*feature*/) const override { return true; }
  bool Supports(ESCALINGMETHOD /*method*/) const override { return true; }
  void TriggerUpdateResolution(float /*fps*/, int /*width*/, int /*height*/,
                               std::string& /*stereomode*/) override
  {
    m_resolutionTriggers++;
  }

  int Pictures() const { return m_pictures; }
  int Renders() const { return m_renders; }
  int FrameMoves() const { return m_frameMoves; }
  int ResolutionTriggers() const { return m_resolutionTriggers; }

private:
  std::atomic<bool> m_configured{false};
  std::atomic<int> m_pictures{0};
  std::atomic<int> m_renders{0};
  std::atomic<int> m_frameMoves{0};
  std::atomic<int> m_resolutionTriggers{0};
  std::atomic<double> m_lastPts{DVD_NOPTS_VALUE};
  std::atomic<bool> m_failConfigure{false};
  std::atomic<int> m_configureCalls{0};
};

// ---------------------------------------------------------------- 回调

class CStubCallback : public IPlayerCallback
{
public:
  void OnPlayBackStarted() override { started++; }
  void OnPlayBackEnded() override { ended++; }
  void OnPlayBackStopped() override { stopped++; }
  void OnPlayBackError() override { errors++; }
  void OnPlayBackError(int code) override
  {
    errorCode = code;
    OnPlayBackError();
  }
  void OnPlayBackPaused() override { paused++; }
  void OnPlayBackResumed() override { resumed++; }
  void OnAVStarted() override { avStarted++; }
  void OnAVChange() override { avChanged++; }

  std::atomic<int> started{0};
  std::atomic<int> ended{0};
  std::atomic<int> stopped{0};
  std::atomic<int> errors{0};
  std::atomic<int> errorCode{-1};
  std::atomic<int> paused{0};
  std::atomic<int> resumed{0};
  std::atomic<int> avStarted{0};
  std::atomic<int> avChanged{0};
};

bool WaitFor(const std::function<bool()>& pred, std::chrono::milliseconds timeout)
{
  XbmcThreads::EndTime<> end(timeout);
  while (!end.IsTimePast())
  {
    if (pred())
      return true;
    std::this_thread::sleep_for(10ms);
  }
  return pred();
}

struct CPlayerHarness
{
  CStubCallback callback;
  CStubRenderManager* render = nullptr;
  CVideoPlayer* player = nullptr;
  int demuxFailFatal = 0; // 非 0 = 解封装工厂按该 HTTP 状态失败（模拟首片 410）
  int inputFailFatal = 0; // 非 0 = 输入流工厂按该 HTTP 状态失败（模拟首请求即 410）
  bool renderFailConfigure = false; // issue #111：模拟选不出渲染器/Configure 持续失败
  std::atomic<int> lastCodecOptions{-1}; // 最近一次创建视频解码器时的 hint.codecOptions

  void Open(const char* url, CPlayerOptions options = CPlayerOptions())
  {
    PlayerFactories factories;
    factories.createInputStream = [this](const std::string& u, int* fatalStatusOut) -> std::shared_ptr<IInputStream> {
      if (inputFailFatal != 0)
      {
        if (fatalStatusOut) *fatalStatusOut = inputFailFatal;
        return nullptr;
      }
      return std::make_shared<CStubInputStream>(u);
    };
    factories.createDemuxer = [this](const std::shared_ptr<IInputStream>& in,
                                     const std::function<void(IDemuxer*)>&,
                                     int* fatalStatusOut) -> std::shared_ptr<IDemuxer> {
      if (demuxFailFatal != 0)
      {
        if (fatalStatusOut) *fatalStatusOut = demuxFailFatal;
        return nullptr;
      }
      return std::make_shared<CStubDemuxer>(in);
    };
    factories.createVideoCodec = [this](CDVDStreamInfo& hint, CProcessInfo&) {
      lastCodecOptions.store(hint.codecOptions);
      return std::unique_ptr<IVideoCodec>(new CStubVideoCodec());
    };
    auto* renderManager = new CStubRenderManager();
    renderManager->SetFailConfigure(renderFailConfigure);
    render = renderManager;
    factories.createRenderManager = [renderManager](IClock&, IRenderMsg*) {
      return std::unique_ptr<IRenderManager>(renderManager);
    };
    // 音频模块（t9）还没接：不给 createAudioPlayer，播放器应走「没有音频流」分支

    player = new CVideoPlayer(callback, std::move(factories));
    player->OpenFile(url, options);
  }

  void Close()
  {
    if (player)
      player->CloseFile();
  }

  ~CPlayerHarness()
  {
    Close();
    delete player;
    render = nullptr; // renderManager 归 player 所有（unique_ptr）
  }
};
} // namespace

// ---------------------------------------------------------------- 自测专用的链接桩
//
// 这两个符号在 UWP 工程里由 ffmpeg 静态库与 buffer 模块提供；桌面自测不链 ffmpeg 静态库
// （它是 UWP 变体），所以给最小桩。运行时用不到：桩包从不带 side data，也不挂 videoBuffer。
// 同时链 StubSwresample.cpp 时（播放+音频合并自测）这两个桩在那边也有，
// 由那里的 FNT_AUDIO_SELFCHECK_MAIN 提供，这里跳过避免 LNK2005 重复定义。

#ifndef FNT_AUDIO_SELFCHECK_MAIN
extern "C" {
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
#endif

void CVideoBuffer::Release()
{
  // 自测里没有真实 surface 池；VideoPlayerVideo 只在 CloseStream 里调它
}

int main()
{
  // 无缓冲：自测中途崩（0xC00000FD）时，块缓冲会把崩溃前的证据全部丢掉。
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  KodiCompat::SetLevel(LOGDEBUG);
  std::printf("== player selfcheck ==\n");

  // ---------------------------------------------------------------- 场景 1：正常起播 → 暂停 → seek → 关
  {
    CPlayerHarness h;
    h.Open("http://192.168.1.10/media/range?id=stub&token=<redacted>");

    Check(h.callback.started.load() == 1, "OpenFile 触发 OnPlayBackStarted");
    Check(WaitFor([&] { return h.callback.avStarted.load() > 0; }, 5000ms),
          "起播三态走到 SYNC_INSYNC 并回调 OnAVStarted");
    Check(h.player->HasVideo(), "识别到视频流");
    Check(!h.player->HasAudio(), "没有音频模块时不虚报 HasAudio");
    Check(WaitFor([&] { return h.render->Pictures() > 5; }, 3000ms), "视频帧进入渲染队列");

    // 时间前进
    std::this_thread::sleep_for(600ms);
    const int64_t t0 = h.player->GetTime();
    std::this_thread::sleep_for(500ms);
    const int64_t t1 = h.player->GetTime();
    Check(t1 > t0, "播放时间在前进");

    // 每帧回调（App 侧）
    for (int i = 0; i < 10; i++)
    {
      h.player->FrameMove();
      h.player->Render(false, 255, false);
      std::this_thread::sleep_for(16ms);
    }
    Check(h.render->FrameMoves() >= 10 && h.render->Renders() >= 10, "FrameMove/Render 逐帧调用");

    // 暂停
    h.player->Pause();
    Check(WaitFor([&] { return h.player->IsPaused(); }, 2000ms), "Pause() 生效");
    const int64_t pausedA = h.player->GetTime();
    std::this_thread::sleep_for(400ms);
    const int64_t pausedB = h.player->GetTime();
    Check(std::llabs(pausedB - pausedA) < 100, "暂停期间时间基本不前进");

    // 恢复
    h.player->Pause();
    Check(WaitFor([&] { return !h.player->IsPaused(); }, 2000ms), "再按一次 Pause 恢复播放");

    // seek 到 6 秒
    h.player->SeekTime(6000);
    Check(WaitFor([&] { return std::llabs(h.player->GetTime() - 6000) < 1200; }, 5000ms),
          "SeekTime(6000) 后播放时间落在 6 s 附近");

    // 变速：2 倍速。断言「设置后真的变成 2.0」——之前只验不崩，漏掉了静默丢弃的路径。
    h.player->SetSpeed(2.0f);
    Check(WaitFor([&] { return std::fabs(h.player->GetSpeed() - 2.0f) < 0.01f; }, 2000ms),
          "T6：SetSpeed(2.0) 在已就绪的流上真的生效（GetSpeed()=2.0）");
    std::this_thread::sleep_for(400ms);
    h.player->SetSpeed(1.0f);
    Check(WaitFor([&] { return std::fabs(h.player->GetSpeed() - 1.0f) < 0.01f; }, 2000ms),
          "T6：SetSpeed(1.0) 回到 1.0");
    // 关闭：必须真 join 播放线程
    const auto closeStart = std::chrono::steady_clock::now();
    h.Close();
    const auto closeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - closeStart)
                             .count();
    Check(!h.player->IsPlaying(), "CloseFile 后播放线程已停止");
    Check(closeMs < 3000, "CloseFile 在 3 秒内返回（队列/线程都被打断）");
    Check(h.callback.stopped.load() == 1, "CloseFile 触发 OnPlayBackStopped");
  }

  // ---------------------------------------------------------------- 场景 1b：解码方式（issue #103）
  // OpenVideoStream 按 CPlayerOptions.forceSoftwareDecode 给 CDVDStreamInfo::codecOptions
  // 置/清 CODEC_FORCE_SOFTWARE，解码器工厂拿到的 hint 必须带着目标位。
  {
    CPlayerHarness h;
    CPlayerOptions options;
    options.forceSoftwareDecode = true;
    h.Open("http://192.168.1.10/media/range?id=stub-soft-decode", options);
    Check(WaitFor([&] { return h.lastCodecOptions.load() >= 0; }, 5000ms),
          "软解：进入创建视频解码器");
    Check((h.lastCodecOptions.load() & CODEC_FORCE_SOFTWARE) != 0,
          "软解：hint.codecOptions 带 CODEC_FORCE_SOFTWARE");
    h.Close();
  }
  {
    CPlayerHarness h;
    h.Open("http://192.168.1.10/media/range?id=stub-hard-decode");
    Check(WaitFor([&] { return h.lastCodecOptions.load() >= 0; }, 5000ms),
          "硬解：进入创建视频解码器");
    Check((h.lastCodecOptions.load() & CODEC_FORCE_SOFTWARE) == 0,
          "硬解：hint.codecOptions 不带 CODEC_FORCE_SOFTWARE（走默认自动选择）");
    h.Close();
  }

  // ---------------------------------------------------------------- 场景 1c：渲染器不可用（issue #111）
  // 选不出渲染器 / Configure 连续失败 → 视频线程累计 3 次后发 PLAYER_ABORT 带错误码，
  // CVideoPlayer::OnExit 必须走 OnPlayBackError(kPlaybackErrorRendererUnavailable)，
  // 不能静默黑屏、也不能误报 OnPlayBackEnded。
  {
    CPlayerHarness h;
    h.renderFailConfigure = true;
    h.Open("http://192.168.1.10/media/range?id=render-fail");
    Check(WaitFor([&] { return h.callback.errors.load() > 0; }, 8000ms),
          "issue #111：渲染器连续配置失败走错误回调（不再静默黑屏）");
    Check(h.callback.errorCode.load() == kPlaybackErrorRendererUnavailable,
          "issue #111：OnPlayBackError 错误码 = -2（渲染器不可用）");
    Check(h.callback.ended.load() == 0, "issue #111：渲染器不可用不触发 OnPlayBackEnded");
    Check(h.render && h.render->ConfigureCalls() >= 3,
          "issue #111：连续失败达到阈值（>=3 次）才终止并按错误退出");
    Check(!h.player->IsPlaying(), "issue #111：错误上报后播放线程已退出");
  }

  // ---------------------------------------------------------------- 场景 2：播到 EOF
  {
    CPlayerHarness h;
    h.Open("http://192.168.1.10/media/range?id=stub-eof");
    Check(WaitFor([&] { return h.callback.avStarted.load() > 0; }, 5000ms), "场景 2 起播成功");
    // 快速跳到片尾，让 demux 立刻 EOF
    h.player->SeekTime(9800);
    Check(WaitFor([&] { return h.callback.ended.load() > 0; }, 15000ms), "播到结尾回调 OnPlayBackEnded");
    Check(!h.player->IsPlaying(), "EOF 后播放线程已退出");
    Check(h.callback.errors.load() == 0, "EOF 路径不算错误");
  }

  // ---------------------------------------------------------------- 场景 3：开关两次，线程不泄漏
  {
    for (int round = 0; round < 2; round++)
    {
      CPlayerHarness h;
      h.Open("http://192.168.1.10/media/range?id=reopen");
      Check(WaitFor([&] { return h.callback.avStarted.load() > 0; }, 5000ms),
            round == 0 ? "第 1 次打开能起播" : "第 2 次打开能起播（上次的线程已回收）");
      h.Close();
      Check(!h.player->IsPlaying(), "每次关闭后线程都停止");
    }
  }

  // ---------------------------------------------------------------- 场景 4：重开时先发倍速（T6 / 121 日志）
  //
  // 现象：2.0x 关播再重开，UI 显示 2.0、实际 1.0。根因是 OpenFile 一返回就回调
  // OnPlayBackStarted（PlaybackState::Playing），此刻 CanSeek() 还是 false，
  // SetSpeed 被静默丢弃，而 UI 的 m_speedPending 已一次性消费。
  // 现在 SetSpeed 把请求记进 m_pendingSpeed，UpdatePlayState 打开 canseek 后补发。
  {
    CPlayerHarness h;
    h.Open("http://192.168.1.10/media/range?id=reopen2x");
    // 模拟 UI：Open 返回后立刻发 2.0x（此时流还没就绪）
    h.player->SetSpeed(2.0f);
    Check(WaitFor([&] { return h.callback.avStarted.load() > 0; }, 5000ms),
          "T6：重开场景起播成功");
    Check(WaitFor([&] { return std::fabs(h.player->GetSpeed() - 2.0f) < 0.01f; }, 5000ms),
          "T6：起播前提交的 2.0x 在流就绪后被补发（GetSpeed()=2.0）");
    h.player->SetSpeed(1.0f);
    h.Close();
  }

  // ---------------------------------------------------------------- 场景 6：首片即 410（解封装 Open 失败）
  //
  // 第三方验收 #107 提的边界：首片 410 发生在 createDemuxer 的 d->Open 里，解封装器随失败销毁，
  // 状态码必须经 createDemuxer 的第三参数带出，OnExit 才会上报 OnPlayBackError(410)（链接失效）。
  {
    CPlayerHarness h;
    h.demuxFailFatal = 410;
    h.Open("http://192.168.1.10/media/range?id=first-seg-410");
    Check(WaitFor([&] { return h.callback.errors.load() > 0; }, 3000ms),
          "issue #107：解封装打开失败（首片 410）走错误回调");
    Check(h.callback.errorCode.load() == 410,
          "issue #107：首片 410 经工厂失败路径带出，OnPlayBackError(410)");
    Check(h.callback.ended.load() == 0, "issue #107：首片 410 不触发 OnPlayBackEnded");
  }

  // ---------------------------------------------------------------- 场景 7：首请求即 410（输入流工厂 Open 失败）
  //
  // 主清单/直连地址的第一次请求就 410/403 时，输入流在工厂里 Open() 失败、随失败析构，
  // 状态码必须经 createInputStream 的第二参数带出，OnExit 才会上报 OnPlayBackError(410)。
  {
    CPlayerHarness h;
    h.inputFailFatal = 410;
    h.Open("http://192.168.1.10/media/range?id=first-request-410");
    Check(WaitFor([&] { return h.callback.errors.load() > 0; }, 3000ms),
          "issue #107：输入流工厂 Open 失败（首请求 410）走错误回调");
    Check(h.callback.errorCode.load() == 410,
          "issue #107：首请求 410 经输入流工厂失败路径带出，OnPlayBackError(410)");
    Check(h.callback.ended.load() == 0, "issue #107：首请求 410 不触发 OnPlayBackEnded");
  }

  // ---------------------------------------------------------------- 场景 5：桥的回调中继（P0-2）
  //
  // 代码评审发现：生产桥只把 OnPlayBackEnded 映射成 Stopped，IPlaybackObserver::OnEnded()
  // 全树没有调用点 —— 播完页与自动连播永远不会出现。而屏幕自测用假桥直接调 OnEnded()，
  // 绕过了这条接线，所以自测发现不了。
  //
  // 这里直接测 BridgeCallback（现为 PlayerEventRelay）本身：
  //   · Ended → 既发 Stopped（UI 需要状态落地）又发 OnEnded（播完页的唯一入口）；
  //   · Stopped → 只发 Stopped，不发 OnEnded（用户退出不能弹播完页）。
  {
    enum class St
    {
      Idle,
      Opening,
      Playing,
      Paused,
      Stopped,
      Error
    };
    std::vector<St> states;
    int endedCount = 0;
    FnTv::KodiBridge::PlayerEventRelay<St> relay(St::Playing, St::Paused, St::Stopped, St::Error,
                                                 [&](St s) { states.push_back(s); },
                                                 [&] { ++endedCount; });

    relay.OnPlayBackEnded();
    Check(states.size() == 1 && states.back() == St::Stopped, "P0-2：Ended 先发 Stopped");
    Check(endedCount == 1, "P0-2：Ended 触发 OnEnded（播完页的唯一入口）");

    states.clear();
    relay.OnPlayBackStopped();
    Check(states.size() == 1 && states.back() == St::Stopped, "P0-2：Stopped 发 Stopped");
    Check(endedCount == 1, "P0-2：Stopped 不触发 OnEnded（用户退出不弹播完页）");

    relay.OnPlayBackError();
    Check(states.size() == 2 && states.back() == St::Error && endedCount == 1,
          "P0-2：Error 走错误分支，不触发 OnEnded");

    relay.OnPlayBackPaused();
    relay.OnPlayBackResumed();
    Check(states.size() == 4 && states[2] == St::Paused && states[3] == St::Playing,
          "P0-2：Pause/Resume 映射到 Paused/Playing");

    // issue #107：带 HTTP 状态码的错误（410 链接失效）也要走错误分支、不触发 OnEnded，
    // 且状态码经 OnPlayBackError(int) 转发给 relay 的 onError 回调（桥据此 OnError(410)）。
    states.clear();
    int errorCodeSeen = 0;
    FnTv::KodiBridge::PlayerEventRelay<St> relayHttp(St::Playing, St::Paused, St::Stopped,
                                                     St::Error,
                                                     [&](St s) { states.push_back(s); },
                                                     [&] { ++endedCount; }, {}, {}, {}, {},
                                                     [&](int code) { errorCodeSeen = code; });
    relayHttp.OnPlayBackError(410);
    Check(states.size() == 1 && states.back() == St::Error && endedCount == 1 &&
              errorCodeSeen == 410,
          "issue #107：OnPlayBackError(410) 走错误分支、带状态码、不触发 OnEnded");
    relayHttp.OnPlayBackError();
    Check(errorCodeSeen == -1, "issue #107：无码错误按 -1 上报");
  }

  std::printf("== %s (failures=%d) ==\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
  return g_failures == 0 ? 0 : 1;
}

#endif // FNT_PLAYER_SELFCHECK_MAIN
