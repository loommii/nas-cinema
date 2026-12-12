// SPDX-License-Identifier: AGPL-3.0-or-later
// UI 后端自测 2/2：每类图元出一张 PNG + 单帧耗时。
// 走真实链路：D2D -> B8G8R8A8 中间层 -> CComposePass -> R10G10B10A2 后缓冲。
#define NOMINMAX // 必须先于其他头：contracts/UiTypes.h 用了 std::max，windows.h 宏会拆坏
#include "ui/backend/d2d/D2DDrawContext.h"

#include <windows.h>
#include <d3d11.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
constexpr UINT kWidth = 1920;
constexpr UINT kHeight = 1080;
const wchar_t* kOutDir = L"NasCinema\\selfcheck\\render\\out\\ui-selfcheck";

struct Target
{
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<ID3D11RenderTargetView> rtv;
};

bool CreateTarget(ID3D11Device* device, Target& out)
{
  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = kWidth;
  desc.Height = kHeight;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &out.texture)))
    return false;
  return SUCCEEDED(device->CreateRenderTargetView(out.texture.Get(), nullptr, &out.rtv));
}

bool ReadBackToBgra8(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture,
                     std::vector<uint8_t>& out)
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

  out.resize(static_cast<size_t>(kWidth) * kHeight * 4);
  for (UINT y = 0; y < kHeight; y++)
  {
    const auto* row = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
    for (UINT x = 0; x < kWidth; x++)
    {
      const uint32_t v = *reinterpret_cast<const uint32_t*>(row + x * 4);
      const size_t o = (static_cast<size_t>(y) * kWidth + x) * 4;
      out[o + 0] = static_cast<uint8_t>(((v >> 20) & 0x3FF) >> 2);
      out[o + 1] = static_cast<uint8_t>(((v >> 10) & 0x3FF) >> 2);
      out[o + 2] = static_cast<uint8_t>((v & 0x3FF) >> 2);
      out[o + 3] = static_cast<uint8_t>(((v >> 30) & 0x3) * 85);
    }
  }
  context->Unmap(staging.Get(), 0);
  return true;
}

bool SavePng(const std::wstring& path, std::vector<uint8_t>& bgra)
{
  ComPtr<IWICImagingFactory> wic;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&wic))))
    return false;
  ComPtr<IWICStream> stream;
  if (FAILED(wic->CreateStream(&stream)) ||
      FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)))
    return false;
  ComPtr<IWICBitmapEncoder> encoder;
  if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
      FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)))
    return false;
  ComPtr<IWICBitmapFrameEncode> frame;
  if (FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) ||
      FAILED(frame->SetSize(kWidth, kHeight)))
    return false;
  WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
  if (FAILED(frame->SetPixelFormat(&format)))
    return false;
  if (FAILED(frame->WritePixels(kHeight, kWidth * 4, static_cast<UINT>(bgra.size()), bgra.data())))
    return false;
  return SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

// 测试位图：不透明角块 + 半透明圆盘，缩放/裁剪/透明度都能看出来。
std::shared_ptr<ui::IBitmap> MakeTestBitmap(ui::d2d::CDrawContext& ctx, int size)
{
  std::vector<uint8_t> pixels(static_cast<size_t>(size) * size * 4);
  for (int y = 0; y < size; y++)
  {
    for (int x = 0; x < size; x++)
    {
      const float dx = (x - size * 0.5f) / (size * 0.5f);
      const float dy = (y - size * 0.5f) / (size * 0.5f);
      const bool inside = dx * dx + dy * dy <= 1.0f;
      const bool corner = x < size / 6 && y < size / 6;
      uint8_t* p = &pixels[(static_cast<size_t>(y) * size + x) * 4];
      p[0] = inside ? 240 : 40;
      p[1] = inside ? 160 : 40;
      p[2] = corner ? 255 : (inside ? 60 : 20);
      p[3] = corner ? 255 : (inside ? 200 : 60);
    }
  }
  auto shared = std::make_shared<const std::string>(reinterpret_cast<const char*>(pixels.data()),
                                                    pixels.size());
  ui::ImageBuffer image;
  image.bgra = shared;
  image.width = size;
  image.height = size;
  image.stride = size * 4;
  return ctx.CreateFromBgra(image);
}

struct SampleResult
{
  bool ok;
  uint8_t r, g, b;
};

// 九宫格验证图：168x168 = 4x42，每格一种纯色，
// 才能逐像素检查「四角 1:1」「接缝没有 1 px 混色」。
struct NsTile
{
  int x0, y0, x1, y1;
  uint8_t r, g, b;
  char const* name;
};

constexpr int kNsSlice = 42;
constexpr int kNsSize = kNsSlice * 4;

std::vector<NsTile> NsTiles()
{
  return {
      {0, 0, 42, 42, 255, 0, 0, "TL"},
      {42, 0, 126, 42, 0, 255, 0, "Top"},
      {126, 0, 168, 42, 0, 0, 255, "TR"},
      {0, 42, 42, 126, 255, 255, 0, "Left"},
      {42, 42, 126, 126, 255, 255, 255, "Center"},
      {126, 42, 168, 126, 255, 0, 255, "Right"},
      {0, 126, 42, 168, 0, 255, 255, "BL"},
      {42, 126, 126, 168, 128, 128, 128, "Bottom"},
      {126, 126, 168, 168, 255, 128, 0, "BR"},
  };
}

std::shared_ptr<ui::IBitmap> MakeNineSliceAtlas(ui::d2d::CDrawContext& ctx)
{
  std::vector<uint8_t> pixels(static_cast<size_t>(kNsSize) * kNsSize * 4, 0);
  for (auto const& tile : NsTiles())
  {
    for (int y = tile.y0; y < tile.y1; y++)
    {
      for (int x = tile.x0; x < tile.x1; x++)
      {
        uint8_t* p = &pixels[(static_cast<size_t>(y) * kNsSize + x) * 4];
        p[0] = tile.b;
        p[1] = tile.g;
        p[2] = tile.r;
        p[3] = 255;
      }
    }
  }
  ui::ImageBuffer image;
  image.bgra = std::make_shared<const std::string>(reinterpret_cast<const char*>(pixels.data()),
                                                   pixels.size());
  image.width = kNsSize;
  image.height = kNsSize;
  image.stride = kNsSize * 4;
  return ctx.CreateFromBgra(image);
}

struct Sample
{
  char const* what;
  int x, y;
  uint8_t r, g, b;
};

SampleResult SamplePixel(std::vector<uint8_t> const& bgra, Sample const& s)
{
  const size_t o = (static_cast<size_t>(s.y) * kWidth + s.x) * 4;
  return SampleResult{bgra[o + 2] == s.r && bgra[o + 1] == s.g && bgra[o + 0] == s.b, bgra[o + 2],
                      bgra[o + 1], bgra[o + 0]};
}

using DrawFn = std::function<void(ui::IDrawContext&, ui::IBitmap*)>;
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
    std::printf("FATAL: D3D11CreateDevice hr=0x%08lX\n", static_cast<unsigned long>(hr));
    return 1;
  }

  ui::d2d::CDrawContext ctx;
  // 字体路径按运行目录解析成绝对路径（CreateFontFileReference 对相对路径依赖 cwd，容易踩坑）。
  wchar_t cwd[MAX_PATH] = {};
  GetCurrentDirectoryW(MAX_PATH, cwd);
  const std::wstring uiFont = L"C:\\Windows\\Fonts\\msyh.ttc"; // 仓库没有正文 ttf，用系统 CJK 字体代替
  const std::wstring iconFont = std::wstring(cwd) + L"\\NasCinema\\Assets\\fn\\icon.ttf";
  ctx.SetFontFiles(uiFont, iconFont);
  if (!ctx.Initialize(device.Get(), context.Get()))
  {
    std::printf("FATAL: CDrawContext::Initialize failed\n");
    return 1;
  }

  {
    // 字体自检：MeasureText 宽度为 0 说明 TextFormat 没建起来（字体集合加载失败）
    ui::TextStyle probe;
    probe.size = 32.0f;
    const ui::Size m1 = ctx.MeasureText(L"AB", probe);
    const ui::Size m2 = ctx.MeasureText(L"\u4E2D\u6587", probe);
    std::printf("font probe: latin=%.1fx%.1f cjk=%.1fx%.1f\n", m1.w, m1.h, m2.w, m2.h);
    std::printf("fonts: ui=%ls icon=%ls packaged=%d\n", ctx.UiFamily().c_str(),
                ctx.IconFamily().c_str(), ctx.UsingPackagedFonts() ? 1 : 0);
  }

  CreateDirectoryW(L"NasCinema\\selfcheck\\render\\out", nullptr);
  CreateDirectoryW(kOutDir, nullptr);

  Target target;
  if (!CreateTarget(device.Get(), target))
  {
    std::printf("FATAL: create 10bit target failed\n");
    return 1;
  }

  const auto testBitmap = MakeTestBitmap(ctx, 128);
  if (!testBitmap)
  {
    std::printf("FATAL: CreateFromBgra failed\n");
    return 1;
  }
  const std::shared_ptr<ui::IBitmap> bitmapView = testBitmap;

  int failures = 0;
  auto renderScene = [&](const char* name, DrawFn draw) {
    const ui::d2d::FrameTarget frameTarget{target.texture.Get(), target.rtv.Get(), kWidth, kHeight,
                                           DXGI_FORMAT_R10G10B10A2_UNORM};
    if (!ctx.BeginFrame(frameTarget, 1.0f, 0.0f, 0.0f))
    {
      std::printf("FAIL %-10s BeginFrame\n", name);
      failures++;
      return;
    }
    const float bg[4] = {0.05f, 0.08f, 0.16f, 1.0f};
    context->ClearRenderTargetView(target.rtv.Get(), bg);
    draw(ctx, const_cast<ui::IBitmap*>(bitmapView.get()));
    if (!ctx.EndFrame())
    {
      std::printf("FAIL %-10s EndFrame\n", name);
      failures++;
      return;
    }
    context->Flush();

    std::vector<uint8_t> pixels;
    if (!ReadBackToBgra8(device.Get(), context.Get(), target.texture.Get(), pixels))
    {
      std::printf("FAIL %-10s ReadBack\n", name);
      failures++;
      return;
    }
    const std::wstring path =
        std::wstring(kOutDir) + L"\\scene-" + std::wstring(name, name + std::strlen(name)) + L".png";
    const bool ok = SavePng(path, pixels);
    std::printf("%-4s scene-%s.png\n", ok ? "ok" : "FAIL", name);
    if (!ok)
      failures++;
  };

  using namespace ui;

  renderScene("rect", [](IDrawContext& c, IBitmap*) {
    for (int i = 0; i < 6; i++)
      c.FillRect(Rect{60.0f + i * 300.0f, 60.0f, 240.0f, 160.0f},
                 Color::FromBytes(static_cast<uint8_t>(40 + i * 35), 120, 200));
    c.FillRect(Rect{60.0f, 260.0f, 1740.0f, 40.0f}, Color::FromBytes(255, 255, 255, 90));
  });

  renderScene("rounded", [](IDrawContext& c, IBitmap*) {
    for (int i = 0; i < 5; i++)
      c.FillRoundedRect(Rect{80.0f + i * 340.0f, 100.0f, 280.0f, 380.0f}, 16.0f + i * 8.0f,
                        Color::FromBytes(90, static_cast<uint8_t>(60 + i * 40), 180));
    c.StrokeRoundedRect(Rect{80.0f, 560.0f, 1720.0f, 200.0f}, 24.0f, 4.0f,
                        Color::FromBytes(255, 220, 120));
  });

  renderScene("gradient", [](IDrawContext& c, IBitmap*) {
    c.FillGradientRect(Rect{60.0f, 60.0f, 860.0f, 420.0f}, Color::FromBytes(20, 40, 120),
                       Color::FromBytes(240, 120, 60), Gradient::Vertical);
    c.FillGradientRect(Rect{1000.0f, 60.0f, 860.0f, 420.0f}, Color::FromBytes(20, 40, 120),
                       Color::FromBytes(240, 120, 60), Gradient::Horizontal);
  });

  renderScene("stroke", [](IDrawContext& c, IBitmap*) {
    for (int i = 0; i < 4; i++)
      c.StrokeRect(Rect{80.0f + i * 460.0f, 120.0f, 380.0f, 300.0f}, 2.0f + i * 3.0f,
                   Color::FromBytes(255, static_cast<uint8_t>(200 - i * 40), 90));
    c.DrawLine(Point{80.0f, 520.0f}, Point{1840.0f, 520.0f}, 6.0f, Color::FromBytes(120, 220, 255));
    c.DrawFocusRing(Rect{200.0f, 600.0f, 400.0f, 160.0f}, 18.0f, 3.0f,
                    Color::FromBytes(255, 255, 255));
  });

  renderScene("text", [](IDrawContext& c, IBitmap*) {
    TextStyle big;
    big.size = 64.0f;
    big.weight = 700.0f;
    c.DrawText(L"\u98DE\u725B\u5F71\u89C6 \u00B7 \u4E2D\u6587\u6807\u9898 4K HDR",
               Rect{80.0f, 80.0f, 1760.0f, 90.0f}, big);

    TextStyle body;
    body.size = 36.0f;
    c.DrawText(L"\u5355\u884C\u7701\u7565\u53F7: \u8FD9\u662F\u4E00\u6BB5\u5F88\u957F\u7684\u8BF4\u660E"
               L"\u6587\u5B57\uFF0C\u7528\u6765\u9A8C\u8BC1 Ellipsis \u622A\u65AD",
               Rect{80.0f, 200.0f, 700.0f, 60.0f}, body);

    TextStyle wrap = body;
    wrap.overflow = Overflow::Wrap;
    c.DrawText(L"\u591A\u884C\u6362\u884C: \u8FD9\u4E00\u53E5\u4F1A\u6309 600dip \u5BBD\u5EA6\u81EA\u52A8"
               L"\u6298\u884C\uFF0C\u7528\u6765\u9A8C\u8BC1\u884C\u8DDD\u4E0E\u6BB5\u843D\u6392\u7248\u3002",
               Rect{80.0f, 300.0f, 600.0f, 260.0f}, wrap);

    TextStyle measure;
    measure.size = 30.0f;
    const Size measured = c.MeasureText(L"\u6D4B\u91CF\u6587\u672C", measure);
    std::wstring out;
    c.Ellipsize(L"\u8FD9\u4E00\u6BB5\u4F1A\u88AB Ellipsize \u622A\u65AD\u5230 240 dip", measure, 240.0f,
                out);
    c.DrawText(out, Rect{900.0f, 300.0f, 600.0f, 50.0f}, measure);

    wchar_t info[128] = {};
    swprintf_s(info, L"MeasureText=%.1f x %.1f", measured.w, measured.h);
    TextStyle smallStyle = measure;
    smallStyle.size = 22.0f;
    c.DrawText(std::wstring_view(info), Rect{900.0f, 360.0f, 600.0f, 40.0f}, smallStyle);

    IconStyle icon;
    icon.size = 72.0f;
    c.DrawIcon(L"\uE9BE", Rect{80.0f, 640.0f, 120.0f, 120.0f}, icon);
    c.DrawIcon(L"\uE80F", Rect{240.0f, 640.0f, 120.0f, 120.0f}, icon);
  });

  renderScene("bitmap", [&](IDrawContext& c, IBitmap*) {
    c.DrawBitmap(bitmapView, Rect{80.0f, 80.0f, 256.0f, 256.0f}, Rect{}, 1.0f);
    c.DrawBitmap(bitmapView, Rect{420.0f, 80.0f, 512.0f, 512.0f}, Rect{}, 0.5f);
    c.DrawBitmap(bitmapView, Rect{1000.0f, 80.0f, 300.0f, 300.0f}, Rect{0.0f, 0.0f, 64.0f, 64.0f},
                 1.0f);
    c.DrawNineSlice(bitmapView, Rect{80.0f, 560.0f, 800.0f, 240.0f},
                    Thickness{24.0f, 24.0f, 24.0f, 24.0f}, 0.9f);
  });

  renderScene("stack", [](IDrawContext& c, IBitmap*) {
    c.PushClip(Rect{100.0f, 100.0f, 600.0f, 300.0f});
    for (int i = 0; i < 12; i++)
      c.FillRect(Rect{120.0f + i * 60.0f, 140.0f, 90.0f, 240.0f},
                 Color::FromBytes(static_cast<uint8_t>(60 + i * 15), 200, 120));
    c.PopClip();

    c.PushClipRounded(Rect{800.0f, 100.0f, 500.0f, 300.0f}, 40.0f);
    for (int i = 0; i < 10; i++)
      c.FillRect(Rect{800.0f + i * 55.0f, 100.0f, 120.0f, 300.0f},
                 Color::FromBytes(220, static_cast<uint8_t>(60 + i * 18), 60));
    c.PopClip();

    c.PushTransform(120.0f, 520.0f, 0.5f, Point{0.0f, 0.0f});
    c.PushOpacity(0.5f);
    c.FillRoundedRect(Rect{0.0f, 0.0f, 600.0f, 200.0f}, 20.0f, Color::FromBytes(120, 200, 255));
    c.PopOpacity();
    c.PopTransform();
  });

  // ---- 九宫格：四角 1:1、接缝无 1 px 混色、退化拉伸（t89）----
  const auto atlas = MakeNineSliceAtlas(ctx);
  if (!atlas)
  {
    std::printf("FATAL: nine-slice atlas upload failed\n");
    failures++;
  }
  else
  {
    // 60x60 源：边 < 84 → 实现必须回退成整图拉伸，并打一行 DEBUG
    std::vector<uint8_t> tinyPixels(static_cast<size_t>(60) * 60 * 4);
    for (size_t i = 0; i < tinyPixels.size(); i += 4)
    {
      tinyPixels[i + 0] = 40;   // B
      tinyPixels[i + 1] = 200;  // G
      tinyPixels[i + 2] = 220;  // R
      tinyPixels[i + 3] = 255;  // A
    }
    ui::ImageBuffer tinyImage;
    tinyImage.bgra = std::make_shared<const std::string>(
        reinterpret_cast<const char*>(tinyPixels.data()), tinyPixels.size());
    tinyImage.width = 60;
    tinyImage.height = 60;
    tinyImage.stride = 60 * 4;
    const auto tinyBitmap = ctx.CreateFromBgra(tinyImage);

    const ui::Thickness slices{42.0f, 42.0f, 42.0f, 42.0f};
    renderScene("nineslice", [&](IDrawContext& c, IBitmap*) {
      c.DrawNineSlice(atlas, Rect{80.0f, 80.0f, 300.0f, 180.0f}, slices, 1.0f);
      c.DrawNineSlice(atlas, Rect{420.0f, 80.0f, 336.0f, 336.0f}, slices, 1.0f);
      if (tinyBitmap)
        c.DrawNineSlice(tinyBitmap, Rect{80.0f, 620.0f, 300.0f, 120.0f}, slices, 1.0f);
    });

    const ui::d2d::FrameTarget verifyTarget{target.texture.Get(), target.rtv.Get(), kWidth, kHeight,
                                            DXGI_FORMAT_R10G10B10A2_UNORM};
    if (!ctx.BeginFrame(verifyTarget, 1.0f, 0.0f, 0.0f))
    {
      std::printf("FAIL nineslice BeginFrame\n");
      failures++;
    }
    else
    {
      const float bg[4] = {0.05f, 0.08f, 0.16f, 1.0f};
      context->ClearRenderTargetView(target.rtv.Get(), bg);
      ctx.DrawNineSlice(atlas, Rect{80.0f, 80.0f, 300.0f, 180.0f}, slices, 1.0f);
      ctx.DrawNineSlice(atlas, Rect{420.0f, 80.0f, 336.0f, 336.0f}, slices, 1.0f);
      if (tinyBitmap)
        ctx.DrawNineSlice(tinyBitmap, Rect{80.0f, 620.0f, 300.0f, 120.0f}, slices, 1.0f);
      const bool framed = ctx.EndFrame();
      std::vector<uint8_t> pixels;
      if (!framed || !ReadBackToBgra8(device.Get(), context.Get(), target.texture.Get(), pixels))
      {
        std::printf("FAIL nineslice EndFrame/ReadBack\n");
        failures++;
      }
      else
      {
        const Sample samples[] = {
            {"TL corner", 101, 101, 255, 0, 0},
            {"TR corner", 359, 101, 0, 0, 255},
            {"BL corner", 101, 239, 0, 255, 255},
            {"BR corner", 359, 239, 255, 128, 0},
            {"vseam-top L", 121, 101, 255, 0, 0},
            {"vseam-top R", 122, 101, 0, 255, 0},
            {"vseam-mid L", 121, 170, 255, 255, 0},
            {"vseam-mid R", 122, 170, 255, 255, 255},
            {"hseam-left U", 101, 121, 255, 0, 0},
            {"hseam-left D", 101, 122, 255, 255, 0},
            {"top edge mid", 230, 101, 0, 255, 0},
            {"center", 230, 170, 255, 255, 255},
            {"right edge", 359, 170, 255, 0, 255},
            {"bottom edge", 230, 239, 128, 128, 128},
            {"2x TL corner a", 441, 101, 255, 0, 0},
            {"2x TL corner b", 461, 121, 255, 0, 0},
            {"2x seam right", 482, 101, 0, 255, 0},
            {"degenerate solid", 230, 680, 220, 200, 40},
        };
        std::printf("\n%-16s %-9s %-16s %-16s\n", "sample", "pos", "expect", "actual");
        for (auto const& s : samples)
        {
          const SampleResult got = SamplePixel(pixels, s);
          if (!got.ok)
            failures++;
          char pos[16], expect[24], actual[24];
          std::snprintf(pos, sizeof(pos), "%d,%d", s.x, s.y);
          std::snprintf(expect, sizeof(expect), "(%d,%d,%d)", s.r, s.g, s.b);
          std::snprintf(actual, sizeof(actual), "(%d,%d,%d)", got.r, got.g, got.b);
          std::printf("%-16s %-9s %-16s %-16s%s\n", s.what, pos, expect, actual,
                      got.ok ? "" : "  <-- FAIL");
        }
      }
    }
  }

  // ---- 图标必须走图标字体（t92）----
  // 用豆腐块骗不过去的几条不变量：每个字形格都有墨迹；四个码位产出四张不同的位图
  // （任何未映射码位的豆腐块都长一样）；U+E9BE 用图标字体与用正文字体渲染的结果不同。
  {
    struct CellStat
    {
      int ink;
      unsigned long long hash;
    };
    auto cellStat = [](std::vector<uint8_t> const& pixels, int x0, int y0, int w, int h) {
      int ink = 0;
      unsigned long long hash = 0;
      for (int y = y0; y < y0 + h; y++)
      {
        for (int x = x0; x < x0 + w; x++)
        {
          const size_t o = (static_cast<size_t>(y) * kWidth + x) * 4;
          const int b = pixels[o + 0];
          const int g = pixels[o + 1];
          const int r = pixels[o + 2];
          if (std::abs(r - 12) + std::abs(g - 20) + std::abs(b - 41) > 24)
            ink++;
          hash = hash * 1315423911ull + static_cast<unsigned long long>(r * 3 + g * 5 + b * 7);
        }
      }
      return CellStat{ink, hash};
    };

    const wchar_t* glyphs[4] = {L"\uE9BE", L"\uE93D", L"\uEB08", L"\uEAC5"};
    const char* names[4] = {"U+E9BE", "U+E93D", "U+EB08", "U+EAC5"};
    ui::IconStyle iconStyle;
    iconStyle.size = 96.0f;

    const ui::d2d::FrameTarget iconTarget{target.texture.Get(), target.rtv.Get(), kWidth, kHeight,
                                          DXGI_FORMAT_R10G10B10A2_UNORM};
    renderScene("icons", [&](IDrawContext& c, IBitmap*) {
      for (int i = 0; i < 4; i++)
        c.DrawIcon(glyphs[i], Rect{80.0f + i * 200.0f, 200.0f, 160.0f, 160.0f}, iconStyle);
      // 第 5 格：同一码位用正文字体画（正文字体没有 PUA 字形 -> 方框），作为「方框长什么样」的参照
      TextStyle ref;
      ref.size = 96.0f;
      ref.hAlign = HAlign::Center;
      ref.vAlign = VAlign::Middle;
      ref.overflow = Overflow::Clip;
      c.DrawText(glyphs[0], Rect{80.0f + 4 * 200.0f, 200.0f, 160.0f, 160.0f}, ref);
    });

    if (!ctx.BeginFrame(iconTarget, 1.0f, 0.0f, 0.0f))
    {
      std::printf("FAIL icons BeginFrame\n");
      failures++;
    }
    else
    {
      const float bg[4] = {0.05f, 0.08f, 0.16f, 1.0f};
      context->ClearRenderTargetView(target.rtv.Get(), bg);
      for (int i = 0; i < 4; i++)
        ctx.DrawIcon(glyphs[i], Rect{80.0f + i * 200.0f, 200.0f, 160.0f, 160.0f}, iconStyle);
      TextStyle ref;
      ref.size = 96.0f;
      ref.hAlign = HAlign::Center;
      ref.vAlign = VAlign::Middle;
      ref.overflow = Overflow::Clip;
      ctx.DrawText(glyphs[0], Rect{80.0f + 4 * 200.0f, 200.0f, 160.0f, 160.0f}, ref);
      const bool framed = ctx.EndFrame();
      std::vector<uint8_t> pixels;
      if (!framed || !ReadBackToBgra8(device.Get(), context.Get(), target.texture.Get(), pixels))
      {
        std::printf("FAIL icons EndFrame/ReadBack\n");
        failures++;
      }
      else
      {
        CellStat stats[5];
        for (int i = 0; i < 5; i++)
          stats[i] = cellStat(pixels, 80 + i * 200, 200, 160, 160);

        std::printf("\n%-10s %-8s %-20s\n", "glyph", "ink", "hash");
        for (int i = 0; i < 5; i++)
          std::printf("%-10s %-8d %-20llu%s\n", i < 4 ? names[i] : "ref(ui-font)", stats[i].ink,
                      stats[i].hash, i < 4 ? "" : "  <- tofu reference");

        for (int i = 0; i < 4; i++)
        {
          if (stats[i].ink < 100)
          {
            std::printf("FAIL %s: ink=%d 太少（可能是空格/未绘制）\n", names[i], stats[i].ink);
            failures++;
          }
        }
        for (int i = 0; i < 4; i++)
        {
          for (int j = i + 1; j < 4; j++)
          {
            if (stats[i].hash == stats[j].hash)
            {
              std::printf("FAIL %s 与 %s 渲染结果完全相同（方框特征）\n", names[i], names[j]);
              failures++;
            }
          }
        }
        if (stats[0].hash == stats[4].hash)
        {
          std::printf("FAIL U+E9BE 的图标字体渲染与正文字体（方框）完全相同\n");
          failures++;
        }
        else
        {
          std::printf("ok   U+E9BE 图标字体渲染 != 正文字体渲染（不是方框）\n");
        }

        // 回落路径：另起一个 context，故意不给图标字体 -> 回落 Segoe MDL2 Assets（并打一行 WARN）
        ui::d2d::CDrawContext fallbackCtx;
        wchar_t cwd2[MAX_PATH] = {};
        GetCurrentDirectoryW(MAX_PATH, cwd2);
        fallbackCtx.SetFontFiles(std::wstring(L"C:\\Windows\\Fonts\\msyh.ttc"), L"");
        if (fallbackCtx.Initialize(device.Get(), context.Get()))
        {
          std::printf("fallback ctx: icon family=%ls（应为 Segoe MDL2 Assets）\n",
                      fallbackCtx.IconFamily().c_str());
          const ui::d2d::FrameTarget fbTarget{target.texture.Get(), target.rtv.Get(), kWidth, kHeight,
                                              DXGI_FORMAT_R10G10B10A2_UNORM};
          if (fallbackCtx.BeginFrame(fbTarget, 1.0f, 0.0f, 0.0f))
          {
            context->ClearRenderTargetView(target.rtv.Get(), bg);
            for (int i = 0; i < 4; i++)
              fallbackCtx.DrawIcon(glyphs[i], Rect{80.0f + i * 200.0f, 200.0f, 160.0f, 160.0f},
                                   iconStyle);
            const bool fbFramed = fallbackCtx.EndFrame();
            std::vector<uint8_t> fbPixels;
            if (fbFramed &&
                ReadBackToBgra8(device.Get(), context.Get(), target.texture.Get(), fbPixels))
            {
              int totalInk = 0;
              for (int i = 0; i < 4; i++)
                totalInk += cellStat(fbPixels, 80 + i * 200, 200, 160, 160).ink;
              std::printf("fallback icons total ink=%d（>0 表示回落字体确实画出了东西）\n", totalInk);
              const std::wstring fbPath =
                  std::wstring(kOutDir) + L"\\scene-icons-fallback.png";
              SavePng(fbPath, fbPixels);
              if (totalInk <= 0)
              {
                std::printf("FAIL fallback icons 什么都没画\n");
                failures++;
              }
            }
          }
        }
        else
        {
          std::printf("WARN fallback ctx 初始化失败（跳过回落场景）\n");
        }
      }
    }
  }

  // 单帧耗时：1080p，50 段文字 + 20 张位图。
  const ui::d2d::FrameTarget perfTarget{target.texture.Get(), target.rtv.Get(), kWidth, kHeight,
                                        DXGI_FORMAT_R10G10B10A2_UNORM};
  std::vector<double> samples;
  constexpr int kFrames = 120;
  for (int frame = 0; frame < kFrames; frame++)
  {
    const auto begin = std::chrono::steady_clock::now();
    if (!ctx.BeginFrame(perfTarget, 1.0f, 0.0f, 0.0f))
      break;
    TextStyle style;
    style.size = 28.0f;
    for (int i = 0; i < 50; i++)
      ctx.DrawText(L"\u5217\u8868\u9879\u6587\u672C 04K HDR Sample \u7B2C 03 \u96C6",
                   Rect{80.0f + (i % 2) * 900.0f, 40.0f + (i / 2) * 42.0f, 800.0f, 40.0f}, style);
    for (int i = 0; i < 20; i++)
      ctx.DrawBitmap(bitmapView,
                     Rect{120.0f + (i % 10) * 180.0f, 700.0f + (i / 10) * 170.0f, 160.0f, 150.0f},
                     Rect{}, 1.0f);
    if (!ctx.EndFrame())
      break;
    const auto end = std::chrono::steady_clock::now();
    samples.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
  }
  std::sort(samples.begin(), samples.end());
  double median = 0.0;
  double p95 = 0.0;
  if (!samples.empty())
  {
    median = samples[samples.size() / 2];
    p95 = samples[std::min(samples.size() - 1, static_cast<size_t>(samples.size() * 0.95))];
  }
  std::printf("\nperf: %zu frames, 1080p, 50 text runs + 20 bitmaps; median %.2f ms, p95 %.2f ms, max %.2f ms\n",
              samples.size(), median, p95, samples.empty() ? 0.0 : samples.back());
  std::printf("criterion: median <= 2.00 ms -> %s\n", median <= 2.0 ? "PASS" : "FAIL");
  if (samples.empty() || median > 2.0)
    failures++;

  std::printf("RESULT: %s (failures=%d)\n", failures == 0 ? "PASS" : "FAIL", failures);
  CoUninitialize();
  return failures == 0 ? 0 : 1;
}
