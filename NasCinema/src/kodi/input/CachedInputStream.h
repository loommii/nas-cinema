// SPDX-License-Identifier: AGPL-3.0-or-later
// 把 Kodi 的 CFileCache 包成 IInputStream（自研，c 类；对应 Kodi 里 CDVDInputStreamFile 把
// CFile（内含 CFileCache）当输入流的角色）。#99：只套在 HTTP 输入上，不动 demux/播放层。
//
// 约定：
//   · 构造时传入已 Open 的 CHttpInputStream；Open() 建 CFileCache 并启动后台填充线程；
//   · Read/Seek 只读环形缓冲（不阻塞在网络）；Abort() 必须同时打断 CFileCache 的
//     Process()（经 CHttpFileAdapter::Abort），否则 Close() 会卡在 join 上（22:23 教训）；
//   · GetBlockSize() 返回缓存 chunk 大小（Demux 的 AVIOContext 缓冲区尺寸来源）；
//   · CreateNested/SupportsNested 透传给内层（HLS 子流默认不缓存，见 #99 方案）。
#pragma once

#include "kodi/contracts/Demuxer.h"
#include "kodi/filesystem/FileCache.h"
#include "kodi/input/HttpInputStream.h"

#include <memory>
#include <string>

namespace KodiInput
{
class CCachedInputStream : public IInputStream
{
public:
  CCachedInputStream(std::shared_ptr<CHttpInputStream> inner,
                     XFILE::FileCacheConfig const& config = XFILE::FileCacheConfig{});
  ~CCachedInputStream() override;

  CCachedInputStream(const CCachedInputStream&) = delete;
  CCachedInputStream& operator=(const CCachedInputStream&) = delete;

  bool Open() override;
  void Close() override;

  int Read(uint8_t* buf, int buf_size) override;
  int64_t Seek(int64_t offset, int whence) override;
  int64_t GetLength() override;

  std::string& GetContent() override { return m_content; }
  std::string GetFileName() override;

  bool IsEOF() override { return m_eof; }
  void Abort() override;
  int GetBlockSize() override { return m_blockSize; }
  bool IsRealtime() override;

  std::shared_ptr<IInputStream> CreateNested(const std::string& absoluteUrl) override;
  bool SupportsNested() override;

  // #99：把缓存状态（已缓存前向字节/上限/速率）与限速暴露给播放层（IInputStream 契约）。
  bool GetCacheStatus(XFILE::SCacheStatus* status) override;
  void SetReadRate(uint32_t rate) override;
  // 致命 HTTP 状态码透传给内层（主输入被缓存层包着时，解封装器读的是 CCachedInputStream）。
  int GetFatalHttpStatus() const override { return m_inner ? m_inner->GetFatalHttpStatus() : 0; }
  // 22.0 IsStreaming 透传给内层（同 GetFatalHttpStatus；HTTP 本身按上游 CDVDInputStreamFile 口径恒 false）。
  bool IsStreaming() const override { return m_inner ? m_inner->IsStreaming() : false; }

private:
  std::shared_ptr<CHttpInputStream> m_inner;
  XFILE::FileCacheConfig m_config;
  std::unique_ptr<XFILE::CFileCache> m_cache;
  std::string m_content;
  int m_blockSize{0};
  bool m_eof{false};
  bool m_opened{false};
};
} // namespace KodiInput
