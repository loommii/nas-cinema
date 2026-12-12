// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）VideoRenderers/RenderFactory.{h,cpp}。
// 归类 b：注册表 + 工厂，只保留「按名字建渲染器」这一半（没有 addon/动态加载）。
#pragma once

#include "kodi/render/BaseRenderer.h"

#include <functional>
#include <string>
#include <vector>

class CVideoBuffer;

namespace VIDEOPLAYER
{
// 对应 Kodi 的 CRendererFactory::RegisterRenderer / CreateRenderer / GetRenderers。
// 注册由各渲染器自己的 Register() 完成（CWinRenderer::Register），
// App 启动时调一次 VIDEOPLAYER::CRendererFactory::RegisterBuiltinRenderers()。
class CRendererFactory
{
public:
  using CreateFn = std::function<CBaseRenderer*(CVideoBuffer*)>;

  static void RegisterRenderer(const std::string& id, CreateFn create);
  static CBaseRenderer* CreateRenderer(const std::string& id, CVideoBuffer* buffer);
  static std::vector<std::string> GetRenderers();

  // 当前只有 CWinRenderer（内部再挑 DXVA/PS/SW）
  static void RegisterBuiltinRenderers();
};
} // namespace VIDEOPLAYER
