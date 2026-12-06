// SPDX-License-Identifier: LGPL-2.1-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/VideoRenderers/VideoShaders/ToneMappers.{h,cpp}
// （注意：Kodi 这部分是 LGPL-2.1-or-later，不是 GPL；本项目 AGPL-3.0 兼容，保留原 SPDX）。

#pragma once

extern "C"
{
#include <libavutil/mastering_display_metadata.h>
}

// 给 ACES/Hable 两种色调映射算「源峰值亮度」（nits）。
// 不用单纯的 MaxCLL：HDR 片源的元数据经常缺失或只给一半，这里按 Kodi 的加权
// （MaxCLL*0.5 + max_luminance*0.2 + MaxFALL*0.3）取折中值，元数据全缺时退回
// 400 nits（Kodi 对劣质 HDR-PQ 片源的默认值）。
class CToneMappers
{
public:
  static float GetLuminanceValue(bool hasDisplayMetadata,
                                 const AVMasteringDisplayMetadata& displayMetadata,
                                 bool hasLightMetadata,
                                 const AVContentLightMetadata& lightMetadata);
};
