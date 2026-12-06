// SPDX-License-Identifier: LGPL-2.1-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/VideoRenderers/VideoShaders/ToneMappers.cpp。

#include "kodi/render/dx/ToneMappers.h"

float CToneMappers::GetLuminanceValue(bool hasDisplayMetadata,
                                      const AVMasteringDisplayMetadata& displayMetadata,
                                      bool hasLightMetadata,
                                      const AVContentLightMetadata& lightMetadata)
{
  // 劣质 HDR-PQ 片源（元数据缺失/无效）的兜底亮度
  const float defaultLuminance = 400.0f;
  float lum1 = defaultLuminance;

  unsigned int maxLuminance = static_cast<unsigned int>(defaultLuminance);

  if (hasDisplayMetadata && displayMetadata.has_luminance && displayMetadata.max_luminance.den)
  {
    const uint16_t lum = displayMetadata.max_luminance.num / displayMetadata.max_luminance.den;

    if (lum > 0)
      maxLuminance = lum;
  }

  if (hasLightMetadata)
  {
    float lum2;

    if (lightMetadata.MaxCLL >= maxLuminance)
    {
      lum1 = static_cast<float>(maxLuminance);
      lum2 = static_cast<float>(lightMetadata.MaxCLL);
    }
    else
    {
      lum1 = static_cast<float>(lightMetadata.MaxCLL);
      lum2 = static_cast<float>(maxLuminance);
    }
    const float lum3 = static_cast<float>(lightMetadata.MaxFALL);

    lum1 = (lum1 * 0.5f) + (lum2 * 0.2f) + (lum3 * 0.3f);
  }
  else if (hasDisplayMetadata && displayMetadata.has_luminance)
  {
    lum1 = static_cast<float>(maxLuminance);
  }

  return lum1;
}
