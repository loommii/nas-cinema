// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodecFFmpeg.h，归类 b。
//
// 补丁（相对上游）：
//   1. 保留 filter graph 分支（去隔行 bwdif / 旋转 transpose、vflip/hflip）；
//      删 CDVDVideoPPFFmpeg（m_postProc）—— 默认关闭、与软解滤镜无关，不移植
//      （22.0 上游在 HAVE_LIBPOSTPROC 下改用 std::unique_ptr<IDVDVideoPP>；我们 FFmpeg 9 仍无 postproc）。
//   2. CDVDVideoCodec/ICallbackHWAccel 由契约 contracts/VideoCodec.h 提供，本头不重复声明。
//   3. CDVDCodecOptions 在 codec/DVDCodecs.h（上游在 DVDCodecs.h，同位置）。
//   4. 软解缓冲（CVideoBufferFFmpeg）与池（CVideoBufferPoolFFmpeg）的声明放在本头里：
//      两个编译单元都要用它们，且池的 Get() 要返回具体类型。
//   5. CDropControl 保留（late frame 判定的第一层）。
#pragma once

#include "kodi/codec/DVDCodecs.h"
#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/VideoBuffer.h"
#include "kodi/contracts/VideoCodec.h"
#include "kodi/contracts/VideoPicture.h"
#include "kodi/platform/CriticalSection.h"

#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
}

class CProcessInfo;

// 软解缓冲（对应 DVDVideoCodecFFmpeg.cpp:69-121 的 CVideoBufferFFmpeg）
class CVideoBufferFFmpeg : public CVideoBuffer
{
public:
  explicit CVideoBufferFFmpeg(int id);
  ~CVideoBufferFFmpeg() override;

  void GetPlanes(uint8_t* (&planes)[YuvImage::MAX_PLANES]) override;
  void GetStrides(int (&strides)[YuvImage::MAX_PLANES]) override;

  void SetRef(AVFrame* frame);
  void Unref();

protected:
  AVFrame* m_pFrame;
};

// 软解固定池（对应 DVDVideoCodecFFmpeg.cpp:123-181）。
// 与 DXVA 的池结构一致：m_all 持有缓冲，m_free/m_used 是 id 队列；
// 缓冲由池持有，引用计数归零时 Return() 把 id 放回 free 队列。
class CVideoBufferPoolFFmpeg : public IVideoBufferPool
{
public:
  ~CVideoBufferPoolFFmpeg() override;

  CVideoBuffer* Get() override;
  void Return(int id) override;

  // 诊断用：池里被占用的缓冲数（自测断言「不随帧数线性增长」）
  size_t UsedCount();

private:
  CCriticalSection m_critSection;
  std::vector<CVideoBufferFFmpeg*> m_all;
  std::deque<int> m_used;
  std::deque<int> m_free;
};

// 对应 DVDVideoCodecFFmpeg.h:29-125
class CDVDVideoCodecFFmpeg : public IVideoCodec, public ICallbackHWAccel
{
public:
  explicit CDVDVideoCodecFFmpeg(CProcessInfo& processInfo);
  ~CDVDVideoCodecFFmpeg() override;

  // IVideoCodec
  bool Open(CDVDStreamInfo& hints, const CDVDCodecOptions& options) override;
  bool Reconfigure(CDVDStreamInfo& hints) override;
  bool AddData(const DemuxPacket& packet) override;
  void Reset() override;
  void Reopen() override;
  CDVDVideoCodec::VCReturn GetPicture(VideoPicture* pVideoPicture) override;
  void SetSpeed(int iSpeed) override;
  const char* GetName() override { return m_name.c_str(); }
  unsigned GetConvergeCount() override;
  unsigned GetAllowedReferences() override;
  bool GetCodecStats(double& pts, int& droppedFrames, int& skippedPics) override;
  void SetCodecControl(int flags) override;

  // ICallbackHWAccel
  IHardwareDecoder* GetHWAccel() override { return m_pHardware; }
  bool GetPictureCommon(VideoPicture* pVideoPicture) override;

  // 自测/诊断
  //
  // 【HasHardware() 的时序陷阱】ffmpeg 的 get_format 回调（硬解协商）不一定在
  // avcodec_open2 内触发，可能推迟到首次 avcodec_receive_frame。所以 Open() 返回后
  // 立刻读 HasHardware() 会得到 false，而实际解码走的是硬解。判断是否硬解要在
  // 解出第一帧之后读，或直接看帧的 GetFormat()。
  bool HasHardware() const { return m_pHardware != nullptr; }
  int GetDroppedFrames() const { return m_droppedFrames; }
  int GetSkippedDeint() const { return m_skippedDeint; }
  size_t GetPoolUsedCount() const;

  enum EDecoderState
  {
    STATE_NONE,
    STATE_HW_SINGLE,
    STATE_SW_SINGLE,
    STATE_SW_MULTI,
    STATE_HW_FAILED
  };

  // 诊断/自测：硬解状态机当前在哪一态。
  // 硬解不生效时，「状态机没进 STATE_HW_SINGLE」与「注册表为空」的现象完全相同
  // （都是 ff-h264、硬解=0、硬件缓冲 0），只能直接读状态来区分。
  EDecoderState GetDecoderState() const { return m_decoderState; }
  static const char* DecoderStateName(EDecoderState state);

protected:
  void Dispose();
  CDVDVideoCodec::VCReturn HandleHwFatal();
  static enum AVPixelFormat GetFormat(struct AVCodecContext* avctx, const AVPixelFormat* fmt);

  int FilterOpen(const std::string& filters, bool scale);
  void FilterClose();
  // signalEof 只在解码器真正排空后置位：DRAIN 期间顶层也会调本函数取滤镜输出，
  // 那时提前给 buffersrc 送 NULL 会让后续解码帧被拒收（上游把两件事都绑在 DRAIN 上）
  CDVDVideoCodec::VCReturn FilterProcess(AVFrame* frame, bool signalEof = false);
  void SetFilters();
  void UpdateName();
  bool SetPictureParams(VideoPicture* pVideoPicture);
  void SetHardware(IHardwareDecoder* hardware);

  AVFrame* m_pFrame = nullptr;
  AVFrame* m_pDecodedFrame = nullptr;
  AVCodecContext* m_pCodecContext = nullptr;
  std::shared_ptr<CVideoBufferPoolFFmpeg> m_videoBufferPool;

  // 软解滤镜图（对应上游 DVDVideoCodecFFmpeg.h:67-73）：去隔行/旋转/格式转换
  std::string m_filters;
  std::string m_filters_next;
  AVFilterGraph* m_pFilterGraph = nullptr;
  AVFilterContext* m_pFilterIn = nullptr;
  AVFilterContext* m_pFilterOut = nullptr;
  AVFrame* m_pFilterFrame = nullptr;
  bool m_filterEof = false;
  int m_iOrientation = 0;

  bool m_eof = false;

  std::string m_name;
  EDecoderState m_decoderState = STATE_NONE;
  int m_hwFailedCount = 0; // 22.0：连续 hw 失败计数（只在成功取帧时清零，仅作诊断）
  IHardwareDecoder* m_pHardware = nullptr;
  int m_iLastKeyframe = 0;
  double m_dts = DVD_NOPTS_VALUE;
  bool m_started = false;
  bool m_startedInput = false;
  std::vector<AVPixelFormat> m_formats;
  double m_decoderPts = DVD_NOPTS_VALUE;
  int m_skippedDeint = 0;
  // 对应上游 m_requestSkipDeint：渲染侧要求跳过本帧去隔行时置位，取图时消费一次。
  // 硬解路径不做软件去隔行（取舍），但字段与流程保留 ——
  // GetPictureCommon 要把它翻成 DVD_CODEC_CTRL_SKIPDEINT 标志。
  bool m_requestSkipDeint = false;
  int m_droppedFrames = 0;
  int m_skipLogCount = 0; // 起播门槛诊断日志的节流计数
  int m_codecControlFlags = 0;
  bool m_interlaced = false;
  double m_DAR = 1.0;
  CDVDStreamInfo m_hints;
  CDVDCodecOptions m_options;
  bool m_exportDoviRpu = false; // 22.0：Dolby Vision RPU 导出开关
  std::map<int64_t, std::vector<uint8_t>> m_av1DoviRpus; // by packet pts

  // 对应 DVDVideoCodecFFmpeg.h:112-125：late frame 的第一层判定
  struct CDropControl
  {
    CDropControl();
    void Reset(bool init);
    void Process(int64_t pts, bool drop);

    int64_t m_lastPTS;
    int64_t m_diffPTS;
    int m_count;
    enum
    {
      INIT,
      VALID
    } m_state;
  } m_dropCtrl;

  CProcessInfo& m_processInfo;
};
