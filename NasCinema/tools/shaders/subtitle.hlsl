// SPDX-License-Identifier: AGPL-3.0-or-later
// 字幕合成：一张 R8 alpha 图集 → 后缓冲（alpha blend）。
// 与 Kodi OverlayRendererDX 的 COverlayQuadsDX 等价：顶点已按像素坐标 / 帧尺寸归一化到 [0,1]，
// 像素着色器只采样 alpha 并乘顶点色（预乘 alpha）。
// 不依赖 GUI shader：顶点输入是 NDC 坐标，PS 输出预乘 alpha，混合状态由 CPU 侧设置。

cbuffer SubtitleCB : register(b0)
{
    float2 frameSize; // 帧尺寸（像素），用于把像素坐标转 NDC
    float2 pad;
};

Texture2D<float> tex : register(t0);
SamplerState samp : register(s0);

struct VS_INPUT
{
    float2 pos   : POSITION;   // 像素坐标（左上角原点）
    float2 uv    : TEXCOORD0;  // 图集 UV（像素）
    float4 color : COLOR;      // 预乘 RGBA（r,g,b 已乘 a）
};

struct PS_INPUT
{
    float4 pos   : SV_POSITION;
    float2 uv    : TEXCOORD0;
    float4 color : COLOR;
};

PS_INPUT VSMain(VS_INPUT input)
{
    PS_INPUT o;
    // 像素 → NDC：x = 2x/W - 1，y = 1 - 2y/H
    float2 ndc;
    ndc.x = input.pos.x / frameSize.x * 2.0 - 1.0;
    ndc.y = 1.0 - input.pos.y / frameSize.y * 2.0;
    o.pos = float4(ndc, 0.0, 1.0);
    o.uv = input.uv;
    o.color = input.color;
    return o;
}

float4 PSMain(PS_INPUT input) : SV_TARGET
{
    float a = tex.Sample(samp, input.uv);
    // 预乘 alpha：颜色已乘 a，再乘图集 alpha
    return float4(input.color.rgb * a, input.color.a * a);
}
