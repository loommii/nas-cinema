// SPDX-License-Identifier: AGPL-3.0-or-later
#define NOMINMAX
#include "ui/backend/d2d/D2DDrawContext.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace ui::d2d
{
namespace
{
// 「本次 DrawText 用图标字体」的调用作用域开关。不给 DrawText 加参数，因为它是 IDrawContext 的
// 虚函数、签名由契约固定，而复制一份排版逻辑又必然分叉（t36 的教训）。thread_local + RAII 保证
// 只影响当前调用，异常/提前 return 也一定复位。
thread_local bool g_useIconFont = false;

struct ScopedIconFont
{
  ScopedIconFont() { g_useIconFont = true; }
  ~ScopedIconFont() { g_useIconFont = false; }
};
D2D1_RECT_F ToD2D(Rect const& r)
{
  return D2D1::RectF(r.x, r.y, r.Right(), r.Bottom());
}

D2D1_COLOR_F ToD2D(Color const& c, float alphaMul)
{
  return D2D1::ColorF(c.r, c.g, c.b, std::clamp(c.a * alphaMul, 0.0f, 1.0f));
}

// 位图句柄：包一层 ID2D1Bitmap；shared_ptr 归零即回收（纹理随 COM 引用释放）。
class CUiBitmap final : public IBitmap
{
public:
  CUiBitmap(ComPtr<ID2D1Bitmap1> bitmap, int width, int height)
      : m_bitmap(std::move(bitmap)), m_width(width), m_height(height)
  {
  }

  int Width() const override { return m_width; }
  int Height() const override { return m_height; }
  ID2D1Bitmap1* Get() const { return m_bitmap.Get(); }

private:
  ComPtr<ID2D1Bitmap1> m_bitmap;
  int m_width = 0;
  int m_height = 0;
};

// DWrite 的裁切省略号：只提供度量，不画东西（glyph 由 DWrite 自己画）。
class CTrailingEllipsis final : public IDWriteInlineObject
{
public:
  HRESULT STDMETHODCALLTYPE Draw(void*, IDWriteTextRenderer*, FLOAT, FLOAT, BOOL, BOOL,
                                 IUnknown*) override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* metrics) override
  {
    if (!metrics)
      return E_POINTER;
    metrics->width = 12.0f;
    metrics->height = 12.0f;
    metrics->baseline = 10.0f;
    metrics->supportsSideways = FALSE;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS* overhangs) override
  {
    if (!overhangs)
      return E_POINTER;
    *overhangs = DWRITE_OVERHANG_METRICS{0.0f, 0.0f, 0.0f, 0.0f};
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetBreakConditions(DWRITE_BREAK_CONDITION* before,
                                               DWRITE_BREAK_CONDITION* after) override
  {
    if (!before || !after)
      return E_POINTER;
    *before = DWRITE_BREAK_CONDITION_NEUTRAL;
    *after = DWRITE_BREAK_CONDITION_NEUTRAL;
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** obj) override
  {
    if (!obj)
      return E_POINTER;
    if (riid == __uuidof(IDWriteInlineObject) || riid == __uuidof(IUnknown))
    {
      *obj = this;
      return S_OK;
    }
    *obj = nullptr;
    return E_NOINTERFACE;
  }
};

// 单文件字体集合加载器（把包内 ttf 注册成可用的 family）。
class CFontFileEnumerator final : public IDWriteFontFileEnumerator
{
public:
  CFontFileEnumerator(IDWriteFactory* factory, std::wstring const& path)
      : m_factory(factory), m_path(path)
  {
  }

  HRESULT STDMETHODCALLTYPE MoveNext(BOOL* hasCurrentFile) override
  {
    if (!hasCurrentFile)
      return E_POINTER;
    *hasCurrentFile = m_done ? FALSE : TRUE;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetCurrentFontFile(IDWriteFontFile** fontFile) override
  {
    if (!fontFile)
      return E_POINTER;
    if (m_done)
      return E_FAIL;
    m_done = true;
    return m_factory->CreateFontFileReference(m_path.c_str(), nullptr, fontFile);
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** obj) override
  {
    if (!obj)
      return E_POINTER;
    if (riid == __uuidof(IDWriteFontFileEnumerator) || riid == __uuidof(IUnknown))
    {
      *obj = this;
      return S_OK;
    }
    *obj = nullptr;
    return E_NOINTERFACE;
  }

private:
  IDWriteFactory* m_factory = nullptr;
  std::wstring m_path;
  bool m_done = false;
};

class CFontFileLoader final : public IDWriteFontCollectionLoader
{
public:
  HRESULT STDMETHODCALLTYPE CreateEnumeratorFromKey(IDWriteFactory* factory, void const* key,
                                                    UINT32 keySize,
                                                    IDWriteFontFileEnumerator** out) override
  {
    if (!factory || !key || keySize < sizeof(wchar_t) || !out)
      return E_INVALIDARG;
    *out = new CFontFileEnumerator(factory, std::wstring(static_cast<wchar_t const*>(key),
                                                         keySize / sizeof(wchar_t)));
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** obj) override
  {
    if (!obj)
      return E_POINTER;
    if (riid == __uuidof(IDWriteFontCollectionLoader) || riid == __uuidof(IUnknown))
    {
      *obj = this;
      return S_OK;
    }
    *obj = nullptr;
    return E_NOINTERFACE;
  }
};

std::wstring FirstFamilyName(IDWriteFontCollection* collection)
{
  if (!collection || collection->GetFontFamilyCount() == 0)
    return {};
  ComPtr<IDWriteFontFamily> family;
  if (FAILED(collection->GetFontFamily(0, &family)))
    return {};
  ComPtr<IDWriteLocalizedStrings> names;
  if (FAILED(family->GetFamilyNames(&names)) || names->GetCount() == 0)
    return {};
  UINT32 index = 0;
  BOOL exists = FALSE;
  names->FindLocaleName(L"en-us", &index, &exists);
  if (!exists)
    index = 0;
  UINT32 length = 0;
  if (FAILED(names->GetStringLength(index, &length)))
    return {};
  std::wstring name(length + 1, L'\0');
  if (FAILED(names->GetString(index, name.data(), length + 1)))
    return {};
  name.resize(length);
  return name;
}
} // namespace

CDrawContext::~CDrawContext() = default;

bool CDrawContext::Initialize(ID3D11Device* device, ID3D11DeviceContext* context)
{
  if (!device || !context)
    return false;
  m_device = device;
  m_context = context;

  if (!m_d2dFactory)
  {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&m_d2dFactory))))
      return false;
  }
  if (!m_dwFactory)
  {
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(m_dwFactory.GetAddressOf()))))
      return false;
  }
  if (!m_ellipsis)
    m_ellipsis.Attach(new CTrailingEllipsis());

  ReloadFonts();
  return EnsureDeviceResources();
}

bool CDrawContext::EnsureDeviceResources()
{
  if (m_d2d)
    return true;
  if (!m_device || !m_d2dFactory)
    return false;

  ComPtr<IDXGIDevice> dxgiDevice;
  if (FAILED(m_device.As(&dxgiDevice)))
    return false;
  if (FAILED(m_d2dFactory->CreateDevice(dxgiDevice.Get(), &m_d2dDevice)))
    return false;
  if (FAILED(m_d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &m_d2d)))
    return false;

  // 文字按目标像素栅格化（不做位图放大）；抗锯齿走灰度，避免 ClearType 在 α 混合层上出彩边。
  m_d2d->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  m_d2d->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

  m_d2d->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &m_brush);

  // t87：compose 失败不许吞。只置 m_composeReady=false 仍 return true 时，
  // 症状是「UI 初始化成功、10bit 路径一片黑」，比直接失败更难查。
  if (!m_composeReady)
  {
    HRESULT composeHr = E_FAIL;
    m_composeReady = m_compose.Initialize(m_device.Get(), &composeHr);
    if (!m_composeReady)
    {
      ComposeLog("[ERROR] compose: 初始化失败 hr=0x%08lX → UI 绘制不可用（10bit 后缓冲需要合成）",
                 static_cast<unsigned long>(composeHr));
      return false;
    }
  }
  return true;
}

void CDrawContext::ReleaseDeviceResources()
{
  m_textFormats.clear();
  m_lineHeights.clear();
  m_layers.clear();
  m_clipKinds.clear();
  m_transforms.clear();
  m_opacities.clear();
  m_opacityMul = 1.0f;
  m_brush.Reset();
  m_intermediateTarget.Reset();
  m_intermediateSrv.Reset();
  m_intermediate.Reset();
  m_intermediateWidth = m_intermediateHeight = 0;
  m_d2d.Reset();
  m_d2dDevice.Reset();
}

void CDrawContext::OnDeviceLost()
{
  if (m_d2d && m_inFrame)
  {
    m_d2d->EndDraw();
    m_inFrame = false;
  }
  m_composeReady = false;
  m_compose.Dispose();
  ReleaseDeviceResources();
}

void CDrawContext::SetFontFiles(std::wstring uiFontPath, std::wstring iconFontPath)
{
  m_uiFontPath = std::move(uiFontPath);
  m_iconFontPath = std::move(iconFontPath);
}

bool CDrawContext::ReloadFonts()
{
  if (!m_dwFactory)
    return false;

  auto loadOne = [this](std::wstring const& path, ComPtr<IDWriteFontCollection>& out,
                        std::wstring& family, wchar_t const* tag) {
    if (path.empty())
      return false;
    ComPtr<IDWriteFontCollectionLoader> loader;
    loader.Attach(new CFontFileLoader());
    HRESULT hr = m_dwFactory->RegisterFontCollectionLoader(loader.Get());
    if (FAILED(hr))
    {
      ComposeLog("[WARN] %ls font 注册加载器失败 hr=0x%08lX", tag, static_cast<unsigned long>(hr));
      return false;
    }
    ComPtr<IDWriteFontCollection> collection;
    hr = m_dwFactory->CreateCustomFontCollection(
        loader.Get(), path.c_str(), static_cast<UINT32>((path.size() + 1) * sizeof(wchar_t)),
        &collection);
    m_dwFactory->UnregisterFontCollectionLoader(loader.Get());
    if (FAILED(hr) || !collection)
    {
      ComposeLog("[WARN] %ls font 建集合失败 hr=0x%08lX path=%ls", tag, static_cast<unsigned long>(hr),
                 path.c_str());
      return false;
    }
    std::wstring name = FirstFamilyName(collection.Get());
    if (name.empty())
    {
      ComposeLog("[WARN] %ls font 集合里没有 family（%u 个）path=%ls", tag,
                 collection->GetFontFamilyCount(), path.c_str());
      return false;
    }
    out = collection;
    family = std::move(name);
    return true;
  };

  // 加载失败不致命：回落系统字体，保证「字体缺失」不会让整个 UI 画不出来。
  if (!loadOne(m_uiFontPath, m_uiFonts, m_uiFamily, L"ui"))
  {
    m_uiFonts.Reset();
    m_uiFamily = L"Segoe UI";
    ComposeLog("[WARN] ui font 未加载（%ls），回落 Segoe UI", m_uiFontPath.empty() ? L"未指定" : m_uiFontPath.c_str());
  }
  if (!loadOne(m_iconFontPath, m_iconFonts, m_iconFamily, L"icon"))
  {
    m_iconFonts.Reset();
    m_iconFamily = L"Segoe MDL2 Assets";
    // 回落不是静默：PUA 码位在回落字体里也可能缺字形（→ 方框），日志必须能看出来走过这条路。
    ComposeLog("[WARN] icon font 未加载（%ls），回落 Segoe MDL2 Assets；图标可能显示为方框",
               m_iconFontPath.empty() ? L"未指定" : m_iconFontPath.c_str());
  }
  else
  {
    ComposeLog("字体：图标字体已加载（family=%ls）", m_iconFamily.c_str());
  }
  m_textFormats.clear();
  m_lineHeights.clear();
  return true;
}

bool CDrawContext::EnsureIntermediate(uint32_t width, uint32_t height)
{
  if (m_intermediate && m_intermediateWidth == width && m_intermediateHeight == height &&
      m_intermediateTarget)
    return true;

  m_intermediateTarget.Reset();
  m_intermediateSrv.Reset();
  m_intermediate.Reset();

  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = width;
  desc.Height = height;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_intermediate)))
    return false;
  if (FAILED(m_device->CreateShaderResourceView(m_intermediate.Get(), nullptr, &m_intermediateSrv)))
    return false;

  ComPtr<IDXGISurface> surface;
  if (FAILED(m_intermediate.As(&surface)))
    return false;
  const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
      D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
  if (FAILED(m_d2d->CreateBitmapFromDxgiSurface(surface.Get(), &props, &m_intermediateTarget)))
    return false;

  m_intermediateWidth = width;
  m_intermediateHeight = height;
  return true;
}

bool CDrawContext::BeginFrame(FrameTarget const& target, float designScale, float offsetX,
                              float offsetY)
{
  if (!target.texture || !target.rtv || target.width == 0 || target.height == 0)
    return false;
  m_frameLock = std::unique_lock<std::recursive_mutex>(m_d2dMutex);
  if (!EnsureDeviceResources())
  {
    m_frameLock.unlock();
    return false;
  }

  m_baseTransform = D2D1::Matrix3x2F::Scale(designScale, designScale) *
                    D2D1::Matrix3x2F::Translation(offsetX, offsetY);
  m_transforms.clear();
  m_clipKinds.clear();
  m_opacities.clear();
  m_opacityMul = 1.0f;

  // 8bit 后缓冲：直接以它为 D2D 目标，省掉中间层与一次全屏采样
  m_directToBackBuffer = target.format == DXGI_FORMAT_B8G8R8A8_UNORM;
  ComPtr<IDXGISurface> surface;
  ComPtr<ID2D1Bitmap1> d2dTarget;

  if (m_directToBackBuffer)
  {
    if (FAILED(target.texture->QueryInterface(IID_PPV_ARGS(&surface))))
      return false;
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    if (FAILED(m_d2d->CreateBitmapFromDxgiSurface(surface.Get(), &props, &d2dTarget)))
      return false;
    m_previousTarget = d2dTarget; // 保活到 EndFrame
    m_d2d->SetTarget(d2dTarget.Get());
  }
  else
  {
    if (!EnsureIntermediate(target.width, target.height))
      return false;
    m_d2d->SetTarget(m_intermediateTarget.Get());
  }

  m_target = target;
  m_d2d->SetTransform(m_baseTransform);
  m_d2d->BeginDraw();
  // 清屏有两种语义，别混：
  //   · 直画后缓冲（8bit/PC）：绝不能清，视频层已经先画在同一张后缓冲上；
  //   · 走中间层（10bit/主机）：必须每帧清成透明。中间层是独立的 UI 层，
  //     留着上一帧的内容就等于把上一次桌面态的整页 UI 盖到视频上（t104：
  //     合成结果里一直是"桌面 + HUD"，视频永远看不见，且画面定格在进入播放页那一刻）。
  if (!m_directToBackBuffer || target.clearToTransparent)
    m_d2d->Clear(D2D1::ColorF(0, 0, 0, 0));
  m_inFrame = true;
  return true;
}

bool CDrawContext::EndFrame()
{
  // 提前返回也要放锁：帧锁在 BeginFrame 取、在这里放，漏一条路径就会永久死锁。
  struct UnlockOnExit
  {
    std::unique_lock<std::recursive_mutex>& lock;
    ~UnlockOnExit() { if (lock.owns_lock()) lock.unlock(); }
  } unlockGuard{m_frameLock};

  if (!m_inFrame || !m_d2d)
    return false;

  // 未配对的 push 说明调用方有 bug：记断言但保证能退出，不把进程带崩。
  assert(m_clipKinds.empty());
  assert(m_transforms.empty());
  assert(m_opacities.empty());
  while (!m_clipKinds.empty())
    PopClip();
  while (!m_transforms.empty())
    PopTransform();
  while (!m_opacities.empty())
    PopOpacity();

  const HRESULT hr = m_d2d->EndDraw();
  m_d2d->SetTarget(nullptr);
  m_previousTarget.Reset();
  m_inFrame = false;
  if (FAILED(hr))
    return false;

  if (!m_directToBackBuffer)
  {
    if (!m_composeReady || !m_target.rtv || !m_intermediateSrv)
      return false;
    if (!m_compose.Compose(m_context.Get(), m_intermediateSrv.Get(), m_target.rtv, m_target.width,
                           m_target.height))
      return false;
  }
  return true;
}

// ---------------- 栈 ----------------

void CDrawContext::PushClip(Rect const& r)
{
  if (!m_d2d || r.IsEmpty())
    return;
  m_d2d->PushAxisAlignedClip(ToD2D(r), D2D1_ANTIALIAS_MODE_ALIASED);
  m_clipKinds.push_back(0);
}

void CDrawContext::PushClipRounded(Rect const& r, float radius)
{
  if (!m_d2d || r.IsEmpty())
    return;
  if (radius <= 0.0f)
  {
    PushClip(r);
    return;
  }

  ComPtr<ID2D1Layer> layer;
  if (FAILED(m_d2d->CreateLayer(nullptr, &layer)))
    return;
  const float rr = std::min(radius, std::min(r.w, r.h) * 0.5f);
  const D2D1_ROUNDED_RECT rounded = D2D1::RoundedRect(ToD2D(r), rr, rr);

  // LayerParameters 的 mask 要 ID2D1Geometry（不是 rounded rect），且 PushLayer 期间必须保活
  ComPtr<ID2D1RoundedRectangleGeometry> geometry;
  if (!m_d2dFactory || FAILED(m_d2dFactory->CreateRoundedRectangleGeometry(rounded, &geometry)))
    return;
  const D2D1_LAYER_PARAMETERS params =
      D2D1::LayerParameters(D2D1::InfiniteRect(), geometry.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  m_d2d->PushLayer(params, layer.Get());
  m_layers.push_back(layer);
  m_clipGeometry.push_back(geometry);
  m_clipKinds.push_back(1);
}

void CDrawContext::PopClip()
{
  if (!m_d2d || m_clipKinds.empty())
  {
    assert(false && "PopClip 与 PushClip 不配对");
    return;
  }
  const uint8_t kind = m_clipKinds.back();
  m_clipKinds.pop_back();
  if (kind == 1)
  {
    m_d2d->PopLayer();
    if (!m_layers.empty())
      m_layers.pop_back();
    if (!m_clipGeometry.empty())
      m_clipGeometry.pop_back();
  }
  else
  {
    m_d2d->PopAxisAlignedClip();
  }
}

void CDrawContext::PushTransform(float translateX, float translateY, float scale, Point const& origin)
{
  if (!m_d2d)
    return;
  D2D1_MATRIX_3X2_F current;
  m_d2d->GetTransform(&current);
  m_transforms.push_back(current);

  const D2D1_MATRIX_3X2_F delta =
      D2D1::Matrix3x2F::Translation(translateX, translateY) *
      D2D1::Matrix3x2F::Scale(scale, scale, D2D1::Point2F(origin.x, origin.y));
  // delta 先、基础变换后：屏给的平移/缩放（滚动偏移、聚焦放大的中心点）都是设计画布坐标，
  // 必须先在设计空间生效，再走 letterbox（等比例缩放 + 居中偏移）。反过来写（current * delta）
  // 会把设计坐标当成设备坐标用，窗口不是 16:9 时滚动距离与放大中心都会偏。
  m_d2d->SetTransform(delta * current);
}

void CDrawContext::PopTransform()
{
  if (!m_d2d || m_transforms.empty())
  {
    assert(false && "PopTransform 与 PushTransform 不配对");
    return;
  }
  m_d2d->SetTransform(m_transforms.back());
  m_transforms.pop_back();
}

void CDrawContext::PushRotate(float radians, Point const& origin)
{
  if (!m_d2d)
    return;
  D2D1_MATRIX_3X2_F current;
  m_d2d->GetTransform(&current);
  m_transforms.push_back(current);

  // 与 PushTransform 同一顺序约束：delta 先在设计画布空间生效，再乘基础 letterbox 变换。
  const D2D1_MATRIX_3X2_F delta =
      D2D1::Matrix3x2F::Rotation(radians * 180.0f / 3.14159265358979323846f,
                                 D2D1::Point2F(origin.x, origin.y));
  m_d2d->SetTransform(delta * current);
}

void CDrawContext::PopRotate() { PopTransform(); }

void CDrawContext::PushOpacity(float opacity)
{
  m_opacities.push_back(m_opacityMul);
  m_opacityMul *= std::clamp(opacity, 0.0f, 1.0f);
}

void CDrawContext::PopOpacity()
{
  if (m_opacities.empty())
  {
    assert(false && "PopOpacity 与 PushOpacity 不配对");
    return;
  }
  m_opacityMul = m_opacities.back();
  m_opacities.pop_back();
}

float CDrawContext::EffectiveAlpha(float styleAlpha) const
{
  return std::clamp(styleAlpha * m_opacityMul, 0.0f, 1.0f);
}

ID2D1SolidColorBrush* CDrawContext::BrushFor(Color const& c, float extraAlpha)
{
  if (!m_brush)
    return nullptr;
  m_brush->SetColor(ToD2D(c, extraAlpha * m_opacityMul));
  return m_brush.Get();
}

// ---------------- 图元 ----------------

void CDrawContext::FillRect(Rect const& r, Color const& c)
{
  if (!m_d2d || r.IsEmpty())
    return;
  if (auto* brush = BrushFor(c))
    m_d2d->FillRectangle(ToD2D(r), brush);
}

void CDrawContext::FillRoundedRect(Rect const& r, float radius, Color const& c)
{
  if (!m_d2d || r.IsEmpty())
    return;
  if (radius <= 0.0f)
  {
    FillRect(r, c);
    return;
  }
  if (auto* brush = BrushFor(c))
  {
    const float rr = std::min(radius, std::min(r.w, r.h) * 0.5f);
    m_d2d->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(r), rr, rr), brush);
  }
}

void CDrawContext::StrokeRect(Rect const& r, float width, Color const& c)
{
  if (!m_d2d || r.IsEmpty() || width <= 0.0f)
    return;
  if (auto* brush = BrushFor(c))
  {
    // 描边居中：向外扩半个线宽，视觉上贴合「框住这个矩形」的直觉（与 C# 版 Border 一致）
    const float half = width * 0.5f;
    m_d2d->DrawRectangle(D2D1::RectF(r.x - half, r.y - half, r.Right() + half, r.Bottom() + half),
                         brush, width);
  }
}

void CDrawContext::StrokeRoundedRect(Rect const& r, float radius, float width, Color const& c)
{
  if (!m_d2d || r.IsEmpty() || width <= 0.0f)
    return;
  if (radius <= 0.0f)
  {
    StrokeRect(r, width, c);
    return;
  }
  if (auto* brush = BrushFor(c))
  {
    const float half = width * 0.5f;
    const float rr = std::min(radius, std::min(r.w, r.h) * 0.5f);
    m_d2d->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(r.x - half, r.y - half, r.Right() + half, r.Bottom() + half),
                          rr, rr),
        brush, width);
  }
}

void CDrawContext::FillGradientRect(Rect const& r, Color const& from, Color const& to, Gradient dir)
{
  if (!m_d2d || r.IsEmpty())
    return;

  D2D1_GRADIENT_STOP stops[2] = {{0.0f, ToD2D(from, m_opacityMul)},
                                 {1.0f, ToD2D(to, m_opacityMul)}};
  ComPtr<ID2D1GradientStopCollection> collection;
  if (FAILED(m_d2d->CreateGradientStopCollection(stops, 2, &collection)))
    return;

  const D2D1_POINT_2F p0 = dir == Gradient::Vertical ? D2D1::Point2F(r.x, r.y)
                                                    : D2D1::Point2F(r.x, r.y);
  const D2D1_POINT_2F p1 = dir == Gradient::Vertical ? D2D1::Point2F(r.x, r.Bottom())
                                                     : D2D1::Point2F(r.Right(), r.y);
  ComPtr<ID2D1LinearGradientBrush> brush;
  if (FAILED(m_d2d->CreateLinearGradientBrush(
          D2D1::LinearGradientBrushProperties(p0, p1), collection.Get(), &brush)))
    return;
  m_d2d->FillRectangle(ToD2D(r), brush.Get());
}

void CDrawContext::FillGradientRect3(Rect const& r, Color const& start, Color const& center,
                                     Color const& end, Gradient dir)
{
  if (!m_d2d || r.IsEmpty())
    return;

  D2D1_GRADIENT_STOP stops[3] = {{0.0f, ToD2D(start, m_opacityMul)},
                                 {0.5f, ToD2D(center, m_opacityMul)},
                                 {1.0f, ToD2D(end, m_opacityMul)}};
  ComPtr<ID2D1GradientStopCollection> collection;
  if (FAILED(m_d2d->CreateGradientStopCollection(stops, 3, &collection)))
    return;

  const D2D1_POINT_2F p0 = D2D1::Point2F(r.x, r.y);
  const D2D1_POINT_2F p1 = dir == Gradient::Vertical ? D2D1::Point2F(r.x, r.Bottom())
                                                     : D2D1::Point2F(r.Right(), r.y);
  ComPtr<ID2D1LinearGradientBrush> brush;
  if (FAILED(m_d2d->CreateLinearGradientBrush(
          D2D1::LinearGradientBrushProperties(p0, p1), collection.Get(), &brush)))
    return;
  m_d2d->FillRectangle(ToD2D(r), brush.Get());
}

void CDrawContext::DrawLine(Point const& a, Point const& b, float width, Color const& c)
{
  if (!m_d2d || width <= 0.0f)
    return;
  if (auto* brush = BrushFor(c))
    m_d2d->DrawLine(D2D1::Point2F(a.x, a.y), D2D1::Point2F(b.x, b.y), brush, width);
}

void CDrawContext::DrawFocusRing(Rect const& r, float radius, float width, Color const& c)
{
  if (!m_d2d || r.IsEmpty())
    return;
  // 焦点框统一做法：外扩 2px 起两道（外浅内深）——「一处改、全站一致」
  const float w = width > 0.0f ? width : 3.0f;
  const Rect outer = r.Inset(-w, -w, -w, -w);
  StrokeRoundedRect(outer, radius > 0.0f ? radius + w : w, w, c);
}

// ---------------- 文本 ----------------

IDWriteTextFormat* CDrawContext::GetTextFormat(TextStyle const& style, bool icon)
{
  const TextKey key{style.size, style.weight, static_cast<int>(style.hAlign),
                    static_cast<int>(style.vAlign), static_cast<int>(style.overflow), icon};
  auto it = m_textFormats.find(key);
  if (it != m_textFormats.end())
    return it->second.Get();
  if (!m_dwFactory)
    return nullptr;

  const std::wstring& family = icon ? m_iconFamily : m_uiFamily;
  IDWriteFontCollection* collection = icon ? m_iconFonts.Get() : m_uiFonts.Get();

  ComPtr<IDWriteTextFormat> format;
  if (FAILED(m_dwFactory->CreateTextFormat(family.c_str(), collection,
                                           static_cast<DWRITE_FONT_WEIGHT>(
                                               std::clamp<int>(static_cast<int>(style.weight), 100, 900)),
                                           DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                           style.size, L"zh-cn", &format)))
    return nullptr;

  switch (style.hAlign)
  {
    case HAlign::Center:
      format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
      break;
    case HAlign::Right:
      format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
      break;
    case HAlign::Stretch:
      format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_JUSTIFIED);
      break;
    default:
      format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
      break;
  }
  switch (style.vAlign)
  {
    case VAlign::Middle:
      format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      break;
    case VAlign::Bottom:
      format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_FAR);
      break;
    case VAlign::Stretch:
      format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      break;
    default:
      format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
      break;
  }
  format->SetWordWrapping(style.overflow == Overflow::Wrap ? DWRITE_WORD_WRAPPING_WRAP
                                                          : DWRITE_WORD_WRAPPING_NO_WRAP);
  if (style.overflow == Overflow::Ellipsis && m_ellipsis)
  {
    const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    format->SetTrimming(&trimming, m_ellipsis.Get());
  }
  // lineHeight > 0：按像素绝对行高排（官方 TextView 的「字号 × 倍数」口径，DWrite 的
  // UNIFORM 就是每行精确 lineSpacing 像素）；否则走 PROPORTIONAL 倍数（自然行高 × 倍数）。
  // PROPORTIONAL 的倍数不能传像素（size*1.2 会把行高放大到 30 多倍，文字被裁到框外）。
  if (style.lineHeight > 0.0f)
  {
    format->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, style.lineHeight,
                           style.lineHeight * 0.8f);
  }
  else
  {
    const float lineSpacingFactor = style.lineSpacing > 0.1f ? style.lineSpacing : 1.2f;
    format->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, lineSpacingFactor,
                           lineSpacingFactor * 0.8f);
  }

  auto* raw = format.Get();
  m_textFormats.emplace(key, std::move(format));
  return raw;
}

void CDrawContext::DrawText(std::wstring_view text, Rect const& box, TextStyle const& style)
{
  if (!m_d2d || text.empty() || box.IsEmpty())
    return;
  IDWriteTextFormat* format = GetTextFormat(style, g_useIconFont); // 图标走 m_iconFamily/m_iconFonts
  if (!format)
    return;

  ComPtr<IDWriteTextLayout> layout;
  if (FAILED(m_dwFactory->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), format,
                                           box.w, box.h, &layout)))
    return;

  // 对齐完全交给 TextFormat（layout 的框就是 box），这里只给出左上角，
  // 否则「format 内对齐 + 手动偏移」会双重位移（踩过一次）。
  if (auto* brush = BrushFor(style.color))
    m_d2d->DrawTextLayout(D2D1::Point2F(box.x, box.y), layout.Get(), brush,
                          D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void CDrawContext::DrawIcon(std::wstring_view glyph, Rect const& box, IconStyle const& style)
{
  if (!m_d2d || glyph.empty() || box.IsEmpty())
    return;
  TextStyle textStyle;
  textStyle.size = style.size;
  textStyle.weight = 400.0f;
  textStyle.color = style.color;
  textStyle.hAlign = HAlign::Center;
  textStyle.vAlign = VAlign::Middle;
  textStyle.overflow = Overflow::Clip;
  // 字形按 box 居中排版并 CLIP，box 比行高矮就会裁掉字形顶部（不是移位，是真裁掉）。
  // 调用方的框通常只表达「图标占多大」，所以这里按实测行高把框纵向撑开，中心不变：
  // 换字号、换字体（TrimIcons 缺失回落 Segoe MDL2）、换分辨率都不用改调用点。
  Rect draw = box;
  const float lineHeight = LineHeightFor(textStyle, true);
  if (lineHeight > draw.h)
  {
    const float grow = (lineHeight - draw.h) * 0.5f;
    draw.y -= grow;
    draw.h += grow * 2.0f;
  }
  // 图标字体：PUA 码位在正文字体里没有字形（会画成方框），必须走 m_iconFamily。
  const ScopedIconFont useIconFont;
  DrawText(glyph, draw, textStyle);
}

float CDrawContext::LineHeightFor(TextStyle const& style, bool icon)
{
  const TextKey key{style.size, style.weight, static_cast<int>(style.hAlign),
                    static_cast<int>(style.vAlign), static_cast<int>(style.overflow), icon,
                    style.lineSpacing, style.lineHeight};
  auto it = m_lineHeights.find(key);
  if (it != m_lineHeights.end()) return it->second;
  float height = 0.0f;
  if (IDWriteTextFormat* format = GetTextFormat(style, icon))
  {
    ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(m_dwFactory->CreateTextLayout(L" ", 1, format, 4096.0f, 4096.0f, &layout)))
    {
      DWRITE_TEXT_METRICS metrics{};
      if (SUCCEEDED(layout->GetMetrics(&metrics))) height = metrics.height;
    }
  }
  m_lineHeights.emplace(key, height);
  return height;
}

Size CDrawContext::MeasureText(std::wstring_view text, TextStyle const& style)
{
  // 纯函数：不依赖调用顺序、不缓存结果（框架按 (text, style, width) 缓存）
  if (!m_dwFactory)
    return Size{};
  TextStyle noWrap = style;
  noWrap.overflow = Overflow::Clip;
  IDWriteTextFormat* format = GetTextFormat(noWrap, false);
  if (!format)
    return Size{};

  ComPtr<IDWriteTextLayout> layout;
  if (FAILED(m_dwFactory->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), format,
                                           4096.0f, 4096.0f, &layout)))
    return Size{};
  DWRITE_TEXT_METRICS metrics{};
  layout->GetMetrics(&metrics);
  return Size{metrics.widthIncludingTrailingWhitespace, metrics.height};
}

void CDrawContext::Ellipsize(std::wstring_view text, TextStyle const& style, float width,
                             std::wstring& out)
{
  out.clear();
  if (width <= 0.0f || text.empty())
    return;

  const std::wstring_view kEllipsis = L"\u2026";
  // 二分前缀长度：MeasureText 是纯函数，直接量
  size_t lo = 0;
  size_t hi = text.size();
  std::wstring probe;
  while (lo < hi)
  {
    const size_t mid = (lo + hi + 1) / 2;
    probe.assign(text.substr(0, mid));
    probe += kEllipsis;
    if (MeasureText(probe, style).w <= width)
      lo = mid;
    else
      hi = mid - 1;
  }
  out.assign(text.substr(0, lo));
  if (lo < text.size())
    out += kEllipsis;
}

// ---------------- 位图 ----------------

void CDrawContext::DrawBitmap(std::shared_ptr<IBitmap> const& bmp, Rect const& dst, Rect const& src,
                              float opacity)
{
  if (!m_d2d || !bmp || dst.IsEmpty())
    return;
  auto* mine = dynamic_cast<CUiBitmap*>(bmp.get());
  if (!mine || !mine->Get())
    return;

  D2D1_RECT_F srcRect = D2D1::RectF(0.0f, 0.0f, static_cast<float>(bmp->Width()),
                                    static_cast<float>(bmp->Height()));
  if (!src.IsEmpty())
    srcRect = D2D1::RectF(src.x, src.y, src.Right(), src.Bottom());

  // opacity 之前被写死成 1.0f（DrawNineSlice 的 0.9 之类其实没生效）；这里按「图元 opacity × 栈 opacity」算。
  const float alpha = std::clamp(opacity * m_opacityMul, 0.0f, 1.0f);
  m_d2d->DrawBitmap(mine->Get(), ToD2D(dst), alpha, D2D1_INTERPOLATION_MODE_LINEAR, &srcRect);
}

void CDrawContext::DrawNineSlice(std::shared_ptr<IBitmap> const& bmp, Rect const& dst,
                                 Thickness const& srcSlices, float opacity)
{
  if (!m_d2d || !bmp || dst.IsEmpty())
    return;
  auto* mine = dynamic_cast<CUiBitmap*>(bmp.get());
  if (!mine || !mine->Get())
    return;

  const float sw = static_cast<float>(bmp->Width());
  const float sh = static_cast<float>(bmp->Height());
  const float l = std::max(0.0f, srcSlices.left);
  const float t = std::max(0.0f, srcSlices.top);
  const float r = std::max(0.0f, srcSlices.right);
  const float b = std::max(0.0f, srcSlices.bottom);

  // 退化判据：源或目标任一边放不下两侧切片（2×42=84 px）→ 整图拉伸。
  // 必须打一行 DEBUG：静默出错最难查（t87 的教训），这里明确写明退化原因与尺寸。
  const bool degenerate = l + r <= 0.0f || t + b <= 0.0f || sw < l + r || sh < t + b ||
                          dst.w < l + r || dst.h < t + b;
  if (degenerate)
  {
    ComposeLog("[DEBUG] nineslice: 退化整图拉伸 src=%gx%g slice=%.0f/%.0f/%.0f/%.0f dst=%gx%g",
               sw, sh, l, t, r, b, dst.w, dst.h);
    DrawBitmap(bmp, dst, Rect{}, opacity);
    return;
  }

  // 九宫格：列/行边界都只算一次，相邻两格共用同一个边界值 —— 各算一次会因浮点误差错开半像素，
  // 那正是「接缝 1px 亮线」的典型成因。
  const float sx[4] = {0.0f, l, sw - r, sw};
  const float sy[4] = {0.0f, t, sh - b, sh};
  const float dx[4] = {dst.x, dst.x + l, dst.Right() - r, dst.Right()};
  const float dy[4] = {dst.y, dst.y + t, dst.Bottom() - b, dst.Bottom()};

  const float alpha = std::clamp(opacity * m_opacityMul, 0.0f, 1.0f);

  // 关抗锯齿：相邻格共享边界，抗锯齿会把两格颜色混在该像素上，看起来就是一条 1px 亮/暗线。
  const D2D1_ANTIALIAS_MODE oldAa = m_d2d->GetAntialiasMode();
  m_d2d->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
  for (int row = 0; row < 3; row++)
  {
    for (int col = 0; col < 3; col++)
    {
      const float sx0 = sx[col];
      const float sx1 = sx[col + 1];
      const float sy0 = sy[row];
      const float sy1 = sy[row + 1];
      const float dxl = dx[col];
      const float dxr = dx[col + 1];
      const float dyt = dy[row];
      const float dyb = dy[row + 1];
      if (sx1 <= sx0 || sy1 <= sy0 || dxr <= dxl || dyb <= dyt)
        continue;

      // 四角：源切片 == 目标尺寸（1:1），最近邻 —— 像素与源图严格一致，不插值不糊边。
      // 边与中心：拉伸方向用线性，但源矩形要内缩半个纹素：线性采样在切片边界会取到隔壁
      // 切片的像素（实测红角与绿边交界处得到 (78,177,0)，就是一条 1px 混色接缝）。
      const bool isCorner = (row != 1) && (col != 1);
      float isx0 = sx0;
      float isx1 = sx1;
      float isy0 = sy0;
      float isy1 = sy1;
      if (!isCorner)
      {
        const float tileW = sx1 - sx0;
        const float tileH = sy1 - sy0;
        if (tileW > 1.0f && std::abs((dxr - dxl) - tileW) > 0.5f)
        {
          isx0 += 0.5f;
          isx1 -= 0.5f;
        }
        if (tileH > 1.0f && std::abs((dyb - dyt) - tileH) > 0.5f)
        {
          isy0 += 0.5f;
          isy1 -= 0.5f;
        }
      }
      m_d2d->DrawBitmap(mine->Get(), D2D1::RectF(dxl, dyt, dxr, dyb), alpha,
                        isCorner ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR
                                 : D2D1_INTERPOLATION_MODE_LINEAR,
                        D2D1::RectF(isx0, isy0, isx1, isy1));
    }
  }
  m_d2d->SetAntialiasMode(oldAa);
}

std::unique_lock<std::recursive_mutex> CDrawContext::AcquireExclusive()
{
  return std::unique_lock<std::recursive_mutex>(m_d2dMutex);
}

std::shared_ptr<IBitmap> CDrawContext::CreateFromBgra(ImageBuffer const& image)
{
  // 工作线程调这里（海报解码完上传纹理）；与 UI 线程的帧绘制必须串行（见头文件的说明）。
  std::lock_guard<std::recursive_mutex> lock(m_d2dMutex);
  if (!EnsureDeviceResources() || !image.bgra || image.width <= 0 || image.height <= 0)
    return nullptr;
  const int stride = image.stride > 0 ? image.stride : image.width * 4;
  if (static_cast<size_t>(stride) * static_cast<size_t>(image.height) > image.bgra->size())
    return nullptr;

  // services 给的是直色（非预乘）；D2D 预乘位图需要先乘 alpha（不透明图不受影响）。
  std::vector<uint8_t> premultiplied(static_cast<size_t>(image.width) * image.height * 4);
  const auto* src = reinterpret_cast<const uint8_t*>(image.bgra->data());
  for (int y = 0; y < image.height; y++)
  {
    const uint8_t* srcRow = src + static_cast<size_t>(y) * stride;
    uint8_t* dstRow = premultiplied.data() + static_cast<size_t>(y) * image.width * 4;
    for (int x = 0; x < image.width; x++)
    {
      const uint8_t b = srcRow[x * 4 + 0];
      const uint8_t g = srcRow[x * 4 + 1];
      const uint8_t r = srcRow[x * 4 + 2];
      const uint8_t a = srcRow[x * 4 + 3];
      dstRow[x * 4 + 0] = static_cast<uint8_t>((b * a + 127) / 255);
      dstRow[x * 4 + 1] = static_cast<uint8_t>((g * a + 127) / 255);
      dstRow[x * 4 + 2] = static_cast<uint8_t>((r * a + 127) / 255);
      dstRow[x * 4 + 3] = a;
    }
  }

  const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
      D2D1_BITMAP_OPTIONS_NONE,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
  ComPtr<ID2D1Bitmap1> bitmap;
  if (FAILED(m_d2d->CreateBitmap(
          D2D1::SizeU(static_cast<UINT32>(image.width), static_cast<UINT32>(image.height)),
          premultiplied.data(), static_cast<UINT32>(image.width * 4), &props, &bitmap)))
    return nullptr;
  return std::make_shared<CUiBitmap>(std::move(bitmap), image.width, image.height);
}

std::shared_ptr<IBitmap> CDrawContext::CreateSolid(Color const& color)
{
  std::lock_guard<std::recursive_mutex> lock(m_d2dMutex);
  if (!EnsureDeviceResources())
    return nullptr;
  const uint8_t a = static_cast<uint8_t>(std::clamp(color.a, 0.0f, 1.0f) * 255.0f + 0.5f);
  const uint8_t b = static_cast<uint8_t>(std::clamp(color.b, 0.0f, 1.0f) * a);
  const uint8_t g = static_cast<uint8_t>(std::clamp(color.g, 0.0f, 1.0f) * a);
  const uint8_t r = static_cast<uint8_t>(std::clamp(color.r, 0.0f, 1.0f) * a);
  const uint8_t pixels[4] = {b, g, r, a};

  const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
      D2D1_BITMAP_OPTIONS_NONE,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
  ComPtr<ID2D1Bitmap1> bitmap;
  if (FAILED(m_d2d->CreateBitmap(D2D1::SizeU(1, 1), pixels, 4, &props, &bitmap)))
    return nullptr;
  return std::make_shared<CUiBitmap>(std::move(bitmap), 1, 1);
}

} // namespace ui::d2d
