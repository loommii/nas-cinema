// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega cores/AudioEngine/Engines/ActiveAE/ActiveAEFilter.{h,cpp}
// （GPL-2.0-or-later），归类 b（复制 + 只留 PCM 交织这一条路径）。
//
// 为什么需要它：倍速播放时音频必须跟着变速，但不能变调。Kodi 用 ffmpeg 的 atempo
// 滤镜做保持音调的变速（WSOLA），而 swr 的 swr_set_compensation 是硬拉样本率、会变调，
// 只适合做 A/V 纠偏那种千分级的小补偿。Kodi 的分工在 `CActiveAEStreamBuffers::SetRR`
// （ActiveAEStream.cpp:718-731）：
//   |rr−1| < atempoThreshold（1%）→ rr 交给 swr（小纠偏，听不出来）
//   否则                        → swr 驻 1.0，tempo = 1/rr 交给 atempo（大变调走滤镜）
//
// 与上游的差异（都是本工程的形态所致）：
//   1. 只支持交织格式（`AE_FMT_FLOAT` 等），没有 planar / 重映射矩阵 —— 我们只有
//      「解码输出 → sink 格式」这一条直通链（B 方案）。
//   2. 不挂 A/V 纠偏：这个滤镜只吃大倍速，纠偏仍由 swr 负责；两者职责分开后，
//      SyncStream 的 rr 不会再把倍速放大成变调。
//   3. 输出 FIFO 由调用方（ActiveAE）持有，这里只做「喂 N 帧 → 取若干帧」，
//      与上游 `CActiveAEBufferPoolAtempo::ProcessBuffers` 的循环语义等价。
#pragma once

#include "kodi/contracts/Audio.h"

#include <cstdint>
#include <vector>

struct AVFilterGraph;
struct AVFilterContext;
struct AVFrame;

class CAETempoFilter
{
public:
  CAETempoFilter() = default;
  ~CAETempoFilter();

  // fmt 必须是交织格式（本工程只有这一种）。tempo 在 Initialize 时不生效，
  // 由 SetTempo 设置；tempo==1.0 等价于 Close（不建图）。
  bool Initialize(AEDataFormat fmt, unsigned int sampleRate, unsigned int channels);
  void Close();
  bool IsActive() const { return m_graph != nullptr; }

  // 设置变速比（1.0 = 原速）。超出 [0.5, 2.0] 会被夹住（atempo 滤镜自身的范围）。
  // 返回 false 表示滤镜建不起来（调用方应退回 swr 路径，别静默丢声音）。
  bool SetTempo(double tempo);
  double GetTempo() const { return m_tempo; }

  // 喂 inFrames 帧、最多取 outMaxFrames 帧。返回输出帧数（0 = 还需要更多输入），<0 = 出错。
  // 必须先喂再取；滤镜内部有 WSOLA 的重叠窗口，刚喂进去的数据不会立刻全出来。
  // outMaxFrames 不足时剩余样本留在内部（下次 Process 先吐），不会丢。
  int Process(uint8_t* out, int outMaxFrames, const uint8_t* in, int inFrames);

  // 滤镜内部还压着多少帧（折算成输出帧数：tempo<1 时输入会变多，反之变少）。
  // 用于 GetStreamBufferedTime 的延迟估计。
  int GetBufferedFrames() const;

private:
  bool CreateGraph(double tempo);
  void DrainEof();

  AVFilterGraph* m_graph{nullptr};
  AVFilterContext* m_src{nullptr};
  AVFilterContext* m_sink{nullptr};
  AVFrame* m_inFrame{nullptr};
  AVFrame* m_outFrame{nullptr};
  AVChannelLayout m_layout{};
  AEDataFormat m_fmt{AE_FMT_INVALID};
  unsigned int m_sampleRate{0};
  unsigned int m_channels{0};
  unsigned int m_frameSize{0};  // 每帧字节数（交织）
  double m_tempo{1.0};
  int64_t m_samplesIn{0};       // 累计喂入帧数
  int64_t m_samplesOut{0};      // 累计取出帧数（按输出帧计）
  bool m_eof{false};
  // 上次取剩的样本（输出帧数不够时的尾巴）；Process 先吐它再问滤镜。
  std::vector<uint8_t> m_pending;
  unsigned int m_pendingFrames{0};
  unsigned int m_pendingOffset{0};
};
