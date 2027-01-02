// SPDX-License-Identifier: LGPL-2.1-or-later
// 移植自 Kodi 22.0rc2 cores/VideoPlayer/VideoRenderers/VideoShaders/ToneMappers.cpp（#138 S6）。
// 22.0 行为变化：MaxCLL==0 的 MaxCLL 元数据视为无效（不再按 0 参与加权），回退到
// display metadata 或默认 400 尼特。

#include "kodi/render/dx/ToneMappers.h"

float CToneMappers::GetLuminanceValue(bool hasDisplayMetadata,
                                      const AVMasteringDisplayMetadata& displayMetadata,
                                      bool hasLightMetadata,
                                      const AVContentLightMetadata& lightMetadata)
{
  // 劣质 HDR-PQ 片源（元数据缺失/无效）的兜底亮度
  constexpr float defaultLuminance = 400.0f;
  float result = defaultLuminance;

  unsigned int maxLuminance = static_cast<unsigned int>(defaultLuminance);

  if (hasDisplayMetadata && displayMetadata.has_luminance && displayMetadata.max_luminance.den)
  {
    const uint16_t lum = displayMetadata.max_luminance.num / displayMetadata.max_luminance.den;

    if (lum > 0)
      maxLuminance = lum;
  }

  if (hasLightMetadata && lightMetadata.MaxCLL)
  {
    const float lum1 = (lightMetadata.MaxCLL >= maxLuminance)
                           ? static_cast<float>(maxLuminance)
                           : static_cast<float>(lightMetadata.MaxCLL);
    const float lum2 = (lightMetadata.MaxCLL >= maxLuminance)
                           ? static_cast<float>(lightMetadata.MaxCLL)
                           : static_cast<float>(maxLuminance);
    const float lum3 = static_cast<float>(lightMetadata.MaxFALL);

    result = (lum1 * 0.5f) + (lum2 * 0.2f) + (lum3 * 0.3f);
  }
  else if (hasDisplayMetadata && displayMetadata.has_luminance)
  {
    result = static_cast<float>(maxLuminance);
  }

  return result;
}
