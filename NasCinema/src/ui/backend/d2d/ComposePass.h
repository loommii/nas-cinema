// SPDX-License-Identifier: AGPL-3.0-or-later
// UI 层合成：把 B8G8R8A8 中间层（预乘 alpha）全屏合成到交换链后缓冲。
//
// D2D 不能以 R10G10B10A2_UNORM 为渲染目标，而 4K HDR 的交换链就是 10bit，所以 UI 全部画在
// B8G8R8A8 中间纹理上，再用一个全屏三角形把预乘色合成到后缓冲。采样与混合都是 1:1 无滤波
// 缩放（中间层与后缓冲同尺寸），SDR 颜色不偏移。
//
// 着色器内嵌字节码：UWP 应用容器拿不到 d3dcompiler_47，运行时 D3DCompile 在主机上会失败（t87）。
// 两个数组由 fxc 离线编译（vs_4_0 VSMain / ps_4_0 PSMain），改动 HLSL 必须重新离线编译并
// 替换数组，不要再引入运行期编译。
#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>

namespace ui::d2d
{

// 合成层日志：UWP 构建走应用日志（src/Log.h → LocalState\playback.log），
// 桌面自测（无 _WINRT_DLL）走 OutputDebugString，不把 UWP 日志设施拉进控制台程序。
// 成功/失败各一行，失败带 hr，主机取证时一眼能判断 10bit 路径是否真的起来了。
void ComposeLog(char const* fmt, ...);

class CComposePass
{
public:
  // 返回是否成功（保持 bool：既有调用点 selfcheck 与 CDrawContext 都按布尔用）；
  // 失败的 HRESULT 通过出参带出，方便调用方把 hr 写进日志（内部也已各记一行 ERROR）。
  bool Initialize(ID3D11Device* device, HRESULT* outHr = nullptr);
  void Dispose();

  // src 必须是 B8G8R8A8_UNORM（预乘 alpha）的 SRV；dst 可以是任意 *_UNORM 后缓冲 RTV。
  // 会临时改 OM/IA/VS/PS/采样器，调用后把 SRV 解绑，不留悬挂引用。
  bool Compose(ID3D11DeviceContext* context,
               ID3D11ShaderResourceView* src,
               ID3D11RenderTargetView* dst,
               uint32_t width,
               uint32_t height);

  bool IsReady() const { return m_pixelShader != nullptr; }

private:
  Microsoft::WRL::ComPtr<ID3D11VertexShader> m_vertexShader;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> m_pixelShader;
  Microsoft::WRL::ComPtr<ID3D11SamplerState> m_sampler;
  Microsoft::WRL::ComPtr<ID3D11BlendState> m_blend;
  Microsoft::WRL::ComPtr<ID3D11RasterizerState> m_rasterizer;
};

} // namespace ui::d2d
