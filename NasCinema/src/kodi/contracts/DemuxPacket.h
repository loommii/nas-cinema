// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。仅声明，无实现。
#pragma once

// 解封装边界：DemuxPacket / CDemuxStream / CDVDStreamInfo。
// 对应 Kodi：
//   • DemuxPacket      cores/VideoPlayer/Interface/DemuxPacket.h:22-46
//   • CDemuxStream     DVDDemuxers/DVDDemux.h:72-190
//   • CDVDStreamInfo   DVDStreamInfo.h:25-95
//
// 与 Kodi 的偏离（唯一一处）：
//   Kodi 的 DemuxPacket 继承 addon ABI 的 DEMUX_PACKET（给 inputstream 插件用）。
//   我们不移植插件体系，这里直接展开字段，字段名与语义保持一致。

#include "PlaybackTypes.h"

#include <cstdint>
#include <memory>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixfmt.h>
}

// 特殊 stream id（对应 DemuxPacket.h:14-15 / addon demux_packet.h）
#define DEMUX_SPECIALID_STREAMINFO (-1)
#define DEMUX_SPECIALID_STREAMCHANGE (-2)
#define DMX_SPECIALID_STREAMINFO DEMUX_SPECIALID_STREAMINFO
#define DMX_SPECIALID_STREAMCHANGE DEMUX_SPECIALID_STREAMCHANGE

// 对应 DemuxPacket.h:22-46。
// 内存约定：pData 由 CDVDDemuxUtils::AllocateDemuxPacket 分配，尾部带
// AV_INPUT_BUFFER_PADDING_SIZE 并清零；ffmpeg 的 SIMD 解码器会读越界。
struct DemuxPacket
{
  DemuxPacket()
  {
    pData = nullptr;
    iSize = 0;
    iStreamId = -1;
    demuxerId = -1;
    iGroupId = -1;
    pSideData = nullptr;
    iSideDataElems = 0;
    pts = DVD_NOPTS_VALUE;
    dts = DVD_NOPTS_VALUE;
    duration = 0;
    dispTime = 0;
    recoveryPoint = false;
    cryptoInfo = nullptr;
  }

  uint8_t* pData;
  int iSize;
  int iStreamId;
  int64_t demuxerId;
  int iGroupId;
  void* pSideData;
  int iSideDataElems;
  double pts;      // DVD_TIME_BASE 单位
  double dts;
  double duration; // DVD_TIME_BASE 单位
  double dispTime;
  bool recoveryPoint;
  void* cryptoInfo;

  // DemuxPacket.h:44-45
  double m_ptsOffsetCorrection{0};
};

// 对应 DVDDemux.h 的 StreamType（只列播放层用到的）
enum StreamType
{
  STREAM_NONE = 0,
  STREAM_AUDIO,
  STREAM_VIDEO,
  STREAM_SUBTITLE,
  STREAM_TELETEXT,
  STREAM_RADIO_RDS,
  STREAM_AUDIO_ID3,
};

enum StreamSource
{
  STREAM_SOURCE_NONE = 0,
  STREAM_SOURCE_DEMUX,
  STREAM_SOURCE_VIDEOMUX,
  STREAM_SOURCE_NAV,
};

// 对应 Interface/StreamInfo.h:18-31。数值必须与 Kodi 相同（demux 会把它从
// AV_DISPOSITION_* 映射过来，player 侧按位判断默认/强制/听障等）。
enum StreamFlags
{
  FLAG_NONE = 0x0000,
  FLAG_DEFAULT = 0x0001,
  FLAG_DUB = 0x0002,
  FLAG_ORIGINAL = 0x0004,
  FLAG_COMMENT = 0x0008,
  FLAG_LYRICS = 0x0010,
  FLAG_KARAOKE = 0x0020,
  FLAG_FORCED = 0x0040,
  FLAG_HEARING_IMPAIRED = 0x0080,
  FLAG_VISUAL_IMPAIRED = 0x0100,
  FLAG_STILL_IMAGES = 0x100000,
  FLAG_WEBVTT_DATA_PACKETS = 0x200000, // WebVTT packages are derived from a data format
};

// 对应 DVDDemux.h:72-122
class CDemuxStream
{
public:
  CDemuxStream() = default;
  virtual ~CDemuxStream() = default;
  CDemuxStream(CDemuxStream&&) = default;

  virtual std::string GetStreamName() { return name; }

  int uniqueId{0};
  int dvdNavId{0};
  int64_t demuxerId{-1};
  AVCodecID codec{AV_CODEC_ID_NONE};
  unsigned int codec_fourcc{0};
  int profile{AV_PROFILE_UNKNOWN};
  int level{AV_LEVEL_UNKNOWN};
  StreamType type{STREAM_NONE};
  int source{STREAM_SOURCE_NONE};
  StreamFlags flags{StreamFlags::FLAG_NONE}; // DVDDemux.h:111（DVDStreamInfo 赋值要用）

  int iDuration{0};
  void* pPrivate{nullptr};
  // Kodi 用 FFmpegExtraData（带拷贝语义的 AVBufferRef 包一层）；这里直接用 ffmpeg 的原生类型，
  // 由 demux 模块保证「随流生命周期有效、拷贝时深拷」。
  std::shared_ptr<uint8_t[]> extraData;
  int extraDataSize{0};

  std::string language;
  std::string name;
  std::string codecName;
  bool disabled{false};
  int changes{0};
};

// 对应 DVDDemux.h:124-155
class CDemuxStreamVideo : public CDemuxStream
{
public:
  CDemuxStreamVideo() { type = STREAM_VIDEO; }

  int iFpsScale{0}; // 1000/29970 → 29.97fps
  int iFpsRate{0};
  bool interlaced{false};
  int iHeight{0};
  int iWidth{0};
  double fAspect{0.0};
  bool bVFR{false};
  bool bPTSInvalid{false};
  bool bForcedAspect{false};
  int iOrientation{0};
  int iBitsPerPixel{0};
  int iBitRate{0};
  int bitDepth{0};

  AVColorSpace colorSpace{AVCOL_SPC_UNSPECIFIED};
  AVColorRange colorRange{AVCOL_RANGE_UNSPECIFIED};
  AVColorPrimaries colorPrimaries{AVCOL_PRI_UNSPECIFIED};
  AVColorTransferCharacteristic colorTransferCharacteristic{AVCOL_TRC_UNSPECIFIED};

  std::shared_ptr<AVMasteringDisplayMetadata> masteringMetaData;
  std::shared_ptr<AVContentLightMetadata> contentLightMetaData;

  std::string stereo_mode;
  StreamHdrType hdr_type{StreamHdrType::HDR_TYPE_NONE};
  // Dolby Vision 配置（22.0 DVDDemux.h:181；21.1 就有，初版契约漏了，2027-01-02 S3 补回）
  AVDOVIDecoderConfigurationRecord dovi{};
};

// 对应 DVDDemux.h:157-190
class CDemuxStreamAudio : public CDemuxStream
{
public:
  CDemuxStreamAudio() { type = STREAM_AUDIO; }

  int iChannels{0};
  int iSampleRate{0};
  int iBlockAlign{0};
  int iBitRate{0};
  int iBitsPerSample{0};
  std::string strAudioCodecName;
};

// 对应 DVDStreamInfo.h:25-95（demuxer → decoder 的 hint；字段名与 Kodi 一致）
class CDVDStreamInfo
{
public:
  CDVDStreamInfo() = default;
  ~CDVDStreamInfo() = default;
  CDVDStreamInfo(const CDVDStreamInfo& right, bool withextradata = true);
  explicit CDVDStreamInfo(const CDemuxStream& right, bool withextradata = true);

  void Clear();
  bool Equal(const CDVDStreamInfo& right, int compare);
  bool Equal(const CDemuxStream& right, bool withextradata);
  void Assign(const CDVDStreamInfo& right, bool withextradata);
  void Assign(const CDemuxStream& right, bool withextradata);

  // 对应 DVDStreamInfo.h:102-113：纯转发到 Equal/Assign（非 const —— Kodi 的 Equal 也不是 const）
  bool operator==(const CDVDStreamInfo& right) { return Equal(right, COMPARE_ALL); }
  bool operator!=(const CDVDStreamInfo& right) { return !Equal(right, COMPARE_ALL); }

  CDVDStreamInfo& operator=(const CDVDStreamInfo& right)
  {
    if (this != &right)
      Assign(right, true);
    return *this;
  }

  enum
  {
    COMPARE_EXTRADATA = 1,
    COMPARE_ID = 2,
    COMPARE_ALL = 3,
  };

  AVCodecID codec{AV_CODEC_ID_NONE};
  StreamType type{STREAM_NONE};
  int uniqueId{0};
  int demuxerId{-1};
  int source{STREAM_SOURCE_NONE};
  int flags{0};
  std::string filename;
  bool dvd{false};
  int codecOptions{0};
  // extra identifier hints for decoding（DVDStreamInfo.h:107；21.1/22.0 都有，初版契约漏了，
  // 2027-01-02 #138 S5a 补回 —— DVDAudio/OverlayCodecFFmpeg 的 Open 会读它）
  unsigned int codec_tag{0};

  // VIDEO
  int fpsscale{0};
  int fpsrate{0};
  bool interlaced{false};
  int height{0};
  int width{0};
  double aspect{0.0};
  bool vfr{false};
  bool stills{false};
  int level{AV_LEVEL_UNKNOWN};
  int profile{AV_PROFILE_UNKNOWN};
  bool ptsinvalid{false};
  bool forced_aspect{false};
  int orientation{0};
  int bitsperpixel{0};
  int bitdepth{0};
  StreamHdrType hdrType{StreamHdrType::HDR_TYPE_NONE};
  AVColorSpace colorSpace{AVCOL_SPC_UNSPECIFIED};
  AVColorRange colorRange{AVCOL_RANGE_UNSPECIFIED};
  AVColorPrimaries colorPrimaries{AVCOL_PRI_UNSPECIFIED};
  AVColorTransferCharacteristic colorTransferCharacteristic{AVCOL_TRC_UNSPECIFIED};
  std::shared_ptr<AVMasteringDisplayMetadata> masteringMetadata;
  std::shared_ptr<AVContentLightMetadata> contentLightMetadata;
  std::string stereo_mode;

  // Dolby Vision 配置记录（DVDStreamInfo.h:82；21.1/22.0 都有，初版契约漏了）
  AVDOVIDecoderConfigurationRecord dovi{};

  // Dolby Vision profile 8 compatibility IDs 1 and 4 identify HDR10 and HLG
  // base layers respectively.（DVDStreamInfo.h:87-95）
  bool HasHDR10DolbyVisionBaseLayer() const
  {
    return dovi.dv_profile == 8 && dovi.dv_bl_signal_compatibility_id == 1;
  }
  bool HasHLGDolbyVisionBaseLayer() const
  {
    return dovi.dv_profile == 8 && dovi.dv_bl_signal_compatibility_id == 4;
  }

  // AUDIO
  int channels{0};
  int samplerate{0};
  int bitrate{0};
  int blockalign{0};
  int bitspersample{0};
  uint64_t channellayout{0};

  // CODEC EXTRADATA（Kodi 是 FFmpegExtraData；语义见 CDemuxStream::extraData 的注释）
  std::shared_ptr<uint8_t[]> extradata;
  int extradataSize{0};
};
