// SPDX-License-Identifier: AGPL-3.0-or-later
// 把一段内存文本当作 IInputStream 读（自研，c 类）。
//
// 用途：解封装器要把服务端 HLS 主清单里的字幕 rendition 剥掉后再交给 ffmpeg hls
// demuxer，但主清单另外还要保留原文给字幕旁路用；与其在 demuxer 里再搭一套
// AVIO 回调，不如把改写后的文本包成普通输入流，demuxer 主读取路径完全不改。
#pragma once

#include "kodi/contracts/Demuxer.h"

#include <cstdint>
#include <string>

namespace KodiInput
{
class CMemoryInputStream : public IInputStream
{
public:
  CMemoryInputStream(std::string data, std::string name);

  bool Open() override;
  void Close() override;

  int Read(uint8_t* buf, int buf_size) override;
  int64_t Seek(int64_t offset, int whence) override;
  int64_t GetLength() override;

  std::string& GetContent() override { return m_content; }
  std::string GetFileName() override { return m_name; }

  bool IsEOF() override { return m_position >= m_data.size(); }
  void Abort() override { m_aborted = true; }
  int GetBlockSize() override { return 4096; }
  bool IsRealtime() override { return false; }

private:
  std::string m_data;
  std::string m_name;
  std::string m_content;
  size_t m_position{0};
  bool m_opened{false};
  bool m_aborted{false};
};
} // namespace KodiInput
