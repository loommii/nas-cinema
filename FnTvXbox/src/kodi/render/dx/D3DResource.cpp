// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）guilib/D3DResource.cpp:26-500 的 CD3DTexture 部分。
//
// 补丁：
//   · DX::Windowing()->IsFormatSupport(...) → DX::DeviceResources::Get()->IsFormatSupport(...)
//     （Kodi 把能力查询放在渲染系统里；我们只有 DeviceResources 一个设备入口）
//   · 去掉 SaveTexture/RestoreTexture（device lost 恢复路径，不做）
//   · 去掉 DrawQuad（GUI 专用，需要 GUIShader）

#include "kodi/render/dx/D3DResource.h"

#include "kodi/platform/KodiLog.h"
#include "kodi/render/dx/DeviceResources.h"
#include "kodi/render/dx/DirectXHelper.h"

using namespace Microsoft::WRL;

size_t CD3DHelper::BitsPerPixel(DXGI_FORMAT fmt)
{
  switch (fmt)
  {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
      return 128;

    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
      return 96;

    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
      return 64;

    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
      return 32;

    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
      return 16;

    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_A8_UNORM:
      return 8;

    // 视频格式按「每像素总位数（含共用的色度平面）」算，用于行跨距
    case DXGI_FORMAT_NV12:
      return 12;
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_P016:
      return 24;

    default:
      return 32;
  }
}

CD3DTexture::CD3DTexture() = default;

CD3DTexture::~CD3DTexture()
{
  Release();
}

bool CD3DTexture::Create(UINT width, UINT height, UINT mipLevels, D3D11_USAGE usage, DXGI_FORMAT format,
                         const void* pInitData, unsigned int srcPitch)
{
  m_width = width;
  m_height = height;
  m_mipLevels = mipLevels;
  Release();

  if (format == DXGI_FORMAT_UNKNOWN)
    format = DXGI_FORMAT_B8G8R8A8_UNORM;

  auto* resources = DX::DeviceResources::Get();
  if (!resources)
  {
    CLog::LogF(LOGERROR, "CD3DTexture::Create: 没有 DeviceResources");
    return false;
  }

  if (!resources->IsFormatSupport(format, D3D11_FORMAT_SUPPORT_TEXTURE2D))
  {
    CLog::LogF(LOGERROR, "unsupported texture format {}", DX::DXGIFormatToString(format));
    return false;
  }

  m_cpuFlags = 0;
  if (usage == D3D11_USAGE_DYNAMIC || usage == D3D11_USAGE_STAGING)
  {
    m_cpuFlags |= D3D11_CPU_ACCESS_WRITE;
    if (usage == D3D11_USAGE_STAGING)
      m_cpuFlags |= D3D11_CPU_ACCESS_READ;
  }

  m_format = format;
  m_usage = usage;

  m_bindFlags = 0;
  if (usage == D3D11_USAGE_DEFAULT && resources->IsFormatSupport(format, D3D11_FORMAT_SUPPORT_RENDER_TARGET))
    m_bindFlags |= D3D11_BIND_RENDER_TARGET;
  if (usage != D3D11_USAGE_STAGING)
  {
    if (resources->IsFormatSupport(format, D3D11_FORMAT_SUPPORT_SHADER_LOAD) ||
        resources->IsFormatSupport(format, D3D11_FORMAT_SUPPORT_SHADER_SAMPLE))
      m_bindFlags |= D3D11_BIND_SHADER_RESOURCE;
    if (resources->IsFormatSupport(format, D3D11_FORMAT_SUPPORT_DECODER_OUTPUT))
      m_bindFlags |= D3D11_BIND_DECODER;
  }

  if (!CreateInternal(pInitData, srcPitch))
  {
    CLog::LogF(LOGERROR, "failed to create texture.");
    return false;
  }

  Register();
  return true;
}

bool CD3DTexture::CreateInternal(const void* pInitData, unsigned int srcPitch)
{
  auto* resources = DX::DeviceResources::Get();
  if (!resources)
    return false;

  ID3D11Device* device = resources->GetD3DDevice();
  ID3D11DeviceContext* context = resources->GetD3DContext();
  if (!device)
    return false;

  UINT miscFlags = 0;
  bool autogenmm = false;
  if (m_mipLevels == 0 && resources->IsFormatSupport(m_format, D3D11_FORMAT_SUPPORT_MIP_AUTOGEN))
  {
    autogenmm = pInitData != nullptr;
    miscFlags |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
  }
  else
  {
    m_mipLevels = 1;
  }

  CD3D11_TEXTURE2D_DESC textureDesc(m_format, m_width, m_height, 1, m_mipLevels, m_bindFlags, m_usage,
                                    m_cpuFlags, 1, 0, miscFlags);
  D3D11_SUBRESOURCE_DATA initData = {};
  initData.pSysMem = pInitData;
  initData.SysMemPitch = srcPitch ? srcPitch : static_cast<UINT>(CD3DHelper::BitsPerPixel(m_format) * m_width / 8);
  initData.SysMemSlicePitch = 0;

  const HRESULT hr = device->CreateTexture2D(&textureDesc, (!autogenmm && pInitData) ? &initData : nullptr,
                                            m_texture.ReleaseAndGetAddressOf());
  if (SUCCEEDED(hr) && autogenmm && context)
    context->UpdateSubresource(m_texture.Get(), 0, nullptr, pInitData, initData.SysMemPitch, 0);

  if (autogenmm)
    GenerateMipmaps();

  return SUCCEEDED(hr);
}

ID3D11ShaderResourceView* CD3DTexture::GetShaderResource(DXGI_FORMAT format)
{
  if (!m_texture)
    return nullptr;

  if (format == DXGI_FORMAT_UNKNOWN)
    format = m_format;

  auto* resources = DX::DeviceResources::Get();
  if (!resources)
    return nullptr;

  if (!resources->IsFormatSupport(format, D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) &&
      !resources->IsFormatSupport(format, D3D11_FORMAT_SUPPORT_SHADER_LOAD))
    return nullptr;

  if (!m_views[format])
  {
    ComPtr<ID3D11ShaderResourceView> view;
    CD3D11_SHADER_RESOURCE_VIEW_DESC srvDesc(D3D11_SRV_DIMENSION_TEXTURE2D, format);
    const HRESULT hr = resources->GetD3DDevice()->CreateShaderResourceView(m_texture.Get(), &srvDesc,
                                                                          view.GetAddressOf());
    if (SUCCEEDED(hr))
      m_views.insert_or_assign(format, view);
    else
      CLog::LogF(LOGWARNING, "cannot create texture view.");
  }

  return m_views[format].Get();
}

ID3D11ShaderResourceView** CD3DTexture::GetAddressOfSRV(DXGI_FORMAT format)
{
  if (format == DXGI_FORMAT_UNKNOWN)
    format = m_format;

  if (!m_views[format])
    GetShaderResource(format);

  return m_views[format].GetAddressOf();
}

ID3D11RenderTargetView* CD3DTexture::GetRenderTarget()
{
  return GetRenderTargetInternal(m_viewIdx);
}

ID3D11RenderTargetView** CD3DTexture::GetAddressOfRTV()
{
  if (!m_renderTargets[m_viewIdx])
    GetRenderTargetInternal(m_viewIdx);
  return m_renderTargets[m_viewIdx].GetAddressOf();
}

void CD3DTexture::Release()
{
  Unregister();

  m_views.clear();
  m_renderTargets[0] = nullptr;
  m_renderTargets[1] = nullptr;
  m_texture = nullptr;
}

bool CD3DTexture::GetDesc(D3D11_TEXTURE2D_DESC* desc) const
{
  if (!m_texture)
    return false;
  m_texture->GetDesc(desc);
  return true;
}

bool CD3DTexture::LockRect(UINT subresource, D3D11_MAPPED_SUBRESOURCE* res, D3D11_MAP mapType) const
{
  auto* resources = DX::DeviceResources::Get();
  if (!m_texture || !resources || !resources->GetD3DContext())
    return false;

  if (m_usage != D3D11_USAGE_DYNAMIC && m_usage != D3D11_USAGE_STAGING)
    return false;

  return SUCCEEDED(resources->GetD3DContext()->Map(m_texture.Get(), subresource, mapType, 0, res));
}

bool CD3DTexture::UnlockRect(UINT subresource) const
{
  auto* resources = DX::DeviceResources::Get();
  if (!m_texture || !resources || !resources->GetD3DContext())
    return false;

  resources->GetD3DContext()->Unmap(m_texture.Get(), subresource);
  return true;
}

ID3D11RenderTargetView* CD3DTexture::GetRenderTargetInternal(unsigned idx)
{
  if (!m_texture)
    return nullptr;

  auto* resources = DX::DeviceResources::Get();
  if (!resources || m_format == DXGI_FORMAT_UNKNOWN)
    return nullptr;

  if (!m_renderTargets[idx])
  {
    CD3D11_RENDER_TARGET_VIEW_DESC rtvDesc(D3D11_RTV_DIMENSION_TEXTURE2DARRAY, m_format, 0, idx, 1);
    if (FAILED(resources->GetD3DDevice()->CreateRenderTargetView(m_texture.Get(), &rtvDesc,
                                                               m_renderTargets[idx].GetAddressOf())))
      return nullptr;
  }
  return m_renderTargets[idx].Get();
}

unsigned int CD3DTexture::GetMemoryUsage(unsigned int pitch) const
{
  const unsigned int bits = static_cast<unsigned int>(CD3DHelper::BitsPerPixel(m_format));
  if (bits < 8)
    return pitch * m_height * bits / 8;
  return pitch * m_height * bits / 8;
}

void CD3DTexture::GenerateMipmaps()
{
  auto* resources = DX::DeviceResources::Get();
  if (!m_texture || !resources || !resources->GetD3DContext())
    return;

  ID3D11ShaderResourceView* view = GetShaderResource();
  if (view)
    resources->GetD3DContext()->GenerateMips(view);
}

void CD3DTexture::OnDestroyDevice(bool /*fatal*/)
{
  Release();
}

void CD3DTexture::OnCreateDevice()
{
}
