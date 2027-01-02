// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodecFFmpeg.cpp:1022-1084
// （SetPictureParams）与 :1086-1300（GetPictureCommon）。归类 b。
// 补丁清单见 DVDVideoCodecFFmpeg.h。
//
// 这里把解码结果填进 VideoPicture，是渲染几何、HDR 与音画同步的输入：
//   · iDisplayWidth/iDisplayHeight 决定 CalcDestRect 的宽高比
//   · colorBits / hdrType / displayMetadata 决定 10bit 与 tone map 路径
//   · pts/dts 决定播放控制与渲染的同步链
// 填错的表现是「画面比例不对」「HDR 发灰」或「音画以恒定速率漂移」，很难从现象反推。

#include "kodi/codec/DVDVideoCodecFFmpeg.h"

#include "kodi/codec/DolbyVisionRpu.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/player/ProcessInfo.h"

#include <algorithm>
#include <cmath>

extern "C" {
#include <libavutil/dovi_meta.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
}

namespace
{
// 对应上游的 RINT 宏
inline int RoundToInt(double value)
{
  return static_cast<int>(std::lround(value));
}
} // namespace

// 对应 DVDVideoCodecFFmpeg.cpp:1022-1048
bool CDVDVideoCodecFFmpeg::SetPictureParams(VideoPicture* pVideoPicture)
{
  if (!GetPictureCommon(pVideoPicture))
    return false;

  pVideoPicture->iFlags |= m_pFrame->data[0] ? 0 : DVP_FLAG_DROPPED;

  if (pVideoPicture->videoBuffer)
    pVideoPicture->videoBuffer->Release();
  pVideoPicture->videoBuffer = nullptr;

  auto* buffer = dynamic_cast<CVideoBufferFFmpeg*>(m_videoBufferPool->Get());
  if (!buffer)
    return false;
  buffer->SetRef(m_pFrame);
  pVideoPicture->videoBuffer = buffer;

  return true;
}

// 对应 DVDVideoCodecFFmpeg.cpp:1086-1300
bool CDVDVideoCodecFFmpeg::GetPictureCommon(VideoPicture* pVideoPicture)
{
  if (!m_pFrame)
    return false;

  // ---------------------------------------------------------------- 尺寸与宽高比
  pVideoPicture->iWidth = m_pFrame->width;
  pVideoPicture->iHeight = m_pFrame->height;

  // demuxer 要求裁 10 像素时按 coded 尺寸裁（上游 :1093-1100）
  if (m_pCodecContext->coded_width && m_pCodecContext->coded_width < (int)pVideoPicture->iWidth &&
      m_pCodecContext->coded_width > (int)pVideoPicture->iWidth - 10)
    pVideoPicture->iWidth = m_pCodecContext->coded_width;

  if (m_pCodecContext->coded_height && m_pCodecContext->coded_height < (int)pVideoPicture->iHeight &&
      m_pCodecContext->coded_height > (int)pVideoPicture->iHeight - 10)
    pVideoPicture->iHeight = m_pCodecContext->coded_height;

  double aspect_ratio;

  // 像素宽高比来自帧；为 0 时退化成显示宽高比
  const AVRational pixel_aspect = m_pFrame->sample_aspect_ratio;

  if (pixel_aspect.num == 0)
    aspect_ratio = 0;
  else
    aspect_ratio = av_q2d(pixel_aspect) * pVideoPicture->iWidth / pVideoPicture->iHeight;

  if (aspect_ratio <= 0.0)
    aspect_ratio = static_cast<double>(pVideoPicture->iWidth) / pVideoPicture->iHeight;

  if (m_DAR != aspect_ratio)
  {
    m_DAR = aspect_ratio;
    m_processInfo.SetVideoDAR(static_cast<float>(m_DAR));
  }

  // 假定屏幕像素比为 1.0（非方形像素由 CDVDVideo 补偿）
  pVideoPicture->iDisplayHeight = pVideoPicture->iHeight;
  pVideoPicture->iDisplayWidth = RoundToInt(pVideoPicture->iHeight * aspect_ratio) & -3;
  if (pVideoPicture->iDisplayWidth > pVideoPicture->iWidth)
  {
    pVideoPicture->iDisplayWidth = pVideoPicture->iWidth;
    pVideoPicture->iDisplayHeight = RoundToInt(pVideoPicture->iWidth / aspect_ratio) & -3;
  }

  // ---------------------------------------------------------------- 立体模式与帧标志
  if (AVDictionaryEntry* entry = av_dict_get(m_pFrame->metadata, "stereo_mode", nullptr, 0))
    pVideoPicture->stereoMode = entry->value;
  else
    pVideoPicture->stereoMode.clear();

  pVideoPicture->iRepeatPicture = 0.5 * m_pFrame->repeat_pict;
  pVideoPicture->iFlags = 0;
  // 【6.1 废弃字段】interlaced_frame / top_field_first → AV_FRAME_FLAG_* 位（语义相同）
  pVideoPicture->iFlags |=
      (m_pFrame->flags & AV_FRAME_FLAG_INTERLACED) ? DVP_FLAG_INTERLACED : 0;
  pVideoPicture->iFlags |=
      (m_pFrame->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) ? DVP_FLAG_TOP_FIELD_FIRST : 0;

  if (m_codecControlFlags & DVD_CODEC_CTRL_DROP)
    pVideoPicture->iFlags |= DVP_FLAG_DROPPED;

  // ---------------------------------------------------------------- 色彩
  // 22.0：sw_pix_fmt 对「自己分配帧」的解码器不会被 libavcodec 赋值，回退到帧格式，
  // 但绝不回退到硬件 surface 格式（那不代表像素布局）
  pVideoPicture->pixelFormat = m_pCodecContext->sw_pix_fmt;
  if (pVideoPicture->pixelFormat == AV_PIX_FMT_NONE)
  {
    const auto frameFormat = static_cast<AVPixelFormat>(m_pFrame->format);
    const AVPixFmtDescriptor* frameDesc = av_pix_fmt_desc_get(frameFormat);
    if (frameDesc && !(frameDesc->flags & AV_PIX_FMT_FLAG_HWACCEL))
    {
      pVideoPicture->pixelFormat = frameFormat;
    }
  }

  pVideoPicture->chroma_position = m_pCodecContext->chroma_sample_location;
  pVideoPicture->color_primaries = m_pCodecContext->color_primaries == AVCOL_PRI_UNSPECIFIED
                                       ? m_hints.colorPrimaries
                                       : m_pCodecContext->color_primaries;
  pVideoPicture->m_originalColorPrimaries = pVideoPicture->color_primaries;
  pVideoPicture->color_transfer = m_pCodecContext->color_trc == AVCOL_TRC_UNSPECIFIED
                                      ? m_hints.colorTransferCharacteristic
                                      : m_pCodecContext->color_trc;
  pVideoPicture->color_space = m_pCodecContext->colorspace == AVCOL_SPC_UNSPECIFIED
                                   ? m_hints.colorSpace
                                   : m_pCodecContext->colorspace;
  // 22.0：位深直接从像素格式描述符取（上游 :1104-1105，替代原来按 codec/profile 枚举的链）
  const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(pVideoPicture->pixelFormat);
  pVideoPicture->colorBits = desc ? desc->comp[0].depth : 8;

  if (m_pCodecContext->color_range == AVCOL_RANGE_JPEG ||
      m_pCodecContext->pix_fmt == AV_PIX_FMT_YUVJ420P)
    pVideoPicture->color_range = 1;
  else
    pVideoPicture->color_range = m_hints.colorRange == AVCOL_RANGE_JPEG ? 1 : 0;

  // qp_table 不取（av_frame_get_qp_table 已废弃且无替代，上游同处理）
  pVideoPicture->qp_table = nullptr;
  pVideoPicture->qstride = 0;
  pVideoPicture->qscale_type = 0;

  pVideoPicture->hdrType = m_hints.hdrType;

#if defined(TARGET_DARWIN_TVOS)
  // 22.0 新增（上游 :1123-1140）：tvOS 自适应清单可能漏标 HDR 信令，从解码帧颜色信息回推。
  // Windows/Xbox 不编译本段（保留上游原文以便对照）。
  if ((pVideoPicture->hdrType == StreamHdrType::HDR_TYPE_NONE ||
       pVideoPicture->hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION) &&
      pVideoPicture->color_primaries == AVCOL_PRI_BT2020)
  {
    const bool noDolbyVision =
        pVideoPicture->hdrType == StreamHdrType::HDR_TYPE_NONE && m_hints.dovi.dv_profile == 0;
    if (pVideoPicture->color_transfer == AVCOL_TRC_SMPTE2084 &&
        (noDolbyVision || m_hints.HasHDR10DolbyVisionBaseLayer()))
      pVideoPicture->hdrType = StreamHdrType::HDR_TYPE_HDR10;
    else if (pVideoPicture->color_transfer == AVCOL_TRC_ARIB_STD_B67 &&
             (noDolbyVision || m_hints.HasHLGDolbyVisionBaseLayer()))
      pVideoPicture->hdrType = StreamHdrType::HDR_TYPE_HLG;
  }
#endif

  // HDR 静态元数据：渲染器的 tone map 要用（FACTOR_1/FACTOR_2 换算）
  pVideoPicture->hasDisplayMetadata = false;
  pVideoPicture->hasLightMetadata = false;

  if (AVFrameSideData* sd =
          av_frame_get_side_data(m_pFrame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA))
  {
    if (sd->data && sd->size >= static_cast<int>(sizeof(AVMasteringDisplayMetadata)))
    {
      pVideoPicture->displayMetadata =
          *reinterpret_cast<AVMasteringDisplayMetadata*>(sd->data);
      pVideoPicture->hasDisplayMetadata = true;
    }
  }
  // 帧上没有就退到流头里带的（demux 已经放进 hints）
  if (!pVideoPicture->hasDisplayMetadata && m_hints.masteringMetadata)
  {
    pVideoPicture->displayMetadata = *m_hints.masteringMetadata;
    pVideoPicture->hasDisplayMetadata = true;
  }

  if (AVFrameSideData* sd = av_frame_get_side_data(m_pFrame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL))
  {
    if (sd->data && sd->size >= static_cast<int>(sizeof(AVContentLightMetadata)))
    {
      pVideoPicture->lightMetadata = *reinterpret_cast<AVContentLightMetadata*>(sd->data);
      pVideoPicture->hasLightMetadata = true;
    }
  }
  if (!pVideoPicture->hasLightMetadata && m_hints.contentLightMetadata)
  {
    pVideoPicture->lightMetadata = *m_hints.contentLightMetadata;
    pVideoPicture->hasLightMetadata = true;
  }

  // ---------------------------------------------------------------- Dolby Vision / HDR10+（22.0 新增）
  // 对应上游 :1196-1260。
  pVideoPicture->doviRpu.reset();
  if (m_exportDoviRpu)
  {
    std::vector<uint8_t> rpu;
    if (m_hints.codec == AV_CODEC_ID_AV1)
    {
      const auto it = m_av1DoviRpus.find(m_pFrame->pts);
      if (it != m_av1DoviRpus.end())
      {
        rpu = std::move(it->second);
        m_av1DoviRpus.erase(m_av1DoviRpus.begin(), std::next(it));
      }
    }
    else
    {
      AVFrameSideData* sd = av_frame_get_side_data(m_pFrame, AV_FRAME_DATA_DOVI_RPU_BUFFER);
      if (sd && sd->size > 0)
        rpu = KODI::UTILS::DOLBYVISION::HevcRpuToNal(sd->data, sd->size);
    }

    if (!rpu.empty())
      pVideoPicture->doviRpu = std::make_shared<DoviRpu>(DoviRpu{
          m_hints.dovi.dv_profile, m_hints.dovi.dv_bl_signal_compatibility_id, std::move(rpu)});
  }

  if (pVideoPicture->hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
  {
    AVFrameSideData* sd = av_frame_get_side_data(m_pFrame, AV_FRAME_DATA_DOVI_METADATA);
    if (sd)
    {
      AVDOVIMetadata* dovi = reinterpret_cast<AVDOVIMetadata*>(sd->data);
      const AVDOVIRpuDataHeader* hdr = av_dovi_get_header(dovi);
      const AVDOVIDataMapping* mapping = av_dovi_get_mapping(dovi);

      if (hdr != nullptr && hdr->el_spatial_resampling_filter_flag == 1 &&
          hdr->disable_residual_flag == 0)
      {
        pVideoPicture->strDVELType = "MEL";
        for (int i = 0; i < 3; i++)
        {
          if (mapping != nullptr &&
              (mapping->nlq[i].nlq_offset != 0 || mapping->nlq[i].vdr_in_max != 8388608 ||
               mapping->nlq[i].linear_deadzone_slope != 0 ||
               mapping->nlq[i].linear_deadzone_threshold != 0))
          {
            pVideoPicture->strDVELType = "FEL";
            break;
          }
        }
      }
    }
  }

  if (pVideoPicture->hdrType == StreamHdrType::HDR_TYPE_HDR10 ||
      pVideoPicture->hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
  {
    AVFrameSideData* sd = av_frame_get_side_data(m_pFrame, AV_FRAME_DATA_DYNAMIC_HDR_PLUS);
    if (sd)
    {
      if (pVideoPicture->hdrType == StreamHdrType::HDR_TYPE_HDR10)
        pVideoPicture->hdrType = StreamHdrType::HDR_TYPE_HDR10PLUS;
      else
        pVideoPicture->hdrTypeAlt = StreamHdrType::HDR_TYPE_HDR10PLUS;
    }
  }

  // ---------------------------------------------------------------- pts / dts
  //
  // 对应 Kodi DVDVideoCodecFFmpeg.cpp:1121-1146（GetPictureCommon 的收尾段）。
  // 【t28】这一段缺失时每帧 pts 恒为 0（不是时间戳略偏）：
  // picture.pts 是 DVD_NOPTS_VALUE、picture.dts 是契约默认的 0.0，
  // player/VideoPlayerVideo.cpp:683 的「pts 与 dts 都无效」就不成立，走 :688
  // 「只有 pts 无效就用 dts」→ 每帧 pts = 0 → presentpts 恒负 → GetCurrentPts
  // 钳成 0 → 心跳 a/v 以 +1.00/s 线性增长、CalcFrameRate 放弃计数。
  //
  // dts 来自 AddData() 记下的输入包 dts（上游 :571-648 同），消费一次即清成 NOPTS ——
  // 一个输入包只对应一个输出帧的 dts，重复帧继承同一帧的时间，dts 置无效。
  if (pVideoPicture->iRepeatPicture)
    pVideoPicture->dts = DVD_NOPTS_VALUE;
  else
    pVideoPicture->dts = m_dts;

  m_dts = DVD_NOPTS_VALUE;

  // pts 取解码器给的 best_effort_timestamp（ffmpeg 已按 reorder 修正过 B 帧顺序）。
  // 【硬解与软解都走这里】DXVA 路径下 m_pFrame 是 av_frame_move_ref 过来的解码帧，
  // best_effort_timestamp 由 ffmpeg 的 hwaccel 帧原样 carry；GetPicture 里没有
  // av_frame_unref（只有 Reset() 会，那是 flush 场景），所以两条路径都能读到。
  const int64_t bpts = m_pFrame->best_effort_timestamp;
  if (bpts != AV_NOPTS_VALUE)
  {
    pVideoPicture->pts = static_cast<double>(bpts) * DVD_TIME_BASE / AV_TIME_BASE;
    // 同一个 pts 又出现一次 = 编码器标了重复帧（胶片转数字常见）。
    // 上游把它标成 -0.5 让渲染侧知道「这是上一帧的重复」，并把 pts/dts 都清掉。
    //
    // 【硬约束，t36 踩过】这里比较的 m_decoderPts 必须是上一帧的 pts。
    // 全树只有本函数末尾那一处赋值（对应 Kodi :1143），不得在 GetPicture 里
    // 提前把它更新成当前帧：那会让比较退化成「当前帧与自己比」、恒真，
    // 走 SetPictureParams 那条路的帧全被判为重复帧（iRepeatPicture = -0.5、
    // pts/dts 置 NOPTS），player 用运行值合成 pts 再叠 −0.5 帧时长，这些帧的
    // 步长只有半帧 → CPtsTracker 定出 2 倍帧率 → 合成步长随之减半 →
    // 20854 → 10427 → 5213 的级联。表现是帧率越跑越高、Stillframe 频繁切换。
    if (pVideoPicture->pts == m_decoderPts)
    {
      pVideoPicture->iRepeatPicture = -0.5;
      pVideoPicture->pts = DVD_NOPTS_VALUE;
      pVideoPicture->dts = DVD_NOPTS_VALUE;
    }
  }
  else
  {
    pVideoPicture->pts = DVD_NOPTS_VALUE;
  }

  if (pVideoPicture->pts != DVD_NOPTS_VALUE)
    m_decoderPts = pVideoPicture->pts;

  if (m_requestSkipDeint)
  {
    pVideoPicture->iFlags |= DVD_CODEC_CTRL_SKIPDEINT;
    m_skippedDeint++;
  }

  m_requestSkipDeint = false;
  pVideoPicture->iFlags |= m_codecControlFlags;

  // 对应上游 :1151-1157：容器/编码器没写 color_primaries 时按分辨率猜一个。
  // 不猜的后果：color_primaries 保持 AVCOL_PRI_UNSPECIFIED，渲染侧选不出色彩矩阵，
  // 10bit/HDR 路径的色彩会偏（不是黑屏，是说不清哪里不对）。
  // 判据与上游一致：宽度 > 1024 或高度 >= 600 视为 BT.709（HD），否则 BT.470BG（SD）。
  if (pVideoPicture->color_primaries == AVCOL_PRI_UNSPECIFIED)
  {
    if (pVideoPicture->iDisplayWidth > 1024 || pVideoPicture->iDisplayHeight >= 600)
      pVideoPicture->color_primaries = AVCOL_PRI_BT709;
    else
      pVideoPicture->color_primaries = AVCOL_PRI_BT470BG;
  }

  return true;
}
