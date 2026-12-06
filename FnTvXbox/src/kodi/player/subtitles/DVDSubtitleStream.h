// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitleStream.h/.cpp（b 类：复制 + 补丁）。
//
// 【与 Kodi 的偏离（全部）】
//  1. 读文件用 kodi/input/FileInputStream（CreateFile2 + AppContainer 安全），不引入
//     CDVDFactoryInputStream 那套（Kodi 的输入流大件，我们已有自己的 IInputStream）。
//  2. 字符集：Kodi 用 CharsetDetection/CharsetConverter 猜编码并转 UTF-8；我们只做
//     「UTF-8 BOM 剥离 + UTF-8 合法性检查」，非法时没法按 GB18030 兜底（没有转换器），
//     直接返回失败并由调用方记 ERROR。UWP 侧外挂字幕由服务端下发，通常是 UTF-8。
#pragma once

#include "kodi/player/subtitles/CharArrayParser.h"

#include <string>

class CDVDSubtitleStream
{
public:
  CDVDSubtitleStream();
  virtual ~CDVDSubtitleStream();

  bool Open(const std::string& strFile);

  std::string Read(int length);
  bool Seek(int offset);
  bool ReadLine(std::string& line);
  const std::string& GetData() { return m_subtitleData; }

private:
  std::string m_subtitleData;
  CCharArrayParser m_arrayParser;
};
