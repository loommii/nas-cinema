// SPDX-License-Identifier: AGPL-3.0-or-later
// UI 后端自测 1/2：10bit 合成正确性（先证明再往下写）。
//
// 目的：证明「D2D 画到 B8G8R8A8 中间层 → 全屏 quad 合成到 R10G10B10A2 后缓冲」不产生色偏。
// 做法：D2D 画若干已知色块 → 合成到 R10G10B10A2 → 回读 → 与期望值逐通道比对（容差 2/255）；
// 同一份中间层再直接合成到 B8G8R8A8 作为对照（模拟「交换链本来就是 8bit」的直画路径）。
// 两张结果都存 PNG，便于人眼复核。
#define NOMINMAX // 先于任何 Windows 头，否则 std::max({...}) 会被宏拆坏
#include "ui/backend/d2d/ComposePass.h"

#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
constexpr UINT kSize = 256;   // 自测用小块即可，合成的数学与尺寸无关
constexpr int kTolerance = 2; // 允许的通道误差（0..255）

struct Patch
{
  const char* name;
  D2D1_COLOR_F color;  // 直色（非预乘），D2D 会自己预乘
  int expectR, expectG, expectB, expectA;
};

std::vector<Patch> MakePatches()
{
  auto c = [](float r, float g, float b, float a) { return D2D1::ColorF(r, g, b, a); };
  return {
      {"white", c(1, 1, 1, 1), 255, 255, 255, 255},
      {"black", c(0, 0, 0, 1), 0, 0, 0, 255},
      {"red", c(1, 0, 0, 1), 255, 0, 0, 255},
      {"green", c(0, 1, 0, 1), 0, 255, 0, 255},
      {"blue", c(0, 0, 1, 1), 0, 0, 255, 255},
      {"gray128", c(0.5f, 0.5f, 0.5f, 1), 128, 128, 128, 255},
      {"white50", c(1, 1, 1, 0.5f), 128, 128, 128, -1}, // 测预乘；A2 只有 2 bit，alpha 不比
  };
}

// R10G10B10A2 的 32 位打包：B 在低 10 位还是 R？按 DXGI 定义：R=bit0..9, G=10..19, B=20..29, A=30..31。
struct Rgba8
{
  int r = 0, g = 0, b = 0, a = 0;
};

Rgba8 Unpack10(uint32_t v)
{
  const uint32_t r10 = v & 0x3FF;
  const uint32_t g10 = (v >> 10) & 0x3FF;
  const uint32_t b10 = (v >> 20) & 0x3FF;
  const uint32_t a2 = (v >> 30) & 0x3;
  auto to8 = [](uint32_t v10) { return static_cast<int>((v10 * 255u + 511u) / 1023u); };
  return Rgba8{to8(r10), to8(g10), to8(b10), static_cast<int>(a2 * 85u)};
}

Rgba8 Unpack8(uint32_t v) // B8G8R8A8_UNORM：低字节是 B，别按 RGBA 读（这里踩过一次红蓝互换）
{
  return Rgba8{static_cast<int>((v >> 16) & 0xFF), static_cast<int>((v >> 8) & 0xFF),
               static_cast<int>(v & 0xFF), static_cast<int>((v >> 24) & 0xFF)};
}

HRESULT SavePng(const wchar_t* path, std::vector<uint8_t>& bgra, UINT width, UINT height)
{
  ComPtr<IWICImagingFactory> wic;
  HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&wic));
  if (FAILED(hr)) return hr;

  ComPtr<IWICStream> stream;
  if (FAILED(hr = wic->CreateStream(&stream))) return hr;
  if (FAILED(hr = stream->InitializeFromFilename(path, GENERIC_WRITE))) return hr;

  ComPtr<IWICBitmapEncoder> encoder;
  if (FAILED(hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) return hr;
  if (FAILED(hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return hr;

  ComPtr<IWICBitmapFrameEncode> frame;
  if (FAILED(hr = encoder->CreateNewFrame(&frame, nullptr))) return hr;
  if (FAILED(hr = frame->Initialize(nullptr))) return hr;
  if (FAILED(hr = frame->SetSize(width, height))) return hr;

  WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
  if (FAILED(hr = frame->SetPixelFormat(&format))) return hr;

  const UINT stride = width * 4;
  if (FAILED(hr = frame->WritePixels(height, stride, static_cast<UINT>(bgra.size()), bgra.data()))) return hr;
  if (FAILED(hr = frame->Commit())) return hr;
  if (FAILED(hr = encoder->Commit())) return hr;
  return S_OK;
}

struct Target
{
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<ID3D11RenderTargetView> rtv;
  ComPtr<ID3D11ShaderResourceView> srv;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

bool CreateTarget(ID3D11Device* device, DXGI_FORMAT format, Target& out)
{
  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = kSize;
  desc.Height = kSize;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = format;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &out.texture)))
    return false;
  if (FAILED(device->CreateRenderTargetView(out.texture.Get(), nullptr, &out.rtv)))
    return false;
  if (FAILED(device->CreateShaderResourceView(out.texture.Get(), nullptr, &out.srv)))
    return false;
  out.format = format;
  return true;
}

bool ReadBack(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture,
              std::vector<uint32_t>& pixels)
{
  D3D11_TEXTURE2D_DESC desc = {};
  texture->GetDesc(&desc);
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;

  ComPtr<ID3D11Texture2D> staging;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging)))
    return false;
  context->CopyResource(staging.Get(), texture);

  D3D11_MAPPED_SUBRESOURCE mapped = {};
  if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
    return false;

  pixels.assign(static_cast<size_t>(kSize) * kSize, 0);
  for (UINT y = 0; y < kSize; y++)
  {
    const auto* row = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
    for (UINT x = 0; x < kSize; x++)
      pixels[static_cast<size_t>(y) * kSize + x] = *reinterpret_cast<const uint32_t*>(row + x * 4);
  }
  context->Unmap(staging.Get(), 0);
  return true;
}

std::vector<uint8_t> ToBgra8(const std::vector<uint32_t>& pixels, DXGI_FORMAT format)
{
  std::vector<uint8_t> out(pixels.size() * 4);
  for (size_t i = 0; i < pixels.size(); i++)
  {
    Rgba8 c = format == DXGI_FORMAT_R10G10B10A2_UNORM ? Unpack10(pixels[i]) : Unpack8(pixels[i]);
    out[i * 4 + 0] = static_cast<uint8_t>(c.b);
    out[i * 4 + 1] = static_cast<uint8_t>(c.g);
    out[i * 4 + 2] = static_cast<uint8_t>(c.r);
    out[i * 4 + 3] = static_cast<uint8_t>(c.a);
  }
  return out;
}

Rgba8 SampleAt(const std::vector<uint32_t>& pixels, DXGI_FORMAT format, int patchIndex, int patchCount)
{
  const int patchW = static_cast<int>(kSize) / patchCount;
  const int cx = patchIndex * patchW + patchW / 2;
  const int cy = static_cast<int>(kSize) / 2;
  const uint32_t v = pixels[static_cast<size_t>(cy) * kSize + cx];
  return format == DXGI_FORMAT_R10G10B10A2_UNORM ? Unpack10(v) : Unpack8(v);
}
} // namespace

int main()
{
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);

  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                      D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels),
                                 D3D11_SDK_VERSION, &device, &level, &context);
  if (FAILED(hr))
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels),
                           D3D11_SDK_VERSION, &device, &level, &context);
  if (FAILED(hr))
  {
    std::printf("FATAL: D3D11CreateDevice 失败 hr=0x%08lX\n", static_cast<unsigned long>(hr));
    return 1;
  }

  ComPtr<ID2D1Factory1> d2dFactory;
  if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2dFactory))))
  {
    std::printf("FATAL: D2D1CreateFactory 失败\n");
    return 1;
  }

  ComPtr<IDXGIDevice> dxgiDevice;
  if (FAILED(device.As(&dxgiDevice)))
  {
    std::printf("FATAL: ID3D11Device -> IDXGIDevice 失败\n");
    return 1;
  }

  ComPtr<ID2D1Device> d2dDevice;
  if (FAILED(d2dFactory->CreateDevice(dxgiDevice.Get(), &d2dDevice)))
  {
    std::printf("FATAL: ID2D1Factory1::CreateDevice 失败\n");
    return 1;
  }

  ComPtr<ID2D1DeviceContext> d2dContext;
  if (FAILED(d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dContext)))
  {
    std::printf("FATAL: CreateDeviceContext 失败\n");
    return 1;
  }

  // 中间层：B8G8R8A8 + 预乘 alpha，D2D 直接以它为渲染目标
  Target intermediate;
  if (!CreateTarget(device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, intermediate))
  {
    std::printf("FATAL: 创建中间纹理失败\n");
    return 1;
  }

  ComPtr<ID2D1Bitmap1> d2dTarget;
  const D2D1_BITMAP_PROPERTIES1 bitmapProps = D2D1::BitmapProperties1(
      D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
  ComPtr<IDXGISurface> surface;
  if (FAILED(intermediate.texture.As(&surface)) ||
      FAILED(d2dContext->CreateBitmapFromDxgiSurface(surface.Get(), &bitmapProps, &d2dTarget)))
  {
    std::printf("FATAL: CreateBitmapFromDxgiSurface 失败\n");
    return 1;
  }

  const std::vector<Patch> patches = MakePatches();
  d2dContext->SetTarget(d2dTarget.Get());
  d2dContext->BeginDraw();
  d2dContext->Clear(D2D1::ColorF(0, 0, 0, 0));
  const float patchW = static_cast<float>(kSize) / static_cast<float>(patches.size());
  for (size_t i = 0; i < patches.size(); i++)
  {
    ComPtr<ID2D1SolidColorBrush> brush;
    d2dContext->CreateSolidColorBrush(patches[i].color, &brush);
    d2dContext->FillRectangle(
        D2D1::RectF(static_cast<float>(i) * patchW, 0.0f, (static_cast<float>(i) + 1.0f) * patchW,
                    static_cast<float>(kSize)),
        brush.Get());
  }
  if (FAILED(d2dContext->EndDraw()))
  {
    std::printf("FATAL: D2D EndDraw 失败\n");
    return 1;
  }
  d2dContext->SetTarget(nullptr);

  // 合成：10bit 与 8bit 两条目标
  ui::d2d::CComposePass compose;
  if (!compose.Initialize(device.Get()))
  {
    std::printf("FATAL: ComposePass 初始化失败\n");
    return 1;
  }

  Target hdr, sdr;
  if (!CreateTarget(device.Get(), DXGI_FORMAT_R10G10B10A2_UNORM, hdr) ||
      !CreateTarget(device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, sdr))
  {
    std::printf("FATAL: 创建合成目标失败\n");
    return 1;
  }

  const float zero[4] = {0, 0, 0, 0};
  context->ClearRenderTargetView(hdr.rtv.Get(), zero);
  context->ClearRenderTargetView(sdr.rtv.Get(), zero);
  compose.Compose(context.Get(), intermediate.srv.Get(), hdr.rtv.Get(), kSize, kSize);
  compose.Compose(context.Get(), intermediate.srv.Get(), sdr.rtv.Get(), kSize, kSize);
  context->Flush();

  std::vector<uint32_t> hdrPixels, sdrPixels;
  ReadBack(device.Get(), context.Get(), hdr.texture.Get(), hdrPixels);
  ReadBack(device.Get(), context.Get(), sdr.texture.Get(), sdrPixels);

  CreateDirectoryW(L"NasCinema\\selfcheck\\render\\out", nullptr);
  CreateDirectoryW(L"NasCinema\\selfcheck\\render\\out\\ui-selfcheck", nullptr);
  // 10bit 结果不落 PNG：WIC 不能把 R10G10B10A2 编成 PNG（实测 hr=S_FALSE、文件根本不生成）。
  // 10bit 的判据是下面的回读数值；PNG 只保存 8bit 直画对照，供人眼比对。
  const auto hdrBgra = ToBgra8(hdrPixels, DXGI_FORMAT_R10G10B10A2_UNORM);
  auto sdrBgra = ToBgra8(sdrPixels, DXGI_FORMAT_B8G8R8A8_UNORM);
  const HRESULT png8 = SavePng(L"NasCinema\\selfcheck\\render\\out\\ui-selfcheck\\composite-8bit.png",
                               sdrBgra, kSize, kSize);

  // ---- 判定 ----
  int failures = 0;
  int maxErr10 = 0;
  int maxErr8 = 0;
  std::printf("%-8s %-18s %-18s %-6s\n", "patch", "expect(RGBA)", "10bit(RGBA)", "err");
  for (size_t i = 0; i < patches.size(); i++)
  {
    const Patch& p = patches[i];
    const Rgba8 got = SampleAt(hdrPixels, DXGI_FORMAT_R10G10B10A2_UNORM, static_cast<int>(i),
                               static_cast<int>(patches.size()));
    const Rgba8 got8 =
        SampleAt(sdrPixels, DXGI_FORMAT_B8G8R8A8_UNORM, static_cast<int>(i), static_cast<int>(patches.size()));

    const int errA = p.expectA < 0 ? 0 : std::abs(got.a - p.expectA);
    const int err = std::max({std::abs(got.r - p.expectR), std::abs(got.g - p.expectG),
                              std::abs(got.b - p.expectB), errA});
    const int err8A = p.expectA < 0 ? 0 : std::abs(got8.a - p.expectA);
    const int err8 = std::max({std::abs(got8.r - p.expectR), std::abs(got8.g - p.expectG),
                               std::abs(got8.b - p.expectB), err8A});
    maxErr10 = std::max(maxErr10, err);
    maxErr8 = std::max(maxErr8, err8);
    if (err > kTolerance)
      failures++;

    char expect[32], got10[32];
    std::snprintf(expect, sizeof(expect), "(%d,%d,%d,%d)", p.expectR, p.expectG, p.expectB, p.expectA);
    std::snprintf(got10, sizeof(got10), "(%d,%d,%d,%d)", got.r, got.g, got.b, got.a);
    std::printf("%-8s %-18s %-18s %-6d   8bit=(%d,%d,%d,%d)\n", p.name, expect, got10, err, got8.r,
                got8.g, got8.b, got8.a);
  }

  std::printf("\nmax channel error: 10bit=%d/255 (容差 %d), 8bit 对照=%d/255\n", maxErr10, kTolerance,
              maxErr8);
  // PNG 写失败必须让测试变红：图丢到别处 / WIC 编码器缺失时也不能假绿（审查抓到过 hr=S_FALSE 仍 PASS）
  if (png8 != S_OK)
  {
    std::printf("png save failed (hr=0x%08lX)\n", static_cast<unsigned long>(png8));
    failures++;
  }
  std::printf("RESULT: %s (failures=%d)\n", failures == 0 ? "PASS" : "FAIL", failures);

  compose.Dispose();
  CoUninitialize();
  return failures == 0 ? 0 : 1;
}
