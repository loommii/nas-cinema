// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleStream.cpp（b 类：复制 + 补丁）。
// 偏离说明见头文件。
#include "kodi/player/subtitles/DVDSubtitleStream.h"

#include "kodi/input/FileInputStream.h"
#include "kodi/platform/KodiLog.h"

#include <cstdint>
#include <memory>
#include <vector>

CDVDSubtitleStream::CDVDSubtitleStream() = default;

CDVDSubtitleStream::~CDVDSubtitleStream() = default;

bool CDVDSubtitleStream::Open(const std::string& strFile)
{
  KodiInput::CFileInputStream stream(strFile);
  if (!stream.Open())
  {
    CLog::Log(LOGERROR, "{}: 无法打开字幕文件", __FUNCTION__);
    return false;
  }

  std::vector<uint8_t> buf(1024);
  size_t totalread = 0;
  static const size_t chunksize = 64 * 1024;

  int read = 0;
  do
  {
    if (totalread == buf.size())
      buf.resize(buf.size() + chunksize);

    read = stream.Read(buf.data() + totalread, static_cast<int>(buf.size() - totalread));
    if (read > 0)
      totalread += static_cast<size_t>(read);
  } while (read > 0);

  if (!totalread)
  {
    CLog::Log(LOGERROR, "{}: 字幕文件为空", __FUNCTION__);
    return false;
  }

  std::string tmpStr(reinterpret_cast<char*>(buf.data()), totalread);

  // 剥 UTF-8 BOM（Kodi 也做这一步，见 CharArrayParser::ReadNextLine 的注释）。
  if (tmpStr.size() >= 3 && static_cast<uint8_t>(tmpStr[0]) == 0xEF &&
      static_cast<uint8_t>(tmpStr[1]) == 0xBB && static_cast<uint8_t>(tmpStr[2]) == 0xBF)
  {
    tmpStr.erase(0, 3);
  }

  // UTF-8 合法性粗检：非法字节序列直接拒绝（没有转换器，硬解会出乱码）。
  // 用逐字节状态机近似：不允许孤立的 0x80-0xBF 续字节出现在非续位置。
  {
    size_t i = 0;
    bool ok = true;
    while (i < tmpStr.size())
    {
      const uint8_t c = static_cast<uint8_t>(tmpStr[i]);
      int extra = 0;
      if (c < 0x80)
        extra = 0;
      else if ((c & 0xE0) == 0xC0)
        extra = 1;
      else if ((c & 0xF0) == 0xE0)
        extra = 2;
      else if ((c & 0xF8) == 0xF0)
        extra = 3;
      else
      {
        ok = false;
        break;
      }
      if (i + static_cast<size_t>(extra) >= tmpStr.size())
      {
        ok = false;
        break;
      }
      for (int k = 1; k <= extra; ++k)
      {
        if ((static_cast<uint8_t>(tmpStr[i + k]) & 0xC0) != 0x80)
        {
          ok = false;
          break;
        }
      }
      if (!ok)
        break;
      i += static_cast<size_t>(extra) + 1;
    }
    if (!ok)
    {
      CLog::Log(LOGERROR, "{}: 字幕文件不是合法 UTF-8（不支持编码转换）", __FUNCTION__);
      return false;
    }
  }

  m_subtitleData = std::move(tmpStr);
  m_arrayParser.Reset(m_subtitleData.c_str(), static_cast<int>(m_subtitleData.size()));
  return true;
}

std::string CDVDSubtitleStream::Read(int length)
{
  return m_arrayParser.ReadNextString(length);
}

bool CDVDSubtitleStream::Seek(int offset)
{
  return m_arrayParser.SetPosition(offset);
}

bool CDVDSubtitleStream::ReadLine(std::string& line)
{
  return m_arrayParser.ReadNextLine(line);
}
