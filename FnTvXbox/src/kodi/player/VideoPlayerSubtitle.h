// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/VideoPlayerSubtitle.h/.cpp（b 类：复制 + 补丁）。
//
// 两条字幕来源：
//  - 内嵌流（ffmpeg demux 出来的包）走 OpenStream → DEMUXER_PACKET → overlay codec → overlay 容器；
//  - 外挂文件（UI 下载到 LocalState 的 .srt）走 OpenFile → CDVDFactorySubtitle → CDVDSubtitleStream。
// DVD 导航 SPU（CDVDDemuxSPU / SUBTITLE_CLUTCHANGE / UpdateOverlayInfo）不接。
// GENERAL_FLUSH/RESET 清 overlay 容器。
#pragma once

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Platform.h"
#include "kodi/player/IVideoPlayer.h"
#include "kodi/player/overlay/DVDOverlayContainer.h"
#include "kodi/player/overlay/DVDOverlayCodec.h"

#include <memory>
#include <string>

class CDVDStreamInfo;
class CDVDOverlayCodec;
class CDVDSubtitleParser;

class CVideoPlayerSubtitle : public IDVDStreamPlayer
{
public:
  CVideoPlayerSubtitle(CDVDOverlayContainer* pOverlayContainer, CProcessInfo& processInfo);
  ~CVideoPlayerSubtitle() override;

  void Process(double pts, double offset);
  void Flush();

  // 加载外挂字幕文件。返回 true = 已受理并解析完（同步；调用方在 worker 线程调）。
  // 对应 Kodi VideoPlayerSubtitle.cpp:120-143 的文件字幕分支。
  bool OpenFile(const std::string& filename);

  bool AcceptsData() const override;
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override;
  void FlushMessages() override {}
  bool OpenStream(CDVDStreamInfo hints) override;
  void CloseStream(bool bWaitForBuffers) override;

  bool IsInited() const override { return true; }
  bool IsStalled() const override { return m_pOverlayContainer->GetSize() == 0; }

private:
  CDVDOverlayContainer* m_pOverlayContainer;

  std::unique_ptr<CDVDOverlayCodec> m_pOverlayCodec;
  std::unique_ptr<CDVDSubtitleParser> m_pSubtitleFileParser;

  CDVDStreamInfo m_streaminfo;
  double m_lastPts;

  CCriticalSection m_section;
};
