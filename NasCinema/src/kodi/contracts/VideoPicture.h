// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers（GPL-2.0-or-later）。仅声明，无实现。
#pragma once

// 一帧解码结果的元数据。对应 Kodi 22.0rc2 DVDCodecs/Video/DVDVideoCodec.h:45-104。
//
// 数据流上的位置：demux → decode → VideoPicture → RenderManager → DXVA-HD → Present。
// videoBuffer 的引用归调用方（video 线程），经 IRenderManager::AddVideoPicture 交给渲染缓冲，
// 由 IRenderer::ReleaseBuffer 归还。谁把它存起来谁就要负责还，否则解码 surface 池会耗尽。
//
// 单位：pts/dts/iDuration 为 DVD_TIME_BASE（微秒）；
//       iWidth/iHeight 是解码尺寸（含对齐 padding），iDisplayWidth/iDisplayHeight 是显示尺寸。

#include "PlaybackTypes.h"
#include "VideoBuffer.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixfmt.h>
}

// Dolby Vision RPU（Kodi 22.0 新增：UWP/Xbox Dolby Vision 渲染效果用）
struct DoviRpu
{
  int profile = 0;
  int compatibilityId = 0;
  // whole RPU NAL unit (header, prefix, RPU), emulation prevention bytes removed
  std::vector<uint8_t> data;
};

struct VideoPicture
{
public:
  VideoPicture();
  ~VideoPicture();
  VideoPicture& CopyRef(const VideoPicture& pic);
  VideoPicture& SetParams(const VideoPicture& pic);
  void Reset(); // 重新初始化字段；已设置的 videoBuffer 会被 Release
  bool IsSameParams(const VideoPicture& pic) const;

  CVideoBuffer* videoBuffer = nullptr;

  // pts/dts 的默认值必须等于「无效」哨兵：Kodi 在 VideoPicture::Reset() 里把两者都置成
  // DVD_NOPTS_VALUE（DVDVideoCodec.cpp:35-36），而不是 0。
  // 默认给 0.0 的后果（t26/t29）：player 的「pts 与 dts 都无效」判断不成立，会落到
  // 「pts 无效就用 dts」分支，于是每帧 pts=0。改默认值是为了让同类问题立刻暴露，而不是被 0 掩盖。
  double pts{static_cast<double>(DVD_NOPTS_VALUE)};
  double dts{static_cast<double>(DVD_NOPTS_VALUE)};
  unsigned int iFlags{0};
  double iRepeatPicture{0.0};
  double iDuration{0.0};
  unsigned int iFrameType : 4; // 1=I 2=P 3=B 0=Undef
  AVColorSpace color_space{AVCOL_SPC_UNSPECIFIED};
  unsigned int color_range : 1;
  AVChromaLocation chroma_position{AVCHROMA_LOC_UNSPECIFIED};
  AVColorPrimaries color_primaries{AVCOL_PRI_UNSPECIFIED};
  AVColorPrimaries m_originalColorPrimaries{AVCOL_PRI_UNSPECIFIED};
  AVColorTransferCharacteristic color_transfer{AVCOL_TRC_UNSPECIFIED};
  unsigned int colorBits{8};
  std::string stereoMode;

  int8_t* qp_table{nullptr};
  int qstride{0};
  int qscale_type{0};
  int pict_type{0};

  StreamHdrType hdrType{StreamHdrType::HDR_TYPE_NONE};
  StreamHdrType hdrTypeAlt{StreamHdrType::HDR_TYPE_NONE};
  std::string strDVELType;
  std::shared_ptr<const DoviRpu> doviRpu;

  bool hasDisplayMetadata{false};
  AVMasteringDisplayMetadata displayMetadata{};
  bool hasLightMetadata{false};
  AVContentLightMetadata lightMetadata{};

  AVPixelFormat pixelFormat{AV_PIX_FMT_NONE};

  unsigned int iWidth{0};
  unsigned int iHeight{0};
  unsigned int iDisplayWidth{0};
  unsigned int iDisplayHeight{0};

private:
  VideoPicture(VideoPicture const&) = default;
  VideoPicture& operator=(VideoPicture const&) = default;

  bool CompareDisplayMetadata(const VideoPicture& pic) const;
};

// DVDVideoCodec.h:86-97
#define DVP_FLAG_TOP_FIELD_FIRST 0x00000001
#define DVP_FLAG_REPEAT_TOP_FIELD 0x00000002
#define DVP_FLAG_INTERLACED 0x00000008
#define DVP_FLAG_DROPPED 0x00000010
