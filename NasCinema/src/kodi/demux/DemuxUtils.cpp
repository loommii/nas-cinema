// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。
// 源：xbmc/cores/VideoPlayer/DVDDemuxers/DVDDemuxUtils.cpp:89-111、
//     xbmc/cores/FFmpeg.cpp:216-340。归类 b。补丁见 DemuxUtils.h。

#include "kodi/demux/DemuxUtils.h"

#include "kodi/platform/KodiLog.h"

#include <cmath>
#include <cstring>
#include <istream>
#include <locale>
#include <sstream>

namespace CDVDDemuxUtils
{
void StoreSideData(DemuxPacket* pkt, AVPacket* src)
{
  if (!pkt || !src)
    return;

  AVPacket* avPkt = av_packet_alloc();
  if (!avPkt)
  {
    CLog::Log(LOGERROR, "CDVDDemuxUtils::StoreSideData - av_packet_alloc failed");
    return;
  }

  // 借 ffmpeg 分配 side_data（DemuxPacket 只存指针，释放时同样借 AVPacket，见 FreeDemuxPacket）
  av_packet_copy_props(avPkt, src);
  pkt->pSideData = avPkt->side_data;
  pkt->iSideDataElems = avPkt->side_data_elems;

  // 只交出 side_data 的所有权，buf 仍由 ffmpeg 那边管
  av_buffer_unref(&avPkt->buf);
  av_free(avPkt);
}

bool GetPacketExtradata(const AVPacket* pkt, const AVCodecParameters* codecPar,
                        std::shared_ptr<uint8_t[]>& outData, int& outSize)
{
  constexpr int FF_MAX_EXTRADATA_SIZE = ((1 << 28) - AV_INPUT_BUFFER_PADDING_SIZE);

  outData.reset();
  outSize = 0;

  if (!pkt || !codecPar)
    return false;

  // extract_extradata 位流过滤器只对这几类编码实现（上游注释：PR#21248）
  const AVCodecID codecId = codecPar->codec_id;
  if (codecId != AV_CODEC_ID_MPEG1VIDEO && codecId != AV_CODEC_ID_MPEG2VIDEO &&
      codecId != AV_CODEC_ID_H264 && codecId != AV_CODEC_ID_HEVC && codecId != AV_CODEC_ID_MPEG4 &&
      codecId != AV_CODEC_ID_VC1 && codecId != AV_CODEC_ID_AV1 && codecId != AV_CODEC_ID_AVS2 &&
      codecId != AV_CODEC_ID_AVS3 && codecId != AV_CODEC_ID_CAVS)
    return false;

  const AVBitStreamFilter* filter = av_bsf_get_by_name("extract_extradata");
  if (!filter)
    return false;

  AVBSFContext* bsf = nullptr;
  if (av_bsf_alloc(filter, &bsf) < 0)
    return false;

  if (avcodec_parameters_copy(bsf->par_in, codecPar) < 0)
  {
    av_bsf_free(&bsf);
    return false;
  }

  if (av_bsf_init(bsf) < 0)
  {
    av_bsf_free(&bsf);
    return false;
  }

  AVPacket* dstPkt = av_packet_alloc();
  if (!dstPkt)
  {
    CLog::LogF(LOGERROR, "GetPacketExtradata: failed to allocate packet");
    av_bsf_free(&bsf);
    return false;
  }

  AVPacket* pktRef = dstPkt;
  if (av_packet_ref(pktRef, pkt) < 0)
  {
    av_bsf_free(&bsf);
    av_packet_free(&dstPkt);
    return false;
  }

  if (av_bsf_send_packet(bsf, pktRef) < 0)
  {
    av_packet_unref(pktRef);
    av_bsf_free(&bsf);
    av_packet_free(&dstPkt);
    return false;
  }

  bool found = false;
  int ret = 0;
  while (ret >= 0)
  {
    ret = av_bsf_receive_packet(bsf, pktRef);
    if (ret < 0)
    {
      if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF)
        break;
      continue;
    }

    size_t size = 0;
    uint8_t* data = av_packet_get_side_data(pktRef, AV_PKT_DATA_NEW_EXTRADATA, &size);
    if (data && size > 0 && size < static_cast<size_t>(FF_MAX_EXTRADATA_SIZE))
    {
      // 多留 AV_INPUT_BUFFER_PADDING_SIZE 并清零：AVCodecParameters 的调用方（硬解协商）
      // 会按这个约定读越界（上游用 av_mallocz 同理）
      const int total = static_cast<int>(size);
      const size_t bytes = static_cast<size_t>(total) + AV_INPUT_BUFFER_PADDING_SIZE;
      std::shared_ptr<uint8_t[]> buffer(new uint8_t[bytes](), std::default_delete<uint8_t[]>());
      std::memcpy(buffer.get(), data, static_cast<size_t>(total));

      outData = std::move(buffer);
      outSize = total;
      found = true;

      CLog::LogF(LOGDEBUG, "fetching extradata, extradata_size({})", total);
      av_packet_unref(pktRef);
      break;
    }

    av_packet_unref(pktRef);
  }

  av_bsf_free(&bsf);
  av_packet_free(&dstPkt);
  return found;
}

// 22.0 新增（DVDDemuxUtils.cpp:171-215）：整毫秒量化帧率吸附
bool SnapMsQuantisedFrameRate(int& fpsRate, int& fpsScale, double hintFps)
{
  if (fpsRate <= 0 || fpsScale <= 0 || !std::isfinite(hintFps) || hintFps <= 0.0)
    return false;

  // A rate derived from a whole-millisecond frame duration reduces to
  // exactly 1000/N (e.g. 42ms -> 500/21). Anything else is not the
  // whole-millisecond case and is left alone.
  const int64_t num = 1000LL * fpsScale;
  if (num % fpsRate != 0)
    return false;
  const int64_t durationMs = num / fpsRate;

  static constexpr AVRational standardRates[] = {
      {24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {50, 1}, {60000, 1001}, {60, 1}};

  const AVRational* chosen = nullptr;
  // Keep the acceptance ranges for integer and fractional rates disjoint.
  constexpr double maxHintDiff = 0.0002;

  for (const AVRational& rate : standardRates)
  {
    if (std::lround(1000.0 * rate.den / rate.num) != durationMs)
      continue;
    if (static_cast<int64_t>(rate.num) * fpsScale == static_cast<int64_t>(rate.den) * fpsRate)
      return false; // declared rate already is the standard one (PAL 25 = exactly 40ms)

    const double diff = std::fabs(hintFps - av_q2d(rate)) / av_q2d(rate);
    if (diff <= maxHintDiff)
    {
      if (chosen)
        return false;
      chosen = &rate;
    }
  }

  if (!chosen)
    return false;

  fpsRate = chosen->num;
  fpsScale = chosen->den;
  return true;
}

// 22.0 新增（DVDDemuxUtils.cpp:216-238）：Matroska 统计 tag → 平均帧率
double FrameRateFromStatistics(const std::string& frames, const std::string& duration)
{
  std::istringstream frameStream{frames};
  std::istringstream durationStream{duration};
  frameStream.imbue(std::locale::classic());
  durationStream.imbue(std::locale::classic());
  int64_t frameCount = 0;
  int64_t hours = 0;
  int minutes = 0;
  double seconds = 0.0;
  char firstSeparator = 0;
  char secondSeparator = 0;
  if (!(frameStream >> frameCount) || !(frameStream >> std::ws).eof() || frameCount <= 0 ||
      !(durationStream >> hours >> firstSeparator >> minutes >> secondSeparator >> seconds) ||
      !(durationStream >> std::ws).eof() || firstSeparator != ':' || secondSeparator != ':' ||
      hours < 0 || minutes < 0 || minutes >= 60 || !std::isfinite(seconds) || seconds < 0.0 ||
      seconds >= 60.0)
    return 0.0;

  const double totalSeconds = hours * 3600.0 + minutes * 60.0 + seconds;
  return totalSeconds > 0.0 ? frameCount / totalSeconds : 0.0;
}
} // namespace CDVDDemuxUtils
