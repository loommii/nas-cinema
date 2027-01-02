// SPDX-License-Identifier: GPL-2.0-or-later
//
// 字幕链路的桌面自测（不进 UWP 包）。
//
// 覆盖什么：DemuxPacket(SRT) → CVideoPlayerSubtitle 线程 → CDVDOverlayCodecText →
//           CSubtitlesAdapter → CDVDSubtitlesLibass 事件表，断言事件数与时间戳。
//           WebVTT：处理器解析（时间/标签/textRaw）与外挂 .vtt 接线。
// 不覆盖什么：「与 Kodi 一致」的字形/位置由 ass_render_frame + OverlayRenderer 决定，
//           本自测不渲染 D3D，只验事件表与 ASS_Image 链表。判据分开写第七步。
//
// 跑法（桌面 cl，链接 libass 静态栈）：
//   cl /std:c++17 /utf-8 /EHsc /DFNT_SUBTITLE_SELFCHECK_MAIN /I NasCinema\src
//      /I tmp\ffmpeg-uwp-9.0.2\include /I tmp\libass-uwp\include ...
//   见 NasCinema/src/kodi/player/selfcheck/build-subtitle-selfcheck.cmd
//
// 为什么整份包在宏里：工程用通配符 src\kodi\**\*.cpp 收编，宏未定义时它是空 TU，
// 避免把 main() 和自测桩编进 UWP exe。

#ifdef FNT_SUBTITLE_SELFCHECK_MAIN

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Demuxer.h"
#include "kodi/contracts/Platform.h"
#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/input/FileInputStream.h"
#include "kodi/player/ProcessInfo.h"
#include "kodi/player/SubtitleIntentGate.h"
#include "kodi/player/VideoPlayerSubtitle.h"
#include "kodi/player/overlay/DVDOverlayContainer.h"
#include "kodi/player/overlay/DVDOverlaySSA.h"
#include "kodi/player/overlay/DVDOverlayText.h"
#include "kodi/player/subtitles/CharArrayParser.h"
#include "kodi/player/subtitles/DVDSubtitlesLibass.h"
#include "kodi/player/subtitles/hls/HlsSubtitleSource.h"
#include "kodi/player/subtitles/SubtitlesStyle.h"
#include "kodi/player/subtitles/webvtt/WebVTTHandler.h"
#include "kodi/platform/KodiLog.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

// 桌面自测：Log.cpp（UWP 版）不能编（用 winrt 拿 LocalState），给同名桩打到 stdout。
namespace FnTv
{
void Log(char const* fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  std::vfprintf(stdout, fmt, args);
  va_end(args);
}
void LogW(std::wstring const& s)
{
  std::wprintf(L"%ls", s.c_str());
}
} // namespace FnTv

namespace
{
int g_failures = 0;

void Check(bool condition, const char* what, const std::string& detail = std::string())
{
  std::printf("%s %s%s%s\n", condition ? "[PASS]" : "[FAIL]", what, detail.empty() ? "" : " — ",
              detail.c_str());
  if (!condition)
    ++g_failures;
}

// 22.0（#138 S5a）：CVideoPlayerSubtitle 把同一显示窗口的连续 overlay 合并成 CDVDOverlayGroup 再进
// 容器（VideoPlayerSubtitle.cpp 的 InitialiseNewOverlayGroup），断言真实 overlay 前要先拆一层。
std::shared_ptr<CDVDOverlay> UnwrapGroupOverlay(const std::shared_ptr<CDVDOverlay>& overlay)
{
  if (auto group = std::dynamic_pointer_cast<CDVDOverlayGroup>(overlay);
      group && !group->m_overlays.empty())
    return group->m_overlays.front();
  return overlay;
}

// 构造一个 SRT 文本包（ffmpeg 的 subrip 解码器会把它转成 ASS 覆盖标签，但我们的
// CDVDOverlayCodecText 收的是原始文本包 —— 这里直接喂原始 SRT 正文，
// 与 Kodi 的 CDVDOverlayCodecText 输入一致）。
DemuxPacket* MakeTextPacket(const char* text, double ptsUs, double durationUs)
{
  DemuxPacket* p = CDVDDemuxUtils::AllocateDemuxPacket(static_cast<int>(std::strlen(text)));
  std::memcpy(p->pData, text, std::strlen(text));
  p->iSize = static_cast<int>(std::strlen(text));
  p->pts = ptsUs;
  p->dts = ptsUs;
  p->duration = durationUs;
  p->iStreamId = 3; // 任意
  return p;
}

} // namespace

int main()
{
  std::printf("=== 字幕链路自测（M2）===\n");

  // 1) libass 事件表直测：CSubtitlesAdapter 是 CDVDOverlayCodecText 的私有基类，
  //    这里直接用 CDVDOverlayCodecText 走 Decode → GetOverlay，再通过 overlay 拿到
  //    libass 句柄查事件数。
  {
    CDVDOverlayContainer container;
    CProcessInfo* processInfo = CProcessInfo::CreateInstance();

    CVideoPlayerSubtitle subtitle(&container, *processInfo);

    CDVDStreamInfo hint;
    hint.codec = AV_CODEC_ID_SUBRIP;
    hint.type = STREAM_SUBTITLE;
    hint.uniqueId = 3;
    hint.demuxerId = 0;
    hint.source = STREAM_SOURCE_DEMUX;
    Check(subtitle.OpenStream(hint), "OpenStream(SUBRIP)");

    // 三条字幕，时间戳 1s/3s/5s，各 1.5s 长。
    const char* lines[] = {
        "Hello 第一条",
        "<i>Second</i> 第二条",
        "Third 第三条",
    };
    const double starts[] = {1.0, 3.0, 5.0};
    for (int i = 0; i < 3; ++i)
    {
      DemuxPacket* pkt = MakeTextPacket(lines[i], starts[i] * DVD_TIME_BASE,
                                        1.5 * DVD_TIME_BASE);
      subtitle.SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pkt, false));
    }

    // overlay 容器里应有一条「空壳」overlay（iPTSStopTime=NOPTS），它持有 libass 句柄。
    Check(container.GetSize() == 1, "容器里有 1 条文本 overlay（libass 空壳）");

    VecOverlays* overlays = container.GetOverlays();
    bool gotEvents = false;
    int eventCount = -1;
    std::shared_ptr<CDVDOverlayText> textOverlay; // 保存 shared_ptr：Flush 会清空容器，不能再按下标取
    if (overlays && !overlays->empty())
    {
      textOverlay = std::dynamic_pointer_cast<CDVDOverlayText>(UnwrapGroupOverlay((*overlays)[0]));
      if (textOverlay && textOverlay->GetLibassHandler())
      {
        eventCount = textOverlay->GetLibassHandler()->GetNrOfEvents();
        gotEvents = true;
      }
    }
    Check(gotEvents, "overlay 持有 libass 句柄");
    Check(eventCount == 3, "libass 事件表有 3 条事件", "实际 " + std::to_string(eventCount));

    // 事件时间戳（毫秒）：start=1000/3000/5000，duration=1500。
    if (gotEvents && eventCount == 3)
    {
      ASS_Event* events = textOverlay->GetLibassHandler()->GetEvents();
      Check(events != nullptr, "事件表可读");
      if (events)
      {
        const int64_t wantStart[] = {1000, 3000, 5000};
        const int64_t wantDur[] = {1500, 1500, 1500};
        bool timeOk = true;
        for (int i = 0; i < 3; ++i)
        {
          if (events[i].Start != wantStart[i] || events[i].Duration != wantDur[i])
            timeOk = false;
        }
        Check(timeOk, "事件时间戳正确（start 1000/3000/5000, dur 1500）");

        // 文本：第二条应带 {\i1}…{\i0}（TagSami 把 <i> 转成 ASS 覆盖标签）。
        Check(events[0].Text && std::strcmp(events[0].Text, "Hello 第一条") == 0,
              "事件 0 文本");
        const bool italicConverted =
            events[1].Text && std::strstr(events[1].Text, "{\\i1}") != nullptr &&
            std::strstr(events[1].Text, "{\\i0}") != nullptr;
        Check(italicConverted, "事件 1 的 <i> 转成了 {\\i1}/{\\i0}");
      }

      // ---- ass_render_frame 出图（不依赖 D3D，只验 ASS_Image 链表与几何）
      KODI::SUBTITLES::STYLE::renderOpts rOpts{};
      rOpts.sourceWidth = 1920.0f;
      rOpts.sourceHeight = 1080.0f;
      rOpts.videoWidth = 1920.0f;
      rOpts.videoHeight = 1080.0f;
      rOpts.frameWidth = 1920.0f;
      rOpts.frameHeight = 1080.0f;
      rOpts.m_par = 1.0f;
      rOpts.marginsMode = KODI::SUBTITLES::STYLE::MarginsMode::DEFAULT;
      rOpts.horizontalAlignment = KODI::SUBTITLES::STYLE::HorizontalAlign::CENTER;

      auto defaultStyle = std::make_shared<KODI::SUBTITLES::STYLE::style>();
      defaultStyle->fontName = "Arial";
      defaultStyle->fontSize = 48.0;
      defaultStyle->fontColor = 0xFFFFFFFF;
      defaultStyle->borderStyle = KODI::SUBTITLES::STYLE::BorderType::OUTLINE;
      defaultStyle->alignment = KODI::SUBTITLES::STYLE::FontAlign::SUB_CENTER;

      // 在 1.0s（第一条字幕的区间内）渲染
      int changes = 0;
      ASS_Image* imgs = textOverlay->GetLibassHandler()->RenderImage(
          1.0 * DVD_TIME_BASE, rOpts, defaultStyle, &changes);
      int imgCount = 0;
      int minY = 1 << 30;
      int maxY = -1;
      bool inFrame = true;
      for (ASS_Image* p = imgs; p; p = p->next)
      {
        imgCount++;
        if (p->w > 0 && p->h > 0 && (p->color & 0xff) != 0xff)
        {
          minY = std::min(minY, p->dst_y);
          maxY = std::max(maxY, p->dst_y + p->h);
          if (p->dst_x < 0 || p->dst_y < 0 || p->dst_x + p->w > 1920 || p->dst_y + p->h > 1080)
            inFrame = false;
        }
      }
      Check(imgCount > 0, "RenderImage 产出 ASS_Image", "实际 " + std::to_string(imgCount));
      Check(inFrame, "字幕在帧内（不在黑边外）");
      // 底部字幕：y 应落在下半屏
      Check(maxY > 1080 / 2, "字幕在画面下半部", "maxY=" + std::to_string(maxY));
      // 空区间（2.7s：三条字幕分别是 1.0-2.5 / 3.0-4.5 / 5.0-6.5，落在第一条与第二条之间）
      int changes2 = 0;
      ASS_Image* imgs2 = textOverlay->GetLibassHandler()->RenderImage(
          2.7 * DVD_TIME_BASE, rOpts, defaultStyle, &changes2);
      int visible2 = 0;
      for (ASS_Image* p = imgs2; p; p = p->next)
      {
        if (p->w > 0 && p->h > 0 && (p->color & 0xff) != 0xff)
          visible2++;
      }
      Check(visible2 == 0, "2.7s（字幕间隙）不出可见字形",
            "实际 " + std::to_string(visible2));

      // ---- 字号倍率联动（SetSubtitleStyle 的 fontScale → ass_set_font_scale）
      // 同一时刻、同一帧尺寸，100% 与 200% 的字形高度应明显不同。
      int h100 = 0, h200 = 0;
      {
        auto s100 = std::make_shared<KODI::SUBTITLES::STYLE::style>(*defaultStyle);
        auto s200 = std::make_shared<KODI::SUBTITLES::STYLE::style>(*defaultStyle);
        KODI::SUBTITLES::STYLE::renderOpts o100 = rOpts;
        KODI::SUBTITLES::STYLE::renderOpts o200 = rOpts;
        o100.fontScale = 1.0;
        o200.fontScale = 2.0;
        int c1 = 0, c2 = 0;
        ASS_Image* a = textOverlay->GetLibassHandler()->RenderImage(1.0 * DVD_TIME_BASE, o100,
                                                                    s100, &c1);
        for (ASS_Image* p = a; p; p = p->next)
          if (p->w > 0 && p->h > 0 && (p->color & 0xff) != 0xff)
            h100 = std::max(h100, p->h);
        ASS_Image* b = textOverlay->GetLibassHandler()->RenderImage(1.0 * DVD_TIME_BASE, o200,
                                                                    s200, &c2);
        for (ASS_Image* p = b; p; p = p->next)
          if (p->w > 0 && p->h > 0 && (p->color & 0xff) != 0xff)
            h200 = std::max(h200, p->h);
      }
      Check(h100 > 0 && h200 > h100 * 1.5, "字号 200% 的字形明显大于 100%",
            "h100=" + std::to_string(h100) + " h200=" + std::to_string(h200));

      // ---- changes 语义（纹理缓存的前提）——同一时刻连续渲染两次，第二次应为 0
      int chA = 0, chB = 0;
      textOverlay->GetLibassHandler()->RenderImage(1.0 * DVD_TIME_BASE, rOpts, defaultStyle,
                                                   &chA);
      textOverlay->GetLibassHandler()->RenderImage(1.0 * DVD_TIME_BASE, rOpts, defaultStyle,
                                                   &chB);
      Check(chB == 0, "同一时刻第二次渲染 changes==0（缓存可命中）",
            "第二次 changes=" + std::to_string(chB));
    }

    // flush 后事件表应清空（Kodi 的 GENERAL_FLUSH 语义）。
    subtitle.Flush();
    if (gotEvents && textOverlay)
    {
      // Flush 清空了 overlay 容器，但 textOverlay 这个 shared_ptr 仍持有对象，句柄可查。
      int afterFlush = textOverlay->GetLibassHandler()
                           ? textOverlay->GetLibassHandler()->GetNrOfEvents()
                           : -1;
      Check(afterFlush == 0, "Flush 后事件表清空", "实际 " + std::to_string(afterFlush));
    }

    subtitle.CloseStream(true);
    delete processInfo;
  }

  // ---- 外挂字幕文件加载（LoadSubtitleFile → CDVDFactorySubtitle → Subrip 解析器）
  {
    const char* srtPath = "subtitle-selfcheck-tmp.srt";
    {
      FILE* f = std::fopen(srtPath, "wb");
      std::fputs(
          "1\n"
          "00:00:01,000 --> 00:00:02,500\n"
          "外挂字幕第一条\n"
          "\n"
          "2\n"
          "00:00:03,000 --> 00:00:04,500\n"
          "<i>外挂</i> 第二条\n"
          "\n",
          f);
      std::fclose(f);
    }

    CDVDOverlayContainer container;
    CProcessInfo* processInfo = CProcessInfo::CreateInstance();
    CVideoPlayerSubtitle subtitle(&container, *processInfo);

    // 文件存在 → 解析成功
    Check(subtitle.OpenFile(srtPath), "LoadSubtitleFile：解析 .srt 成功");

    // 推进到 1.5s，应从文件解析器取到第一条字幕（overlay 入容器）
    subtitle.Process(1.5 * DVD_TIME_BASE, 0.0);
    Check(container.GetSize() >= 1, "外挂字幕在 1.5s 产出 overlay",
          "size=" + std::to_string(container.GetSize()));

    // 文件不存在 → 返回 false 且不崩
    Check(!subtitle.OpenFile("no-such-subtitle-file.srt"), "LoadSubtitleFile：不存在的文件返回 false");

    subtitle.CloseStream(true);
    delete processInfo;
    std::remove(srtPath);
  }

  // ---- 内嵌 ASS/SSA（M4：CDVDOverlayCodecSSA → DecodeHeader/DecodeDemuxPkt → NATIVE 渲染）
  {
    CDVDOverlayContainer container;
    CProcessInfo* processInfo = CProcessInfo::CreateInstance();

    CVideoPlayerSubtitle subtitle(&container, *processInfo);

    // 一段最小的 ASS 头 + 一条样式。extradata 在内嵌流里就是这整块头。
    static const char kAssHeader[] =
        "[Script Info]\r\n"
        "ScriptType: v4.00+\r\n"
        "PlayResX: 1920\r\n"
        "PlayResY: 1080\r\n"
        "\r\n"
        "[V4+ Styles]\r\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, "
        "BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, "
        "BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\r\n"
        "Style: Default,Arial,48,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,"
        "1,2,1,2,10,10,20,1\r\n"
        "\r\n"
        "[Events]\r\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\r\n";

    CDVDStreamInfo hint;
    hint.codec = AV_CODEC_ID_ASS;
    hint.type = STREAM_SUBTITLE;
    hint.uniqueId = 4;
    hint.demuxerId = 0;
    hint.source = STREAM_SOURCE_DEMUX;
    const size_t headerSize = std::strlen(kAssHeader);
    hint.extradataSize = static_cast<int>(headerSize);
    hint.extradata = std::shared_ptr<uint8_t[]>(new uint8_t[headerSize]());
    std::memcpy(hint.extradata.get(), kAssHeader, headerSize);

    Check(subtitle.OpenStream(hint), "OpenStream(ASS)：extradata 建立 track");

    // 两条 Dialogue 包。整行以 "Dialogue:" 开头时走按行切分分支（与 Kodi 同语义）；
    // 时间以行内 Start/End 为准。
    const char* dialogues[] = {
        "Dialogue: 0,0:00:01.00,0:00:02.50,Default,,0,0,0,,ASS 第一条",
        "Dialogue: 0,0:00:03.00,0:00:04.50,Default,,0,0,0,,ASS 第二条",
    };
    for (const char* line : dialogues)
    {
      DemuxPacket* pkt = MakeTextPacket(line, 0, DVD_NOPTS_VALUE);
      subtitle.SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pkt, false));
    }

    Check(container.GetSize() >= 1, "内嵌 ASS 产出 overlay（SSA 类型）",
          "size=" + std::to_string(container.GetSize()));

    VecOverlays* overlays = container.GetOverlays();
    std::shared_ptr<CDVDOverlaySSA> ssaOverlay;
    int eventCount = -1;
    if (overlays && !overlays->empty())
    {
      ssaOverlay = std::dynamic_pointer_cast<CDVDOverlaySSA>(UnwrapGroupOverlay((*overlays)[0]));
      if (ssaOverlay && ssaOverlay->GetLibassHandler())
        eventCount = ssaOverlay->GetLibassHandler()->GetNrOfEvents();
    }
    Check(ssaOverlay != nullptr, "overlay 是 CDVDOverlaySSA（NATIVE 路径）");
    Check(eventCount == 2, "ASS 事件表有 2 条事件", "实际 " + std::to_string(eventCount));

    subtitle.CloseStream(true);
    delete processInfo;
  }

  // ---- 外挂 ASS 文件（DVDFactorySubtitle → CDVDSubtitleParserSSA → CreateTrack）
  {
    const char* assPath = "subtitle-selfcheck-tmp.ass";
    {
      FILE* f = std::fopen(assPath, "wb");
      std::fputs(
          "[Script Info]\n"
          "ScriptType: v4.00+\n"
          "PlayResX: 1920\n"
          "PlayResY: 1080\n"
          "\n"
          "[V4+ Styles]\n"
          "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, "
          "BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, "
          "BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
          "Style: Default,Arial,48,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,"
          "0,1,2,1,2,10,10,20,1\n"
          "\n"
          "[Events]\n"
          "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
          "Dialogue: 0,0:00:01.00,0:00:02.50,Default,,0,0,0,,外挂 ASS 第一条\n"
          "Dialogue: 0,0:00:03.00,0:00:04.50,Default,,0,0,0,,外挂 ASS 第二条\n",
          f);
      std::fclose(f);
    }

    CDVDOverlayContainer container;
    CProcessInfo* processInfo = CProcessInfo::CreateInstance();
    CVideoPlayerSubtitle subtitle(&container, *processInfo);

    Check(subtitle.OpenFile(assPath), "LoadSubtitleFile：解析 .ass 成功");

    subtitle.Process(1.5 * DVD_TIME_BASE, 0.0);
    Check(container.GetSize() >= 1, "外挂 ASS 在 1.5s 产出 overlay",
          "size=" + std::to_string(container.GetSize()));

    subtitle.CloseStream(true);
    delete processInfo;
    std::remove(assPath);
  }

  // ---- 其余文本格式（S2：DVDFactorySubtitle 嗅探 → 各自解析器 → libass 事件表）
  // 每种格式一份 3 条字幕的临时文件，断言 OpenFile 成功 + 事件数。
  {
    struct FormatCase
    {
      const char* file;
      const char* content;
      const char* what;
    };
    // MicroDVD：{起始帧}{结束帧}正文（默认 25fps：25/50/75 帧 = 1/2/3 秒）
    // MPL2：[起始][结束]正文（0.1s 单位）
    // VPlayer：时:分:秒:正文（只有起点，靠下一行截断）
    // SAMI：<SYNC START=毫秒>正文
    const FormatCase cases[] = {
        {"subtitle-selfcheck-tmp.microdvd",
         "{25}{50}第一条\n"
         "{75}{100}第二条\n"
         "{125}{150}第三条\n",
         "MicroDVD"},
        {"subtitle-selfcheck-tmp.mpl2",
         "[10][25]第一条\n"
         "[30][45]第二条\n"
         "[55][70]第三条\n",
         "MPL2"},
        {"subtitle-selfcheck-tmp.vplayer",
         "0:00:01:第一条\n"
         "0:00:03:第二条\n"
         "0:00:05:第三条\n",
         "VPlayer"},
        {"subtitle-selfcheck-tmp.smi",
         "<SAMI>\n"
         "<HEAD>\n"
         "<STYLE TYPE=\"text/css\">\n"
         "</STYLE>\n"
         "</HEAD>\n"
         "<BODY>\n"
         "<SYNC START=1000><P>第一条\n"
         "<SYNC START=3000><P>第二条\n"
         "<SYNC START=5000><P>第三条\n"
         "<SYNC START=7000>&nbsp;\n"
         "</BODY>\n"
         "</SAMI>\n",
         "SAMI"},
    };

    for (const auto& c : cases)
    {
      FILE* f = std::fopen(c.file, "wb");
      std::fputs(c.content, f);
      std::fclose(f);

      CDVDOverlayContainer container;
      CProcessInfo* processInfo = CProcessInfo::CreateInstance();
      CVideoPlayerSubtitle subtitle(&container, *processInfo);

      Check(subtitle.OpenFile(c.file), (std::string("外挂解析成功：") + c.what).c_str());
      subtitle.Process(1.5 * DVD_TIME_BASE, 0.0);
      Check(container.GetSize() >= 1, (std::string("外挂产出 overlay：") + c.what).c_str(),
            "size=" + std::to_string(container.GetSize()));

      subtitle.CloseStream(true);
      delete processInfo;
      std::remove(c.file);
    }

    // WebVTT（外挂 .vtt）：工厂应返回解析器，OpenFile 成功；解析出的 cue 交给 libass 事件表。
    const char* vttPath = "subtitle-selfcheck-tmp.vtt";
    {
      FILE* f = std::fopen(vttPath, "wb");
      std::fputs(
          "WEBVTT\n\n"
          "00:00:01.000 --> 00:00:02.500 align:start position:10%\n"
          "Hello <b>world</b>\n\n",
          f);
      std::fclose(f);
    }
    CDVDOverlayContainer container;
    CProcessInfo* processInfo = CProcessInfo::CreateInstance();
    CVideoPlayerSubtitle subtitle(&container, *processInfo);
    Check(subtitle.OpenFile(vttPath), "WebVTT 外挂：解析器已接通（OpenFile 成功）");
    subtitle.CloseStream(true);
    delete processInfo;
    std::remove(vttPath);
  }

  // WebVTT 数据包（HLS 转码档的实际形态）：ffmpeg webvtt demuxer 只给 cue 文本，
  // 没有 WEBVTT 签名也没有时间行；时间在包的 dts/duration 上。
  // 走 FLAG_WEBVTT_DATA_PACKETS → InitDecoderCue，文本包（无该标志）仍按签名校验。
  {
    CDVDOverlayContainer container;
    CProcessInfo* processInfo = CProcessInfo::CreateInstance();
    CVideoPlayerSubtitle subtitle(&container, *processInfo);

    CDVDStreamInfo hint;
    hint.codec = AV_CODEC_ID_WEBVTT;
    hint.type = STREAM_SUBTITLE;
    hint.uniqueId = 6;
    hint.demuxerId = 0;
    hint.source = STREAM_SOURCE_DEMUX;
    hint.flags = static_cast<int>(FLAG_WEBVTT_DATA_PACKETS);
    Check(subtitle.OpenStream(hint), "OpenStream(WEBVTT data packet)");

    // 两个 cue：1.0s 起 1.5s；3.0s 起 2.0s（文本不带时间行）
    {
      DemuxPacket* pkt = MakeTextPacket("转码字幕一", 1.0 * DVD_TIME_BASE, 1.5 * DVD_TIME_BASE);
      subtitle.SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pkt, false));
      DemuxPacket* pkt2 = MakeTextPacket("转码字幕二", 3.0 * DVD_TIME_BASE, 2.0 * DVD_TIME_BASE);
      subtitle.SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pkt2, false));
    }

    VecOverlays* overlays = container.GetOverlays();
    std::shared_ptr<CDVDOverlayText> textOverlay;
    if (overlays && !overlays->empty())
      textOverlay = std::dynamic_pointer_cast<CDVDOverlayText>(UnwrapGroupOverlay((*overlays)[0]));
    Check(textOverlay && textOverlay->GetLibassHandler(), "WebVTT 数据包：overlay 持有 libass 句柄");

    if (textOverlay && textOverlay->GetLibassHandler())
    {
      auto libass = textOverlay->GetLibassHandler();
      Check(libass->GetNrOfEvents() == 2, "WebVTT 数据包：libass 事件表 2 条",
            "实际 " + std::to_string(libass->GetNrOfEvents()));
      ASS_Event* events = libass->GetEvents();
      if (events && libass->GetNrOfEvents() == 2)
      {
        bool timeOk = events[0].Start == 1000 && events[0].Duration == 1500 &&
                      events[1].Start == 3000 && events[1].Duration == 2000;
        Check(timeOk, "WebVTT 数据包：时间取包 dts/duration（1000+1500 / 3000+2000）");
        Check(events[0].Text && std::strstr(events[0].Text, "转码字幕一") != nullptr,
              "WebVTT 数据包：文本进事件");
      }

      // 同一时刻（1.5s）应能渲染出字形
      KODI::SUBTITLES::STYLE::renderOpts rOpts{};
      rOpts.sourceWidth = rOpts.videoWidth = rOpts.frameWidth = 1920.0f;
      rOpts.sourceHeight = rOpts.videoHeight = rOpts.frameHeight = 1080.0f;
      rOpts.m_par = 1.0f;
      rOpts.marginsMode = KODI::SUBTITLES::STYLE::MarginsMode::DEFAULT;
      rOpts.horizontalAlignment = KODI::SUBTITLES::STYLE::HorizontalAlign::CENTER;
      auto defaultStyle = std::make_shared<KODI::SUBTITLES::STYLE::style>();
      defaultStyle->fontName = "Arial";
      defaultStyle->fontSize = 48.0;
      defaultStyle->fontColor = 0xFFFFFFFF;
      defaultStyle->borderStyle = KODI::SUBTITLES::STYLE::BorderType::OUTLINE;
      defaultStyle->alignment = KODI::SUBTITLES::STYLE::FontAlign::SUB_CENTER;
      int changes = 0;
      ASS_Image* imgs = libass->RenderImage(1.5 * DVD_TIME_BASE, rOpts, defaultStyle, &changes);
      int visible = 0;
      for (ASS_Image* p = imgs; p; p = p->next)
        if (p->w > 0 && p->h > 0 && (p->color & 0xff) != 0xff)
          visible++;
      Check(visible > 0, "WebVTT 数据包：1.5s 渲染出可见字形",
            "实际 " + std::to_string(visible));
    }

    subtitle.Flush();
    subtitle.CloseStream(true);
    delete processInfo;
  }

  // 无 FLAG_WEBVTT_DATA_PACKETS 的包仍按文本签名校验：无签名应被拒（O_C_OVERLAY 不产生事件）
  {
    CDVDOverlayContainer container;
    CProcessInfo* processInfo = CProcessInfo::CreateInstance();
    CVideoPlayerSubtitle subtitle(&container, *processInfo);
    CDVDStreamInfo hint;
    hint.codec = AV_CODEC_ID_WEBVTT;
    hint.type = STREAM_SUBTITLE;
    hint.uniqueId = 7;
    hint.demuxerId = 0;
    hint.source = STREAM_SOURCE_DEMUX;
    Check(subtitle.OpenStream(hint), "OpenStream(WEBVTT 文本包)");
    DemuxPacket* pkt = MakeTextPacket("no-signature", 1.0 * DVD_TIME_BASE, 1.0 * DVD_TIME_BASE);
    subtitle.SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pkt, false));
    Check(container.GetSize() == 0, "文本包无签名被拒（不生成 overlay）",
          "实际 " + std::to_string(container.GetSize()));
    subtitle.CloseStream(true);
    delete processInfo;
  }

  // ---- HLS 字幕旁路（issue #48）：subtitle.m3u8 的 .vtt 按播放位置取片 → 事件表 ----
  // 夹具写两份 .vtt 分片到临时目录，subtitle.m3u8 指向它们；按位置 0 只应请求第 0 片。
  // 片内 X-TIMESTAMP-MAP=MPEGTS:126000 即 1.4 s 偏移，cue 3.5s → 4.9s（容器 start=0）。
  {
    auto writeText = [](const std::string& path, const char* text) {
      FILE* f = std::fopen(path.c_str(), "wb");
      if (!f) return false;
      std::fputs(text, f);
      std::fclose(f);
      return true;
    };
    const std::string seg0Path = "hls-sub-selfcheck-000.vtt";
    const std::string seg1Path = "hls-sub-selfcheck-001.vtt";
    const std::string playlistPath = "hls-sub-selfcheck-subtitle.m3u8";
    writeText(seg0Path,
              "WEBVTT\nX-TIMESTAMP-MAP=LOCAL:00:00:00.000,MPEGTS:126000\n\n"
              "00:00:03.500 --> 00:00:04.200\n第一条字幕\n\n"
              "00:00:04.500 --> 00:00:05.700\n第二条字幕\n\n");
    writeText(seg1Path,
              "WEBVTT\nX-TIMESTAMP-MAP=LOCAL:00:00:00.000,MPEGTS:126000\n\n"
              "00:00:06.500 --> 00:00:07.000\n第三片字幕\n\n");
    writeText(playlistPath,
              "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:6\n#EXT-X-MEDIA-SEQUENCE:0\n"
              "#EXTINF:6.000000,\n" "hls-sub-selfcheck-000.vtt\n"
              "#EXTINF:6.000000,\n" "hls-sub-selfcheck-001.vtt\n"
              "#EXT-X-ENDLIST\n");

    CDVDOverlayContainer container;
    CProcessInfo* processInfo = CProcessInfo::CreateInstance();
    CVideoPlayerSubtitle subtitle(&container, *processInfo);
    int fetchCount = 0;
    Check(subtitle.OpenHlsSubtitle(playlistPath, [&fetchCount](const std::string& url) {
            ++fetchCount;
            return std::make_shared<KodiInput::CFileInputStream>(url);
          }),
          "HLS 旁路：OpenHlsSubtitle 受理");
    Check(subtitle.GetHlsPlaylistState() ==
              static_cast<int>(KodiSubtitles::HlsPlaylistState::Ready) ||
              subtitle.GetHlsPlaylistState() ==
                  static_cast<int>(KodiSubtitles::HlsPlaylistState::Loading),
          "HLS 旁路：OpenHlsSubtitle 返回时清单仍在加载或已可用（不是未初始化）");
    // 等后台线程拉清单 + 第 0 片；Process 由播放线程调（这里手动驱动）。
    for (int i = 0; i < 200 && container.GetSize() == 0; ++i)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      subtitle.Process(0.0, 0.0);
    }
    Check(container.GetSize() >= 1, "HLS 旁路：空壳 overlay 进容器",
          "实际 " + std::to_string(container.GetSize()));
    Check(subtitle.GetHlsPlaylistState() ==
              static_cast<int>(KodiSubtitles::HlsPlaylistState::Ready),
          "HLS 旁路：新清单解析成功后才进入 Ready");
    std::shared_ptr<CDVDOverlayText> ov;
    VecOverlays* overlays = container.GetOverlays();
    if (overlays && !overlays->empty())
      ov = std::dynamic_pointer_cast<CDVDOverlayText>(UnwrapGroupOverlay((*overlays)[0]));
    Check(ov && ov->GetLibassHandler(), "HLS 旁路：overlay 持有 libass 句柄");
    if (ov && ov->GetLibassHandler())
    {
      auto libass = ov->GetLibassHandler();
      Check(libass->GetNrOfEvents() == 2, "HLS 旁路：事件表 2 条（第 0 片 2 条 cue）",
            "实际 " + std::to_string(libass->GetNrOfEvents()));
      ASS_Event* events = libass->GetEvents();
      if (events && libass->GetNrOfEvents() == 2)
      {
        Check(events[0].Start == 4900 && events[0].Duration == 700,
              "HLS 旁路：第 0 条事件 4.9s +0.7s（X-TIMESTAMP-MAP 1.4s 偏移）",
              "start=" + std::to_string(events[0].Start) +
                  " dur=" + std::to_string(events[0].Duration));
        Check(events[1].Start == 5900 && events[1].Duration == 1200,
              "HLS 旁路：第 1 条事件 5.9s +1.2s");
        Check(events[0].Text && std::strstr(events[0].Text, "第一条字幕") != nullptr,
              "HLS 旁路：文本进事件");
      }
    }
    Check(fetchCount == 2, "HLS 旁路：只请求了 subtitle.m3u8 + 第 0 片（不扫全片）",
          "实际 " + std::to_string(fetchCount));
    // 位置跳到第 1 片：应再请求 1 片（总 3 次）、事件表 3 条。
    subtitle.Process(6.5 * DVD_TIME_BASE, 0.0);
    for (int i = 0; i < 200 && fetchCount < 3; ++i)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      subtitle.Process(6.5 * DVD_TIME_BASE, 0.0);
    }
    for (int i = 0; i < 200 && ov && ov->GetLibassHandler() &&
                    ov->GetLibassHandler()->GetNrOfEvents() < 3;
         ++i)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      subtitle.Process(6.5 * DVD_TIME_BASE, 0.0);
    }
    Check(fetchCount == 3, "HLS 旁路：位置进入第 1 片后只多请求 1 片",
          "实际 " + std::to_string(fetchCount));
    if (ov && ov->GetLibassHandler())
      Check(ov->GetLibassHandler()->GetNrOfEvents() == 3,
            "HLS 旁路：第 1 片 cue 进入事件表（累计 3 条）",
            "实际 " + std::to_string(ov->GetLibassHandler()->GetNrOfEvents()));

    // ---- 评审 #4：Flush 后同段重拉 ----
    // 在当前段（第 1 片）内 Flush：事件表清空，旁路必须作废已标记的 loadedSeq 并重拉
    // 当前分片——旧实现在同段 Flush/seek 后字幕消失到下一段才恢复。
    {
      const int beforeFlushFetch = fetchCount;
      subtitle.Flush();
      const int afterFlushSize = static_cast<int>(container.GetSize());
      Check(afterFlushSize == 0, "HLS 旁路：Flush 清空 overlay 容器",
            "实际 " + std::to_string(afterFlushSize));
      // 位置不动（仍在第 1 片）：重拉同一段，事件表恢复 1 条（第 1 片只有 1 条 cue）。
      for (int i = 0; i < 200; ++i)
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        subtitle.Process(6.5 * DVD_TIME_BASE, 0.0);
        if (container.GetSize() > 0)
          break;
      }
      Check(fetchCount == beforeFlushFetch + 1,
            "HLS 旁路：同段 Flush 后重拉当前分片（多 1 次请求）",
            "before=" + std::to_string(beforeFlushFetch) + " now=" + std::to_string(fetchCount));
      if (container.GetSize() > 0)
      {
        std::shared_ptr<CDVDOverlayText> ov2 =
            std::dynamic_pointer_cast<CDVDOverlayText>(UnwrapGroupOverlay((*container.GetOverlays())[0]));
        Check(ov2 && ov2->GetLibassHandler() && ov2->GetLibassHandler()->GetNrOfEvents() == 1,
              "HLS 旁路：同段 Flush 后事件表恢复（1 条）",
              ov2 && ov2->GetLibassHandler()
                  ? ("实际 " + std::to_string(ov2->GetLibassHandler()->GetNrOfEvents()))
                  : std::string("无 libass"));
      }
      else
      {
        Check(false, "HLS 旁路：同段 Flush 后 overlay 重新进容器");
      }
    }

    // ---- 评审 #6 的非零容器起始 PTS 用例（容器起始 1.4 s，与 MPEGTS 同基） ----
    // 首包 PTS 1.4 s 被 ConvertTimestamp 减掉 start_time 归零；旁路的 X-TIMESTAMP-MAP
    // 同样要减：MPEGTS:126000 对应片内 1.4 s，cue 3.5 s 的绝对时钟是 4.9 s，
    // 减去容器起始 1.4 s 后应落在片内 3.5 s（旧实现生成 4.9 s，整条晚一个起始 PTS）。
    {
      const std::string segPath = "hls-sub-selfcheck-offset.vtt";
      const std::string plPath = "hls-sub-selfcheck-offset.m3u8";
      writeText(segPath,
                "WEBVTT\nX-TIMESTAMP-MAP=LOCAL:00:00:00.000,MPEGTS:126000\n\n"
                "00:00:03.500 --> 00:00:04.200\n非零起始\n\n");
      writeText(plPath,
                "#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:6.000000,\n"
                "hls-sub-selfcheck-offset.vtt\n#EXT-X-ENDLIST\n");
      CDVDOverlayContainer c2;
      CProcessInfo* pi2 = CProcessInfo::CreateInstance();
      CVideoPlayerSubtitle sub2(&c2, *pi2);
      // 容器起始 PTS = 1.4 s（MPEGTS 同基）
      Check(sub2.OpenHlsSubtitle(plPath,
                                 [](const std::string& url) {
                                   return std::make_shared<KodiInput::CFileInputStream>(url);
                                 },
                                 1.4 * DVD_TIME_BASE),
            "HLS 旁路（非零起始）：OpenHlsSubtitle 受理");
      for (int i = 0; i < 200 && c2.GetSize() == 0; ++i)
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        sub2.Process(0.0, 0.0); // 片内 0s = 原始 1.4s
      }
      if (c2.GetSize() > 0)
      {
        std::shared_ptr<CDVDOverlayText> ov2 =
            std::dynamic_pointer_cast<CDVDOverlayText>(UnwrapGroupOverlay((*c2.GetOverlays())[0]));
        ASS_Event* ev = ov2 && ov2->GetLibassHandler() ? ov2->GetLibassHandler()->GetEvents()
                                                       : nullptr;
        const int n = ov2 && ov2->GetLibassHandler()
                          ? ov2->GetLibassHandler()->GetNrOfEvents()
                          : 0;
        Check(n == 1 && ev && ev[0].Start == 3500 && ev[0].Duration == 700,
              "HLS 旁路（非零起始）：MPEGTS 1.4s 映射 → 片内 3.5s（不是 4.9s）",
              n == 1 && ev ? ("start=" + std::to_string(ev[0].Start) + " dur=" +
                              std::to_string(ev[0].Duration))
                           : ("事件数=" + std::to_string(n)));
      }
      else
      {
        Check(false, "HLS 旁路（非零起始）：overlay 进容器");
      }
      sub2.CloseStream(true);
      delete pi2;
      std::remove(segPath.c_str());
      std::remove(plPath.c_str());
    }

    // ---- 评审 #7：非法响应不标记已加载，按失败退避；清单失败重试 ----
    {
      const std::string badPath = "hls-sub-selfcheck-bad.vtt";
      const std::string badPl = "hls-sub-selfcheck-bad.m3u8";
      writeText(badPath, "{\"error\":\"not ready\"}"); // 不是 WebVTT
      writeText(badPl,
                "#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:6.000000,\n"
                "hls-sub-selfcheck-bad.vtt\n#EXT-X-ENDLIST\n");
      CDVDOverlayContainer c3;
      CProcessInfo* pi3 = CProcessInfo::CreateInstance();
      CVideoPlayerSubtitle sub3(&c3, *pi3);
      int badFetches = 0;
      Check(sub3.OpenHlsSubtitle(badPl, [&badFetches](const std::string& url) {
              ++badFetches;
              return std::make_shared<KodiInput::CFileInputStream>(url);
            }),
            "HLS 旁路（非 WebVTT）：OpenHlsSubtitle 受理");
      // 等清单（1 次）+ 分片重试（至少 2 次，说明非法响应没有标记为已加载）。
      const auto t0 = std::chrono::steady_clock::now();
      while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2600))
      {
        sub3.Process(0.0, 0.0);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      Check(c3.GetSize() == 0, "HLS 旁路（非 WebVTT）：不产生 overlay");
      Check(badFetches >= 3,
            "HLS 旁路（非 WebVTT）：非法响应按失败重试（清单 1 次 + 分片至少 2 次）",
            "实际 " + std::to_string(badFetches));
      sub3.CloseStream(true);
      delete pi3;
      std::remove(badPath.c_str());
      std::remove(badPl.c_str());
    }
    {
      // 清单首次失败（文件不存在）后重试成功：先给空目录清单路径，2s 后再写入。
      const std::string segPath = "hls-sub-selfcheck-retry.vtt";
      const std::string plPath = "hls-sub-selfcheck-retry.m3u8";
      writeText(segPath,
                "WEBVTT\n\n00:00:01.000 --> 00:00:02.000\n重试成功\n\n");
      std::remove(plPath.c_str()); // 确保首次拉取失败
      CDVDOverlayContainer c4;
      CProcessInfo* pi4 = CProcessInfo::CreateInstance();
      CVideoPlayerSubtitle sub4(&c4, *pi4);
      int plFetches = 0;
      Check(sub4.OpenHlsSubtitle(plPath, [&plFetches](const std::string& url) {
              ++plFetches;
              return std::make_shared<KodiInput::CFileInputStream>(url);
            }),
            "HLS 旁路（清单重试）：OpenHlsSubtitle 受理");
      // 等第一次失败 + 第一次退避（2s）…在退避期间写入真实清单。
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      writeText(plPath,
                "#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:6.000000,\n"
                "hls-sub-selfcheck-retry.vtt\n#EXT-X-ENDLIST\n");
      for (int i = 0; i < 250 && c4.GetSize() == 0; ++i)
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        sub4.Process(0.0, 0.0);
      }
      Check(c4.GetSize() > 0 && plFetches >= 2,
            "HLS 旁路（清单重试）：首次失败后重试成功拿到清单",
            "fetches=" + std::to_string(plFetches));
      Check(sub4.GetHlsPlaylistState() ==
                static_cast<int>(KodiSubtitles::HlsPlaylistState::Ready),
            "HLS 旁路（清单重试）：重试成功后源状态才变 Ready");
      sub4.CloseStream(true);
      delete pi4;
      std::remove(segPath.c_str());
      std::remove(plPath.c_str());
    }

    subtitle.CloseStream(true);
    delete processInfo;
    std::remove(seg0Path.c_str());
    std::remove(seg1Path.c_str());
    std::remove(playlistPath.c_str());
  }

  // ---- CharArrayParser::ReadNextLine 行尾（22.0：畸形 \r\r\n 算一次换行）----
  {
    CCharArrayParser parser;
    const std::string data = "line1\r\nline2\r\r\nline3\nline4\rlast";
    parser.Reset(data.c_str(), static_cast<int>(data.size()));
    std::vector<std::string> lines;
    std::string line;
    while (parser.ReadNextLine(line))
      lines.push_back(line);
    Check(lines.size() == 5, "CharArrayParser：\\r\\r\\n 算一次换行（共 5 行）",
          "实际 " + std::to_string(lines.size()));
    if (lines.size() == 5)
    {
      Check(lines[0] == "line1" && lines[1] == "line2" && lines[2] == "line3" &&
                lines[3] == "line4" && lines[4] == "last",
            "CharArrayParser：各行内容正确（无残留 \\r）");
    }
  }

  // ---- WebVTT 处理器单测（不依赖 libass 像素，只验解析结果）----
  {
    CWebVTTHandler handler;
    Check(handler.Initialize(), "WebVTT Initialize：正则全部编译成功");
    Check(handler.CheckSignature("WEBVTT\n"), "WebVTT 签名校验通过");
    Check(!handler.CheckSignature("NOTVTT\n"), "WebVTT 非法签名被拒绝");

    std::vector<subtitleData> subs;
    handler.Reset();
    const char* lines[] = {
        "WEBVTT", "",
        "00:00:01.000 --> 00:00:02.500 align:start position:10%",
        "Hello <b>world</b>", "",
        "02:03:04.500 --> 02:03:06.000",
        "second", ""};
    for (char const* l : lines)
      handler.DecodeLine(l, &subs);

    Check(subs.size() == 2, "WebVTT 解析出 2 条 cue");
    if (subs.size() == 2)
    {
      // DVD_TIME_BASE = 1e6 微秒
      Check(std::fabs(subs[0].startTime - 1.0 * DVD_TIME_BASE) < 1.0, "WebVTT 第一条 start=1.000s");
      Check(std::fabs(subs[0].stopTime - 2.5 * DVD_TIME_BASE) < 1.0, "WebVTT 第一条 stop=2.500s");
      Check(subs[0].text.find("{\\b1}") != std::string::npos, "WebVTT <b> 转成 {\\b1}");
      Check(subs[0].text.find("Hello") != std::string::npos, "WebVTT 文本保留");
      // 02:03:04.500 = 7384.5s
      Check(std::fabs(subs[1].startTime - 7384.5 * DVD_TIME_BASE) < 1.0,
            "WebVTT 带小时的 start=7384.5s");
      Check(subs[1].textRaw == "second", "WebVTT textRaw 去标签");
    }
  }

  // ---- 评审 #5：WebVTT STYLE CSS 选择器（::cue(.red) / ::cue(b) / ::cue(#id)）----
  {
    auto decode = [](const char* doc, std::vector<subtitleData>& subs) {
      CWebVTTHandler h;
      h.Initialize();
      h.Reset();
      std::string text(doc);
      size_t start = 0;
      while (start <= text.size())
      {
        size_t pos = start;
        while (pos < text.size() && text[pos] != '\n' && text[pos] != '\r') ++pos;
        std::string line = text.substr(start, pos - start);
        if (pos >= text.size()) start = text.size() + 1;
        else
        {
          start = pos + 1;
          if (text[pos] == '\r' && start < text.size() && text[start] == '\n') ++start;
        }
        h.DecodeLine(line, &subs);
      }
      h.DecodeLine("", &subs);
    };
    std::vector<subtitleData> s1;
    decode("WEBVTT\n\nSTYLE\n::cue(.red) { color: yellow; }\n\n"
           "00:00:01.000 --> 00:00:02.000\n<c.red>class cue</c>\n\n", s1);
    Check(s1.size() == 1 && s1[0].text.find("\\c&H00ffff&") != std::string::npos,
          "WebVTT CSS ::cue(.red)：class 选择器生效（不落到空捕获组）",
          s1.empty() ? std::string("无 cue") : s1[0].text);

    std::vector<subtitleData> s2;
    decode("WEBVTT\n\nSTYLE\n::cue(b) { color: lime; }\n\n"
           "00:00:01.000 --> 00:00:02.000\n<b>type cue</b>\n\n", s2);
    Check(s2.size() == 1 && s2[0].text.find("\\c&H00ff00&") != std::string::npos,
          "WebVTT CSS ::cue(b)：TYPE 选择器生效（空 class 列表不误判为 CLASS）",
          s2.empty() ? std::string("无 cue") : s2[0].text);

    std::vector<subtitleData> s3;
    decode("WEBVTT\n\nSTYLE\n::cue(#chapter1) { color: cyan; }\n\n"
           "chapter1\n00:00:01.000 --> 00:00:02.000\nid cue\n\n", s3);
    Check(s3.size() == 1 && s3[0].text.find("\\c&Hffff00&") != std::string::npos,
          "WebVTT CSS ::cue(#id)：ID 选择器生效",
          s3.empty() ? std::string("无 cue") : s3[0].text);

    // 畸形设置值/时间行不应抛异常（std::stoi/stod 异常不能逃出播放线程）
    std::vector<subtitleData> s4;
    decode("WEBVTT\n\n00:00:01.000 --> 00:00:02.000 line:1e999 position:abc\nbad\n\n", s4);
    Check(s4.size() == 1, "WebVTT 畸形 cue 设置：不崩且仍解析出 cue", std::to_string(s4.size()));
  }

  // ---- WebVTT X-TIMESTAMP-MAP 33 位时钟回绕（评审 #6）----
  {
    CWebVTTHandler h;
    h.Initialize();
    h.Reset();
    // 参照点在第 2^33 周期结束前 3 s；MPEGTS 在回绕后 1 s → 展开后应比参照点晚 4 s。
    const int64_t kPeriodTicks = 1LL << 33;
    const double refUs = static_cast<double>(kPeriodTicks - 90000LL * 3) * 1000000.0 / 90000.0;
    h.SetTimestampMapAlignment(0.0, refUs);
    std::vector<subtitleData> subs;
    h.DecodeLine("WEBVTT", &subs);
    h.DecodeLine("X-TIMESTAMP-MAP=LOCAL:00:00:00.000,MPEGTS:90000", &subs);
    h.DecodeLine("", &subs);
    h.DecodeLine("00:00:01.000 --> 00:00:02.000", &subs);
    h.DecodeLine("wrap", &subs);
    h.DecodeLine("", &subs);
    const double expected = refUs + 4.0 * DVD_TIME_BASE + 1.0 * DVD_TIME_BASE;
    Check(subs.size() == 1 && std::fabs(subs[0].startTime - expected) < 100.0,
          "WebVTT X-TIMESTAMP-MAP：MPEGTS 33 位回绕按最近周期展开",
          subs.empty() ? std::string("无 cue")
                       : ("start=" + std::to_string(subs[0].startTime) +
                          " expected=" + std::to_string(expected)));
  }

  // ---- 图像类（PGS）解码器接线（S4：CDVDOverlayCodecFFmpeg）----  // ---- 图像类（PGS）解码器接线（S4：CDVDOverlayCodecFFmpeg）----
  // 无编码器可生成 PGS 样本，这里验证「选了 ffmpeg 解码器 + 脏包不崩」；
  // 真实 PGS 片源的上屏验收在 PC/Xbox 实机做（没有可脚本化的 PGS 生成工具）。
  {
    CDVDOverlayContainer container;
    CProcessInfo* processInfo = CProcessInfo::CreateInstance();
    CVideoPlayerSubtitle subtitle(&container, *processInfo);

    CDVDStreamInfo hint;
    hint.codec = AV_CODEC_ID_HDMV_PGS_SUBTITLE;
    hint.type = STREAM_SUBTITLE;
    hint.uniqueId = 5;
    hint.demuxerId = 0;
    hint.source = STREAM_SOURCE_DEMUX;
    Check(subtitle.OpenStream(hint), "OpenStream(PGS)：由 ffmpeg subtitle 解码器接管");

    // 脏包：不应崩（返回 OC_ERROR 或 OC_BUFFER 均可）。
    DemuxPacket* pkt = MakeTextPacket("not-a-pgs-packet", 0, DVD_NOPTS_VALUE);
    subtitle.SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pkt, false));
    Check(true, "PGS 脏包不崩");

    subtitle.CloseStream(true);
    delete processInfo;
  }

  // ---- 字幕意图栅栏：会话归属、最新优先、重复 Begin 不倒退 ----
  {
    CSubtitleIntentGate gate;
    gate.Begin(7);
    gate.Supersede(7, 10);
    Check(gate.IsCurrent(7, 10), "栅栏：当前会话的最新 opId 可执行");
    Check(!gate.IsCurrent(7, 9), "栅栏：同一会话的旧 opId 被拒绝");
    gate.Supersede(7, 8);
    Check(gate.IsCurrent(7, 10), "栅栏：迟到的较小 opId 不能倒退栅栏");
    gate.Begin(7);
    Check(gate.IsCurrent(7, 10), "栅栏：重复登记同一会话不重置最新意图");
    gate.Begin(8);
    Check(!gate.IsCurrent(7, 10) && !gate.IsCurrent(8, 10) && gate.Session() == 8,
          "栅栏：新会话立即作废旧会话，且从无意图开始");
    gate.Supersede(7, 11);
    Check(!gate.IsCurrent(7, 11), "栅栏：旧会话不能被推进，也不能执行");
    gate.Supersede(8, 12);
    Check(gate.IsCurrent(8, 12), "栅栏：新会话自己的意图正常受理");
    gate.End(8);
    Check(!gate.IsCurrent(8, 12) && gate.Session() == 0,
          "栅栏：结束会话后迟到结果不能通过");
    gate.Begin(9);
    Check(gate.Session() == 9 && !gate.IsCurrent(8, 12),
          "栅栏：下一个会话重新建立归属");
  }

  std::printf("=== %s（%d 个失败）===\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
  return g_failures == 0 ? 0 : 1;
}

#endif // FNT_SUBTITLE_SELFCHECK_MAIN
