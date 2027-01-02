// SPDX-License-Identifier: GPL-2.0-or-later
//
// 字幕 overlay 渲染器实现。几何与 convert_quad 与 Kodi 一致（出处见头文件），
// 绘制后端换成离线 fxc shader + 裸 D3D11（c 类重写）。
#include "kodi/render/overlay/SubtitleRenderer.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/player/overlay/DVDOverlay.h"
#include "kodi/player/overlay/DVDOverlayImage.h"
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
  // 22.0：行距来自设置 subtitles.linespacing，默认 12（system/settings/settings.xml）。
  // 22.0 起不再由 BOX 背景固定加 8.0*scale 行距，改由 ApplyStyle 统一按该值算（见 DVDSubtitlesLibass）。
  // 本工程无设置系统，取默认值 12。
  m_style->lineSpacing = 12;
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
  else if (o.IsOverlayType(DVDOVERLAY_TYPE_IMAGE))
  {
    RenderImageOverlay(static_cast<::CDVDOverlayImage&>(o), e.pts);
  }
  // SPU / GROUP 不接（DVD 导航菜单）。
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
  // 内嵌/外挂 ASS 用 SetForcedMargins(true)（默认不覆盖文件自带样式）→ libass 不套
  // 我们的 margin，位置由文件自己定（Kodi OverlayRenderer.cpp:461-464 同语义）。
  rOpts.marginsMode = o.IsForcedMargins() ? MarginsMode::DISABLED : MarginsMode::DEFAULT;
  rOpts.position = 0.0; // 默认底部
  rOpts.horizontalAlignment = HorizontalAlign::CENTER;
  rOpts.fontScale = m_userFontScale; // UI 的字号倍率（1.0 = 100%）

  // 22.0 的 libass 包装按「样式对象指针变化」判断是否重新 ApplyStyle（m_appliedStyle）。
  // shared_ptr 原地修改不会换指针，所以这里在样式脏时克隆一个新对象再传进去，
  // 效果等同 Kodi 的 UpdateSubtitleStyle()（每次重建 style）。
  if (m_styleDirty)
  {
    if (m_style)
      m_style = std::make_shared<style>(*m_style);
    m_styleDirty = false;
  }

  int changes = 0;
  ASS_Image* images = o.GetLibassHandler()->RenderImage(pts, rOpts, m_style, &changes);
  // 样式只在「脏」的那一帧应用一次，与 Kodi OverlayRenderer.cpp:547-551 的
  // `m_isSettingsChanged = false` 一致。
  if (!images)
    return false;

  // 纹理缓存（对应 Kodi OverlayRenderer.cpp:517-533）：ASS 每秒几十次重绘，changes == 0
  // 表示这一帧的字形与上一帧完全相同，直接复用图集纹理 + 顶点，不重建。
  // 缓存键带 overlay 的 textureid：文本 overlay 与 SSA overlay 是两份独立的事件表，
  // 不能共用一个图集缓存（Kodi 的 Convert 里同样是按 textureid 分桶）。
  if (o.m_textureid == 0)
    o.m_textureid = ++m_textureidCounter;
  CacheKey key;
  key.textureid = o.m_textureid;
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
  m_imageCache.clear();
}

// ---------------------------------------------------------------- 图像 overlay（PGS/DVD/DVB）
// 对应 Kodi OverlayRendererDX.cpp:204-267（COverlayImageDX 构造 + ALIGN_VIDEO）与
// OverlayRenderer.cpp:160-260（CRenderer::Render 的几何换算）。
//
// 与 libass 路径的差别：图不在字号/位置的语义里，用户「调整大小」按官方 PGS 语义
// 对整张图做缩放（绕中心），「调整位置」按 marginV 与默认值的差做垂直位移。
bool CSubtitleRenderer::RenderImageOverlay(::CDVDOverlayImage& o, double /*pts*/)
{
  if (o.width <= 0 || o.height <= 0)
    return false;

  // 纹理缓存：PGS 的每条字幕只出一次图，同一 overlay 的重绘直接复用。
  if (o.m_textureid == 0)
    o.m_textureid = ++m_textureidCounter;
  auto it = m_imageCache.find(o.m_textureid);
  if (it != m_imageCache.end() && it->second)
  {
    DrawImage(*it->second, m_rv.Width(), m_rv.Height());
    return true;
  }

  auto img = BuildImage(o);
  if (!img)
    return false;
  DrawImage(*img, m_rv.Width(), m_rv.Height());
  // 只保留最近几张：PGS 每条字幕一张纹理，不清会随播放时长无限涨。
  if (m_imageCache.size() > 8)
    m_imageCache.clear();
  m_imageCache[o.m_textureid] = img;
  return true;
}

std::shared_ptr<CSubtitleRenderer::CachedImage> CSubtitleRenderer::BuildImage(
    ::CDVDOverlayImage& o)
{
  auto* resources = DX::DeviceResources::Get();
  if (!resources || !resources->GetD3DDevice())
    return nullptr;
  ID3D11Device* device = resources->GetD3DDevice();

  // 调色板索引图 → RGBA32。palette 为空 = 已经是 RGBA32（ffmpeg 的 TX3G 等）。
  std::vector<uint32_t> rgba;
  bool premultiplied = false;
  if (o.palette.empty())
  {
    const uint32_t* src = reinterpret_cast<const uint32_t*>(o.pixels.data());
    rgba.assign(src, src + static_cast<size_t>(o.width) * o.height);
  }
  else
  {
    // 对应 OverlayRendererUtil.cpp:47-61 的 convert_rgba（mergealpha=true：预乘）。
    // 调色板是 Kodi 的 AARRGGBB 打包（PIXEL_ASHIFT=24 / RSHIFT=16 / GSHIFT=8 / BSHIFT=0，
    // 与 ffmpeg 的 AVSubtitleRect palette 一致）。
    constexpr int PIXEL_ASHIFT = 24, PIXEL_RSHIFT = 16, PIXEL_GSHIFT = 8, PIXEL_BSHIFT = 0;
    uint32_t palette[256] = {};
    for (size_t i = 0; i < o.palette.size() && i < 256; i++)
    {
      const int a = (o.palette[i] >> PIXEL_ASHIFT) & 0xff;
      const int r = (o.palette[i] >> PIXEL_RSHIFT) & 0xff;
      const int g = (o.palette[i] >> PIXEL_GSHIFT) & 0xff;
      const int b = (o.palette[i] >> PIXEL_BSHIFT) & 0xff;
      // B8G8R8A8 的内存序（Windows 的 32 位颜色），与 Kodi 的 DXGI_FORMAT_B8G8R8A8_UNORM 一致。
      palette[i] = (static_cast<uint32_t>(a) << 24) |
                   (static_cast<uint32_t>(r * a / 255) << 16) |
                   (static_cast<uint32_t>(g * a / 255) << 8) |
                   static_cast<uint32_t>(b * a / 255);
    }
    premultiplied = true;
    rgba.resize(static_cast<size_t>(o.width) * o.height);
    for (int row = 0; row < o.height; row++)
      for (int col = 0; col < o.width; col++)
        rgba[static_cast<size_t>(row) * o.width + col] =
            palette[o.pixels[static_cast<size_t>(row) * o.linesize + col]];
  }
  (void)premultiplied;

  auto img = std::make_shared<CachedImage>();
  img->width = o.width;
  img->height = o.height;

  D3D11_TEXTURE2D_DESC td{};
  td.Width = static_cast<UINT>(o.width);
  td.Height = static_cast<UINT>(o.height);
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA sd{};
  sd.pSysMem = rgba.data();
  sd.SysMemPitch = static_cast<UINT>(o.width * 4);
  if (FAILED(device->CreateTexture2D(&td, &sd, img->texture.GetAddressOf())))
  {
    CLog::Log(LOGERROR, "{} - CreateTexture2D(图像字幕) 失败", __FUNCTION__);
    return nullptr;
  }
  D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
  srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  srvd.Texture2D.MipLevels = 1;
  if (FAILED(device->CreateShaderResourceView(img->texture.Get(), &srvd,
                                              img->srv.GetAddressOf())))
  {
    CLog::Log(LOGERROR, "{} - CreateShaderResourceView(图像字幕) 失败", __FUNCTION__);
    return nullptr;
  }

  // ---- 几何：Kodi COverlayImageDX 构造 + CRenderer::Render（ALIGN_VIDEO）
  float x, y, w, h;
  if (o.source_width > 0 && o.source_height > 0)
  {
    // POSITION_RELATIVE → 按片源尺寸归一化，ALIGN_VIDEO 时再按 dest 放大。
    const float nx = (0.5f * o.width + o.x) / o.source_width;
    const float ny = (0.5f * o.height + o.y) / o.source_height;
    const float nw = static_cast<float>(o.width) / o.source_width;
    const float nh = static_cast<float>(o.height) / o.source_height;
    const float scaleX = m_rd.Width() / m_rs.Width();
    const float scaleY = m_rd.Height() / m_rs.Height();
    w = nw * m_rd.Width();
    h = nh * m_rd.Height();
    x = nx * m_rd.Width() - w * 0.5f + m_rd.x1;
    y = ny * m_rd.Height() - h * 0.5f + m_rd.y1;
    (void)scaleX;
    (void)scaleY;
  }
  else
  {
    // POSITION_ABSOLUTE + ALIGN_VIDEO：按片源→输出放大后平移到 dest 原点。
    const float scaleX = m_rd.Width() / m_rs.Width();
    const float scaleY = m_rd.Height() / m_rs.Height();
    w = static_cast<float>(o.width) * scaleX;
    h = static_cast<float>(o.height) * scaleY;
    x = static_cast<float>(o.x) * scaleX + m_rd.x1;
    y = static_cast<float>(o.y) * scaleY + m_rd.y1;
  }

  // 用户调整：字号缩放绕中心、位置按 marginV 与默认 30 的差上移（1080 画布像素）。
  const double fontScale = m_userFontScale > 0.0 ? m_userFontScale : 1.0;
  if (fontScale != 1.0)
  {
    const float cx = x + w * 0.5f;
    const float cy = y + h * 0.5f;
    w *= static_cast<float>(fontScale);
    h *= static_cast<float>(fontScale);
    x = cx - w * 0.5f;
    y = cy - h * 0.5f;
  }
  const int marginV = m_style ? m_style->marginVertical : 30;
  const float marginDelta = static_cast<float>(marginV - 30) * (m_rv.Height() / 1080.0f);
  y -= marginDelta;

  img->x = x;
  img->y = y;
  img->w = w;
  img->h = h;
  return img;
}

void CSubtitleRenderer::DrawImage(const CachedImage& img, float frameWidth, float frameHeight)
{
  auto* resources = DX::DeviceResources::Get();
  if (!resources || !resources->GetD3DDevice() || !resources->GetD3DContext())
    return;
  ID3D11Device* device = resources->GetD3DDevice();
  ID3D11DeviceContext* context = resources->GetD3DContext();

  // shader：与文本/ASS 共用 VS（同一顶点格式），PS 换成 RGBA 采样版（离线字节码）。
  static Microsoft::WRL::ComPtr<ID3D11VertexShader> s_vs;
  static Microsoft::WRL::ComPtr<ID3D11PixelShader> s_ps;
  static Microsoft::WRL::ComPtr<ID3D11InputLayout> s_il;
  static Microsoft::WRL::ComPtr<ID3D11Buffer> s_cb;
  static Microsoft::WRL::ComPtr<ID3D11SamplerState> s_sampler;
  static Microsoft::WRL::ComPtr<ID3D11BlendState> s_blend;
  if (!s_vs)
  {
    if (FAILED(device->CreateVertexShader(kSubtitleVS, kSubtitleVS_size, nullptr, &s_vs)) ||
        FAILED(device->CreatePixelShader(kSubtitleImagePS, kSubtitleImagePS_size, nullptr, &s_ps)))
    {
      CLog::Log(LOGERROR, "{} - 创建图像字幕 shader 失败", __FUNCTION__);
      return;
    }
    const D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(device->CreateInputLayout(layout, 3, kSubtitleVS, kSubtitleVS_size, &s_il)))
      return;
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(SubtitleCB);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbd, nullptr, &s_cb)))
      return;
    D3D11_SAMPLER_DESC sdesc{};
    sdesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sdesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sdesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sdesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sdesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sdesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sdesc, &s_sampler)))
      return;
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE; // 预乘 alpha
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bd, &s_blend)))
      return;
  }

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

  // 6 个顶点（两张三角形）铺满 img 的像素矩形，u/v 全图。
  SubtitleVertex verts[6];
  const float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
  auto setV = [&](int i, float px, float py, float u, float v) {
    verts[i] = SubtitleVertex{px, py, u, v, 1.0f, 1.0f, 1.0f, 1.0f};
  };
  setV(0, img.x, img.y, u0, v0);
  setV(1, img.x + img.w, img.y, u1, v0);
  setV(2, img.x, img.y + img.h, u0, v1);
  setV(3, img.x + img.w, img.y, u1, v0);
  setV(4, img.x + img.w, img.y + img.h, u1, v1);
  setV(5, img.x, img.y + img.h, u0, v1);

  D3D11_BUFFER_DESC vbd{};
  vbd.ByteWidth = sizeof(verts);
  vbd.Usage = D3D11_USAGE_IMMUTABLE;
  vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA vsd{};
  vsd.pSysMem = verts;
  Microsoft::WRL::ComPtr<ID3D11Buffer> vb;
  if (FAILED(device->CreateBuffer(&vbd, &vsd, vb.GetAddressOf())))
    return;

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
  context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context->VSSetShader(s_vs.Get(), nullptr, 0);
  context->PSSetShader(s_ps.Get(), nullptr, 0);
  // frameSize 由顶点着色器用来把像素坐标换算成 NDC，必须绑到 VS 阶段。
  // 只绑 PS 时 VS 读到的是全 0 → 除以 0 得 inf → 顶点全被裁掉，
  // 表现为「几何算对了、Draw 也调了，但一个像素都不上屏」。
  context->VSSetConstantBuffers(0, 1, s_cb.GetAddressOf());
  context->PSSetShaderResources(0, 1, img.srv.GetAddressOf());
  context->PSSetSamplers(0, 1, s_sampler.GetAddressOf());
  const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  context->OMSetBlendState(s_blend.Get(), blendFactor, 0xFFFFFFFF);
  context->Draw(6, 0);

  ID3D11ShaderResourceView* nullSrv[1] = {nullptr};
  context->PSSetShaderResources(0, 1, nullSrv);
}

} // namespace OVERLAY
