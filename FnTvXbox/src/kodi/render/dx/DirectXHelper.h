// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）rendering/dx/DirectXHelper.{h,cpp} 的子集。
// 归类 b：日志里要用的格式名/错误描述与 DIP 换算，全部 inline（没有独立状态）。
#pragma once

#include <d3d11_1.h>
#include <dxgi1_5.h>
#include <windows.h>

#include <cstdio>
#include <string>

namespace DX
{
inline std::string DXGIFormatToString(DXGI_FORMAT format)
{
  switch (format)
  {
    case DXGI_FORMAT_UNKNOWN:
      return "DXGI_FORMAT_UNKNOWN";
    case DXGI_FORMAT_B8G8R8A8_UNORM:
      return "DXGI_FORMAT_B8G8R8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM:
      return "DXGI_FORMAT_R8G8B8A8_UNORM";
    case DXGI_FORMAT_R10G10B10A2_UNORM:
      return "DXGI_FORMAT_R10G10B10A2_UNORM";
    case DXGI_FORMAT_NV12:
      return "DXGI_FORMAT_NV12";
    case DXGI_FORMAT_P010:
      return "DXGI_FORMAT_P010";
    case DXGI_FORMAT_P016:
      return "DXGI_FORMAT_P016";
    case DXGI_FORMAT_R16_UNORM:
      return "DXGI_FORMAT_R16_UNORM";
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
      return "DXGI_FORMAT_R16G16B16A16_FLOAT";
    default:
      break;
  }
  char buf[64];
  std::snprintf(buf, sizeof(buf), "DXGI_FORMAT_%d", static_cast<int>(format));
  return buf;
}

// 日志里「4K 片源在 2K 屏」的对比行用短名，与 kodi.log 的 alignment 一致
inline std::string DXGIFormatToShortString(DXGI_FORMAT format)
{
  switch (format)
  {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
      return "BGRA8";
    case DXGI_FORMAT_R10G10B10A2_UNORM:
      return "RGBA10";
    case DXGI_FORMAT_NV12:
      return "NV12";
    case DXGI_FORMAT_P010:
      return "P010";
    case DXGI_FORMAT_P016:
      return "P016";
    default:
      return DXGIFormatToString(format);
  }
}

inline std::string DXGIColorSpaceTypeToString(DXGI_COLOR_SPACE_TYPE type)
{
  switch (type)
  {
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
      return "RGB_FULL_G22_NONE_P709";
    case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
      return "RGB_FULL_G2084_NONE_P2020";
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020:
      return "YCBCR_STUDIO_G22_LEFT_P2020";
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020:
      return "YCBCR_STUDIO_G2084_LEFT_P2020";
    default:
      break;
  }
  char buf[64];
  std::snprintf(buf, sizeof(buf), "DXGI_COLOR_SPACE_%d", static_cast<int>(type));
  return buf;
}

inline std::string GetErrorDescription(HRESULT hr)
{
  char buf[32];
  std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
  return buf;
}

// PCI 厂商号（Kodi PlatformDefs/win32 头里定义；数值固定，直接写死）
constexpr unsigned PCIV_Intel = 0x8086;
constexpr unsigned PCIV_NVIDIA = 0x10DE;
constexpr unsigned PCIV_AMD = 0x1002;

inline std::string D3D11VideoProcessorFormatSupportToString(D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT support)
{
  switch (support)
  {
    case D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT:
      return "input";
    case D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT:
      return "output";
    default:
      break;
  }
  char buf[64];
  std::snprintf(buf, sizeof(buf), "format support 0x%X", static_cast<unsigned>(support));
  return buf;
}

inline UINT ConvertDipsToPixels(float dips, float dpi)
{
  if (dpi <= 0.0f)
    return static_cast<UINT>(dips);
  return static_cast<UINT>(dips * dpi / 96.0f + 0.5f);
}

inline float ConvertPixelsToDips(UINT pixels, float dpi)
{
  if (dpi <= 0.0f)
    return static_cast<float>(pixels);
  return static_cast<float>(pixels) * 96.0f / dpi;
}
} // namespace DX
