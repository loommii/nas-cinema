// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/VideoRenderers/VideoShaders/WinVideoFilter.cpp
// 的 COutputShader 部分（GPL-2.0-or-later）。补丁见头文件。

#include "kodi/render/dx/OutputShader.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/platform/StringUtils.h"
#include "kodi/render/dx/DeviceResources.h"
#include "kodi/render/dx/Dither.h"
#include "kodi/render/dx/OutputShaderBytes.h"
#include "kodi/render/dx/ToneMappers.h"

#include <cmath>
#include <cstring>

using namespace Microsoft::WRL;

namespace
{
// 输出 shader 的 HLSL 源码已移到 NasCinema/tools/shaders/output.hlsl，离线 fxc 预编译成
// OutputShaderBytes.h（kOutputShaderVS/kOutputShaderPS）。这里不再内联 HLSL、不再运行时 D3DCompile：
// exe 导入 D3DCOMPILER_47.dll 在 UWP 沙箱可能加载失败，Create 失败 → FinalOutput 不画 → 黑屏
// （AGENTS.md 平台事实 2）。

struct ShaderParams
{
  float uvRect[4];
  float corners[4][4];
  float ditherParams[4];
  float toneParams[4];
  float flags[4];
};

const size_t kDitherMatrixCount = dither_size * dither_size;

const char* ToneMapMethodName(ETONEMAPMETHOD method)
{
  switch (method)
  {
    case VS_TONEMAPMETHOD_OFF:
      return "off";
    case VS_TONEMAPMETHOD_REINHARD:
      return "reinhard";
    case VS_TONEMAPMETHOD_ACES:
      return "aces";
    case VS_TONEMAPMETHOD_HABLE:
      return "hable";
    default:
      return "unknown";
  }
}
} // namespace

COutputShader::~COutputShader()
{
  Release();
}

void COutputShader::Release()
{
  m_vs = nullptr;
  m_ps = nullptr;
  m_cb = nullptr;
  m_sampler = nullptr;
  m_ditherView = nullptr;
  m_inited = false;
}

bool COutputShader::CreateDitherView()
{
  auto* resources = DX::DeviceResources::Get();
  if (!resources || !resources->GetD3DDevice())
    return false;

  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = dither_size;
  desc.Height = dither_size;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_R16_UINT;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_IMMUTABLE;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

  D3D11_SUBRESOURCE_DATA data = {};
  data.pSysMem = dither_matrix;
  data.SysMemPitch = static_cast<UINT>(dither_size * sizeof(uint16_t));

  ComPtr<ID3D11Texture2D> texture;
  if (FAILED(resources->GetD3DDevice()->CreateTexture2D(&desc, &data, texture.GetAddressOf())))
  {
    CLog::LogF(LOGERROR, "创建 dither 矩阵纹理失败");
    return false;
  }

  return SUCCEEDED(resources->GetD3DDevice()->CreateShaderResourceView(
      texture.Get(), nullptr, m_ditherView.GetAddressOf()));
}

bool COutputShader::Create(bool useDithering, int ditherDepth, bool toneMapping,
                           ETONEMAPMETHOD toneMethod, bool HLGtoPQ)
{
  Release();

  auto* resources = DX::DeviceResources::Get();
  if (!resources || !resources->GetD3DDevice())
    return false;

  m_useDithering = useDithering;
  m_ditherDepth = ditherDepth;
  m_toneMapping = toneMapping;
  m_toneMapMethod = toneMethod;
  m_useHLGtoPQ = HLGtoPQ;
  m_ditherMax = static_cast<float>((1 << m_ditherDepth) - 1);

  // shader 是离线 fxc 预编译的字节码（OutputShaderBytes.h），不做运行时 D3DCompile：
  // exe 若导入 D3DCOMPILER_47.dll，UWP 沙箱可能加载失败 → Create 失败 → FinalOutput
  // 什么都不画 → 整屏黑（AGENTS.md 平台事实 2）。字节码没有这个依赖。
  ID3D11Device* device = resources->GetD3DDevice();
  if (FAILED(device->CreateVertexShader(kOutputShaderVS, kOutputShaderVS_size, nullptr,
                                       m_vs.GetAddressOf())) ||
      FAILED(device->CreatePixelShader(kOutputShaderPS, kOutputShaderPS_size, nullptr,
                                      m_ps.GetAddressOf())))
  {
    CLog::LogF(LOGERROR, "输出 shader 创建失败（离线字节码不匹配设备？）");
    return false;
  }

  D3D11_BUFFER_DESC cbDesc = {};
  cbDesc.ByteWidth = sizeof(ShaderParams);
  cbDesc.Usage = D3D11_USAGE_DYNAMIC;
  cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  if (FAILED(device->CreateBuffer(&cbDesc, nullptr, m_cb.GetAddressOf())))
  {
    CLog::LogF(LOGERROR, "输出 shader 常量缓冲创建失败");
    return false;
  }

  D3D11_SAMPLER_DESC samplerDesc = {};
  samplerDesc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
  samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
  samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
  samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
  if (FAILED(device->CreateSamplerState(&samplerDesc, m_sampler.GetAddressOf())))
    return false;

  if (m_useDithering && !CreateDitherView())
  {
    m_useDithering = false; // 矩阵建不出来就关掉，画面仍然正确
    CLog::LogF(LOGWARNING, "dither 矩阵创建失败，本次输出关闭 dithering");
  }

  m_inited = true;

  // 先算一遍参数：Create 之后可能还没有 SetDisplayMetadata（第一帧就是这样），
  // 峰值亮度不能留在 0，否则日志里的 peakLuminance 永远是 0，t11 无从比对。
  UpdateParameters(0, 0);

  // 这一行是 t11 的 V3 比对基准之一（tone map 开/关、方法、峰值亮度）
  CLog::LogF(LOGINFO, "output shader: toneMap={} method={} peakLuminance={:.0f}nits dither={}({}-bit) HLGtoPQ={}",
             m_toneMapping ? "on" : "off", ToneMapMethodName(m_toneMapMethod), m_luminance,
             m_useDithering ? "on" : "off", m_ditherDepth, m_useHLGtoPQ ? "yes" : "no");
  return true;
}

void COutputShader::SetDisplayMetadata(bool hasDisplayMetadata,
                                       AVMasteringDisplayMetadata displayMetadata,
                                       bool hasLightMetadata,
                                       AVContentLightMetadata lightMetadata)
{
  m_hasDisplayMetadata = hasDisplayMetadata;
  m_displayMetadata = displayMetadata;
  m_hasLightMetadata = hasLightMetadata && lightMetadata.MaxCLL;
  m_lightMetadata = lightMetadata;
  UpdateParameters(0, 0);
}

void COutputShader::SetToneMapParam(ETONEMAPMETHOD method, float param)
{
  m_toneMapMethod = method;
  m_toneMapParam = param > 0.0f ? param : 1.0f;
  UpdateParameters(0, 0);
}

// Kodi WinVideoFilter.cpp:165-226 的参数计算（三种算子的入参逐项对齐）
void COutputShader::UpdateParameters(unsigned /*sourceWidth*/, unsigned /*sourceHeight*/)
{
  m_toneP1 = 1.0f;
  m_toneP2 = 1.0f;

  // 源峰值亮度：ACES/Hable 用 CToneMappers 的加权值；Reinhard 用 MaxCLL/最大母版亮度
  m_luminance = CToneMappers::GetLuminanceValue(m_hasDisplayMetadata, m_displayMetadata,
                                                m_hasLightMetadata, m_lightMetadata);

  if (m_toneMapMethod == VS_TONEMAPMETHOD_REINHARD)
  {
    const float defParam = std::log10(100.0f) / std::log10(600.0f); // 600 nits → 0.72
    float param = defParam;

    if (m_hasLightMetadata && m_lightMetadata.MaxCLL > 0)
      param = static_cast<float>(std::log10(100.0) / std::log10(m_lightMetadata.MaxCLL));
    else if (m_hasDisplayMetadata && m_displayMetadata.has_luminance &&
             m_displayMetadata.max_luminance.den)
      param = static_cast<float>(std::log10(100.0) /
                                 std::log10(m_displayMetadata.max_luminance.num /
                                            static_cast<double>(m_displayMetadata.max_luminance.den)));

    // 参数越界说明元数据不可信，回退默认（Kodi 同判据）
    if (param < 0.1f || param > 5.0f)
      param = defParam;

    m_toneP1 = param * m_toneMapParam;
  }
  else if (m_toneMapMethod == VS_TONEMAPMETHOD_HABLE)
  {
    m_toneP1 = (10000.0f / m_luminance) * (2.0f / m_toneMapParam);
    m_toneP2 = m_luminance / (100.0f * m_toneMapParam);
  }
  else if (m_toneMapMethod == VS_TONEMAPMETHOD_ACES)
  {
    m_toneP1 = m_toneMapParam;
  }
}

void COutputShader::Render(CD3DTexture& sourceTexture,
                           const CRect& sourceRect,
                           const CPoint (&points)[4],
                           CD3DTexture& target)
{
  if (!m_inited)
    return;

  auto* resources = DX::DeviceResources::Get();
  if (!resources)
    return;

  ID3D11DeviceContext* context = resources->GetD3DContext();
  if (!context || !sourceTexture.Get() || !target.Get())
    return;

  ID3D11ShaderResourceView* srv = sourceTexture.GetShaderResource();
  if (!srv)
    return;

  ID3D11RenderTargetView* rtv = target.GetRenderTarget();
  if (!rtv)
    return;

  const float targetWidth = static_cast<float>(target.GetWidth());
  const float targetHeight = static_cast<float>(target.GetHeight());
  if (targetWidth <= 0.0f || targetHeight <= 0.0f)
    return;

  ShaderParams params = {};
  params.uvRect[0] = sourceRect.x1 / static_cast<float>(sourceTexture.GetWidth());
  params.uvRect[1] = sourceRect.y1 / static_cast<float>(sourceTexture.GetHeight());
  params.uvRect[2] = sourceRect.x2 / static_cast<float>(sourceTexture.GetWidth());
  params.uvRect[3] = sourceRect.y2 / static_cast<float>(sourceTexture.GetHeight());

  // 像素坐标 → NDC；顺序 0 左上、1 右上、2 左下、3 右下（triangle strip）
  const int order[4] = {0, 1, 3, 2};
  for (int i = 0; i < 4; i++)
  {
    const CPoint& p = points[order[i]];
    params.corners[i][0] = (p.x / targetWidth) * 2.0f - 1.0f;
    params.corners[i][1] = 1.0f - (p.y / targetHeight) * 2.0f;
    params.corners[i][2] = 0.0f;
    params.corners[i][3] = 1.0f;
  }

  params.ditherParams[0] = static_cast<float>(sourceTexture.GetWidth()) / dither_size;
  params.ditherParams[1] = static_cast<float>(sourceTexture.GetHeight()) / dither_size;
  params.ditherParams[2] = m_ditherMax;

  params.toneParams[0] = m_toneP1;
  params.toneParams[1] = m_toneP2;
  params.toneParams[2] = m_luminance;

  params.flags[0] = m_toneMapping ? 1.0f : 0.0f;

  // 只在参数变化时记一行（DEBUG）：60 fps 下每帧都打会淹掉日志（t35 分析时实测过），
  // 而这些值本来只在换片/换 HDR 状态时才变。
  if (!m_loggedRender || m_loggedToneMapping != m_toneMapping || m_loggedMethod != m_toneMapMethod ||
      m_loggedP1 != m_toneP1 || m_loggedLuminance != m_luminance ||
      m_loggedHlg != m_useHLGtoPQ || m_loggedDither != m_useDithering)
  {
    m_loggedRender = true;
    m_loggedToneMapping = m_toneMapping;
    m_loggedMethod = m_toneMapMethod;
    m_loggedP1 = m_toneP1;
    m_loggedLuminance = m_luminance;
    m_loggedHlg = m_useHLGtoPQ;
    m_loggedDither = m_useDithering;
    CLog::LogF(LOGDEBUG,
               "output shader render: toneMapping={} method={} p1={:.3f} luminance={:.0f} hlgToPQ={} dither={}",
               m_toneMapping ? 1 : 0, static_cast<int>(m_toneMapMethod), m_toneP1, m_luminance,
               m_useHLGtoPQ ? 1 : 0, m_useDithering ? 1 : 0);
  }
  params.flags[1] = m_useHLGtoPQ ? 1.0f : 0.0f;
  params.flags[2] = m_useDithering ? 1.0f : 0.0f;
  params.flags[3] = static_cast<float>(m_toneMapMethod == VS_TONEMAPMETHOD_ACES
                                           ? 1
                                           : (m_toneMapMethod == VS_TONEMAPMETHOD_HABLE ? 2 : 0));

  D3D11_MAPPED_SUBRESOURCE mapped = {};
  if (FAILED(context->Map(m_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    return;
  memcpy(mapped.pData, &params, sizeof(params));
  context->Unmap(m_cb.Get(), 0);

  D3D11_VIEWPORT viewport = {};
  viewport.Width = targetWidth;
  viewport.Height = targetHeight;
  viewport.MaxDepth = 1.0f;

  context->OMSetRenderTargets(1, &rtv, nullptr);
  context->RSSetViewports(1, &viewport);
  context->IASetInputLayout(nullptr);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  context->VSSetShader(m_vs.Get(), nullptr, 0);
  context->VSSetConstantBuffers(0, 1, m_cb.GetAddressOf());
  context->PSSetShader(m_ps.Get(), nullptr, 0);
  // PS 也必须绑常量缓冲：toneParams/flags/ditherParams 都在里面，
  // 只绑 VS 的话 PS 读到全零，表现就是「色调映射开关无效」。
  context->PSSetConstantBuffers(0, 1, m_cb.GetAddressOf());
  context->PSSetShaderResources(0, 1, &srv);

  ID3D11ShaderResourceView* dither = m_ditherView.Get();
  if (m_useDithering && dither)
    context->PSSetShaderResources(1, 1, &dither);
  else
  {
    ID3D11ShaderResourceView* none[1] = {nullptr};
    context->PSSetShaderResources(1, 1, none);
  }

  context->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
  context->Draw(4, 0);
}

std::string COutputShader::GetDebugInfo() const
{
  if (!m_inited)
    return "output shader: 未初始化";

  return StringUtils::Format("output shader: toneMap={} method={} peakLuminance={:.0f}nits dither={}({}-bit) HLGtoPQ={}",
                             m_toneMapping ? "on" : "off", ToneMapMethodName(m_toneMapMethod),
                             m_luminance, m_useDithering ? "on" : "off", m_ditherDepth,
                             m_useHLGtoPQ ? "yes" : "no");
}
