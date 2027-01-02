// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers cores/VideoPlayer/DVDCodecs/Audio/DVDAudioCodecPassthrough.h
// （GPL-2.0-or-later），#142 S3（音频直通）。
//
// 适配（相对上游）：基类 CDVDAudioCodec 换成本仓契约 IAudioCodec；GetName 返回 const char*；
// Open 的第二参为 const CDVDCodecOptions&（与 IAudioCodec 契约一致）。
#pragma once

#include "kodi/audio/AEStreamInfo.h"
#include "kodi/contracts/Audio.h"
#include "kodi/contracts/VideoCodec.h"

#include <memory>
#include <string>
#include <vector>

class CProcessInfo;
class CPackerMAT;

class CDVDAudioCodecPassthrough : public IAudioCodec
{
public:
  CDVDAudioCodecPassthrough(CProcessInfo& processInfo, CAEStreamInfo::DataType streamType);
  ~CDVDAudioCodecPassthrough() override;

  bool Open(CDVDStreamInfo& hints, const CDVDCodecOptions& options) override;
  void Dispose() override;
  bool AddData(const DemuxPacket& packet) override;
  void GetData(DVDAudioFrame& frame) override;
  void Reset() override;
  AEAudioFormat GetFormat() override { return m_format; }
  bool NeedPassthrough() override { return true; }
  const char* GetName() override { return m_codecName.c_str(); }
  int GetBufferSize() override;

private:
  int GetData(uint8_t** dst);
  unsigned int PackTrueHD();
  CProcessInfo& m_processInfo;
  CAEStreamParser m_parser;
  uint8_t* m_buffer = nullptr;
  unsigned int m_bufferSize = 0;
  unsigned int m_dataSize = 0;
  AEAudioFormat m_format;
  uint8_t* m_backlogBuffer = nullptr;
  unsigned int m_backlogBufferSize = 0;
  unsigned int m_backlogSize = 0;
  double m_currentPts = DVD_NOPTS_VALUE;
  double m_nextPts = DVD_NOPTS_VALUE;
  std::string m_codecName;

  // TrueHD specifics
  std::unique_ptr<CPackerMAT> m_packerMAT;
  std::vector<uint8_t> m_trueHDBuffer;
  unsigned int m_trueHDoffset = 0;
  unsigned int m_trueHDframes = 0;
  bool m_deviceIsRAW{false};
};
