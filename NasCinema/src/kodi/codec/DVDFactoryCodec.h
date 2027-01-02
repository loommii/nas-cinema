// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDCodecs/DVDFactoryCodec.{h,cpp}，归类 b。
//
// 补丁（相对上游）：
//   1. 只保留视频硬解注册表（上游还有 CreateAudioCodec / CreateVideoCodec 的软解选择链，
//      音频解码归 audio 模块）。
//   2. 注册表从按名字的静态 map 改成按名字的静态 vector + 显式 Register：
//      Kodi 在 `CDVDFactoryCodec::CDVDFactoryCodec()` 里静态初始化（`DXVA.cpp:1133`），
//      我们由 App 显式调用 `RegisterHWAccel()`，避免静态初始化顺序问题。
//   3. `IHardwareDecoder` 的 `Release()` 在契约里没有（上游用 `IDVDResourceCounted`），
//      这里直接 `delete`。
#pragma once

#include "kodi/codec/DVDCodecs.h"
#include "kodi/contracts/VideoCodec.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace CDVDFactoryCodec
{
using CreateHWAccelFunc = IHardwareDecoder* (*)(const CDVDStreamInfo& hint, CProcessInfo& processInfo,
                                                AVPixelFormat fmt);

// 对应 DVDFactoryCodec.cpp:139-157（上游是静态 map，这里显式注册）
void RegisterHWAccel(const std::string& name, CreateHWAccelFunc createFunc);
void ClearHWAccels();
// 已注册的硬解名（按注册顺序）
std::vector<std::string> GetHWAccels();

// 按注册顺序挑第一个「自称支持该像素格式」的硬解并创建；全都不行返回 nullptr。
// 对应 DVDFactoryCodec.cpp 的 CreateVideoCodecHWAccel。
IHardwareDecoder* CreateVideoCodecHWAccel(const std::string& name, const CDVDStreamInfo& hint,
                                          CProcessInfo& processInfo, AVPixelFormat fmt);

// 供 `CDVDVideoCodecFFmpeg::GetFormat` 用：对每个候选像素格式依次问注册表。
IHardwareDecoder* CreateVideoCodecHWAccel(const CDVDStreamInfo& hint, CProcessInfo& processInfo,
                                          AVPixelFormat fmt);

// 视频解码器入口（对应 DVDFactoryCodec.cpp 的 CreateVideoCodec）：
// 只有 ffmpeg 软解 + D3D11VA 硬解这一条链，所以直接构造 CDVDVideoCodecFFmpeg。
std::unique_ptr<IVideoCodec> CreateVideoCodec(CDVDStreamInfo& hint, CProcessInfo& processInfo);

// 音频解码器入口（对应 DVDFactoryCodec.cpp:171-214 的 CreateAudioCodec，#142 S3）：
// 直通优先（allowpassthrough && ptStreamType != NULL → CDVDAudioCodecPassthrough），
// 失败/不直通回落 CDVDAudioCodecFFmpeg（软解）。
std::unique_ptr<IAudioCodec> CreateAudioCodec(CDVDStreamInfo& hint,
                                              CProcessInfo& processInfo,
                                              bool allowpassthrough,
                                              bool allowdtshddecode,
                                              CAEStreamInfo::DataType ptStreamType);
} // namespace CDVDFactoryCodec
