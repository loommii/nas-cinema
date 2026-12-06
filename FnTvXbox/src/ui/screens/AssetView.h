// SPDX-License-Identifier: AGPL-3.0-or-later
// 包内静态资源的小工具：屏只认资源名（IAssetLoader 约定），这里统一做「取位图 + 等比放入矩形」。
#pragma once

#include "ui/contracts/UiHost.h"
#include "ui/screens/ScreenUtil.h"

#include <memory>
#include <string_view>

namespace ui::screens
{

inline std::shared_ptr<IBitmap> Asset(ScreenContext& ctx, std::string_view name)
{
  return ctx.services.Assets().LoadBitmap(name);
}

// 等比装入 dst（letterbox）；bitmap 为空时返回 false，屏自行画占位。
inline bool DrawAssetFit(IDrawContext& dc, std::shared_ptr<IBitmap> const& bitmap,
                         Rect const& dst)
{
  if (!bitmap || bitmap->Width() <= 0 || bitmap->Height() <= 0 || dst.IsEmpty()) return false;
  const float srcAspect = static_cast<float>(bitmap->Width()) / static_cast<float>(bitmap->Height());
  const float dstAspect = dst.w / dst.h;
  Rect fit = dst;
  if (srcAspect > dstAspect)
  {
    fit.h = dst.w / srcAspect;
    fit.y = dst.y + (dst.h - fit.h) * 0.5f;
  }
  else
  {
    fit.w = dst.h * srcAspect;
    fit.x = dst.x + (dst.w - fit.w) * 0.5f;
  }
  dc.DrawBitmap(bitmap, fit, Rect{}, 1.0f);
  return true;
}

} // namespace ui::screens
