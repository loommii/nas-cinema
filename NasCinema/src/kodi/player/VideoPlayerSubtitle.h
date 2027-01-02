// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/VideoPlayerSubtitle.h/.cpp（b 类：复制 + 补丁）。
// 22.0 对齐（#138 S5a）：overlay 分组、字幕解码器名上报、ClearSubtitles/GetSubtitleSize。
//
// 三条字幕来源：
//  - 内嵌流（ffmpeg demux 出来的包）走 OpenStream → DEMUXER_PACKET → overlay codec → overlay 容器；
//  - 外挂文件（UI 下载到 LocalState 的 .srt）走 OpenFile → CDVDFactorySubtitle → CDVDSubtitleStream；
//  - HLS 字幕旁路（转码档的 subtitle.m3u8，自研，issue #48）走 OpenHlsSubtitle → 后台按播放位置
//    取 .vtt → 本线程 Process() 里交给同一 COverlayCodecWebVTT → overlay 容器。
// DVD 导航 SPU（CDVDDemuxSPU / SUBTITLE_CLUTCHANGE / UpdateOverlayInfo）不接。
// GENERAL_FLUSH/RESET 清 overlay 容器。
#pragma once

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Platform.h"
#include "kodi/player/IVideoPlayer.h"
#include "kodi/player/overlay/DVDOverlayContainer.h"
#include "kodi/player/overlay/DVDOverlayCodec.h"

#include <functional>
#include <memory>
#include <string>

class CDVDStreamInfo;
class CDVDOverlayCodec;
class CDVDSubtitleParser;
class IInputStream;
struct PreparedSubtitleFile;
namespace KodiSubtitles
{
class CHlsSubtitleSource;
}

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
  // 两阶段加载：PrepareFile 只读文件、构造并初始化一个独立解析器，可在外线程做；
  // InstallPreparedFile 在播放线程上成功替换旧来源（失败不清旧字幕）。
  static std::shared_ptr<PreparedSubtitleFile> PrepareFile(const std::string& filename);
  bool InstallPreparedFile(std::shared_ptr<PreparedSubtitleFile> prepared);

  // 打开 HLS 字幕旁路：从 playlistUrl（subtitle.m3u8 的绝对地址）独立取片。
  // factory 负责为每个绝对 URL 建一条流（生产是 CHttpInputStream::CreateNested，
  // 自测是本地文件流）；containerStartUs 是容器起始 PTS（微秒，与解封装
  // ConvertTimestamp 减掉的 start_time 同值），用于 X-TIMESTAMP-MAP 的片内归零。
  // 返回 true = 已开始取片（清单是否有效由后台日志体现）。
  bool OpenHlsSubtitle(const std::string& playlistUrl,
                       std::function<std::shared_ptr<IInputStream>(const std::string&)> factory,
                       double containerStartUs = 0.0);
  // 当前 HLS 源的后台清单状态。OpenHlsSubtitle 只表示已开始取清单，调用方必须等
  // Ready 才能把新语言当作已生效。
  int GetHlsPlaylistState() const;

  bool AcceptsData() const override;
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override;
  void FlushMessages() override {}
  bool OpenStream(CDVDStreamInfo hints) override;
  void CloseStream(bool bWaitForBuffers) override;

  bool IsInited() const override { return true; }
  bool IsStalled() const override { return m_pOverlayContainer->GetSize() == 0; }

private:
  void StopHlsSubtitle();

  CDVDOverlayContainer* m_pOverlayContainer;

  std::unique_ptr<CDVDOverlayCodec> m_pOverlayCodec;
  std::unique_ptr<CDVDSubtitleParser> m_pSubtitleFileParser;
  std::unique_ptr<KodiSubtitles::CHlsSubtitleSource> m_hlsSubtitle;

  CDVDStreamInfo m_streaminfo;
  double m_lastPts;
  double m_hlsStartUs{0.0}; // HLS 旁路：容器起始 PTS（微秒），解码 .vtt 时用于对齐时间轴
  bool m_overlayAdded{false};
  bool m_loggedOverlay{false};

  CCriticalSection m_section;
};
