// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega xbmc/utils/CharArrayParser.h（a 类：原样复制）。
//
// 为什么放 subtitles/ 而不是 platform/：它唯一的调用方是 CDVDSubtitleStream（外挂字幕
// 文件解析）。放 platform/ 会让人以为它是通用工具，实际只有字幕用。
#pragma once

#include <cstdint>
#include <string>

class CCharArrayParser
{
public:
  CCharArrayParser() = default;
  ~CCharArrayParser() = default;

  void Reset();
  void Reset(const char* data, int limit);

  int CharsLeft();
  int GetPosition();
  bool SetPosition(int position);
  bool SkipChars(int nChars);

  uint8_t ReadNextUnsignedChar();
  uint16_t ReadNextUnsignedShort();
  uint32_t ReadNextUnsignedInt();
  std::string ReadNextString(int length);
  bool ReadNextArray(int length, char* data);
  bool ReadNextLine(std::string& line);

  const char* GetData() { return m_data; }

private:
  const char* m_data{nullptr};
  int m_position{0};
  int m_limit{0};
};
