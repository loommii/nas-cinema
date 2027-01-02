// SPDX-License-Identifier: AGPL-3.0-or-later
// 本地文件输入流。见 FileInputStream.h。

#include "kodi/input/FileInputStream.h"

#include "kodi/platform/KodiLog.h"

#include <windows.h>

// AVSEEK_SIZE / AVSEEK_FORCE（契约的 IInputStream 只承诺 SEEK_* 语义）
extern "C" {
#include <libavformat/avio.h>
}

#include <algorithm>
#include <cstring>

namespace KodiInput
{
namespace
{
std::wstring ToWide(const std::string& utf8)
{
  if (utf8.empty())
    return std::wstring();
  const int needed = ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
                                           static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0)
    return std::wstring();
  std::wstring out(static_cast<size_t>(needed), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), out.data(), needed);
  return out;
}
} // namespace

CFileInputStream::CFileInputStream(std::string path) : m_path(std::move(path)) {}

CFileInputStream::~CFileInputStream()
{
  Close();
}

bool CFileInputStream::Open()
{
  Close();

  const std::wstring wide = ToWide(m_path);
  if (wide.empty())
    return false;

  CREATEFILE2_EXTENDED_PARAMETERS ext = {};
  ext.dwSize = sizeof(ext);
  // 顺序读 + 随机 seek：普通 FILE_ATTRIBUTE_NORMAL 就够，不设 SEQUENTIAL（seek 会退化）
  HANDLE handle = ::CreateFile2(wide.c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, &ext);
  if (handle == INVALID_HANDLE_VALUE)
  {
    CLog::LogF(LOGERROR, "CFileInputStream: open failed ({})", static_cast<int>(::GetLastError()));
    return false;
  }

  LARGE_INTEGER size = {};
  if (!::GetFileSizeEx(handle, &size))
  {
    ::CloseHandle(handle);
    return false;
  }

  m_handle = handle;
  m_length = size.QuadPart;
  m_position = 0;
  m_eof = false;
  m_aborted = false;
  return true;
}

void CFileInputStream::Close()
{
  if (m_handle)
  {
    ::CloseHandle(static_cast<HANDLE>(m_handle));
    m_handle = nullptr;
  }
}

int CFileInputStream::Read(uint8_t* buf, int buf_size)
{
  if (!m_handle || buf_size <= 0 || m_aborted)
    return 0;

  if (m_position >= m_length)
  {
    m_eof = true;
    return 0;
  }

  const DWORD want =
      static_cast<DWORD>(std::min<int64_t>(buf_size, m_length - m_position));

  // 用 OVERLAPPED 携带偏移：AppContainer 里 SetFilePointerEx 不可用
  OVERLAPPED overlapped = {};
  overlapped.Offset = static_cast<DWORD>(m_position & 0xFFFFFFFF);
  overlapped.OffsetHigh = static_cast<DWORD>((m_position >> 32) & 0xFFFFFFFF);

  DWORD read = 0;
  if (!::ReadFile(static_cast<HANDLE>(m_handle), buf, want, &read, &overlapped))
  {
    const DWORD error = ::GetLastError();
    if (error == ERROR_HANDLE_EOF)
    {
      m_eof = true;
      return 0;
    }
    CLog::LogF(LOGERROR, "CFileInputStream: read failed ({})", static_cast<int>(error));
    return -1;
  }

  m_position += read;
  if (read == 0 || m_position >= m_length)
    m_eof = true;
  return static_cast<int>(read);
}

int64_t CFileInputStream::Seek(int64_t offset, int whence)
{
  if (!m_handle)
    return -1;

  if (whence == DVDSTREAM_SEEK_POSSIBLE)
    return 1;
  if (whence == AVSEEK_SIZE)
    return m_length;

  int64_t target = 0;
  switch (whence & ~AVSEEK_FORCE)
  {
    case SEEK_SET:
      target = offset;
      break;
    case SEEK_CUR:
      target = m_position + offset;
      break;
    case SEEK_END:
      target = m_length + offset;
      break;
    default:
      return -1;
  }

  if (target < 0)
    return -1;
  if (target > m_length)
    target = m_length;

  m_position = target;
  m_eof = m_position >= m_length;
  return m_position;
}

int64_t CFileInputStream::GetLength()
{
  return m_length;
}

std::shared_ptr<IInputStream> CFileInputStream::CreateNested(const std::string& absoluteUrl)
{
  return std::make_shared<CFileInputStream>(absoluteUrl);
}
} // namespace KodiInput
