// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodec.cpp:25-110，归类 a（原样复制）。
//
// VideoPicture 是「一帧解码结果」的元数据容器，不拥有画面数据：
// videoBuffer 持有解码 surface 的一份引用，谁长期存着谁负责归还，
// 否则 surface 池耗尽、解码停住（contracts/README.md 规则三之一）。
//
// 补丁：无（Reset() 的字段列表与上游一致；color_primaries 的
// AVCOL_PRI_UNSPECIFIED 限定写法是 MSVC 要求，语义相同）。

#include "kodi/contracts/VideoPicture.h"

VideoPicture::VideoPicture() = default;

VideoPicture::~VideoPicture()
{
  if (videoBuffer)
    videoBuffer->Release();
}

void VideoPicture::Reset()
{
  if (videoBuffer)
    videoBuffer->Release();
  videoBuffer = nullptr;

  pts = DVD_NOPTS_VALUE;
  dts = DVD_NOPTS_VALUE;
  iFlags = 0;
  iRepeatPicture = 0;
  iDuration = 0;
  iFrameType = 0;
  color_space = AVCOL_SPC_UNSPECIFIED;
  color_range = 0;
  chroma_position = AVCHROMA_LOC_UNSPECIFIED;
  color_primaries = AVColorPrimaries::AVCOL_PRI_UNSPECIFIED;
  color_transfer = AVCOL_TRC_UNSPECIFIED;
  colorBits = 8;
  stereoMode.clear();

  qp_table = nullptr;
  qstride = 0;
  qscale_type = 0;
  pict_type = 0;

  hdrType = StreamHdrType::HDR_TYPE_NONE;
  doviRpu.reset();

  hasDisplayMetadata = false;
  hasLightMetadata = false;

  iWidth = 0;
  iHeight = 0;
  iDisplayWidth = 0;
  iDisplayHeight = 0;
}

VideoPicture& VideoPicture::CopyRef(const VideoPicture& pic)
{
  // 先放掉自己的引用再整体拷贝，最后为新拷贝的 videoBuffer 再取一份引用
  if (videoBuffer)
    videoBuffer->Release();
  *this = pic;
  if (videoBuffer)
    videoBuffer->Acquire();
  return *this;
}

VideoPicture& VideoPicture::SetParams(const VideoPicture& pic)
{
  // 只拷元数据：videoBuffer 归零（调用方接着要挂自己的缓冲）
  if (videoBuffer)
    videoBuffer->Release();
  *this = pic;
  videoBuffer = nullptr;
  return *this;
}


bool VideoPicture::CompareDisplayMetadata(const VideoPicture& pic) const
{
  if (this->hasDisplayMetadata != pic.hasDisplayMetadata)
    return false;

  // both this and pic not has display metadata (e.g. SDR video)
  // returns true because it is equal and there is no need to compare
  if (!pic.hasDisplayMetadata)
    return true;

  // both this and pic has display metadata
  return this->displayMetadata.max_luminance.num == pic.displayMetadata.max_luminance.num &&
         this->displayMetadata.max_luminance.den == pic.displayMetadata.max_luminance.den &&
         this->displayMetadata.min_luminance.num == pic.displayMetadata.min_luminance.num &&
         this->displayMetadata.min_luminance.den == pic.displayMetadata.min_luminance.den;
}

bool VideoPicture::IsSameParams(const VideoPicture& pic) const
{
  return this->iWidth == pic.iWidth && this->iHeight == pic.iHeight &&
         this->iDisplayWidth == pic.iDisplayWidth && this->iDisplayHeight == pic.iDisplayHeight &&
         this->stereoMode == pic.stereoMode && this->color_primaries == pic.color_primaries &&
         this->color_transfer == pic.color_transfer && this->hdrType == pic.hdrType &&
         CompareDisplayMetadata(pic);
}
