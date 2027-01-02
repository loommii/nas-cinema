// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers cores/AudioEngine/Utils/AEUtil.cpp 的子集（#142 音频直通）。
// 函数体对照上游同名函数；AEDataFormat 已与上游枚举同序同值（#142 S4），DataFormatToBits/ToStr 用上游整表。

#include "kodi/audio/AEUtil.h"

#include <cstring>

extern "C" {
#include <libavutil/channel_layout.h>
}

unsigned int CAEUtil::DataFormatToBits(const enum AEDataFormat dataFormat)
{
  if (dataFormat < 0 || dataFormat >= AE_FMT_MAX)
    return 0;

  static const unsigned int formats[AE_FMT_MAX] =
  {
    8,                   /* U8     */

    16,                  /* S16BE  */
    16,                  /* S16LE  */
    16,                  /* S16NE  */

    32,                  /* S32BE  */
    32,                  /* S32LE  */
    32,                  /* S32NE  */

    32,                  /* S24BE  */
    32,                  /* S24LE  */
    32,                  /* S24NE  */
    32,                  /* S24NER */

    24,                  /* S24BE3 */
    24,                  /* S24LE3 */
    24,                  /* S24NE3 */

    sizeof(double) << 3, /* DOUBLE */
    sizeof(float ) << 3, /* FLOAT  */

     8,                  /* RAW    */

     8,                  /* U8P    */
    16,                  /* S16NEP */
    32,                  /* S32NEP */
    32,                  /* S24NEP */
    32,                  /* S24NERP*/
    24,                  /* S24NE3P*/
    sizeof(double) << 3, /* DOUBLEP */
    sizeof(float ) << 3  /* FLOATP  */
 };

  return formats[dataFormat];
}

const char* CAEUtil::StreamTypeToStr(const enum CAEStreamInfo::DataType dataType)
{
  switch (dataType)
  {
    case CAEStreamInfo::STREAM_TYPE_AC3:
      return "STREAM_TYPE_AC3";
    case CAEStreamInfo::STREAM_TYPE_DTSHD:
      return "STREAM_TYPE_DTSHD";
    case CAEStreamInfo::STREAM_TYPE_DTSHD_MA:
      return "STREAM_TYPE_DTSHD_MA";
    case CAEStreamInfo::STREAM_TYPE_DTSHD_CORE:
      return "STREAM_TYPE_DTSHD_CORE";
    case CAEStreamInfo::STREAM_TYPE_DTS_1024:
      return "STREAM_TYPE_DTS_1024";
    case CAEStreamInfo::STREAM_TYPE_DTS_2048:
      return "STREAM_TYPE_DTS_2048";
    case CAEStreamInfo::STREAM_TYPE_DTS_512:
      return "STREAM_TYPE_DTS_512";
    case CAEStreamInfo::STREAM_TYPE_EAC3:
      return "STREAM_TYPE_EAC3";
    case CAEStreamInfo::STREAM_TYPE_MLP:
      return "STREAM_TYPE_MLP";
    case CAEStreamInfo::STREAM_TYPE_TRUEHD:
      return "STREAM_TYPE_TRUEHD";

    default:
      return "STREAM_TYPE_NULL";
  }
}

const char* CAEUtil::DataFormatToStr(const enum AEDataFormat dataFormat)
{
  if (dataFormat < 0 || dataFormat >= AE_FMT_MAX)
    return "UNKNOWN";

  static const char *formats[AE_FMT_MAX] =
  {
    "AE_FMT_U8",

    "AE_FMT_S16BE",
    "AE_FMT_S16LE",
    "AE_FMT_S16NE",

    "AE_FMT_S32BE",
    "AE_FMT_S32LE",
    "AE_FMT_S32NE",

    "AE_FMT_S24BE4",
    "AE_FMT_S24LE4",
    "AE_FMT_S24NE4",  /* S24 in 4 bytes */
    "AE_FMT_S24NE4MSB",

    "AE_FMT_S24BE3",
    "AE_FMT_S24LE3",
    "AE_FMT_S24NE3", /* S24 in 3 bytes */

    "AE_FMT_DOUBLE",
    "AE_FMT_FLOAT",

    "AE_FMT_RAW",

    /* planar formats */
    "AE_FMT_U8P",
    "AE_FMT_S16NEP",
    "AE_FMT_S32NEP",
    "AE_FMT_S24NE4P",
    "AE_FMT_S24NE4MSBP",
    "AE_FMT_S24NE3P",
    "AE_FMT_DOUBLEP",
    "AE_FMT_FLOATP"
  };

  return formats[dataFormat];
}

uint64_t CAEUtil::GetAVChannelLayout(const CAEChannelInfo& info)
{
  uint64_t channelLayout = 0;
  if (info.HasChannel(AE_CH_FL)) channelLayout |= AV_CH_FRONT_LEFT;
  if (info.HasChannel(AE_CH_FR)) channelLayout |= AV_CH_FRONT_RIGHT;
  if (info.HasChannel(AE_CH_FC)) channelLayout |= AV_CH_FRONT_CENTER;
  if (info.HasChannel(AE_CH_LFE)) channelLayout |= AV_CH_LOW_FREQUENCY;
  if (info.HasChannel(AE_CH_BL)) channelLayout |= AV_CH_BACK_LEFT;
  if (info.HasChannel(AE_CH_BR)) channelLayout |= AV_CH_BACK_RIGHT;
  if (info.HasChannel(AE_CH_FLOC)) channelLayout |= AV_CH_FRONT_LEFT_OF_CENTER;
  if (info.HasChannel(AE_CH_FROC)) channelLayout |= AV_CH_FRONT_RIGHT_OF_CENTER;
  if (info.HasChannel(AE_CH_BC)) channelLayout |= AV_CH_BACK_CENTER;
  if (info.HasChannel(AE_CH_SL)) channelLayout |= AV_CH_SIDE_LEFT;
  if (info.HasChannel(AE_CH_SR)) channelLayout |= AV_CH_SIDE_RIGHT;
  if (info.HasChannel(AE_CH_TC)) channelLayout |= AV_CH_TOP_CENTER;
  if (info.HasChannel(AE_CH_TFL)) channelLayout |= AV_CH_TOP_FRONT_LEFT;
  if (info.HasChannel(AE_CH_TFC)) channelLayout |= AV_CH_TOP_FRONT_CENTER;
  if (info.HasChannel(AE_CH_TFR)) channelLayout |= AV_CH_TOP_FRONT_RIGHT;
  if (info.HasChannel(AE_CH_TBL)) channelLayout |= AV_CH_TOP_BACK_LEFT;
  if (info.HasChannel(AE_CH_TBC)) channelLayout |= AV_CH_TOP_BACK_CENTER;
  if (info.HasChannel(AE_CH_TBR)) channelLayout |= AV_CH_TOP_BACK_RIGHT;

  return channelLayout;
}

CAEChannelInfo CAEUtil::GetAEChannelLayout(uint64_t layout)
{
  CAEChannelInfo channelLayout;
  channelLayout.Reset();

  if (layout & AV_CH_FRONT_LEFT) channelLayout += AE_CH_FL;
  if (layout & AV_CH_FRONT_RIGHT) channelLayout += AE_CH_FR;
  if (layout & AV_CH_FRONT_CENTER) channelLayout += AE_CH_FC;
  if (layout & AV_CH_LOW_FREQUENCY) channelLayout += AE_CH_LFE;
  if (layout & AV_CH_BACK_LEFT) channelLayout += AE_CH_BL;
  if (layout & AV_CH_BACK_RIGHT) channelLayout += AE_CH_BR;
  if (layout & AV_CH_FRONT_LEFT_OF_CENTER) channelLayout += AE_CH_FLOC;
  if (layout & AV_CH_FRONT_RIGHT_OF_CENTER) channelLayout += AE_CH_FROC;
  if (layout & AV_CH_BACK_CENTER) channelLayout += AE_CH_BC;
  if (layout & AV_CH_SIDE_LEFT) channelLayout += AE_CH_SL;
  if (layout & AV_CH_SIDE_RIGHT) channelLayout += AE_CH_SR;
  if (layout & AV_CH_TOP_CENTER) channelLayout += AE_CH_TC;
  if (layout & AV_CH_TOP_FRONT_LEFT) channelLayout += AE_CH_TFL;
  if (layout & AV_CH_TOP_FRONT_CENTER) channelLayout += AE_CH_TFC;
  if (layout & AV_CH_TOP_FRONT_RIGHT) channelLayout += AE_CH_TFR;
  if (layout & AV_CH_TOP_BACK_LEFT) channelLayout += AE_CH_BL;
  if (layout & AV_CH_TOP_BACK_CENTER) channelLayout += AE_CH_BC;
  if (layout & AV_CH_TOP_BACK_RIGHT) channelLayout += AE_CH_BR;

  return channelLayout;
}

uint64_t CAEUtil::GetAVChannelMask(enum AEChannel aechannel)
{
  enum AVChannel ch = GetAVChannel(aechannel);
  if (ch == AV_CHAN_NONE)
    return 0;
  return (1ULL << ch);
}

enum AVChannel CAEUtil::GetAVChannel(enum AEChannel aechannel)
{
  switch (aechannel)
  {
    case AE_CH_FL:
      return AV_CHAN_FRONT_LEFT;
    case AE_CH_FR:
      return AV_CHAN_FRONT_RIGHT;
    case AE_CH_FC:
      return AV_CHAN_FRONT_CENTER;
    case AE_CH_LFE:
      return AV_CHAN_LOW_FREQUENCY;
    case AE_CH_BL:
      return AV_CHAN_BACK_LEFT;
    case AE_CH_BR:
      return AV_CHAN_BACK_RIGHT;
    case AE_CH_FLOC:
      return AV_CHAN_FRONT_LEFT_OF_CENTER;
    case AE_CH_FROC:
      return AV_CHAN_FRONT_RIGHT_OF_CENTER;
    case AE_CH_BC:
      return AV_CHAN_BACK_CENTER;
    case AE_CH_SL:
      return AV_CHAN_SIDE_LEFT;
    case AE_CH_SR:
      return AV_CHAN_SIDE_RIGHT;
    case AE_CH_TC:
      return AV_CHAN_TOP_CENTER;
    case AE_CH_TFL:
      return AV_CHAN_TOP_FRONT_LEFT;
    case AE_CH_TFC:
      return AV_CHAN_TOP_FRONT_CENTER;
    case AE_CH_TFR:
      return AV_CHAN_TOP_FRONT_RIGHT;
    case AE_CH_TBL:
      return AV_CHAN_TOP_BACK_LEFT;
    case AE_CH_TBC:
      return AV_CHAN_TOP_BACK_CENTER;
    case AE_CH_TBR:
      return AV_CHAN_TOP_BACK_RIGHT;
    default:
      return AV_CHAN_NONE;
  }
}

int CAEUtil::GetAVChannelIndex(enum AEChannel aechannel, uint64_t layout)
{
  AVChannelLayout ch_layout = {};
  av_channel_layout_from_mask(&ch_layout, layout);
  int idx = av_channel_layout_index_from_channel(&ch_layout, GetAVChannel(aechannel));
  av_channel_layout_uninit(&ch_layout);
  return idx;
}

void CAEUtil::GenerateSilence(AEDataFormat format,
                              unsigned int frameSize,
                              void* buffer,
                              unsigned int frames)
{
  const unsigned int dataLength{frames * frameSize};

  switch (format)
  {
    case AE_FMT_U8:
      memset(buffer, 0x80, dataLength);
      break;

    default:
      // binary representation of 0 in all other formats regardless of number of bits per sample
      // is a concatenation of 0 bytes.
      memset(buffer, 0, dataLength);
  }
}
