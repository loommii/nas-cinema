// SPDX-License-Identifier: AGPL-3.0-or-later
// 本地文件输入流，归类 b（对应 Kodi DVDInputStreams/DVDInputStreamFile.cpp，只保留读取/seek）。
//
// 自测要在桌面直接喂本地 mp4 给 demux，绕开网络；UWP 里访问应用自有目录
// （LocalState / 安装目录）也必须走这条，不能用 std::ifstream 去猜路径
// （AppContainer 的路径映射与桌面不同）。
//
// 用 CreateFile2 + 带 OVERLAPPED 偏移的 ReadFile。
// 不用 SetFilePointerEx：它在 AppContainer 里被 WINAPI_FAMILY 裁掉，
// 而带偏移的 ReadFile 在 UWP 与桌面都能用（与 Log.cpp 的取舍一致）。
#pragma once

#include "kodi/contracts/Demuxer.h"

#include <cstdint>
#include <string>

namespace KodiInput
{
class CFileInputStream : public IInputStream
{
public:
  explicit CFileInputStream(std::string path);
  ~CFileInputStream() override;

  CFileInputStream(const CFileInputStream&) = delete;
  CFileInputStream& operator=(const CFileInputStream&) = delete;

  bool Open() override;
  void Close() override;

  int Read(uint8_t* buf, int buf_size) override;
  int64_t Seek(int64_t offset, int whence) override;
  int64_t GetLength() override;

  std::string& GetContent() override { return m_content; }
  std::string GetFileName() override { return m_path; }

  bool IsEOF() override { return m_eof; }
  void Abort() override { m_aborted = true; }
  int GetBlockSize() override { return DVDSTREAM_BLOCK_SIZE_FILE; }
  bool IsRealtime() override { return false; }

  // 本地 HLS（自测用）：分片是同一目录下的文件，直接按路径新开一条。
  // 生产路径的 HLS 走 CHttpInputStream；这里支持是为了桌面上能对 HLS 做端到端自测。
  std::shared_ptr<IInputStream> CreateNested(const std::string& absoluteUrl) override;
  bool SupportsNested() override { return true; }

private:
  std::string m_path;
  std::string m_content; // 本地文件没有 Content-Type，恒为空
  void* m_handle{nullptr}; // HANDLE，避免在头里 include windows.h
  int64_t m_length{0};
  int64_t m_position{0};
  bool m_eof{false};
  bool m_aborted{false};
};
} // namespace KodiInput
