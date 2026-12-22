// SPDX-License-Identifier: AGPL-3.0-or-later
// UI 绘制后端（Direct2D + DirectWrite）：实现 IDrawContext，帧末经 ComposePass 合成到 10bit 后缓冲。
//
// 分三层的原因：
//   · D2D 不能以 R10G10B10A2_UNORM 为渲染目标，UI 默认画在 B8G8R8A8 中间纹理上，
//     帧末用 CComposePass 合成到后缓冲（色差实测 0/255）。
//   · 后缓冲本来就是 B8G8R8A8 时直接以它为 D2D 目标（中间层那条路省掉），两条路径同一份绘制代码。
//   · 纹理上传（IBitmapFactory）也在这里：services 只出 BGRA 字节，不碰 GPU。
#pragma once

#include "ui/backend/d2d/ComposePass.h"
#include "ui/contracts/IDrawContext.h"
#include "ui/contracts/UiTypes.h"

#include <d2d1_1.h>
#include <d3d11.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

namespace ui::d2d
{

struct FrameTarget
{
  ID3D11Texture2D* texture = nullptr;
  ID3D11RenderTargetView* rtv = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
  // 播放态必须为 false：8bit 直画后缓冲时 Clear 会连视频层刚画好的画面一起擦掉
  // （10bit 走中间层合成，alpha 混合不受影响，所以只有 PC 的 8bit 路径暴露）。
  bool clearToTransparent = true;
};

// 一个 CDrawContext 同时实现 IDrawContext 与 IBitmapFactory：
// 位图上传与绘制共用一个 D3D 设备，绘制时把 IBitmap 还原成 ID2D1Bitmap，避免两处各持一份设备。
class CDrawContext final : public IDrawContext, public IBitmapFactory
{
public:
  ~CDrawContext() override;

  // 设备与上下文由宿主持有（DeviceResources）；本类只借用，不负责其生命周期。
  bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context);

  // 字体文件：传空串则回落到系统字体（PC: Segoe UI / Segoe MDL2 Assets）。
  // UWP 里调用方负责把 ms-appx:/// 解析成安装目录下的绝对路径（宿主层职责）。
  void SetFontFiles(std::wstring uiFontPath, std::wstring iconFontPath);
  bool ReloadFonts();
  // 诊断用：当前实际生效的 family 名（字体文件加载失败时会回落到系统字体，这里能看出来）
  std::wstring const& UiFamily() const { return m_uiFamily; }
  std::wstring const& IconFamily() const { return m_iconFamily; }
  bool UsingPackagedFonts() const { return m_uiFonts && m_iconFonts; }

  // 每帧：target 为交换链后缓冲；designScale/offset 由宿主按 1920×1080 画布做 letterbox 后给出。
  bool BeginFrame(FrameTarget const& target, float designScale, float offsetX, float offsetY);
  bool EndFrame();

  // 设备丢失：舍弃所有 D2D 资源，调用方下次 BeginFrame 会自动重建。
  void OnDeviceLost();

  // ---- IDrawContext ----
  void PushClip(Rect const& r) override;
  void PushClipRounded(Rect const& r, float radius) override;
  void PopClip() override;
  void PushTransform(float translateX, float translateY, float scale, Point const& origin) override;
  void PopTransform() override;
  void PushRotate(float radians, Point const& origin) override;
  void PopRotate() override;
  void PushOpacity(float opacity) override;
  void PopOpacity() override;

  void FillRect(Rect const& r, Color const& c) override;
  void FillRoundedRect(Rect const& r, float radius, Color const& c) override;
  void StrokeRect(Rect const& r, float width, Color const& c) override;
  void StrokeRoundedRect(Rect const& r, float radius, float width, Color const& c) override;
  void FillGradientRect(Rect const& r, Color const& from, Color const& to, Gradient dir) override;
  void FillGradientRect3(Rect const& r, Color const& start, Color const& center, Color const& end,
                         Gradient dir) override;
  void DrawLine(Point const& a, Point const& b, float width, Color const& c) override;
  void DrawFocusRing(Rect const& r, float radius, float width, Color const& c) override;

  void DrawText(std::wstring_view text, Rect const& box, TextStyle const& style) override;
  void DrawIcon(std::wstring_view glyph, Rect const& box, IconStyle const& style) override;
  Size MeasureText(std::wstring_view text, TextStyle const& style) override;
  // 该字号/字体下的行高（DWrite 实测，缓存）。DrawIcon 用它把框撑到不裁字形的高度：
  // 图标字体行高约 1.2×size，回落字体（Segoe MDL2）可能更高，不能写死系数。
  float LineHeightFor(TextStyle const& style, bool icon);
  void Ellipsize(std::wstring_view text, TextStyle const& style, float width, std::wstring& out) override;

  void DrawBitmap(std::shared_ptr<IBitmap> const& bmp,
                  Rect const& dst,
                  Rect const& src,
                  float opacity = 1.0f) override;
  void DrawNineSlice(std::shared_ptr<IBitmap> const& bmp,
                     Rect const& dst,
                     Thickness const& srcSlices,
                     float opacity = 1.0f) override;

  bool IsTextRasterizedAtTarget() const override { return true; }

  // 独占访问：整帧（BeginFrame…EndFrame）+ Present 必须与工作线程的纹理上传互斥。
  // 只锁 BeginFrame…EndFrame 不够：Present 也走 D3D 立即上下文，实测仍会 0xC0000005
  // （启动 0.27 秒、首张海报上传与 Present 重叠时崩，三个线程同时报）。
  // 递归锁：调用方可能已在帧内（自检），重复加锁必须安全。
  std::unique_lock<std::recursive_mutex> AcquireExclusive();

  // ---- IBitmapFactory ----
  std::shared_ptr<IBitmap> CreateFromBgra(ImageBuffer const& image) override;
  std::shared_ptr<IBitmap> CreateSolid(Color const& color) override;

private:
  struct TextKey
  {
    float size;
    float weight;
    int hAlign;
    int vAlign;
    int overflow;
    bool icon;
    // 行距也决定排版结果（MeasureText 的高度是排出来的行高），不进键就会串缓存。
    float lineSpacing;
    float lineHeight;

    bool operator<(TextKey const& o) const
    {
      return std::tie(size, weight, hAlign, vAlign, overflow, icon, lineSpacing, lineHeight) <
             std::tie(o.size, o.weight, o.hAlign, o.vAlign, o.overflow, o.icon, o.lineSpacing,
                      o.lineHeight);
    }
  };

  // D2D 的设备上下文不保证线程安全：工厂建的是 SINGLE_THREADED，且同一个 ID2D1DeviceContext
  // 被 UI 线程（BeginFrame…EndFrame）与工作线程（海报解码后 CreateFromBgra 上传纹理）同时用，
  // 会直接 0xC0000005（实测：媒体库进屏 4 秒、50 张海报上屏时崩）。
  // 串行化放在后端这一层：屏与 services 都不必知道 D2D 的线程规则。
  // 用递归锁：帧内会嵌套调用（CreateSolid/BrushFor 等），非递归锁会自锁。
  std::recursive_mutex m_d2dMutex;
  // 帧期间一直持有（BeginFrame 取、EndFrame 放）：整帧对工作线程是一个临界区，
  // 而不是每次绘制调用各锁一次 —— 后者会让工作线程插进 BeginDraw/EndDraw 之间，照样崩。
  std::unique_lock<std::recursive_mutex> m_frameLock;

  bool EnsureDeviceResources();
  void ReleaseDeviceResources();
  bool EnsureIntermediate(uint32_t width, uint32_t height);

  IDWriteTextFormat* GetTextFormat(TextStyle const& style, bool icon);
  ID2D1SolidColorBrush* BrushFor(Color const& c, float extraAlpha = 1.0f);
  void ApplyOpacityToBrush(float styleAlpha);

  float EffectiveAlpha(float styleAlpha) const;

  Microsoft::WRL::ComPtr<ID3D11Device> m_device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;

  Microsoft::WRL::ComPtr<ID2D1Factory1> m_d2dFactory;
  Microsoft::WRL::ComPtr<ID2D1Device> m_d2dDevice;
  Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2d;
  Microsoft::WRL::ComPtr<IDWriteFactory> m_dwFactory;

  Microsoft::WRL::ComPtr<IDWriteFontCollection> m_uiFonts;
  Microsoft::WRL::ComPtr<IDWriteFontCollection> m_iconFonts;
  std::wstring m_uiFamily = L"Segoe UI";
  std::wstring m_iconFamily = L"Segoe MDL2 Assets";
  std::wstring m_uiFontPath;
  std::wstring m_iconFontPath;
  Microsoft::WRL::ComPtr<IUnknown> m_fontLoaderRegistration; // 保活：自定义集合加载器

  Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_brush;
  Microsoft::WRL::ComPtr<IDWriteInlineObject> m_ellipsis;

  std::map<TextKey, Microsoft::WRL::ComPtr<IDWriteTextFormat>> m_textFormats;
  std::map<TextKey, float> m_lineHeights;

  // 中间层（10bit 后缓冲时使用）
  Microsoft::WRL::ComPtr<ID3D11Texture2D> m_intermediate;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_intermediateSrv;
  Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_intermediateTarget;
  uint32_t m_intermediateWidth = 0;
  uint32_t m_intermediateHeight = 0;

  CComposePass m_compose;
  FrameTarget m_target;
  Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_previousTarget; // 直画到后缓冲时保活到 EndFrame
  bool m_composeReady = false;
  bool m_directToBackBuffer = false;
  bool m_inFrame = false;

  std::vector<uint8_t> m_clipKinds;                     // 0 = 矩形裁剪，1 = 圆角 layer
  std::vector<Microsoft::WRL::ComPtr<ID2D1Layer>> m_layers;
  // 圆角裁剪的 mask 几何：PushLayer 期间必须保活（D2D 不替我们持有）
  std::vector<Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry>> m_clipGeometry;
  std::vector<D2D1_MATRIX_3X2_F> m_transforms;
  std::vector<float> m_opacities;
  float m_opacityMul = 1.0f;
  D2D1_MATRIX_3X2_F m_baseTransform = D2D1::Matrix3x2F::Identity();
};

// 每帧 Acquire/Release 的工厂包装（契约要求）。
class CDrawContextFactory final : public IDrawContextFactory
{
public:
  CDrawContextFactory(IDrawContext* context) : m_context(context) {}
  IDrawContext* Acquire() override { return m_context; }
  void Release() override {}

private:
  IDrawContext* m_context = nullptr;
};

} // namespace ui::d2d
