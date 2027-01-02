// SPDX-License-Identifier: AGPL-3.0-or-later
// 内存文本输入流。见 MemoryInputStream.h。

#include "kodi/input/MemoryInputStream.h"

#include <algorithm>
#include <cstring>

// AVSEEK_SIZE / AVSEEK_FORCE（契约的 IInputStream 只承诺 SEEK_* 语义）
extern "C" {
#include <libavformat/avio.h>
}

namespace KodiInput
{
CMemoryInputStream::CMemoryInputStream(std::string data, std::string name)
  : m_data(std::move(data)), m_name(std::move(name))
{
}

bool CMemoryInputStream::Open()
{
  m_position = 0;
  m_opened = true;
  m_aborted = false;
  return true;
}

void CMemoryInputStream::Close()
{
  m_opened = false;
  m_aborted = true;
}

int CMemoryInputStream::Read(uint8_t* buf, int buf_size)
{
  if (!m_opened || m_aborted || !buf || buf_size <= 0)
    return 0;
  if (m_position >= m_data.size())
    return 0;

  const size_t want = std::min<size_t>(static_cast<size_t>(buf_size), m_data.size() - m_position);
  std::memcpy(buf, m_data.data() + m_position, want);
  m_position += want;
  return static_cast<int>(want);
}

int64_t CMemoryInputStream::Seek(int64_t offset, int whence)
{
  if (whence == DVDSTREAM_SEEK_POSSIBLE)
    return 1;
  if (whence == AVSEEK_SIZE)
    return static_cast<int64_t>(m_data.size());

  int64_t target = 0;
  switch (whence & ~AVSEEK_FORCE)
  {
    case SEEK_SET:
      target = offset;
      break;
    case SEEK_CUR:
      target = static_cast<int64_t>(m_position) + offset;
      break;
    case SEEK_END:
      target = static_cast<int64_t>(m_data.size()) + offset;
      break;
    default:
      return -1;
  }
  if (target < 0)
    target = 0;
  if (static_cast<size_t>(target) > m_data.size())
    target = static_cast<int64_t>(m_data.size());
  m_position = static_cast<size_t>(target);
  return target;
}

int64_t CMemoryInputStream::GetLength()
{
  return static_cast<int64_t>(m_data.size());
}
} // namespace KodiInput
