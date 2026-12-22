// SPDX-License-Identifier: AGPL-3.0-or-later
// 字幕图像层（PGS/DVD/DVB）合成：RGBA8 纹理 → 后缓冲（预乘 alpha）。
// 与文本/ASS 的 subtitle.hlsl 同一套 VS（subtitle_vs.cso 直接复用），差别只在 PS：
// 这里采样的是 RGBA 颜色纹理，图集版采样的是 R8 alpha。
// 顶点格式、像素→NDC 换算、混合状态都与 subtitle.hlsl 完全一致。

cbuffer SubtitleCB : register(b0)
{
    float2 frameSize; // 帧尺寸（像素）
    float2 pad;
};

Texture2D<float4> tex : register(t0);
SamplerState samp : register(s0);

struct VS_INPUT
{
    float2 pos   : POSITION;   // 像素坐标（左上角原点）
    float2 uv    : TEXCOORD0;
    float4 color : COLOR;
};

struct PS_INPUT
{
    float4 pos   : SV_POSITION;
    float2 uv    : TEXCOORD0;
    float4 color : COLOR;
};

float4 PSMainImage(PS_INPUT input) : SV_TARGET
{
    // 纹理已是预乘 alpha（convert_rgba mergealpha / RGBA32 overlay 自带），
    // 顶点色只用来整体调透明（当前恒为 1）。
    float4 c = tex.Sample(samp, input.uv);
    return float4(c.rgb * input.color.rgb, c.a * input.color.a);
}
