// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。22.0rc2 上游与本文件无 diff（#138 S3b 已用 FFmpeg 9.0.2 头编译验证）。
// 源：xbmc/cores/VideoPlayer/DVDCodecs/Audio/DVDAudioCodecFFmpeg.{h,cpp}，归类 b。
//
// 补丁（相对上游）：
//   1. 删 passthrough 编码器分支（`m_pPassThroughDecoder` / `SetupPassthrough`）：不出直通。
//   2. 删 `CDVDAudioCodec` 基类（上游的 `CDVDAudioCodec(processInfo)` 只存 processInfo），
//      直接实现契约的 `IAudioCodec`；processInfo 作为成员保留（写解码器名/格式用）。
//   3. 输出改成交织 PCM：契约的 `AEDataFormat` 没有 planar 变体（只有
//      AE_FMT_S16NE/S32NE/FLOAT/DOUBLE），而 ffmpeg 的 AAC/AC3/DTS 都解成 planar（FLTP）。
//      所以加一条 swresample 路径把 planar 转成交织 —— 这也正是 audio 侧约定的
//      「data[0] 起、planes=1 的整块 PCM」。代价是多一次内存拷贝（每帧几十 KB，
//      与视频的 4K 帧拷贝不是一个量级）。
//   4. `CAEUtil::DataFormatToBits` → 本文件内的 DataFormatToBits（AudioEngine 工具类
//      未移植，只有这一处用）。
//   5. 删 `m_audioApplyDrc` 的设置项读取（platform 的 CAdvancedSettings 没有该项，
//      默认等价于 ffmpeg 的 drc_scale=0）。
//   6. 删 `AV_CODEC_FLAG_TRUNCATED`（libavcodec 60 起已移除该分支）。
#pragma once

#include "kodi/codec/DVDCodecs.h"
#include "kodi/contracts/Audio.h"
#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/VideoCodec.h"

#include <cstdint>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/downmix_info.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

class CProcessInfo;

class CDVDAudioCodecFFmpeg : public IAudioCodec
{
public:
  explicit CDVDAudioCodecFFmpeg(CProcessInfo& processInfo);
  ~CDVDAudioCodecFFmpeg() override;

  // IAudioCodec
  bool Open(CDVDStreamInfo& hints, const CDVDCodecOptions& options) override;
  void Dispose() override;
  bool AddData(const DemuxPacket& packet) override;
  void GetData(DVDAudioFrame& frame) override;
  void Reset() override;
  AEAudioFormat GetFormat() override { return m_format; }
  int GetBitRate() override;
  int GetChannels() override;
  int GetSampleRate() override;
  int GetBitsPerSample() override;
  const char* GetName() override { return m_codecName.c_str(); }

  // 诊断：至今解出的 PCM 字节数（自测用）
  int64_t GetTotalBytes() const { return m_totalBytes; }
  // 诊断：重采样器是否被创建（planar → interleaved）
  bool HasResampler() const { return m_swr != nullptr; }
  // 诊断：解码器的原生采样格式（未做任何改写；重采样只发生在 swr 一侧）
  AVSampleFormat GetNativeSampleFormat() const { return m_iSampleFormat; }

protected:
  int GetData(uint8_t** dst);
  AEDataFormat GetDataFormat();
  CAEChannelInfo GetChannelMap();
  void BuildChannelMap();
  // 按当前解码器原生格式配置 swr；返回 false = 配置失败
  bool EnsureResampler();

  AEAudioFormat m_format;
  AVCodecContext* m_pCodecContext{nullptr};
  // 【不要改写它】m_pCodecContext->sample_fmt 是 ffmpeg 解码器的输出格式，
  // 改写会让下一帧按错误布局写缓冲（见 DVDAudioCodecFFmpeg.cpp 的说明）。
  // 解码器的原生格式记在这里，重采样后的格式记在 m_outputSampleFormat。
  AVSampleFormat m_iSampleFormat{AV_SAMPLE_FMT_NONE};
  // GetData 实际产出的采样格式：planar 输入经 swr 转成交织后是 FLT/S16/S32/DBL，
  // 交织输入则与 m_iSampleFormat 相同。GetDataFormat() 以它为准（t20）。
  AVSampleFormat m_outputSampleFormat{AV_SAMPLE_FMT_NONE};
  CAEChannelInfo m_channelLayout;
  AVFrame* m_pFrame{nullptr};
  AVDownmixInfo m_downmixInfo{};
  bool m_hasDownmix{false};
  bool m_eof{false};
  int m_channels{0};
  uint64_t m_layout{0};
  std::string m_codecName;
  uint64_t m_hint_layout{0};

  // planar → interleaved 的重采样器（补丁 3）
  SwrContext* m_swr{nullptr};
  // 重采样输出的交织缓冲（每帧重新分配足够大）
  uint8_t* m_interleaved{nullptr};
  int m_interleavedSize{0};

  int64_t m_totalBytes{0};

  CProcessInfo& m_processInfo;
};
