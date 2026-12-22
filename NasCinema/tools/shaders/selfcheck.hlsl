// SPDX-License-Identifier: AGPL-3.0-or-later
cbuffer CB : register(b0) { float4 uvRect; float4 corners[4]; };
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VSOut VSMain(uint id : SV_VertexID)
{
  VSOut o;
  o.pos = float4(corners[id].xy, 0.0, 1.0);
  float u = (id == 1 || id == 3) ? uvRect.z : uvRect.x;
  float v = (id >= 2) ? uvRect.w : uvRect.y;
  o.uv = float2(u, v);
  return o;
}
float4 PSMain(VSOut i) : SV_Target { return tex.Sample(samp, i.uv); }
