// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDStreamInfo.cpp，归类 a（原样复制）。
//
// 补丁（相对上游）：
//   1. 头文件换成契约 contracts/DemuxPacket.h（CDVDStreamInfo 的唯一定义）。
//   2. `FFmpegExtraData extradata` → `std::shared_ptr<uint8_t[]> extradata` +
//      `int extradataSize`（契约已定的偏离，见 contracts/README.md 规则二）。
//   3. 删 `cryptoSession` / `externalInterfaces`（不移植插件与 DRM 体系）。
//   4. `AVDOVIDecoderConfigurationRecord dovi` 于 2027-01-02（#138 S3）随契约补回
//      （S3 的 Dolby Vision RPU 导出需要 hints.dovi）。
//   5. `codec_tag` 字段：初版契约未收录被删；2027-01-02（#138 S5a，OverlayCodecFFmpeg 等要读
//      hints.codec_tag）随契约补回，Clear/Equal/Assign（从 CDemuxStream::codec_fourcc 来）同步恢复。
//
// 语义保持：Equal(COMPARE_EXTRADATA) 比较字节内容而不是指针。

#include "kodi/contracts/DemuxPacket.h"

#include <algorithm>
#include <cstring>

extern "C" {
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/rational.h>
}

namespace
{
bool ExtraDataEqual(const std::shared_ptr<uint8_t[]>& left, int leftSize,
                    const std::shared_ptr<uint8_t[]>& right, int rightSize)
{
  if (leftSize != rightSize)
    return false;
  if (leftSize == 0)
    return true;
  if (!left || !right)
    return false;
  return std::memcmp(left.get(), right.get(), static_cast<size_t>(leftSize)) == 0;
}

bool MasteringEqual(const std::shared_ptr<AVMasteringDisplayMetadata>& left,
                    const std::shared_ptr<AVMasteringDisplayMetadata>& right)
{
  if (!left && !right)
    return true;
  if (!left || !right)
    return false;

  if (left->has_luminance != right->has_luminance || left->has_primaries != right->has_primaries)
    return false;

  if (left->has_primaries)
  {
    for (unsigned int i = 0; i < 3; ++i)
      for (unsigned int j = 0; j < 2; ++j)
        if (av_cmp_q(left->display_primaries[i][j], right->display_primaries[i][j]))
          return false;
    for (unsigned int i = 0; i < 2; ++i)
      if (av_cmp_q(left->white_point[i], right->white_point[i]))
        return false;
  }

  if (left->has_luminance)
  {
    if (av_cmp_q(left->min_luminance, right->min_luminance) ||
        av_cmp_q(left->max_luminance, right->max_luminance))
      return false;
  }

  return true;
}

bool ContentLightEqual(const std::shared_ptr<AVContentLightMetadata>& left,
                       const std::shared_ptr<AVContentLightMetadata>& right)
{
  if (!left && !right)
    return true;
  if (!left || !right)
    return false;
  return left->MaxCLL == right->MaxCLL && left->MaxFALL == right->MaxFALL;
}
} // namespace

CDVDStreamInfo::CDVDStreamInfo(const CDVDStreamInfo& right, bool withextradata)
{
  Clear();
  Assign(right, withextradata);
}

CDVDStreamInfo::CDVDStreamInfo(const CDemuxStream& right, bool withextradata)
{
  Clear();
  Assign(right, withextradata);
}

void CDVDStreamInfo::Clear()
{
  codec = AV_CODEC_ID_NONE;
  type = STREAM_NONE;
  uniqueId = -1;
  demuxerId = -1;
  source = STREAM_SOURCE_NONE;
  codecOptions = 0;
  codec_tag = 0;
  flags = 0;
  filename.clear();
  dvd = false;

  extradata.reset();
  extradataSize = 0;

  fpsscale = 0;
  fpsrate = 0;
  interlaced = false;
  height = 0;
  width = 0;
  aspect = 0.0;
  vfr = false;
  stills = false;
  level = 0;
  profile = 0;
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
  masteringMetadata = nullptr;
  contentLightMetadata = nullptr;
  stereo_mode.clear();
  dovi = {};

  channels = 0;
  samplerate = 0;
  blockalign = 0;
  bitrate = 0;
  bitspersample = 0;
  channellayout = 0;
}

bool CDVDStreamInfo::Equal(const CDVDStreamInfo& right, int compare)
{
  if (codec != right.codec || type != right.type ||
      ((compare & COMPARE_ID) && uniqueId != right.uniqueId) ||
      ((compare & COMPARE_ID) && demuxerId != right.demuxerId) || codec_tag != right.codec_tag ||
      flags != right.flags)
    return false;

  if ((compare & COMPARE_EXTRADATA) &&
      !ExtraDataEqual(extradata, extradataSize, right.extradata, right.extradataSize))
    return false;

  // VIDEO
  if (fpsscale != right.fpsscale || fpsrate != right.fpsrate || interlaced != right.interlaced ||
      height != right.height || width != right.width || stills != right.stills ||
      level != right.level || profile != right.profile || ptsinvalid != right.ptsinvalid ||
      forced_aspect != right.forced_aspect || bitsperpixel != right.bitsperpixel ||
      bitdepth != right.bitdepth || vfr != right.vfr || hdrType != right.hdrType ||
      colorSpace != right.colorSpace || colorRange != right.colorRange ||
      colorPrimaries != right.colorPrimaries ||
      colorTransferCharacteristic != right.colorTransferCharacteristic ||
      stereo_mode != right.stereo_mode)
    return false;

  if (!MasteringEqual(masteringMetadata, right.masteringMetadata))
    return false;
  if (!ContentLightEqual(contentLightMetadata, right.contentLightMetadata))
    return false;

  if (std::memcmp(&dovi, &right.dovi, sizeof(AVDOVIDecoderConfigurationRecord)) != 0)
    return false;

  // AUDIO
  if (channels != right.channels || samplerate != right.samplerate ||
      blockalign != right.blockalign || bitrate != right.bitrate ||
      bitspersample != right.bitspersample || channellayout != right.channellayout)
    return false;

  return true;
}

bool CDVDStreamInfo::Equal(const CDemuxStream& right, bool withextradata)
{
  CDVDStreamInfo info;
  info.Assign(right, withextradata);
  return Equal(info, withextradata ? COMPARE_ALL : COMPARE_ALL & ~COMPARE_EXTRADATA);
}

void CDVDStreamInfo::Assign(const CDVDStreamInfo& right, bool withextradata)
{
  codec = right.codec;
  type = right.type;
  uniqueId = right.uniqueId;
  demuxerId = right.demuxerId;
  source = right.source;
  codec_tag = right.codec_tag;
  flags = right.flags;
  filename = right.filename;
  dvd = right.dvd;

  if (withextradata && right.extradata && right.extradataSize > 0)
  {
    extradataSize = right.extradataSize;
    // MSVC 14.44 的 make_shared 不支持数组形式（C2440），显式 new
    extradata = std::shared_ptr<uint8_t[]>(new uint8_t[static_cast<size_t>(extradataSize)]());
    std::memcpy(extradata.get(), right.extradata.get(), static_cast<size_t>(extradataSize));
  }
  else
  {
    extradata.reset();
    extradataSize = 0;
  }

  // VIDEO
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
  dovi = right.dovi;

  // AUDIO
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
  // 契约的 CDemuxStream::demuxerId 是 int64_t，CDVDStreamInfo::demuxerId 是 int
  // （上游两者都是 int64_t；契约按「只有一个 demuxer」收窄了）
  demuxerId = static_cast<int>(right.demuxerId);
  source = right.source;
  codec_tag = right.codec_fourcc;
  profile = right.profile;
  level = right.level;
  flags = static_cast<int>(right.flags);

  if (withextradata && right.extraData && right.extraDataSize > 0)
  {
    extradataSize = right.extraDataSize;
    extradata = std::shared_ptr<uint8_t[]>(new uint8_t[static_cast<size_t>(extradataSize)]());
    std::memcpy(extradata.get(), right.extraData.get(), static_cast<size_t>(extradataSize));
  }

  if (right.type == STREAM_AUDIO)
  {
    const auto* stream = static_cast<const CDemuxStreamAudio*>(&right);
    channels = stream->iChannels;
    samplerate = stream->iSampleRate;
    blockalign = stream->iBlockAlign;
    bitrate = stream->iBitRate;
    bitspersample = stream->iBitsPerSample;
  }
  else if (right.type == STREAM_VIDEO)
  {
    const auto* stream = static_cast<const CDemuxStreamVideo*>(&right);
    fpsscale = stream->iFpsScale;
    fpsrate = stream->iFpsRate;
    interlaced = stream->interlaced;
    height = stream->iHeight;
    width = stream->iWidth;
    aspect = stream->fAspect;
    vfr = stream->bVFR;
    ptsinvalid = stream->bPTSInvalid;
    forced_aspect = stream->bForcedAspect;
    orientation = stream->iOrientation;
    bitsperpixel = stream->iBitsPerPixel;
    bitdepth = stream->bitDepth;
    hdrType = stream->hdr_type;
    colorSpace = stream->colorSpace;
    colorRange = stream->colorRange;
    colorPrimaries = stream->colorPrimaries;
    colorTransferCharacteristic = stream->colorTransferCharacteristic;
    masteringMetadata = stream->masteringMetaData;
    contentLightMetadata = stream->contentLightMetaData;
    stereo_mode = stream->stereo_mode;
    dovi = stream->dovi;
  }
}
