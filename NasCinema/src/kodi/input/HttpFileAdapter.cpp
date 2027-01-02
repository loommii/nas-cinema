// SPDX-License-Identifier: AGPL-3.0-or-later
// CHttpInputStream → XFILE::IFile 的最小适配器。见 HttpFileAdapter.h。

#include "kodi/input/HttpFileAdapter.h"

#include <cstring>

namespace KodiInput
{
CHttpFileAdapter::CHttpFileAdapter(std::shared_ptr<CHttpInputStream> inner)
  : m_inner(std::move(inner))
{
}

bool CHttpFileAdapter::Open(const std::string& /*url*/)
{
  // 内层 CHttpInputStream 由 CCachedInputStream 的持有方在构造前已 Open 过（桥的工厂里）。
  // 不在这里调 inner->Open()：CHttpInputStream::Open() 未做幂等、且 Abort/Close 后是粘滞拒绝的
  // （issue #55：abort 后不允许重新 Open）—— 缓存层重复 Open 会重发探测请求/复位位置。
  if (!m_inner)
    return false;
  m_position = 0;
  m_opened = true;
  return true;
}

bool CHttpFileAdapter::Exists(const std::string& url)
{
  (void)url;
  return m_inner != nullptr;
}

ssize_t CHttpFileAdapter::Read(void* bufPtr, size_t bufSize)
{
  if (!m_inner || !bufPtr || bufSize == 0)
    return 0;
  const int want = static_cast<int>(std::min<size_t>(bufSize, 1024 * 1024));
  const int got = m_inner->Read(static_cast<uint8_t*>(bufPtr), want);
  if (got > 0)
    m_position += got;
  return got;
}

int64_t CHttpFileAdapter::Seek(int64_t iFilePosition, int iWhence)
{
  if (!m_inner)
    return -1;
  const int64_t pos = m_inner->Seek(iFilePosition, iWhence);
  if (pos >= 0)
    m_position = pos;
  return pos;
}

int64_t CHttpFileAdapter::GetPosition()
{
  return m_position;
}

int64_t CHttpFileAdapter::GetLength()
{
  return m_inner ? m_inner->GetLength() : -1;
}

void CHttpFileAdapter::Close()
{
  // 只有缓存层 Open 过的才转发给内层（见头文件 m_opened 注释）：
  // CFileCache::Open 开头会先 Close() 一次，此时绝不能把外层已开好的内层流关掉
  // （CHttpInputStream::Close 的 m_aborted 是粘滞的，关了就再也读不出数据）。
  if (m_inner && m_opened)
    m_inner->Close();
  m_opened = false;
}

int CHttpFileAdapter::GetChunkSize()
{
  return m_inner ? m_inner->GetBlockSize() : 0;
}

int CHttpFileAdapter::IoControl(XFILE::IOControl request, void* param)
{
  if (!m_inner)
    return -1;

  if (request == XFILE::IOControl::SEEK_POSSIBLE)
    return m_inner->Seek(0, DVDSTREAM_SEEK_POSSIBLE) != 0 ? 1 : 0;

  if (request == XFILE::IOControl::CACHE_STATUS || request == XFILE::IOControl::CACHE_SETRATE)
    return -1; // 缓存状态由外层 CFileCache 提供，内层 HTTP 流没有

  return -1;
}

const std::string CHttpFileAdapter::GetProperty(XFILE::FileProperty type, const std::string& /*name*/) const
{
  if (type == XFILE::FileProperty::CONTENT_TYPE && m_inner)
    return m_inner->GetContent();
  return "";
}

void CHttpFileAdapter::Abort()
{
  if (m_inner)
    m_inner->Abort();
}
} // namespace KodiInput
