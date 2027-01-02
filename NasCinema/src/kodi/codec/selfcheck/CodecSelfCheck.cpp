// SPDX-License-Identifier: AGPL-3.0-or-later
// codec 层自测驱动（t5 交付物）。桌面控制台程序，不进 UWP 工程
// （入口在 obj/codec-selftest/CodecSelfCheckMain.cpp，理由见 demux/selfcheck 的说明）。
// 注（#144 评审）：本自测在仓库内没有构建入口（入口与对象清单只在本地 tmp/issue103），未接入
// 持续验证。若恢复维护：链接源清单需含 #142 起新增的 DVDAudioCodecPassthrough.cpp、AEStreamInfo.cpp、
// PackerMAT.cpp、BitstreamReader.cpp（DVDFactoryCodec 5 参调用的直通链）。
//
// 验证三件事（任务验收）：
//   1. 解码 tmp/probe-test.mp4 全程，输出帧数 = 容器报告帧数
//   2. 池占用在播放中稳定（不随帧数线性增长）
//   3. 硬解路径能协商出 D3D11VA（拿不到时退回软解，仍要满足 1、2）
//
// 用法：
//   codec-selftest <file> [--sw] [--verbose] [--xbox]

#include "kodi/codec/DVDAudioCodecFFmpeg.h"
#include "kodi/codec/DVDFactoryCodec.h"
#include "kodi/codec/DVDVideoCodecFFmpeg.h"
#include "kodi/codec/DXVA.h"
#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Demuxer.h"
#include "kodi/contracts/VideoPicture.h"
#include "kodi/demux/DVDDemuxFFmpeg.h"
#include "kodi/input/FileInputStream.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/SysInfo.h"
#include "kodi/player/ProcessInfo.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace
{
int g_failures = 0;

void Check(bool condition, const char* what, const std::string& detail = std::string())
{
  std::printf("%s %s%s%s\n", condition ? "[PASS]" : "[FAIL]", what,
              detail.empty() ? "" : " — ", detail.c_str());
  if (!condition)
    ++g_failures;
}

struct DecodeStats
{
  int videoPackets{0};
  int framesOutput{0};
  int framesDroppedByFlag{0};
  int hwFrames{0};
  int swFrames{0};
  int maxPoolUsed{0};
  int lastPoolUsed{0};
  double firstPts{DVD_NOPTS_VALUE};
  double lastPts{0};
  int width{0};
  int height{0};
  int colorBits{0};
  int hdrType{0};
  int displayWidth{0};
  int displayHeight{0};
  bool sawHwBuffer{false};
  int interlacedFrames{0};
};

// 池占用的采样间隔：用于判断「是否随帧数线性增长」
constexpr int kSampleInterval = 25;

// 与 DVDAudioCodecFFmpeg.cpp 里的同名函数一致（那个在匿名命名空间里，外部取不到）。
// 自测用它算「每帧字节数应当是多少」，以此校验 GetDataFormat 上报的格式是否自洽。
unsigned int DataFormatToBits(AEDataFormat format)
{
  switch (format)
  {
    case AE_FMT_U8:
      return 8;
    case AE_FMT_S16LE:
    case AE_FMT_S16BE:
    case AE_FMT_S16NE:
      return 16;
    case AE_FMT_S32LE:
    case AE_FMT_S32BE:
    case AE_FMT_S32NE:
    case AE_FMT_FLOAT:
      return 32;
    case AE_FMT_DOUBLE:
      return 64;
    default:
      return 0;
  }
}
} // namespace

namespace KodiCodecSelfCheck
{
int Run(const std::string& file, bool forceSoftware, bool verbose)
{
  // ---------------------------------------------------------------- 输入 + 解封装
  auto input = std::make_shared<KodiInput::CFileInputStream>(file);
  if (!input->Open())
  {
    std::printf("[FAIL] cannot open input: %s\n", file.c_str());
    return 1;
  }

  CDVDDemuxFFmpeg demuxer;
  if (!demuxer.Open(input, false))
  {
    std::printf("[FAIL] demuxer open failed\n");
    return 1;
  }

  std::printf("[INFO] container: duration=%d ms streams=%d\n", demuxer.GetStreamLength(),
              demuxer.GetNrOfStreams());

  CDemuxStream* videoStream = nullptr;
  for (CDemuxStream* stream : demuxer.GetStreams())
  {
    if (stream->type == STREAM_VIDEO)
    {
      videoStream = stream;
      break;
    }
  }
  // 纯音频素材（例如只含 EAC3 的 .mka）也要能测音频路径：视频段整段跳过
  if (!videoStream)
    std::printf("[INFO] no video stream, video assertions will be skipped\n");

  const auto* video =
      videoStream ? static_cast<CDemuxStreamVideo*>(videoStream) : nullptr;
  if (video)
  {
    std::printf("[INFO] video: %dx%d fps=%d/%d bitDepth=%d hdr=%d extradata=%d\n", video->iWidth,
                video->iHeight, video->iFpsRate, video->iFpsScale, video->bitDepth,
                static_cast<int>(video->hdr_type), videoStream->extraDataSize);
  }

  // ---------------------------------------------------------------- 解码器
  std::unique_ptr<CProcessInfo> processInfo(CProcessInfo::CreateInstance());
  if (!processInfo)
  {
    std::printf("[FAIL] CProcessInfo::CreateInstance returned null\n");
    return 1;
  }

  // 渲染器声明它能吃的像素格式；这里用 Kodi 的 DXVA 清单
  std::vector<AVPixelFormat> pixFormats = {AV_PIX_FMT_D3D11VA_VLD, AV_PIX_FMT_NV12,
                                           AV_PIX_FMT_P010,        AV_PIX_FMT_P016,
                                           AV_PIX_FMT_YUV420P,     AV_PIX_FMT_YUV420P10};
  processInfo->SetPixFormats(pixFormats);

  // 【不要在这里调 DXVA::CDecoder::Register()】t5 的第一版就是这么做的，
  // 结果自测能过、产品路径（App 不调）硬解永不激活 —— 自测把要验证的前提自己造好了。
  // 硬解注册改由 DVDFactoryCodec 首次访问注册表时自动完成，这里只断言注册表确实被填上了。
  const std::vector<std::string> hwAccels = CDVDFactoryCodec::GetHWAccels();
  std::printf("[INFO] registered hwaccels: %zu", hwAccels.size());
  for (const auto& name : hwAccels)
    std::printf(" '%s'", name.c_str());
  std::printf("\n");
  Check(!hwAccels.empty(), "hardware decoder registered without explicit Register() call",
        "count=" + std::to_string(hwAccels.size()));

  // ---------------------------------------------------------------- 视频（可跳过）
  // 纯音频素材没有视频流，整段跳过；g_failures 由音频段负责。
  // 循环保护计数在两段之外声明：音频段（无论视频段是否跳过）都要用。
  int guard = 0;
  const int kMaxIterations = 500000; // 防死循环兜底

  if (videoStream)
  {
  CDVDStreamInfo hints(*videoStream, true);
  if (forceSoftware)
  {
    hints.codecOptions |= CODEC_FORCE_SOFTWARE;
    std::printf("[INFO] forcing software decode\n");
  }

  auto codec = CDVDFactoryCodec::CreateVideoCodec(hints, *processInfo);
  if (!codec)
  {
    std::printf("[FAIL] codec open failed\n");
    return 1;
  }

  auto* ffCodec = dynamic_cast<CDVDVideoCodecFFmpeg*>(codec.get());
  if (!ffCodec)
  {
    std::printf("[FAIL] decoder is not CDVDVideoCodecFFmpeg (not the product path)\n");
    return 1;
  }

  const bool usingHardware = ffCodec->HasHardware();
  const auto decoderState = ffCodec->GetDecoderState();
  std::printf("[INFO] decoder: %s (hardware=%d decoderState=%s hwaccel=%p)\n", codec->GetName(),
              usingHardware ? 1 : 0, CDVDVideoCodecFFmpeg::DecoderStateName(decoderState),
              static_cast<const void*>(ffCodec->GetHWAccel()));
  Check(true, "decoder is CDVDVideoCodecFFmpeg (product path)");
  if (!usingHardware)
  {
    // 硬解是在 avcodec_open2 内部（get_format 回调）协商的；某些 ffmpeg 版本会推迟到
    // 第一次 avcodec_receive_frame。这里记录一次，解码循环结束后再断言。
    std::printf("[INFO] hardware not yet active at open time (state=%s), will re-check after "
                "first frames\n",
                CDVDVideoCodecFFmpeg::DecoderStateName(decoderState));
  }

  // 硬解状态机的断言放在解码循环之后：get_format 可能推迟到首次解码才触发
  // （见上面那条 INFO），此时读 HasHardware() 才是最终态。

  // ---------------------------------------------------------------- 解码主循环
  // 语义与 CVideoPlayerVideo::Process 一致：
  //   喂一个包 → 取帧；取到帧就继续取（解码器可能一次吐出多帧）；
  //   取不到（VC_BUFFER）就再喂包；输入耗尽后置 DRAIN 排空解码器内部缓冲。
  DecodeStats stats;
  VideoPicture picture;
  std::vector<int> poolSamples;

  const auto startTime = std::chrono::steady_clock::now();
  bool eof = false;
  bool draining = false;

  // 【喂包节奏】Kodi 里解码线程每轮 Process 只处理一个包，然后调一次
  // GetPicture（VideoPlayerVideo.cpp:535-608）。这里要与这个节奏逐项一致：
  // m_iLastKeyframe 在每次 AddData 里 +1，起播门槛是「距上一个关键帧的包数」
  // 与 6000000/diffPTS 的比较（DVDVideoCodecFFmpeg.cpp:862-878）——
  // 一次塞进几十个包会让这个计数虚高，起播判定与真实播放时不一致。
  // AddData 返回 false 是「解码器要先把已解码的帧取走」的背压信号（EAGAIN）。
  // 播放线程会把这包 SendMessageBack 重投；自测必须同样保留重试，不能丢包。
  DemuxPacket* pendingVideo = nullptr;
  while (!eof && ++guard < kMaxIterations)
  {
    if (!draining)
    {
      DemuxPacket* packet = pendingVideo ? pendingVideo : demuxer.Read();
      if (!packet)
      {
        codec->SetCodecControl(DVD_CODEC_CTRL_DRAIN);
        draining = true;
      }
      else if (packet->iSize == 0 && packet->iStreamId < 0)
      {
        if (pendingVideo == packet)
          pendingVideo = nullptr;
        CDVDDemuxUtils::FreeDemuxPacket(packet);
        codec->SetCodecControl(DVD_CODEC_CTRL_DRAIN);
        draining = true;
      }
      else if (packet->iStreamId == videoStream->uniqueId)
      {
        const bool accepted = codec->AddData(*packet);
        if (accepted)
        {
          stats.videoPackets++;
          if (verbose && stats.videoPackets <= 3)
            std::printf("[INFO] AddData #%d size=%d accepted=1\n", stats.videoPackets,
                        packet->iSize);
          CDVDDemuxUtils::FreeDemuxPacket(packet);
          pendingVideo = nullptr;
        }
        else
        {
          pendingVideo = packet;
        }
      }
      else
      {
        CDVDDemuxUtils::FreeDemuxPacket(packet);
      }
    }

    picture.Reset();
    const CDVDVideoCodec::VCReturn ret = codec->GetPicture(&picture);

    switch (ret)
    {
      case CDVDVideoCodec::VC_PICTURE:
      {
        stats.framesOutput++;
        if (picture.iFlags & DVP_FLAG_DROPPED)
          stats.framesDroppedByFlag++;
        if (picture.iFlags & DVP_FLAG_INTERLACED)
          stats.interlacedFrames++;

        if (picture.videoBuffer)
        {
          // 零拷贝接口是否可用（渲染器靠它拿纹理切片）
          if (dynamic_cast<IHardwareVideoBuffer*>(picture.videoBuffer))
            stats.sawHwBuffer = true;
          if (picture.videoBuffer->GetFormat() == AV_PIX_FMT_D3D11VA_VLD)
            stats.hwFrames++;
          else
            stats.swFrames++;

          // 【关键】用完必须归还，否则 surface 池耗尽（contracts/README 规则三之一）
          picture.videoBuffer->Release();
          picture.videoBuffer = nullptr;
        }

        // 【pts 的正确来源】VideoPicture::pts 在 GetPicture 之后可能仍是
        // DVD_NOPTS_VALUE —— Kodi 由 CVideoPlayerVideo::ProcessDecoderOutput 用
        // dts/推算补齐（VideoPlayerVideo.cpp:683-741）。解码器侧的真实时间戳
        // 从 GetCodecStats 取，这也是播放控制线程用的那一份。
        double decoderPts = DVD_NOPTS_VALUE;
        int ignoredDropped = 0;
        int ignoredSkipped = 0;
        if (codec->GetCodecStats(decoderPts, ignoredDropped, ignoredSkipped) &&
            decoderPts != DVD_NOPTS_VALUE)
        {
          if (stats.firstPts == DVD_NOPTS_VALUE)
            stats.firstPts = decoderPts;
          stats.lastPts = decoderPts;
        }

        stats.width = static_cast<int>(picture.iWidth);
        stats.height = static_cast<int>(picture.iHeight);
        stats.displayWidth = static_cast<int>(picture.iDisplayWidth);
        stats.displayHeight = static_cast<int>(picture.iDisplayHeight);
        stats.colorBits = static_cast<int>(picture.colorBits);
        stats.hdrType = static_cast<int>(picture.hdrType);

        if (stats.framesOutput % kSampleInterval == 0)
        {
          int used = 0;
          if (ffCodec)
          {
            if (auto* dxva = dynamic_cast<DXVA::CDecoder*>(ffCodec->GetHWAccel()))
              used = static_cast<int>(dxva->GetPoolUsedCount());
          }
          poolSamples.push_back(used);
          stats.lastPoolUsed = used;
          stats.maxPoolUsed = std::max(stats.maxPoolUsed, used);
        }

        if (verbose && stats.framesOutput % 100 == 0)
        {
          std::printf("[INFO] frame %d decoderPts=%.0f %ux%u display=%ux%u colorBits=%u\n",
                      stats.framesOutput, decoderPts, picture.iWidth, picture.iHeight,
                      picture.iDisplayWidth, picture.iDisplayHeight, picture.colorBits);
        }

        // 取到帧后继续下一轮（Kodi 也是一包一取，见主循环顶部说明）
        break;
      }
      case CDVDVideoCodec::VC_BUFFER:
        // 解码器要更多数据：下一轮继续喂
        break;
      case CDVDVideoCodec::VC_EOF:
        if (verbose)
        {
          std::printf("[INFO] VC_EOF at round %d (packets=%d frames=%d draining=%d)\n", guard,
                      stats.videoPackets, stats.framesOutput, draining ? 1 : 0);
        }
        eof = true;
        break;
      case CDVDVideoCodec::VC_REOPEN:
      {
        // 硬解协商失败 → 重开走软解（对应上游 GetPicture 的 VC_REOPEN 分支）。
        //
        // 【必须同时回退 demuxer】解码器重开后内部缓冲被清空，而重开点在 GOP 中间；
        // 不回退的话要等到下一个关键帧才能出帧（实测 10 秒片源只出最后 1.6 秒的帧）。
        // Kodi 的播放器在重开时会重新 SeekTime 到上一个关键帧（VideoPlayer.cpp 的
        // HandleMessages/OpenStream），这里等价处理：回到片头。
        std::printf("[INFO] decoder requested reopen (hw negotiation failed), falling back\n");
        codec->Reopen();
        if (!demuxer.SeekTime(0, true, nullptr))
          std::printf("[WARN] rewind after reopen failed\n");
        break;
      }
      case CDVDVideoCodec::VC_FLUSHED:
        codec->Reset();
        break;
      case CDVDVideoCodec::VC_ERROR:
      case CDVDVideoCodec::VC_FATAL:
        std::printf("[FAIL] decoder returned error/fatal\n");
        eof = true;
        break;
      default:
        break;
    }
  }
  if (pendingVideo)
    CDVDDemuxUtils::FreeDemuxPacket(pendingVideo);

  const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - startTime)
                             .count();

  // ---------------------------------------------------------------- 结果
  const int fpsDen = video->iFpsScale > 0 ? video->iFpsScale : 1;
  int expectedFrames =
      static_cast<int>(static_cast<int64_t>(demuxer.GetStreamLength()) * video->iFpsRate / fpsDen / 1000);
  // bwdif mode=1 是 send_field（每场一帧）：交织片源软解去隔行后帧数翻倍（25i → 50p）
  const std::string deintMethod = processInfo->GetVideoDeintMethod();
  if (deintMethod.rfind("bwdif=1", 0) == 0)
    expectedFrames *= 2;

  std::printf("\n[RESULT] videoPackets=%d framesOutput=%d droppedByFlag=%d interlaced=%d\n",
              stats.videoPackets, stats.framesOutput, stats.framesDroppedByFlag,
              stats.interlacedFrames);
  std::printf("[RESULT] hwFrames=%d swFrames=%d hwBufferInterface=%d\n", stats.hwFrames,
              stats.swFrames, stats.sawHwBuffer ? 1 : 0);
  std::printf("[RESULT] geometry: %dx%d display=%dx%d colorBits=%d hdrType=%d\n", stats.width,
              stats.height, stats.displayWidth, stats.displayHeight, stats.colorBits,
              stats.hdrType);
  std::printf("[RESULT] pts: first=%.0f last=%.0f span=%.3f s\n", stats.firstPts, stats.lastPts,
              stats.lastPts > 0 ? (stats.lastPts - stats.firstPts) / DVD_TIME_BASE : 0.0);
  std::printf("[RESULT] interlaced=%d deintMethod=%s\n", processInfo->GetVideoInterlaced() ? 1 : 0,
              deintMethod.c_str());
  std::printf("[RESULT] decodeMs=%lld\n", static_cast<long long>(elapsedMs));

  std::printf("[RESULT] pool samples (every %d frames):", kSampleInterval);
  for (int sample : poolSamples)
    std::printf(" %d", sample);
  std::printf("\n[RESULT] pool used: last=%d max=%d\n", stats.lastPoolUsed, stats.maxPoolUsed);

  // 判据 1：帧数 = 容器报告帧数（允许 ±1 的收尾误差：B 帧重排）
  Check(std::abs(stats.framesOutput - expectedFrames) <= 1, "frame count matches container",
        "expected=" + std::to_string(expectedFrames) +
            " actual=" + std::to_string(stats.framesOutput));

  // 判据 2：池占用不随帧数线性增长（线性增长时 max 会接近 framesOutput）
  const bool poolBounded = stats.maxPoolUsed > 0 ? stats.maxPoolUsed <= 32 : true;
  Check(poolBounded, "pool usage bounded (not growing with frame count)",
        "maxUsed=" + std::to_string(stats.maxPoolUsed) +
            " frames=" + std::to_string(stats.framesOutput));

  // 判据 3：硬解状态机与 D3D11VA 缓冲。
  // 【在解码之后取最终态】get_format 可能推迟到首次解码才触发，Open 时刻读不到。
  const bool hwActive = ffCodec->HasHardware();
  const auto finalState = ffCodec->GetDecoderState();
  std::printf("[RESULT] final decoderState=%s hardware=%d hwaccel=%p\n",
              CDVDVideoCodecFFmpeg::DecoderStateName(finalState), hwActive ? 1 : 0,
              static_cast<const void*>(ffCodec->GetHWAccel()));

  if (forceSoftware)
  {
    Check(!hwActive, "no hardware decoder when CODEC_FORCE_SOFTWARE");
    Check(finalState != CDVDVideoCodecFFmpeg::STATE_HW_SINGLE,
          "decoderState left STATE_HW_SINGLE when software forced",
          CDVDVideoCodecFFmpeg::DecoderStateName(finalState));
    Check(stats.hwFrames == 0, "no D3D11VA buffers in software mode",
          "hwFrames=" + std::to_string(stats.hwFrames));
  }
  else if (hwActive)
  {
    Check(finalState == CDVDVideoCodecFFmpeg::STATE_HW_SINGLE,
          "decoderState == STATE_HW_SINGLE in hardware mode",
          CDVDVideoCodecFFmpeg::DecoderStateName(finalState));
    Check(stats.hwFrames > 0, "hardware path produced D3D11VA buffers",
          "hwFrames=" + std::to_string(stats.hwFrames));
    Check(stats.sawHwBuffer, "buffers implement IHardwareVideoBuffer (zero-copy)");
  }
  else
  {
    // 没有可用硬解（驱动不支持该 profile 等）：软解结果仍必须正确
    std::printf("[INFO] software fallback: hw-specific assertions skipped (state=%s)\n",
                CDVDVideoCodecFFmpeg::DecoderStateName(finalState));
    Check(stats.swFrames > 0, "software fallback produced frames",
          "swFrames=" + std::to_string(stats.swFrames));
  }

  // 判据 4：几何（显示宽高比不能为 0，否则渲染侧 CalcDestRect 会除零）
  Check(stats.width > 0 && stats.height > 0 && stats.displayWidth > 0 && stats.displayHeight > 0,
        "picture geometry populated");

  // 判据 5：软解交织片源必须进 bwdif 滤镜（issue #110）
  if (forceSoftware && processInfo->GetVideoInterlaced())
  {
    Check(deintMethod.rfind("bwdif", 0) == 0,
          "software deinterlace filter active for interlaced source", "deintMethod=" + deintMethod);
  }
  } // end of video section (videoStream != nullptr)

  // ---------------------------------------------------------------- 音频解码
  // 这一段对应 DVDAudioCodecFFmpeg 保留解码 + GetData、删掉直通分支。
  // 验证「解码全程无错、PCM 字节数与声道/采样率自洽、输出是交织的」。
  CDemuxStream* audioStream = nullptr;
  for (CDemuxStream* stream : demuxer.GetStreams())
  {
    if (stream->type == STREAM_AUDIO)
    {
      audioStream = stream;
      break;
    }
  }

  if (!audioStream)
  {
    std::printf("[INFO] no audio stream, audio assertions skipped\n");
    return g_failures == 0 ? 0 : 1;
  }

  const auto* audio = static_cast<CDemuxStreamAudio*>(audioStream);
  std::printf("\n[INFO] audio: %dch %dHz bits=%d layout=%s\n", audio->iChannels,
              audio->iSampleRate, audio->iBitsPerSample, audio->strAudioCodecName.c_str());

  // 重新从片头读一遍，这次喂音频包
  if (!demuxer.SeekTime(0, true, nullptr))
    std::printf("[WARN] rewind for audio pass failed\n");

  CDVDStreamInfo audioHints(*audioStream, true);
  auto audioCodec = CDVDFactoryCodec::CreateAudioCodec(audioHints, *processInfo, false, true,
                                                       CAEStreamInfo::STREAM_TYPE_NULL);
  if (!audioCodec)
  {
    std::printf("[FAIL] audio codec open failed\n");
    return 1;
  }
  const auto* ffAudio = dynamic_cast<CDVDAudioCodecFFmpeg*>(audioCodec.get());
  if (!ffAudio)
  {
    std::printf("[FAIL] audio decoder is not CDVDAudioCodecFFmpeg (not the product path)\n");
    return 1;
  }
  std::printf("[INFO] audio decoder: %s (nativeSampleFmt=%d resampler=%d)\n",
              audioCodec->GetName(), static_cast<int>(ffAudio->GetNativeSampleFormat()),
              ffAudio->HasResampler() ? 1 : 0);

  int64_t audioBytes = 0;
  int audioFrames = 0;
  int audioPackets = 0;
  double audioFirstPts = DVD_NOPTS_VALUE;
  double audioLastPts = 0;
  bool sawInvalidFormat = false;
  bool sawPlanar = false;
  bool sawFrameSizeMismatch = false;

  bool audioDraining = false;
  guard = 0;
  while (++guard < kMaxIterations)
  {
    if (!audioDraining)
    {
      DemuxPacket* packet = demuxer.Read();
      if (!packet)
      {
        audioDraining = true;
      }
      else if (packet->iSize == 0 && packet->iStreamId < 0)
      {
        CDVDDemuxUtils::FreeDemuxPacket(packet);
        audioDraining = true;
      }
      else
      {
        if (packet->iStreamId == audioStream->uniqueId)
        {
          audioPackets++;
          audioCodec->AddData(*packet);
        }
        CDVDDemuxUtils::FreeDemuxPacket(packet);
      }
    }

    DVDAudioFrame frame = {};
    audioCodec->GetData(frame);

    if (frame.nb_frames == 0)
    {
      if (audioDraining)
        break;
      continue;
    }

    audioFrames++;
    audioBytes += static_cast<int64_t>(frame.nb_frames) * frame.framesize;

    if (frame.format.m_dataFormat == AE_FMT_INVALID)
      sawInvalidFormat = true;
    // 输出必须是交织的（planes=1）—— 契约的 AEDataFormat 没有 planar 变体
    if (frame.planes != 1)
      sawPlanar = true;

    // 【t20 判据】上报格式必须与 GetData 实际产出的字节布局自洽：
    //   framesize（每帧字节）= 声道数 × 位深/8
    // 且 nb_frames × framesize 必须等于 GetData 实际给的字节数（由调用方核对总量）。
    // 这条断言就是为了防「上报 planar 原生格式、实际给交织数据」这类错位。
    const unsigned int expectedFrameSize =
        (DataFormatToBits(frame.format.m_dataFormat) >> 3) * frame.format.m_channelLayout.Count();
    if (frame.framesize != expectedFrameSize)
    {
      sawFrameSizeMismatch = true;
      if (audioFrames == 1)
      {
        std::printf("[WARN] frame.framesize=%u but channels(%u) x bits/8(%u) = %u\n",
                    frame.framesize, frame.format.m_channelLayout.Count(),
                    DataFormatToBits(frame.format.m_dataFormat) >> 3, expectedFrameSize);
      }
    }

    if (audioFrames == 1)
    {
      std::printf("[INFO] first audio frame: dataFormat=%d bits=%d channels=%u framesize=%u "
                  "nb_frames=%u planes=%u nativeSampleFmt=%d\n",
                  static_cast<int>(frame.format.m_dataFormat), frame.bits_per_sample,
                  frame.format.m_channelLayout.Count(), frame.framesize, frame.nb_frames,
                  frame.planes, static_cast<int>(ffAudio->GetNativeSampleFormat()));
    }

    if (frame.pts != DVD_NOPTS_VALUE)
    {
      if (audioFirstPts == DVD_NOPTS_VALUE)
        audioFirstPts = frame.pts;
      audioLastPts = frame.pts;
    }

    if (audioDraining && frame.nb_frames == 0)
      break;
  }

  const auto* ffAudioCheck = static_cast<CDVDAudioCodecFFmpeg*>(audioCodec.get());
  std::printf("[RESULT] audioPackets=%d pcmFrames=%d pcmBytes=%lld\n", audioPackets, audioFrames,
              static_cast<long long>(audioBytes));
  std::printf("[RESULT] audio pts: first=%.0f last=%.0f span=%.3f s\n", audioFirstPts,
              audioLastPts,
              audioLastPts > 0 ? (audioLastPts - audioFirstPts) / DVD_TIME_BASE : 0.0);
  std::printf("[RESULT] audio codec totalBytes=%lld\n",
              static_cast<long long>(ffAudioCheck->GetTotalBytes()));

  Check(audioFrames > 0, "audio decoded at least one frame",
        "frames=" + std::to_string(audioFrames));
  Check(!sawInvalidFormat, "audio data format valid (not AE_FMT_INVALID)");
  Check(!sawPlanar, "audio output is interleaved (planes == 1)");
  Check(audioBytes > 0, "audio produced PCM bytes");
  // t20：上报格式必须与 GetData 实际产出的字节布局自洽（channels × bits/8 == framesize）
  Check(!sawFrameSizeMismatch, "reported dataFormat matches actual byte layout",
        "framesize == channels x bits/8 for every frame");

  return g_failures == 0 ? 0 : 1;
}
} // namespace KodiCodecSelfCheck
