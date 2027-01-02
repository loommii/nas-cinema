// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// 播放控制对下游四个模块的注入点。
//
// 为什么需要它（偏离 Kodi）：Kodi 的 CVideoPlayer 直接 `CDVDFactoryInputStream::CreateInputStream`
// / `CDVDFactoryDemuxer::CreateDemuxer` / `CDVDFactoryCodec::CreateVideoCodec` / `new CRenderManager`
// / `new CVideoPlayerAudio`。这四个模块由不同的人并行落地，
// 直接 new 会让「谁的模块先编过」决定全队能不能链接。改成 std::function 注入后：
//   · player 只依赖 contracts 的接口类型，链接期不依赖下游符号（IRenderMsg 除外，见下）；
//   · 下游模块只需实现 contracts 的接口 + 一个构造；
//   · App 在一个地方装配，也只有它知道「用哪套实现」。
// 语义与调用顺序不变：仍是 Kodi VideoPlayer.cpp:756-1017、VideoPlayerVideo.cpp:104-164 的次序。

#include "kodi/contracts/Clock.h"
#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Demuxer.h"
#include "kodi/contracts/Platform.h"
#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/contracts/VideoCodec.h"
#include "kodi/contracts/VideoRenderer.h"
#include "kodi/player/IVideoPlayer.h"

#include <functional>
#include <memory>
#include <string>

class CProcessInfo;

struct PlayerFactories
{
  // 输入层（input/）：URL → 字节流。每次 read/seek 都要重新签 Authx。
  // 第二参数是失败时的致命 HTTP 状态码出口（可为空）：工厂里 Open() 就失败时（首请求即
  // 410/403 等）输入流会随失败一起析构，状态码只能从这里带出，否则 OnExit 丢链接失效。
  std::function<std::shared_ptr<IInputStream>(const std::string& url, int* fatalStatusOut)>
      createInputStream;

  // 解封装（demux/）：没设则播放器判定为「打不开」。
  // 第二参数是「Open 之前登记」的回调：工厂必须在调 demuxer->Open() 之前把实例交给它。
  // 原因：HLS 的 Open 会同步拉子播放列表（可能几十秒），这期间 CloseFile 必须能 Abort 到它
  // （否则播放线程卡在 Open 里，下一次 Open 永远排不上；t109 实机复现）。
  // 允许为空（自测/单文件路径不需要）。
  // 第三参数是失败时的致命 HTTP 状态码出口（可为空）：Open 失败时工厂在销毁解封装器之前把
  // demuxer->GetFatalError() 写进去。首片 HLS 分片 410 就发生在 Open 里、解封装器随失败一起析构，
  // 不从这里带出来，CVideoPlayer::OnExit 只能看到「打不开」而丢链接失效（410）。
  std::function<std::shared_ptr<IDemuxer>(const std::shared_ptr<IInputStream>&,
                                          const std::function<void(IDemuxer*)>&, int*)>
      createDemuxer;

  // 视频解码（codec/）：hints + 播放统计视图 → 解码器
  std::function<std::unique_ptr<IVideoCodec>(CDVDStreamInfo&, CProcessInfo&)> createVideoCodec;

  // 渲染（render/）：CVideoPlayer 自己作为 IRenderMsg 传进去（Kodi: CRenderManager(clock, this)）
  std::function<std::unique_ptr<IRenderManager>(IClock&, IRenderMsg*)> createRenderManager;

  // 音频解码（codec/）：hints + 进程信息 + 直通判定（allowpassthrough / allowdtshddecode /
  // ptStreamType）→ 音频解码器。参数表照上游 CDVDFactoryCodec::CreateAudioCodec（#142 S3）。
  // 为空 = 只播视频（CVideoPlayer 走「没有音频流」分支）；音频播放器本身由 player 模块
  // 自己构造（player/VideoPlayerAudio.h），因为它是 B 方案里「单流 AE」的持有者，
  // 不需要 App 参与装配（Kodi 里 AE 是 CServiceBroker 的全局单例，这里没有全局单例）。
  std::function<std::unique_ptr<IAudioCodec>(CDVDStreamInfo&, CProcessInfo&, bool, bool,
                                             CAEStreamInfo::DataType)>
      createAudioCodec;

  // 选显示模式（render/Resolution::ChooseBestResolution）。为空 = 不切显示模式。
  // 单独拎出来：这条链要读白名单与显示模式表，属窗口系统/设置的事，
  // 不该让 player 直接依赖 CResolutionUtils 与 IWindowSystem 的枚举细节。
  std::function<RESOLUTION(float fps, int width, int height, bool is3D)> chooseResolution;
};
