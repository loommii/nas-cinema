// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）guilib/D3DResource.{h,cpp} 的 CD3DTexture 子集。
// 归类 b（复制 + 补丁）。
#pragma once

// 只移植播放渲染链路真正用到的部分：
//   · CD3DTexture：交换链后缓冲、中间目标、DXVA-HD 输出视图全靠它
//   · CD3DHelper::BitsPerPixel：Create 时算行跨距
// 未移植：CD3DEffect / CD3DBuffer / CD3DVertexShader / CD3DPixelShader / DrawQuad
// （GUI 与 output shader 专用，等 OutputShader 任务一起做）。
//
// 补丁：ID3DResource 的设备丢失回调注册是空实现 —— 不做 device lost 恢复
// （UWP 上设备丢失等于进程重启，Kodi 的重建路径在 Xbox 上从未走通）。

#include <d3d11_1.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <map>

class ID3DResource
{
public:
  virtual ~ID3DResource() = default;

  virtual void OnDestroyDevice(bool fatal) = 0;
  virtual void OnCreateDevice() = 0;

protected:
  void Register() { m_bRegistered = true; }
  void Unregister() { m_bRegistered = false; }

  bool m_bRegistered = false;
};

class CD3DHelper
{
public:
  static size_t BitsPerPixel(DXGI_FORMAT fmt);
};

class CD3DTexture : public ID3DResource
{
public:
  CD3DTexture();
  ~CD3DTexture() override;

  bool Create(UINT width, UINT height, UINT mipLevels, D3D11_USAGE usage, DXGI_FORMAT format,
              const void* pInitData = nullptr, unsigned int srcPitch = 0);

  void Release();
  bool GetDesc(D3D11_TEXTURE2D_DESC* desc) const;
  bool LockRect(UINT subresource, D3D11_MAPPED_SUBRESOURCE* res, D3D11_MAP mapType) const;
  bool UnlockRect(UINT subresource) const;

  // Accessors
  ID3D11Texture2D* Get() const { return m_texture.Get(); }
  ID3D11ShaderResourceView* GetShaderResource(DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN);
  ID3D11ShaderResourceView** GetAddressOfSRV(DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN);
  ID3D11RenderTargetView* GetRenderTarget();
  ID3D11RenderTargetView** GetAddressOfRTV();
  UINT GetWidth() const { return m_width; }
  UINT GetHeight() const { return m_height; }
  DXGI_FORMAT GetFormat() const { return m_format; }
  void GenerateMipmaps();

  void OnDestroyDevice(bool fatal) override;
  void OnCreateDevice() override;

protected:
  ID3D11RenderTargetView* GetRenderTargetInternal(unsigned idx = 0);
  unsigned int GetMemoryUsage(unsigned int pitch) const;
  bool CreateInternal(const void* pInitData = nullptr, unsigned int srcPitch = 0);

  UINT m_width = 0;
  UINT m_height = 0;
  UINT m_mipLevels = 0;
  UINT m_pitch = 0;
  UINT m_bindFlags = 0;
  UINT m_cpuFlags = 0;
  UINT m_viewIdx = 0;
  D3D11_USAGE m_usage = D3D11_USAGE_DEFAULT;
  DXGI_FORMAT m_format = DXGI_FORMAT_B8G8R8A8_UNORM;

  Microsoft::WRL::ComPtr<ID3D11Texture2D> m_texture;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_renderTargets[2];
  // 不同格式的 SRV 缓存（10bit/8bit 视图会被要求互转）
  std::map<DXGI_FORMAT, Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>> m_views;
};
