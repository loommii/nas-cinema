// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/AudioEngine/Engines/ActiveAE/ActiveAEResampleFFMPEG.{h,cpp}
// （GPL-2.0-or-later），归类 b：保留 swr 的用法与 SetRR 的补偿数学，删掉重映射矩阵/抖动/atempo。
// 22.0rc2 对齐（#138 S7）：Resample 采用带整样本余量累计的 swr_set_compensation（见 .cpp）。
#pragma once

// 重采样器：把解码输出的 PCM 转到 sink 格式（48 kHz / float / 同声道数），并承担 A/V 纠偏的
// 变速 —— Kodi 用 swr_set_compensation(delta, distance) 实现，公式按上游逐项移植
// （ActiveAEResampleFFMPEG.cpp:191-210），因为 SyncStream 的 CalcResampleRatio 结果就是喂给它的。

#include "kodi/contracts/Audio.h"

#include <atomic>
#include <cstdint>

struct SwrContext;

class CAEResampler
{
public:
  CAEResampler() = default;
  ~CAEResampler();

  bool Init(const AEAudioFormat& inputFormat, const AEAudioFormat& outputFormat);
  void UnInit();
  bool IsInitialized() const { return m_pContext != nullptr; }

  // 重采样一段交织 PCM。outMaxFrames 是输出缓冲能容纳的帧数。
  // ratio 由 SetRR 提供（1.0 = 不纠偏）；返回输出帧数，<0 = 出错。
  // 调用方必须按 inFrames 全额推进输入游标：libswresample 每次调用都会把喂进去的输入
  // 全部取走（没转换完的进它自己的 in_buffer），不存在「留在调用方缓冲里」的那一截；
  // 按「转换量」推进会把已经进了 swr 的样本重复喂一遍。
  int Resample(uint8_t* out, int outMaxFrames, const uint8_t* in, int inFrames);

  // 喂 inFrames 帧最多能产出多少帧（走 swr_get_out_samples，已含内部积压与 rr 补偿）。
  // 调用方用它分配输出缓冲，就不会因为容量截断而把输入积压起来。返回 <0 = 出错。
  int GetMaxOutputFrames(int inFrames);

  void SetRR(double rr) { m_rr = rr; }
  double GetRR() const { return m_rr; }

  // swr 内部还压着多少输入帧（用于 GetCacheTime 的精确估计）
  int GetBufferedSamples() const;

private:
  SwrContext* m_pContext{nullptr};
  AEAudioFormat m_inFormat;
  AEAudioFormat m_outFormat;
  double m_rr{1.0};
  bool m_doesResample{false};
  // 22.0：swr_set_compensation 的整样本换算余量（见 Resample）。ratio 接近 1 或单次喂入很短时
  // 请求的补偿不足一个样本，直接截断会永久丢失；未凑整的部分随输入累计到下次。
  double m_compensationRemainder{0.0};
  int64_t m_compensationInput{0};
};
