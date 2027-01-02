// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。
// 22.0rc2 上游 diff 仅 unique_lock CTAD / 注释拼写 / addon 枚举（我们无 addon），无逻辑变化（#138 S3b）。
// 源：xbmc/cores/VideoPlayer/DVDCodecs/DVDFactoryCodec.cpp，归类 b。补丁见 DVDFactoryCodec.h。

#include "kodi/codec/DVDFactoryCodec.h"

#include "kodi/codec/DVDAudioCodecFFmpeg.h"
#include "kodi/codec/DVDAudioCodecPassthrough.h"
#include "kodi/codec/DVDVideoCodecFFmpeg.h"
#include "kodi/codec/DXVA.h"
#include "kodi/platform/KodiLog.h"

#include <mutex>
#include <utility>

namespace CDVDFactoryCodec
{
namespace
{
struct HWAccelEntry
{
  std::string name;
  CreateHWAccelFunc createFunc;
};

std::vector<HWAccelEntry>& Registry()
{
  // 函数内静态：避免跨编译单元的静态初始化顺序问题（见头文件补丁 2）
  static std::vector<HWAccelEntry> registry;
  return registry;
}

// 【为什么必须有懒初始化】把「注册硬解」交给调用方显式调 CDecoder::Register()
// 时，自测里调了、产品路径忘了调，注册表就是空的 → CreateVideoCodecHWAccel 恒
// 返回 nullptr → GetFormat 的硬解分支永远失败，现象是「ff-h264、硬解=0、
// 硬件缓冲 0」，与「状态机没进 STATE_HW_SINGLE」一模一样（t10 集成时踩到）。
// Kodi 在 DVDFactoryCodec 的构造里做静态注册，从不依赖调用方；这里改成首次访问
// 注册表时自动填一次，语义等价，也不依赖初始化顺序。
void EnsureDefaultsRegistered()
{
  static std::once_flag once;
  std::call_once(once, [] {
    // 只注册 Windows/Xbox 上唯一可用的硬解（DXVA.cpp:1133）
    Registry().push_back({"dxva", &DXVA::CDecoder::Create});
  });
}
} // namespace

void RegisterHWAccel(const std::string& name, CreateHWAccelFunc createFunc)
{
  EnsureDefaultsRegistered();

  auto& registry = Registry();
  for (auto& entry : registry)
  {
    if (entry.name == name)
    {
      entry.createFunc = createFunc;
      return;
    }
  }
  registry.push_back({name, createFunc});
}

void ClearHWAccels()
{
  // 先注册默认项再清空：ClearHWAccels 的语义是恢复默认
  // （自测里想验证「无硬解可用」的路径时会再显式清一次）
  EnsureDefaultsRegistered();
  Registry().clear();
}

std::vector<std::string> GetHWAccels()
{
  EnsureDefaultsRegistered();

  std::vector<std::string> names;
  names.reserve(Registry().size());
  for (const auto& entry : Registry())
    names.push_back(entry.name);
  return names;
}

IHardwareDecoder* CreateVideoCodecHWAccel(const std::string& name, const CDVDStreamInfo& hint,
                                          CProcessInfo& processInfo, AVPixelFormat fmt)
{
  EnsureDefaultsRegistered();

  for (const auto& entry : Registry())
  {
    if (entry.name != name)
      continue;
    return entry.createFunc ? entry.createFunc(hint, processInfo, fmt) : nullptr;
  }
  return nullptr;
}

IHardwareDecoder* CreateVideoCodecHWAccel(const CDVDStreamInfo& hint, CProcessInfo& processInfo,
                                          AVPixelFormat fmt)
{
  EnsureDefaultsRegistered();

  for (const auto& entry : Registry())
  {
    if (!entry.createFunc)
      continue;
    if (IHardwareDecoder* decoder = entry.createFunc(hint, processInfo, fmt))
      return decoder;
  }
  return nullptr;
}

std::unique_ptr<IVideoCodec> CreateVideoCodec(CDVDStreamInfo& hint, CProcessInfo& processInfo)
{
  // 对应上游 CreateVideoCodec：先问硬解工厂，再回落到 ffmpeg 软解。
  // 我们的硬解是在 ffmpeg 的 get_format 回调里协商的（与 Kodi 相同），
  // 所以这里只构造一个 CDVDVideoCodecFFmpeg，它内部会去问注册表。
  auto codec = std::make_unique<CDVDVideoCodecFFmpeg>(processInfo);
  CDVDCodecOptions options;
  if (!codec->Open(hint, options))
  {
    CLog::LogF(LOGERROR, "CDVDFactoryCodec::CreateVideoCodec - failed to open codec");
    return nullptr;
  }
  return codec;
}

// 对应上游 DVDFactoryCodec.cpp:171-214 的 CreateAudioCodec（#142 S3）：
// 参数与判定顺序照上游；本仓没有硬解音频解码器注册表（m_hwAudioCodecs 跳过）。
std::unique_ptr<IAudioCodec> CreateAudioCodec(CDVDStreamInfo& hint,
                                              CProcessInfo& processInfo,
                                              bool allowpassthrough,
                                              bool allowdtshddecode,
                                              CAEStreamInfo::DataType ptStreamType)
{
  CDVDCodecOptions options;

  if (allowpassthrough && ptStreamType != CAEStreamInfo::STREAM_TYPE_NULL)
    options.m_keys.emplace_back("ptstreamtype", std::to_string(static_cast<int>(ptStreamType)));

  if (!allowdtshddecode)
    options.m_keys.emplace_back("allowdtshddecode", "0");

  // 直通优先（上游 :198-205）
  if (allowpassthrough && ptStreamType != CAEStreamInfo::STREAM_TYPE_NULL)
  {
    auto codec = std::make_unique<CDVDAudioCodecPassthrough>(processInfo, ptStreamType);
    if (codec->Open(hint, options))
      return codec;
  }

  auto codec = std::make_unique<CDVDAudioCodecFFmpeg>(processInfo);
  if (!codec->Open(hint, options))
  {
    CLog::LogF(LOGERROR, "CDVDFactoryCodec::CreateAudioCodec - failed to open codec");
    return nullptr;
  }
  return codec;
}
} // namespace CDVDFactoryCodec
