// SPDX-License-Identifier: GPL-2.0-or-later
//
// 字幕 overlay 渲染器实现。几何与 convert_quad 与 Kodi 一致（出处见头文件），
// 绘制后端换成离线 fxc shader + 裸 D3D11（c 类重写）。
#include "kodi/render/overlay/SubtitleRenderer.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/player/overlay/DVDOverlay.h"
#include "kodi/player/overlay/DVDOverlayLibass.h"
#include "kodi/player/subtitles/DVDSubtitlesLibass.h"
#include "kodi/render/dx/D3DResource.h"
#include "kodi/render/dx/DeviceResources.h"
#include "kodi/render/overlay/SubtitleShaderBytes.h"

#include <ass/ass.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

using namespace KODI::SUBTITLES::STYLE;

namespace OVERLAY
{

namespace
{
// ---------------------------------------------------------------- convert_quad
// 移植自 Kodi OverlayRendererUtil.cpp:162-284（a/b 类）。把 ASS_Image 链表打包成一张 R8 图集，
// 每个字形对应一个 SQuad（像素坐标 + 预乘颜色）。
struct SQuad
{
  int u, v;
  unsigned char r, g, b, a;
  int x, y;
  int w, h;
};

struct SQuads
{
  int size_x{0};
  int size_y{0};
  std::vector<uint8_t> texture;
  std::vector<SQuad> quad;
};

bool convert_quad(ASS_Image* images, SQuads& quads, int max_x)
{
  ASS_Image* img;
  int count = 0;

  if (!images)
    return false;

  // first calculate how many glyph we have and the total x length
  for (img = images; img; img = img->next)
  {
    // fully transparent or width or height is 0 -> not displayed
    if ((img->color & 0xff) == 0xff || img->w == 0 || img->h == 0)
      continue;

    quads.size_x += img->w + 1;
    count++;
  }

  if (count == 0)
    return false;

  if (quads.size_x > max_x)
    quads.size_x = max_x;

  int curr_x = 0;
  int curr_y = 0;

  // calculate the y size of the texture
  for (img = images; img; img = img->next)
  {
    if ((img->color & 0xff) == 0xff || img->w == 0 || img->h == 0)
      continue;

    // check if we need to split to new line
    if (curr_x + img->w >= quads.size_x)
    {
      quads.size_y += curr_y + 1;
      curr_x = 0;
      curr_y = 0;
    }

    curr_x += img->w + 1;

    if (img->h > curr_y)
      curr_y = img->h;
  }

  quads.size_y += curr_y + 1;

  // allocate space for the glyph positions and texturedata
  quads.quad.resize(count);
  quads.texture.resize(static_cast<size_t>(quads.size_x) * quads.size_y);

  SQuad* v = quads.quad.data();
  uint8_t* data = quads.texture.data();

  int y = 0;

  curr_x = 0;
  curr_y = 0;

  for (img = images; img; img = img->next)
  {
    if ((img->color & 0xff) == 0xff || img->w == 0 || img->h == 0)
      continue;

    unsigned int color = img->color;
    unsigned int alpha = (color & 0xff);

    if (curr_x + img->w >= quads.size_x)
    {
      curr_y += y + 1;
      curr_x = 0;
      y = 0;
      data = quads.texture.data() + static_cast<size_t>(curr_y) * quads.size_x;
    }

    unsigned int r = ((color >> 24) & 0xff);
    unsigned int g = ((color >> 16) & 0xff);
    unsigned int b = ((color >> 8) & 0xff);

    v->a = static_cast<unsigned char>(255 - alpha);
    v->r = static_cast<unsigned char>(r);
    v->g = static_cast<unsigned char>(g);
    v->b = static_cast<unsigned char>(b);

    v->u = curr_x;
    v->v = curr_y;

    v->x = img->dst_x;
    v->y = img->dst_y;

    v->w = img->w;
    v->h = img->h;

    v++;

    for (int i = 0; i < img->h; i++)
      memcpy(data + static_cast<size_t>(quads.size_x) * i, img->bitmap + img->stride * i,
             static_cast<size_t>(img->w));

    if (img->h > y)
      y = img->h;

    curr_x += img->w + 1;
    data += img->w + 1;
  }
  return true;
}

// 顶点格式与 subtitle.hlsl 的 VS_INPUT 一致
struct SubtitleVertex
{
  float x, y;       // 像素坐标
  float u, v;       // 图集 UV（像素）
  float r, g, b, a; // 预乘颜色
};

struct SubtitleCB
{
  float frameSize[2];
  float pad[2];
};
} // namespace

CSubtitleRenderer::CSubtitleRenderer()
{
  // 默认样式（对应 Kodi 从 SubtitlesSettings 读的默认值）：白字、黑边、居中、底部。
  // 之后由 SetSubtitleStyle 覆盖，没有 UI 时也能显示。
  m_style = std::make_shared<style>();
  m_style->fontName = "Arial";
  m_style->fontSize = 48.0;
  m_style->fontColor = 0xFFFFFFFF;
  m_style->fontBorderColor = 0xFF000000;
  m_style->borderStyle = BorderType::OUTLINE;
  m_style->alignment = FontAlign::SUB_CENTER;
  m_style->marginVertical = MARGIN_VERTICAL;
}

CSubtitleRenderer::~CSubtitleRenderer()
{
  Flush();
}

void CSubtitleRenderer::UnInit()
{
  Flush();
}

void CSubtitleRenderer::Flush()
{
  std::unique_lock<CCriticalSection> lock(m_section);
  for (auto& b : m_buffers)
    b.clear();
  ReleaseCache();
  m_styleDirty = true;
}

void CSubtitleRenderer::Reset()
{
  m_styleDirty = true;
}

void CSubtitleRenderer::Release(int idx)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (idx >= 0 && idx < NUM_BUFFERS)
    m_buffers[idx].clear();
}

bool CSubtitleRenderer::HasOverlay(int idx)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (idx < 0 || idx >= NUM_BUFFERS)
    return false;
  for (const auto& e : m_buffers[idx])
  {
    if (e.overlay)
      return true;
  }
  return false;
}

void CSubtitleRenderer::AddOverlay(std::shared_ptr<CDVDOverlay> o, double pts, int index)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (index < 0 || index >= NUM_BUFFERS)
    return;
  SElement e;
  e.pts = pts;
  e.overlay = std::move(o);
  m_buffers[index].push_back(std::move(e));
}

void CSubtitleRenderer::SetVideoRect(CRect& source, CRect& dest, CRect& view)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (m_rv != view)
    m_styleDirty = true;
  m_rv = view;
  m_rs = source;
  m_rd = dest;
}

void CSubtitleRenderer::SetStereoMode(const std::string& stereomode)
{
  m_stereomode = stereomode;
}

void CSubtitleRenderer::SetSubtitleStyle(double fontScale, int marginV)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (!m_style)
    m_style = std::make_shared<style>();
  // fontScale 是倍数（1.0 = 100%）。libass 的 font_scale 在 RenderImage 里还要按
  // 「view/video 比例」再乘一次；这里先存用户倍率，渲染时乘进去。
  m_userFontScale = fontScale > 0.0 ? fontScale : 1.0;
  // marginV 是 Kodi 的 720 样式刻度（调用方负责把 1080 画布像素换算成它）。
  // ApplyStyle 里 `MarginV = marginVertical * PlayResY/720`，而 PlayResY 恒 1080，
  // 所以最终 script 单位 = marginV × 1.5，恰好等于 UI 传的 1080 画布像素。
  m_style->marginVertical = marginV > 0 ? marginV : MARGIN_VERTICAL;
  m_styleDirty = true;
}

void CSubtitleRenderer::SetSubtitleStyle(const style& s)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  m_style = std::make_shared<style>(s);
  m_styleDirty = true;
}

void CSubtitleRenderer::Render(int idx)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  if (idx < 0 || idx >= NUM_BUFFERS)
    return;

  for (const auto& e : m_buffers[idx])
  {
    if (e.overlay)
      RenderElement(e);
  }
}

void CSubtitleRenderer::RenderElement(const SElement& e)
{
  CDVDOverlay& o = *e.overlay;
  if (o.IsOverlayType(DVDOVERLAY_TYPE_TEXT) || o.IsOverlayType(DVDOVERLAY_TYPE_SSA))
  {
    auto& ovAss = static_cast<CDVDOverlayLibass&>(o);
    if (!ovAss.GetLibassHandler())
      return;
    ConvertLibass(ovAss, e.pts, -1);
  }
  // 图像类（PGS/DVD）未接：只做文本/ASS（都走 libass）。
}

bool CSubtitleRenderer::ConvertLibass(CDVDOverlayLibass& o, double pts, int /*index*/)
{
  // 对应 Kodi OverlayRenderer.cpp:426-539 的 ConvertLibass（简化：去掉立体/校准/设置系统）。
  renderOpts rOpts{};
  rOpts.sourceWidth = m_rs.Width();
  rOpts.sourceHeight = m_rs.Height();
  rOpts.videoWidth = m_rd.Width();
  rOpts.videoHeight = m_rd.Height();
  // 关键：ass_set_frame_size 用 view 尺寸（Kodi OverlayRenderer.cpp:418-419），不是片源尺寸，
  // 这样字按最终分辨率栅格化，不糊。
  rOpts.frameWidth = m_rv.Width();
  rOpts.frameHeight = m_rv.Height();
  rOpts.m_par = 1.0f;
  rOpts.marginsMode = MarginsMode::DEFAULT;
  rOpts.position = 0.0; // 默认底部
  rOpts.horizontalAlignment = HorizontalAlign::CENTER;
  rOpts.fontScale = m_userFontScale; // UI 的字号倍率（1.0 = 100%）

  int changes = 0;
  ASS_Image* images =
      o.GetLibassHandler()->RenderImage(pts, rOpts, m_styleDirty, m_style, &changes);
  // 样式只在「脏」的那一帧应用一次，与 Kodi OverlayRenderer.cpp:547-551 的
  // `m_isSettingsChanged = false` 一致。不复位的话 libass 每帧重算整套样式，
  // 单条字幕就是几千次/秒的 ApplyStyle。
  m_styleDirty = false;
  if (!images)
    return false;

  // 纹理缓存（对应 Kodi OverlayRenderer.cpp:517-533）：ASS 每秒几十次重绘，changes == 0
  // 表示这一帧的字形与上一帧完全相同，直接复用图集纹理 + 顶点，不重建。
  // 这里是「单 overlay」模型（CDVDOverlayText 持整条 libass 事件表的句柄），
  // 缓存键不需要 textureid，用「帧尺寸 + 字号」即可：它们变了才必须重建。
  CacheKey key;
  key.frameW = static_cast<int>(rOpts.frameWidth);
  key.frameH = static_cast<int>(rOpts.frameHeight);
  key.fontScalePct = static_cast<int>(m_userFontScale * 100.0);

  if (changes == 0 && !m_textureCache.empty())
  {
    auto it = m_textureCache.find(key);
    if (it != m_textureCache.end() && it->second)
    {
      DrawQuads(*it->second, rOpts.frameWidth, rOpts.frameHeight);
      return true;
    }
  }

  auto cq = BuildQuads(images, rOpts.frameWidth, rOpts.frameHeight);
  if (!cq)
    return false;
  DrawQuads(*cq, rOpts.frameWidth, rOpts.frameHeight);

  // 只保留最新一张：旧 key（换片/换字号/换尺寸）直接丢弃，与 Kodi 的 ReleaseUnused 等价。
  m_textureCache.clear();
  m_textureCache[key] = cq;
  return true;
}

// 构建图集纹理 + 顶点（缓存未命中时调用），对应 Kodi 的 COverlayQuadsDX 构造。
std::shared_ptr<CSubtitleRenderer::CachedQuads> CSubtitleRenderer::BuildQuads(
    ASS_Image* images, float frameWidth, float frameHeight)
{
  if (!images || frameWidth <= 0.0f || frameHeight <= 0.0f)
    return nullptr;

  SQuads quads;
  if (!convert_quad(images, quads, static_cast<int>(frameWidth)))
    return nullptr;

  auto* resources = DX::DeviceResources::Get();
  if (!resources || !resources->GetD3DDevice())
    return nullptr;
  ID3D11Device* device = resources->GetD3DDevice();

  auto cq = std::make_shared<CachedQuads>();
  cq->sizeX = quads.size_x;
  cq->sizeY = quads.size_y;

  // ---- 纹理（R8 alpha 图集）
  D3D11_TEXTURE2D_DESC td{};
  td.Width = static_cast<UINT>(quads.size_x);
  td.Height = static_cast<UINT>(quads.size_y);
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA sd{};
  sd.pSysMem = quads.texture.data();
  sd.SysMemPitch = static_cast<UINT>(quads.size_x);
  if (FAILED(device->CreateTexture2D(&td, &sd, cq->texture.GetAddressOf())))
  {
    CLog::Log(LOGERROR, "{} - CreateTexture2D(字幕图集) 失败", __FUNCTION__);
    return nullptr;
  }
  D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
  srvd.Format = DXGI_FORMAT_R8_UNORM;
  srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  srvd.Texture2D.MipLevels = 1;
  if (FAILED(device->CreateShaderResourceView(cq->texture.Get(), &srvd, cq->srv.GetAddressOf())))
  {
    CLog::Log(LOGERROR, "{} - CreateShaderResourceView(字幕图集) 失败", __FUNCTION__);
    return nullptr;
  }

  // ---- 顶点：每个字形 6 个（两个三角形）
  // UV 必须归一化到 [0,1]：纹理尺寸就是图集尺寸（quads.size_x × size_y），采样器是 CLAMP，
  // 传像素坐标进去等于全采到右上角一个 texel。Kodi 在 OverlayRendererDX.cpp:94-95 用
  // scale_u/scale_v 做同一件事。
  const float invSizeX = quads.size_x > 0 ? 1.0f / static_cast<float>(quads.size_x) : 0.0f;
  const float invSizeY = quads.size_y > 0 ? 1.0f / static_cast<float>(quads.size_y) : 0.0f;
  auto U = [invSizeX](int px) { return static_cast<float>(px) * invSizeX; };
  auto V = [invSizeY](int py) { return static_cast<float>(py) * invSizeY; };

  std::vector<SubtitleVertex> verts;
  verts.reserve(quads.quad.size() * 6);
  for (const auto& q : quads.quad)
  {
    const float r = q.r / 255.0f * (q.a / 255.0f);
    const float g = q.g / 255.0f * (q.a / 255.0f);
    const float b = q.b / 255.0f * (q.a / 255.0f);
    const float a = q.a / 255.0f;
    const float u0 = U(q.u);
    const float v0t = V(q.v);
    const float u1 = U(q.u + q.w);
    const float v1t = V(q.v + q.h);
    SubtitleVertex v0{static_cast<float>(q.x), static_cast<float>(q.y), u0, v0t, r, g, b, a};
    SubtitleVertex v1{static_cast<float>(q.x + q.w), static_cast<float>(q.y), u1, v0t, r, g, b, a};
    SubtitleVertex v2{static_cast<float>(q.x), static_cast<float>(q.y + q.h), u0, v1t, r, g, b, a};
    SubtitleVertex v3 = v1;
    SubtitleVertex v4{static_cast<float>(q.x + q.w), static_cast<float>(q.y + q.h), u1, v1t, r, g, b, a};
    SubtitleVertex v5 = v2;
    verts.push_back(v0);
    verts.push_back(v1);
    verts.push_back(v2);
    verts.push_back(v3);
    verts.push_back(v4);
    verts.push_back(v5);
  }

  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = static_cast<UINT>(verts.size() * sizeof(SubtitleVertex));
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA bsd{};
  bsd.pSysMem = verts.data();
  if (FAILED(device->CreateBuffer(&bd, &bsd, cq->vertex.GetAddressOf())))
  {
    CLog::Log(LOGERROR, "{} - CreateBuffer(字幕顶点) 失败", __FUNCTION__);
    return nullptr;
  }
  cq->vertexCount = static_cast<unsigned int>(verts.size());
  return cq;
}

void CSubtitleRenderer::DrawQuads(const CachedQuads& cq, float frameWidth, float frameHeight)
{
  auto* resources = DX::DeviceResources::Get();
  if (!resources || !resources->GetD3DDevice() || !resources->GetD3DContext())
    return;
  ID3D11Device* device = resources->GetD3DDevice();
  ID3D11DeviceContext* context = resources->GetD3DContext();

  // ---- shader（首次创建；离线字节码）
  static Microsoft::WRL::ComPtr<ID3D11VertexShader> s_vs;
  static Microsoft::WRL::ComPtr<ID3D11PixelShader> s_ps;
  static Microsoft::WRL::ComPtr<ID3D11InputLayout> s_il;
  static Microsoft::WRL::ComPtr<ID3D11Buffer> s_cb;
  static Microsoft::WRL::ComPtr<ID3D11SamplerState> s_sampler;
  static Microsoft::WRL::ComPtr<ID3D11BlendState> s_blend;
  if (!s_vs)
  {
    if (FAILED(device->CreateVertexShader(kSubtitleVS, kSubtitleVS_size, nullptr, &s_vs)) ||
        FAILED(device->CreatePixelShader(kSubtitlePS, kSubtitlePS_size, nullptr, &s_ps)))
    {
      CLog::Log(LOGERROR, "{} - 创建字幕 shader 失败", __FUNCTION__);
      return;
    }
    const D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(device->CreateInputLayout(layout, 3, kSubtitleVS, kSubtitleVS_size, &s_il)))
    {
      CLog::Log(LOGERROR, "{} - CreateInputLayout 失败", __FUNCTION__);
      return;
    }
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(SubtitleCB);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbd, nullptr, &s_cb)))
    {
      CLog::Log(LOGERROR, "{} - CreateBuffer(字幕 CB) 失败", __FUNCTION__);
      return;
    }
    D3D11_SAMPLER_DESC sdesc{};
    sdesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sdesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sdesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sdesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sdesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sdesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sdesc, &s_sampler)))
    {
      CLog::Log(LOGERROR, "{} - CreateSamplerState 失败", __FUNCTION__);
      return;
    }
    D3D11_BLEND_DESC bd2{};
    bd2.RenderTarget[0].BlendEnable = TRUE;
    bd2.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE; // 预乘 alpha
    bd2.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd2.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd2.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd2.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd2.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd2.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bd2, &s_blend)))
      return;
  }

  // ---- 常量缓冲
  D3D11_MAPPED_SUBRESOURCE ms{};
  if (SUCCEEDED(context->Map(s_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms)))
  {
    auto* cb = static_cast<SubtitleCB*>(ms.pData);
    cb->frameSize[0] = frameWidth;
    cb->frameSize[1] = frameHeight;
    cb->pad[0] = 0.0f;
    cb->pad[1] = 0.0f;
    context->Unmap(s_cb.Get(), 0);
  }

  // ---- 状态：画到后缓冲，alpha blend
  ID3D11RenderTargetView* rtv = resources->RenderTarget();
  D3D11_VIEWPORT vp{};
  vp.Width = frameWidth;
  vp.Height = frameHeight;
  vp.MaxDepth = 1.0f;
  context->OMSetRenderTargets(1, &rtv, nullptr);
  context->RSSetViewports(1, &vp);

  const UINT stride = sizeof(SubtitleVertex);
  const UINT offset = 0;
  context->IASetInputLayout(s_il.Get());
  context->IASetVertexBuffers(0, 1, cq.vertex.GetAddressOf(), &stride, &offset);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

  context->VSSetShader(s_vs.Get(), nullptr, 0);
  context->VSSetConstantBuffers(0, 1, s_cb.GetAddressOf());
  context->PSSetShader(s_ps.Get(), nullptr, 0);
  context->PSSetShaderResources(0, 1, cq.srv.GetAddressOf());
  context->PSSetSamplers(0, 1, s_sampler.GetAddressOf());

  const float blendFactor[4] = {0, 0, 0, 0};
  context->OMSetBlendState(s_blend.Get(), blendFactor, 0xffffffff);

  context->Draw(cq.vertexCount, 0);

  // 恢复：解绑 SRV（避免下一帧把它当渲染目标时警告）
  ID3D11ShaderResourceView* nullSrv[1] = {nullptr};
  context->PSSetShaderResources(0, 1, nullSrv);
}

void CSubtitleRenderer::ReleaseCache()
{
  m_textureCache.clear();
}

} // namespace OVERLAY
