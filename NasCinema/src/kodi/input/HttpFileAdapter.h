// SPDX-License-Identifier: AGPL-3.0-or-later
// CHttpInputStream → XFILE::IFile 的最小适配器（自研，c 类；对应 Kodi 里 CurlFile 在
// CFileCache 眼中的角色）。只服务 #99：把 Kodi 的 FileCache 套在现有 HTTP 输入层外面，
// 不引入 VFS 整层（见 #99 方案评论）。
#pragma once

#include "kodi/filesystem/IFile.h"
#include "kodi/input/HttpInputStream.h"

#include <memory>
#include <string>

namespace KodiInput
{
class CHttpFileAdapter : public XFILE::IFile
{
public:
  explicit CHttpFileAdapter(std::shared_ptr<CHttpInputStream> inner);

  CHttpFileAdapter(const CHttpFileAdapter&) = delete;
  CHttpFileAdapter& operator=(const CHttpFileAdapter&) = delete;

  // IFile
  bool Open(const std::string& url) override;
  bool Exists(const std::string& url) override;
  ssize_t Read(void* bufPtr, size_t bufSize) override;
  int64_t Seek(int64_t iFilePosition, int iWhence = 0) override;
  int64_t GetPosition() override;
  int64_t GetLength() override;
  void Close() override;
  int GetChunkSize() override;
  int IoControl(XFILE::EIoControl request, void* param) override;
  const std::string GetProperty(XFILE::FileProperty type, const std::string& name = "") const override;

  // 供 CFileCache::Abort()/外层关闭用：打断在途读（CHttpInputStream::Abort 的有界等待）。
  void Abort();

private:
  std::shared_ptr<CHttpInputStream> m_inner;
  int64_t m_position{0};
  // 内层流由外层（桥工厂）在构造前已 Open、并由 CCachedInputStream::Close 负责关；
  // 只有「缓存层 Open 过」之后 Close 才转发给内层 —— CFileCache::Open 开头会先 Close()
  // 一次，若不拦，CHttpInputStream::Close（m_aborted 粘滞）会把刚开好的流关掉。
  bool m_opened{false};
};
} // namespace KodiInput
