// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/VideoRenderers/VideoShaders/WinVideoFilter.cpp
// 的 COutputShader（GPL-2.0-or-later），归类 b（复制 + 补丁）。
#pragma once

// 输出 shader：把「中间目标」（DXVA-HD/PixelShader 渲染的结果）贴到后缓冲。
// 真正要它做的事只有三件（裁剪结果）：
//   1) 色调映射：HDR10/HLG 片源在 SDR 输出上必须压到 SDR 白点，否则高光被裁（§11.6）
//   2) dithering：8bit 输出时的量化噪点，抑制暗部色带（§11.8）
//   3) HLG→PQ：Windows 不支持 HLG 直通，HDR 输出时按 BT.2100 转 PQ（§11.4）
// 未移植：3DLUT/CMS（不做色彩管理）、卷积 HQ scaler（属 PS 渲染器路径）、对比度/亮度滤镜。
//
// 【与 Kodi 的实现差异】
// Kodi 用 D3DX11Effects 加载 system/shaders/output_d3d.fx，本仓库快照里没有 system/ 目录，
// 也没有 Effects11 源码。所以着色器一律离线 fxc 预编译成字节码内嵌（OutputShaderBytes.h，
// 生成脚本见该文件头）：UWP 沙箱里没有 d3dcompiler_47，运行时 D3DCompile 在主机上直接失败
// （曾导致整屏黑且无降级）。参数与判据逐项对齐 WinVideoFilter.cpp:165-254
// （Reinhard 的 log10 系数、ACES/Hable 的 lumin 参数、dither 的
// (源宽/64, 源高/64, (1<<depth)-1)、HLG→PQ），三种算子的曲线按公开形式实现。
// 若后续拿到 Kodi 的 .fx，改 HLSL 后重跑生成脚本即可，参数接口不变。

#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/render/dx/D3DResource.h"

#include <wrl/client.h>

#include <string>

extern "C"
{
#include <libavutil/mastering_display_metadata.h>
}

// cores/VideoSettings.h:144-151（数值必须与 Kodi 相同：进日志、被比较）
enum ETONEMAPMETHOD
{
  VS_TONEMAPMETHOD_OFF = 0,
  VS_TONEMAPMETHOD_REINHARD = 1,
  VS_TONEMAPMETHOD_ACES = 2,
  VS_TONEMAPMETHOD_HABLE = 3,
  VS_TONEMAPMETHOD_MAX
};

class COutputShader
{
public:
  COutputShader() = default;
  ~COutputShader();

  // HLGtoPQ：输出是 HDR（PQ 色空间）且源是 HLG 时置 true
  bool Create(bool useDithering, int ditherDepth, bool toneMapping, ETONEMAPMETHOD toneMethod,
              bool HLGtoPQ);
  void Release();

  void Render(CD3DTexture& sourceTexture,
              const CRect& sourceRect,
              const CPoint (&points)[4],
              CD3DTexture& target);

  void SetDisplayMetadata(bool hasDisplayMetadata,
                          AVMasteringDisplayMetadata displayMetadata,
                          bool hasLightMetadata,
                          AVContentLightMetadata lightMetadata);
  // param 来自 CVideoSettings.m_ToneMapParam（契约里是字符串，这里已解析成 float）
  void SetToneMapParam(ETONEMAPMETHOD method, float param);

  // 供日志/调试面板：当前 tone map 的判定依据（t11 的 V3 比对要用这一行）
  std::string GetDebugInfo() const;

  bool IsInitialized() const { return m_inited; }

private:
  bool CreateDitherView();
  void UpdateParameters(unsigned sourceWidth, unsigned sourceHeight);

  Microsoft::WRL::ComPtr<ID3D11VertexShader> m_vs;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> m_ps;
  Microsoft::WRL::ComPtr<ID3D11Buffer> m_cb;
  Microsoft::WRL::ComPtr<ID3D11SamplerState> m_sampler;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_ditherView;

  bool m_inited = false;
  bool m_useDithering = false;
  bool m_toneMapping = false;
  bool m_useHLGtoPQ = false;
  int m_ditherDepth = 8;

  ETONEMAPMETHOD m_toneMapMethod = VS_TONEMAPMETHOD_OFF;
  float m_toneMapParam = 1.0f;

  bool m_hasDisplayMetadata = false;
  bool m_hasLightMetadata = false;
  AVMasteringDisplayMetadata m_displayMetadata = {};
  AVContentLightMetadata m_lightMetadata = {};

  // 计算出来的 shader 参数（每次 SetDisplayMetadata/SetToneMapParam 后重算）
  float m_toneP1 = 1.0f;
  float m_toneP2 = 1.0f;
  float m_luminance = 0.0f;
  float m_ditherMax = 255.0f;

  // t35：日志去抖（每帧打会淹掉 playback.log）
  bool m_loggedRender = false;
  bool m_loggedToneMapping = false;
  ETONEMAPMETHOD m_loggedMethod = VS_TONEMAPMETHOD_OFF;
  float m_loggedP1 = 0.0f;
  float m_loggedLuminance = 0.0f;
  bool m_loggedHlg = false;
  bool m_loggedDither = false;
};
