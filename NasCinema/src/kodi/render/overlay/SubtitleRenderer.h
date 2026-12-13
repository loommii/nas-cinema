// SPDX-License-Identifier: GPL-2.0-or-later
//
// 字幕 overlay 渲染器。移植自 Kodi 21.1-Omega
//   cores/VideoPlayer/VideoRenderers/OverlayRenderer.cpp / OverlayRendererDX.cpp / OverlayRendererUtil.cpp
// 归类 b（复制 + 补丁），渲染后端重写（c 类）：Kodi 的 OverlayRendererDX 依赖 CGUIShaderDX
// （整套 GUI 着色器系统），我们没有，这里用离线 fxc 预编译的最小 VS/PS + 裸 D3D11 管线画。
//
// 【为什么不用 CGUIShaderDX】UWP 没有 d3dcompiler_47（AGENTS.md 平台事实 2），运行时 D3DCompile
// 在主机上必失败，shader 只能离线编成字节码内嵌（见 SubtitleShaderBytes.h）。
//
// 【几何】Kodi 的 CRenderer::Render（OverlayRenderer.cpp:140-232）按 overlay 的 align/pos 把
// 归一化坐标换算成像素；这里与上游逐行一致，只是最后的绘制换成我们的 quad。
#pragma once

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/contracts/Platform.h"
#include "kodi/player/overlay/DVDOverlay.h"
#include "kodi/player/subtitles/SubtitlesStyle.h"
#include "kodi/render/BaseRenderer.h" // NUM_BUFFERS（m_buffers 的槽位数与渲染队列一致）

#include <map>
#include <memory>
#include <string>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

// 对应 Kodi OverlayRenderer.h：libass 的 ASS_Image 是 `typedef struct ass_image ASS_Image`，
// 不能写成 `struct ASS_Image;`（会与 ass.h 冲突，C2371 重定义）。
typedef struct ass_image ASS_Image;
class CDVDOverlayLibass;
class CDVDOverlayImage;

namespace OVERLAY
{
// 对应 Kodi OverlayRenderer.h 的 SRenderState（像素坐标）
struct SRenderState
{
  float x;
  float y;
  float width;
  float height;
};

class CSubtitleRenderer
{
public:
  CSubtitleRenderer();
  ~CSubtitleRenderer();

  CSubtitleRenderer(const CSubtitleRenderer&) = delete;
  CSubtitleRenderer& operator=(const CSubtitleRenderer&) = delete;

  // ---- 生命周期（对应 Kodi CRenderer::UnInit/Flush/Reset/Release）----
  void UnInit();
  void Flush();
  void Reset();
  void Release(int idx);
  bool HasOverlay(int idx);

  // ---- 每帧入口 ----
  void AddOverlay(std::shared_ptr<CDVDOverlay> o, double pts, int index);
  void Render(int idx);

  // 几何：source=片源矩形、dest=输出矩形、view=整个 view（含黑边）
  void SetVideoRect(CRect& source, CRect& dest, CRect& view);
  void SetStereoMode(const std::string& stereomode);

  // 字幕样式：fontScale = 字号倍数（1.0 = 100%），marginV = 距底刻度，
  // 单位是 Kodi 的 720 样式刻度（ApplyStyle 里乘 PlayResY/720，PlayResY 恒 1080）。
  void SetSubtitleStyle(double fontScale, int marginV);
  // 完整样式对象（内部用；默认样式与将来的样式系统都走这个）
  void SetSubtitleStyle(const KODI::SUBTITLES::STYLE::style& style);
  void SetSubtitleDelay(double delaySeconds) { m_subtitleDelay = delaySeconds; }

private:
  struct SElement
  {
    double pts{0.0};
    std::shared_ptr<CDVDOverlay> overlay;
  };

  // 对应 Kodi CRenderer::Convert / ConvertLibass
  void RenderElement(const SElement& e);
  bool ConvertLibass(CDVDOverlayLibass& o, double pts, int index);
  // 图像类 overlay（PGS/DVD/DVB，对应 Kodi COverlayImageDX）：
  // 调色板 + 索引位图 → RGBA 纹理 → 一张 quad，几何照 OverlayRenderer.cpp 的 ALIGN_VIDEO。
  // CDVDOverlayImage 在全局命名空间（DVDOverlayImage.h），这里显式写 :: 避免在 OVERLAY 里被重解析。
  bool RenderImageOverlay(::CDVDOverlayImage& o, double pts);
  // 图像 overlay 的纹理缓存（按 overlay 的 textureid；PGS 每条字幕只出一次图）。
  struct CachedImage
  {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    int width{0};
    int height{0};
    float x{0.0f};      // 最终像素矩形（view 坐标）
    float y{0.0f};
    float w{0.0f};
    float h{0.0f};
  };
  std::shared_ptr<CachedImage> BuildImage(::CDVDOverlayImage& o);
  void DrawImage(const CachedImage& img, float frameWidth, float frameHeight);
  std::map<unsigned long, std::shared_ptr<CachedImage>> m_imageCache;

  // 图集纹理 + 顶点缓冲的缓存（对应 Kodi 的 m_textureCache：ASS 每秒几十次重绘，
  // changes == 0 时直接复用，不重建纹理/顶点）。
  struct CachedQuads
  {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    Microsoft::WRL::ComPtr<ID3D11Buffer> vertex;
    unsigned int vertexCount{0};
    int sizeX{0};
    int sizeY{0};
  };
  // 按「overlay 的 textureid + 帧尺寸 + 字号」区分缓存：同一 overlay 在不同 frameSize/字号下
  // 栅格化结果不同，不能混用。
  struct CacheKey
  {
    unsigned long textureid{0};
    int frameW{0};
    int frameH{0};
    int fontScalePct{100};
    bool operator<(const CacheKey& o) const
    {
      if (textureid != o.textureid) return textureid < o.textureid;
      if (frameW != o.frameW) return frameW < o.frameW;
      if (frameH != o.frameH) return frameH < o.frameH;
      return fontScalePct < o.fontScalePct;
    }
  };
  std::shared_ptr<CachedQuads> BuildQuads(ASS_Image* images, float frameWidth, float frameHeight);
  void DrawQuads(const CachedQuads& cq, float frameWidth, float frameHeight);
  std::map<CacheKey, std::shared_ptr<CachedQuads>> m_textureCache;
  // overlay 的 textureid 分配（对应 Kodi OverlayRenderer.cpp:578-581 的 m_textureid++）。
  unsigned long m_textureidCounter{0};
  void ReleaseCache();

  CCriticalSection m_section;
  // 对应 Kodi OverlayRenderer.h:180 的 `m_buffers[NUM_BUFFERS]`。下标是渲染队列的缓冲号
  // （m_presentsource / m_free.front()，取值 0..NUM_BUFFERS-1），不是 present/past 两个位置 ——
  // 写成 2 会把 2..5 号缓冲的字幕全部丢掉。
  std::vector<SElement> m_buffers[NUM_BUFFERS];

  CRect m_rv; // view（帧）尺寸
  CRect m_rs; // source（片源）尺寸
  CRect m_rd; // dest（输出）尺寸
  std::string m_stereomode;

  double m_subtitleDelay{0.0};
  std::shared_ptr<KODI::SUBTITLES::STYLE::style> m_style;
  bool m_styleDirty{true};
  double m_userFontScale{1.0}; // UI 的字号倍率（1.0 = 100%），渲染时乘进 ass_set_font_scale
};
} // namespace OVERLAY
