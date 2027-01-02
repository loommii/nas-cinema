// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers（GPL-2.0-or-later）。
// 源：xbmc/utils/DolbyVisionRpu.h，归类 b（原样复制）。
//
// 两个函数都把 RPU 输出成 HEVC unspecified-62 NAL：NAL 头 + RPU 前缀 + 去掉防竞争字节的 RPU。
// 用途：Xbox/UWP 的 Dolby Vision 渲染效果（CDVDVideoCodecFFmpeg::GetPictureCommon 里
// 发到 VideoPicture::doviRpu，再经 ProcessInfo::WantsDolbyVisionRpu 生效）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace KODI::UTILS::DOLBYVISION
{
/*!
 * \brief Converts the RPU exported by FFmpeg (AV_FRAME_DATA_DOVI_RPU_BUFFER), which lacks the NAL
 * header and still contains emulation prevention bytes.
 */
std::vector<uint8_t> HevcRpuToNal(const uint8_t* data, size_t size);

/*!
 * \brief Extracts the RPU from the ITU-T T.35 metadata OBU of an AV1 temporal unit.
 * \return empty if there is none, or without libdovi
 */
std::vector<uint8_t> ExtractAv1Rpu(const uint8_t* data, size_t size);
} // namespace KODI::UTILS::DOLBYVISION
