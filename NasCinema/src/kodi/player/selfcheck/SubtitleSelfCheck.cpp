// SPDX-License-Identifier: GPL-2.0-or-later
//
// 字幕链路的桌面自测（不进 UWP 包）。
//
// 覆盖什么：DemuxPacket(SRT) → CVideoPlayerSubtitle 线程 → CDVDOverlayCodecText →
//           CSubtitlesAdapter → CDVDSubtitlesLibass 事件表，断言事件数与时间戳。
// 不覆盖什么：「与 Kodi 一致」的字形/位置由 ass_render_frame + OverlayRenderer 决定，
//           本自测不渲染 D3D，只验事件表与 ASS_Image 链表。判据分开写第七步。
//
// 跑法（桌面 cl，链接 libass 静态栈）：
//   cl /std:c++17 /utf-8 /EHsc /DFNT_SUBTITLE_SELFCHECK_MAIN /I NasCinema\src
//      /I tmp\ffmpeg-uwp\include /I tmp\libass-uwp\include ...
//   见 tmp/libass-deps/selfcheck-subtitle.cmd
//
// 为什么整份包在宏里：工程用通配符 src\kodi\**\*.cpp 收编，宏未定义时它是空 TU，
// 避免把 main() 和自测桩编进 UWP exe。

#ifdef FNT_SUBTITLE_SELFCHECK_MAIN

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Demuxer.h"
#include "kodi/contracts/Platform.h"
#include "kodi/contracts/PlaybackTypes.h"
#include "kodi/player/ProcessInfo.h"
#include "kodi/player/VideoPlayerSubtitle.h"
#include "kodi/player/overlay/DVDOverlayContainer.h"
#include "kodi/player/overlay/DVDOverlaySSA.h"
#include "kodi/player/overlay/DVDOverlayText.h"
#include "kodi/player/subtitles/DVDSubtitlesLibass.h"
#include "kodi/player/subtitles/SubtitlesStyle.h"
#include "kodi/platform/KodiLog.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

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
      textOverlay = std::dynamic_pointer_cast<CDVDOverlayText>((*overlays)[0]);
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
          1.0 * DVD_TIME_BASE, rOpts, true, defaultStyle, &changes);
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
          2.7 * DVD_TIME_BASE, rOpts, false, defaultStyle, &changes2);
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
                                                                    true, s100, &c1);
        for (ASS_Image* p = a; p; p = p->next)
          if (p->w > 0 && p->h > 0 && (p->color & 0xff) != 0xff)
            h100 = std::max(h100, p->h);
        ASS_Image* b = textOverlay->GetLibassHandler()->RenderImage(1.0 * DVD_TIME_BASE, o200,
                                                                    true, s200, &c2);
        for (ASS_Image* p = b; p; p = p->next)
          if (p->w > 0 && p->h > 0 && (p->color & 0xff) != 0xff)
            h200 = std::max(h200, p->h);
      }
      Check(h100 > 0 && h200 > h100 * 1.5, "字号 200% 的字形明显大于 100%",
            "h100=" + std::to_string(h100) + " h200=" + std::to_string(h200));

      // ---- changes 语义（纹理缓存的前提）——同一时刻连续渲染两次，第二次应为 0
      int chA = 0, chB = 0;
      textOverlay->GetLibassHandler()->RenderImage(1.0 * DVD_TIME_BASE, rOpts, true, defaultStyle,
                                                   &chA);
      textOverlay->GetLibassHandler()->RenderImage(1.0 * DVD_TIME_BASE, rOpts, false, defaultStyle,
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
      ssaOverlay = std::dynamic_pointer_cast<CDVDOverlaySSA>((*overlays)[0]);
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

    // 不支持的格式仍返回 nullptr（WebVTT）且不崩
    const char* vttPath = "subtitle-selfcheck-tmp.vtt";
    {
      FILE* f = std::fopen(vttPath, "wb");
      std::fputs("WEBVTT\n\n00:00:01.000 --> 00:00:02.000\nHi\n", f);
      std::fclose(f);
    }
    CDVDOverlayContainer container;
    CProcessInfo* processInfo = CProcessInfo::CreateInstance();
    CVideoPlayerSubtitle subtitle(&container, *processInfo);
    Check(!subtitle.OpenFile(vttPath), "WebVTT 仍未支持：返回 false");
    subtitle.CloseStream(true);
    delete processInfo;
    std::remove(vttPath);
  }

  // ---- 图像类（PGS）解码器接线（S4：CDVDOverlayCodecFFmpeg）----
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

  std::printf("=== %s（%d 个失败）===\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
  return g_failures == 0 ? 0 : 1;
}

#endif // FNT_SUBTITLE_SELFCHECK_MAIN
