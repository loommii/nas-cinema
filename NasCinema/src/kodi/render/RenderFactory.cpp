// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）VideoRenderers/RenderFactory.cpp。

#include "RenderFactory.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/render/WinRenderer.h"

#include <map>
#include <mutex>

namespace
{
std::mutex g_mutex;
std::map<std::string, VIDEOPLAYER::CRendererFactory::CreateFn>& Registry()
{
  static std::map<std::string, VIDEOPLAYER::CRendererFactory::CreateFn> registry;
  return registry;
}
} // namespace

void VIDEOPLAYER::CRendererFactory::RegisterRenderer(const std::string& id, CreateFn create)
{
  std::lock_guard<std::mutex> lock(g_mutex);
  Registry()[id] = std::move(create);
}

CBaseRenderer* VIDEOPLAYER::CRendererFactory::CreateRenderer(const std::string& id, CVideoBuffer* buffer)
{
  CreateFn create;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = Registry().find(id);
    if (it == Registry().end())
      return nullptr;
    create = it->second;
  }
  return create ? create(buffer) : nullptr;
}

std::vector<std::string> VIDEOPLAYER::CRendererFactory::GetRenderers()
{
  std::vector<std::string> ids;
  std::lock_guard<std::mutex> lock(g_mutex);
  for (const auto& entry : Registry())
    ids.push_back(entry.first);
  return ids;
}

void VIDEOPLAYER::CRendererFactory::RegisterBuiltinRenderers()
{
  static bool registered = false;
  if (registered)
    return;
  registered = true;

  CWinRenderer::Register();
  CLog::Log(LOGDEBUG, "renderer factory: %zu renderer(s) registered", GetRenderers().size());
}
