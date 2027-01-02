// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。仅声明，无实现。
#pragma once

// 解码边界。对应 Kodi：
//   • CDVDVideoCodec / VCReturn / DVD_CODEC_CTRL_*  DVDCodecs/Video/DVDVideoCodec.h:86-245
//   • IHardwareDecoder / ICallbackHWAccel          DVDCodecs/Video/DVDVideoCodec.h:247-270
//   • CDVDAudioCodec                               DVDCodecs/Audio/DVDAudioCodec.h:48-123
//
// 两条铁律（写在这里是给三位工程师看）：
//   1) GetPicture 返回的 VideoPicture 里 videoBuffer 的引用归调用方（video 线程），
//      必须经 RenderManager::AddVideoPicture → 渲染缓冲 AppendPicture → ReleaseBuffer 归还。
//   2) 硬解工厂（DXVA）拿到的 D3D11 设备必须与渲染器同一个（DXVA.cpp:1633-1651）。

#include "DemuxPacket.h"
#include "PlaybackTypes.h"
#include "VideoPicture.h"

#include <atomic>
#include <cassert>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
}

class CProcessInfo; // 播放统计/设置视图（platform 侧最小实现）
class CDVDStreamInfo;

// DVDVideoCodec.h:114-125
class CDVDVideoCodec
{
public:
  enum VCReturn
  {
    VC_NONE = 0,
    VC_ERROR,   // 出错，后续不再有消息
    VC_FATAL,   // 不可恢复
    VC_BUFFER,  // 需要更多数据
    VC_PICTURE, // 出了这张图，可再调 Decode(NULL)
    VC_FLUSHED, // 解码器丢了状态，需重启
    VC_NOBUFFER,
    VC_REOPEN,
    VC_EOF
  };
};

// DVDVideoCodec.h:86-97
#define DVD_CODEC_CTRL_SKIPDEINT 0x01000000
#define DVD_CODEC_CTRL_NO_POSTPROC 0x02000000
#define DVD_CODEC_CTRL_HURRY 0x04000000
#define DVD_CODEC_CTRL_DROP 0x08000000
#define DVD_CODEC_CTRL_DROP_ANY 0x10000000
#define DVD_CODEC_CTRL_DRAIN 0x20000000
#define DVD_CODEC_CTRL_ROTATE 0x40000000

// DVDVideoCodec.h:110-245（只列播放控制调用的方法）
class IVideoCodec
{
public:
  virtual ~IVideoCodec() = default;

  virtual bool Open(CDVDStreamInfo& hints, const class CDVDCodecOptions& options) = 0;
  virtual bool Reconfigure(CDVDStreamInfo& hints) { return false; }
  virtual bool AddData(const DemuxPacket& packet) = 0;
  virtual void Reset() = 0;
  virtual CDVDVideoCodec::VCReturn GetPicture(VideoPicture* pVideoPicture) = 0;
  virtual void SetSpeed(int iSpeed) {}
  virtual const char* GetName() = 0;
  virtual unsigned GetConvergeCount() { return 0; }
  virtual unsigned GetAllowedReferences() { return 0; }
  virtual bool GetCodecStats(double& pts, int& droppedFrames, int& skippedPics)
  {
    droppedFrames = -1;
    skippedPics = -1;
    return false;
  }
  virtual void SetCodecControl(int flags) {}
  virtual void Reopen() {}
};

// DVDVideoCodec.h:247-262（DXVA 实现它）
//
// 【引用计数不是装饰】上游继承 IDVDResourceCounted<IHardwareDecoder>（DVDResource.h:14-37）：
// 初始 1 份（工厂返回），DXVA 每收到一个解码输出（get_buffer2）就 Acquire 一份，
// ffmpeg 释放该帧的 AVBufferRef 时 Release 一份，归零才 delete。
// 丢了这层，seek/重开解码器时 SetHardware(nullptr) 会把 CDecoder 当场删掉，
// 而渲染队列里还没回收的帧仍持有 AVBufferRef{opaque=该解码器}——旧帧归还时
// 在已析构对象上加锁，进程 0xC0000005（2026-12-03 主机日志，三次栈一致：
// FrameMove → ReleasePicture → FFReleaseBuffer → ReturnView → CCriticalSection::lock）。
//
// 语义与上游一字不差：谁 new / 谁 Release；delete 只允许出现在 Release 归零的分支里。
class IHardwareDecoder
{
public:
  IHardwareDecoder() : m_refs(1) {}
  virtual ~IHardwareDecoder() = default;
  IHardwareDecoder(const IHardwareDecoder&) = delete;
  IHardwareDecoder& operator=(const IHardwareDecoder&) = delete;

  IHardwareDecoder* Acquire()
  {
    ++m_refs;
    return this;
  }
  long Release()
  {
    long count = --m_refs;
    assert(count >= 0);
    if (count == 0)
      delete this;
    return count;
  }

  virtual bool Open(AVCodecContext* avctx, AVCodecContext* mainctx,
                    const enum AVPixelFormat fmt) = 0;
  virtual CDVDVideoCodec::VCReturn Decode(AVCodecContext* avctx, AVFrame* frame) = 0;
  virtual bool GetPicture(AVCodecContext* avctx, VideoPicture* picture) = 0;
  virtual CDVDVideoCodec::VCReturn Check(AVCodecContext* avctx) = 0;
  virtual void Reset() {}
  virtual unsigned GetAllowedReferences() { return 0; }
  virtual bool CanSkipDeint() { return false; }
  virtual const std::string Name() = 0;
  virtual void SetCodecControl(int flags) {}

private:
  std::atomic<long> m_refs;
};

// DVDVideoCodec.h:264-270
class ICallbackHWAccel
{
public:
  virtual ~ICallbackHWAccel() = default;
  virtual IHardwareDecoder* GetHWAccel() = 0;
  virtual bool GetPictureCommon(VideoPicture* pVideoPicture) = 0;
};

// 硬解工厂：对应 CDVDFactoryCodec 的注册表（DVDFactoryCodec.cpp:139-157）。
// Windows/Xbox 上只注册 "dxva"（DXVA.cpp:1133）。
class IHardwareCodecFactory
{
public:
  virtual ~IHardwareCodecFactory() = default;
  virtual IHardwareDecoder* Create(const CDVDStreamInfo& hint, AVPixelFormat fmt) = 0;
};

// ---------------------------------------------------------------- 音频解码

// 音频帧（DVDAudioCodec.h:27-46）。格式描述见 Audio.h 的 AEAudioFormat。
#include "Audio.h"

class IAudioCodec
{
public:
  virtual ~IAudioCodec() = default;

  virtual bool Open(CDVDStreamInfo& hints, const class CDVDCodecOptions& options) = 0;
  virtual void Dispose() = 0;
  virtual bool AddData(const DemuxPacket& packet) = 0;
  virtual void GetData(DVDAudioFrame& frame) = 0; // 数据有效到下帧
  virtual void Reset() = 0;
  virtual AEAudioFormat GetFormat() = 0;
  // #142（22.0 CDVDAudioCodec.h:76,82）：直通解码器（DVDAudioCodecPassthrough）返回 true；
  // 其余解码器沿用默认 false / 0（additive，既有实现无需改动）。
  virtual bool NeedPassthrough() { return false; }
  virtual int GetBufferSize() { return 0; }
  virtual int GetBitRate() { return 0; }
  virtual int GetChannels() { return 0; }
  virtual int GetSampleRate() { return 0; }
  virtual int GetBitsPerSample() { return 0; }
  virtual const char* GetName() = 0;
};
