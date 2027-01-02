// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayImage.h（a 类：原样复制）。
// 22.0 对齐（#138 S5a）：新增 m_isHDROverlay（PGS+HDR 字幕标记）。
//
// 剪裁：去掉 Kodi 的 PlatformDefs.h 依赖（只为 uint8_t/uint32_t 引入，这里直接用 <cstdint>）。
#pragma once

#include "DVDOverlay.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

class CDVDOverlayImage : public CDVDOverlay
{
public:
  CDVDOverlayImage() : CDVDOverlay(DVDOVERLAY_TYPE_IMAGE)
  {
  }

  CDVDOverlayImage(const CDVDOverlayImage& src, int sub_x, int sub_y, int sub_w, int sub_h)
  : CDVDOverlay(src)
  {
    int bpp;
    if (!src.palette.empty())
    {
      bpp = 1;
      palette = src.palette;
    }
    else
    {
      bpp = 4;
      palette.clear();
    }

    linesize = sub_w * bpp;
    x = sub_x;
    y = sub_y;
    width = sub_w;
    height = sub_h;
    source_width = src.source_width;
    source_height = src.source_height;
    m_isHDROverlay = src.m_isHDROverlay;

    pixels.resize(sub_h * linesize);

    uint8_t* s = src.data_at(sub_x, sub_y);
    uint8_t* t = pixels.data();

    for (int row = 0; row < sub_h; ++row)
    {
      memcpy(t, s, linesize);
      s += src.linesize;
      t += linesize;
    }

    m_textureid = 0;
  }

  ~CDVDOverlayImage() override = default;

  std::shared_ptr<CDVDOverlay> Clone() override
  {
    return std::make_shared<CDVDOverlayImage>(*this);
  }

  uint8_t* data_at(int sub_x, int sub_y) const
  {
    const int bpp = palette.empty() ? 4 : 1;
    return const_cast<uint8_t*>(pixels.data() + ((sub_y - y) * linesize + (sub_x - x) * bpp));
  }

  std::vector<uint8_t> pixels;
  std::vector<uint32_t> palette;

  // pixels are already HDR, matching video's colorimetry（22.0：UHD BD 的 PGS 字幕像素按 HDR 编码）
  bool m_isHDROverlay{false};

  int linesize{0};
  int x{0};
  int y{0};
  int width{0};
  int height{0};
  int source_width{0};
  int source_height{0};
};
