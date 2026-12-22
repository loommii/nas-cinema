// SPDX-License-Identifier: AGPL-3.0-or-later
cbuffer CB : register(b0)
{
  float4 uvRect;        // u1, v1, u2, v2
  float4 corners[4];    // NDC 四角（0 左上、1 右上、2 左下、3 右下）
  float4 ditherParams;  // 源宽/64, 源高/64, (1<<depth)-1, 0
  float4 toneParams;    // p1, p2, luminance(nits), 0
  float4 flags;         // toneMapping, hlgToPQ, dithering, 0
};

Texture2D tex : register(t0);
SamplerState samp : register(s0);
Texture2D<uint> ditherMatrix : register(t1);

struct VSOut
{
  float4 pos : SV_POSITION;
  float2 uv : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID)
{
  VSOut o;
  o.pos = float4(corners[id].xy, 0.0, 1.0);
  float u = (id == 1 || id == 3) ? uvRect.z : uvRect.x;
  float v = (id >= 2) ? uvRect.w : uvRect.y;
  o.uv = float2(u, v);
  return o;
}

// ---- SMPTE ST 2084（PQ）
static const float PQ_m1 = 2610.0 / 16384.0;
static const float PQ_m2 = 2523.0 / 4096.0 * 128.0;
static const float PQ_c1 = 3424.0 / 4096.0;
static const float PQ_c2 = 2413.0 / 4096.0 * 32.0;
static const float PQ_c3 = 2392.0 / 4096.0 * 32.0;

float3 PQToLinear(float3 v)
{
  float3 p = pow(max(v, 0.0), 1.0 / PQ_m2);
  float3 num = max(p - PQ_c1, 0.0);
  float3 den = max(PQ_c2 - PQ_c3 * p, 1e-6);
  return pow(num / den, 1.0 / PQ_m1); // 0..1 对应 0..10000 nits
}

float3 LinearToPQ(float3 v)
{
  float3 p = pow(max(v, 0.0), PQ_m1);
  return pow((PQ_c1 + PQ_c2 * p) / (1.0 + PQ_c3 * p), PQ_m2);
}

// ---- BT.2100 HLG → PQ（Windows 不支持 HLG 直通，Kodi 用 HDR10 + 参考元数据代替）
float3 HLGToPQ(float3 v)
{
  const float a = 0.17883277;
  const float b = 0.28466892;
  const float c = 0.55991073;
  float3 l;
  l.r = v.r <= 0.5 ? (v.r * v.r) / 3.0 : (exp((v.r - c) / a) + b) / 12.0;
  l.g = v.g <= 0.5 ? (v.g * v.g) / 3.0 : (exp((v.g - c) / a) + b) / 12.0;
  l.b = v.b <= 0.5 ? (v.b * v.b) / 3.0 : (exp((v.b - c) / a) + b) / 12.0;
  // 系统 gamma 1.2，参考白 1000 nits（POWER 后归一化到 PQ 的 10000 nits 刻度）
  l = pow(max(l, 0.0), 1.2) * (1000.0 / 10000.0);
  return LinearToPQ(l);
}

// ---- 三种色调映射算子。输入是「相对 SDR 白」的线性亮度（100 nits = 1.0）
float3 ReinhardExtended(float3 L, float peakNorm, float param)
{
  // 扩展 Reinhard：峰值恰好压到 1.0；param 用来微调压缩强度（Kodi 的 g_toneP1）
  float Lw = max(peakNorm * param, 1e-3);
  return L * (1.0 + L / (Lw * Lw)) / (1.0 + L);
}

float3 ACESFilm(float3 x)
{
  // Narkowicz 的 ACES 近似（Kodi 的 ACES 路径同属这一类曲线）
  const float a = 2.51;
  const float b = 0.03;
  const float c = 2.43;
  const float d = 0.59;
  const float e = 0.14;
  return saturate((x * (a * x + b)) / (x * (c * x + d) + e));
}

float3 HableCurve(float3 x)
{
  const float A = 0.15, B = 0.50, C = 0.10, D = 0.20, E = 0.02, F = 0.30;
  return ((x * (A * x + C * B) + D * E) / (x * (A * x + B) + D * F)) - E / F;
}

float4 PSMain(VSOut i) : SV_Target
{
  float3 c = tex.Sample(samp, i.uv).rgb;

  if (flags.y > 0.5) // HLG → PQ
    c = HLGToPQ(c);

  if (flags.x > 0.5) // 色调映射（HDR 片源 + SDR 输出）
  {
    float peakNits = max(toneParams.z, 100.0);
    float peakNorm = peakNits / 100.0;            // 以 SDR 白（100 nits）为单位
    float3 L = PQToLinear(c) * 100.0;             // 0..1(PQ) → 0..100(相对 SDR 白)

    float3 mapped;
    if (flags.w < 0.5)      // Reinhard（Kodi 默认方法）
      mapped = ReinhardExtended(L, peakNorm, toneParams.x);
    else if (flags.w < 1.5) // ACES
      mapped = ACESFilm(L / peakNorm) * 1.0;
    else                    // Hable
    {
      float3 x = L * toneParams.x;
      mapped = HableCurve(x) / max(HableCurve(toneParams.y), 1e-5);
    }

    // 线性 → G22（SDR 交换链是 G22 色空间）
    c = pow(saturate(mapped), 1.0 / 2.2);
  }

  if (flags.z > 0.5) // dithering：在 LSB 上加一档噪声
  {
    int2 p = int2(fmod(i.pos.xy * 64.0 / ditherParams.xy, 64.0));
    p = clamp(p, int2(0, 0), int2(63, 63)); // 64x64 矩阵（见 Dither.h）
    float d = ditherMatrix.Load(int3(p, 0)) / 65535.0;
    c += (d - 0.5) / max(ditherParams.z, 1.0);
  }

  return float4(saturate(c), 1.0);
}
