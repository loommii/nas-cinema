// SPDX-License-Identifier: AGPL-3.0-or-later
// demux 层自测驱动（t4 交付物）。桌面控制台程序，不进 UWP 工程：
// 它只负责把同一批源码（input/ + demux/ + platform/）链接起来跑真实数据。
//
// 不用单元测试框架：本工程没有测试基础设施，而这里要验证的是
// 「解出的包数/时长与 ffprobe 一致」「HTTP seek 后连续读不报错」这类端到端行为。
//
// 用法：
//   demux-selftest local <file>           解出全部包，统计音/视频包数与时长
//   demux-selftest http  <url> [seekMs]   解出全部包；给了 seekMs 就先 seek 再读 10 秒
//   demux-selftest authx                   Authx/MD5/URL 的向量自测

#include "kodi/contracts/DemuxPacket.h"
#include "kodi/contracts/Demuxer.h"
#include "kodi/demux/DVDDemuxFFmpeg.h"
#include "kodi/demux/HlsPlaylistStrip.h"
#include "kodi/input/Authx.h"
#include "kodi/input/FileInputStream.h"
#include "kodi/input/HttpInputStream.h"
#include "kodi/input/Md5.h"
#include "kodi/input/Url.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/ServiceBroker.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>

extern "C" {
#include <libavformat/avio.h>
}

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

std::string Join(const std::string& a, const std::string& b)
{
  return a + b;
}

// ---------------------------------------------------------------- Authx 向量

// ---------------------------------------------------------------- 重试策略向量
//
// 【为什么用纯逻辑验证】PC 上不允许跑播放器（用户在用这台电脑），而重试策略
// 又必须在提交前验证。所以把「瞬时/永久判定」与「退避阶梯」做成可断言的静态函数，
// 在这里逐条核对；真正的端到端（合成 500 → 重试 → 继续播放）放到主机上做。
int RunRetryPolicySelfTest()
{
  using KodiInput::CHttpInputStream;

  // 永久错误：这些重试没有意义，必须立即失败（否则会把「文件不存在」拖 30 秒）
  Check(!CHttpInputStream::IsTransientHttpStatus(400), "400 is permanent");
  Check(!CHttpInputStream::IsTransientHttpStatus(401), "401 is permanent (bad signature)");
  Check(!CHttpInputStream::IsTransientHttpStatus(403), "403 is permanent");
  Check(!CHttpInputStream::IsTransientHttpStatus(404), "404 is permanent");
  Check(!CHttpInputStream::IsTransientHttpStatus(410), "410 is permanent");
  Check(!CHttpInputStream::IsTransientHttpStatus(416), "416 is permanent (handled as EOF)");

  // 致命 4xx（官方 IjkVideoView 口径：4xx 但 408/416 豁免；429 按瞬时错误重试，不能同时记致命；
  // VTT 字幕请求豁免）：410 → 链接失效。
  Check(CHttpInputStream::IsFatalHttpStatus(400), "400 is fatal 4xx");
  Check(CHttpInputStream::IsFatalHttpStatus(401), "401 is fatal 4xx");
  Check(CHttpInputStream::IsFatalHttpStatus(403), "403 is fatal 4xx");
  Check(CHttpInputStream::IsFatalHttpStatus(404), "404 is fatal 4xx");
  Check(CHttpInputStream::IsFatalHttpStatus(410), "410 is fatal 4xx (link invalid)");
  Check(!CHttpInputStream::IsFatalHttpStatus(408), "408 is not fatal (timeout)");
  Check(!CHttpInputStream::IsFatalHttpStatus(416), "416 is not fatal (range not satisfiable)");
  Check(!CHttpInputStream::IsFatalHttpStatus(429), "429 is not fatal (retried as transient)");
  Check(!CHttpInputStream::IsFatalHttpStatus(200), "200 is not fatal");
  Check(!CHttpInputStream::IsFatalHttpStatus(500), "500 is not fatal 4xx (transient)");
  // 429 先到、后来 410：429 不占致命槽位，否则退避恢复后 Aborted() 会永久打断播放。
  {
    KodiInput::HttpOptions options;
    CHttpInputStream stream("http://192.168.1.10:45346/v/media/abc/00001.ts", options);
    stream.RecordFatalStatus(429);
    const int after429 = stream.GetFatalHttpStatus();
    stream.RecordFatalStatus(410);
    Check(after429 == 0 && stream.GetFatalHttpStatus() == 410,
          "429 does not occupy fatal slot; later 410 still recorded");
  }
  Check(CHttpInputStream::IsSubtitleVttUrl("http://192.168.1.10:45346/v/media/abc/00001.vtt"),
        "subtitle .vtt url is exempt");
  Check(!CHttpInputStream::IsSubtitleVttUrl("http://192.168.1.10:45346/v/media/abc/00001.ts"),
        "media .ts url is not exempt");

  // 瞬时错误：t24 的实测就是 500
  Check(CHttpInputStream::IsTransientHttpStatus(500), "500 is transient (the t24 case)");
  Check(CHttpInputStream::IsTransientHttpStatus(502), "502 is transient");
  Check(CHttpInputStream::IsTransientHttpStatus(503), "503 is transient");
  Check(CHttpInputStream::IsTransientHttpStatus(504), "504 is transient");
  Check(CHttpInputStream::IsTransientHttpStatus(599), "599 is transient");
  Check(CHttpInputStream::IsTransientHttpStatus(429), "429 is transient (rate limit)");
  Check(CHttpInputStream::IsTransientHttpStatus(408), "408 is transient (server timeout)");
  Check(!CHttpInputStream::IsTransientHttpStatus(200), "200 is not an error");

  // 连接层：超时/重置/无法连接算瞬时；其它 HRESULT 不算
  Check(CHttpInputStream::IsTransientHResult(static_cast<int32_t>(0x80072EE2)),
        "HRESULT timeout is transient");
  Check(CHttpInputStream::IsTransientHResult(static_cast<int32_t>(0x80072EFE)),
        "HRESULT connection aborted is transient");
  Check(CHttpInputStream::IsTransientHResult(static_cast<int32_t>(0x80072EFF)),
        "HRESULT connection reset is transient");
  Check(!CHttpInputStream::IsTransientHResult(static_cast<int32_t>(0x80070005)),
        "HRESULT access denied is permanent");

  // 退避阶梯：0.5/1/2/4/8，之后封顶 8 s
  Check(CHttpInputStream::RetryBackoffMs(0) == 500, "backoff #0 = 500 ms");
  Check(CHttpInputStream::RetryBackoffMs(1) == 1000, "backoff #1 = 1000 ms");
  Check(CHttpInputStream::RetryBackoffMs(2) == 2000, "backoff #2 = 2000 ms");
  Check(CHttpInputStream::RetryBackoffMs(3) == 4000, "backoff #3 = 4000 ms");
  Check(CHttpInputStream::RetryBackoffMs(4) == 8000, "backoff #4 = 8000 ms");
  Check(CHttpInputStream::RetryBackoffMs(5) == 8000, "backoff #5 capped at 8000 ms");
  Check(CHttpInputStream::RetryBackoffMs(99) == 8000, "backoff far out capped at 8000 ms");
  Check(CHttpInputStream::RetryBackoffMs(-1) == 500, "negative attempt clamped to first step");

  // 默认预算 30 s 必须够跑完前 5 步阶梯（0.5+1+2+4+8 = 15.5 s），
  // 但不应长到让「真挂了」变成假死（< 60 s）。
  {
    KodiInput::HttpOptions options;
    Check(options.retryBudgetMs >= 30000, "default retry budget >= 30 s",
          "budget=" + std::to_string(options.retryBudgetMs) + " ms");
    Check(options.retryBudgetMs < 60000, "default retry budget < 60 s (no fake alive)",
          "budget=" + std::to_string(options.retryBudgetMs) + " ms");
    Check(options.retryEnabled, "retry enabled by default");
    Check(options.faultInjection.offset < 0, "fault injection disabled by default (production)");
  }

  // ---------------------------------------------------------------- 故障注入命中判定
  //
  // 【这条自测的来由】真机长跑 16 分钟 0 次命中，根因是旧判据要求
  // 「Range 起点 == offset」精确相等；而 ReadAsync(Partial) 会少给字节、
  // ffmpeg 打开阶段还会 seek 到非对齐位置，起点几乎不可能恰好落在注入偏移上。
  // 改成「区间覆盖」后，这里用故意不对齐的参数验证它真能命中。
  {
    using KodiInput::CHttpInputStream;

    const int64_t chunk = 1024;
    const int64_t offset = 1500; // 故意不对齐（不是 1024 的整数倍）

    // 模拟顺序读：第 1 次 from=0、第 2 次 from=1024、第 3 次 from=2048 ...
    Check(!CHttpInputStream::FaultInjectionHits(0, chunk, offset),
          "fault: request [0,1024) does not cover 1500");
    Check(CHttpInputStream::FaultInjectionHits(1024, chunk, offset),
          "fault: request [1024,2048) covers 1500 (the unaligned case)");
    Check(!CHttpInputStream::FaultInjectionHits(2048, chunk, offset),
          "fault: request [2048,3072) does not cover 1500");

    // 边界：offset 恰在区间起点/终点
    Check(CHttpInputStream::FaultInjectionHits(1500, chunk, 1500), "fault: offset at range start");
    Check(CHttpInputStream::FaultInjectionHits(1500 - chunk + 1, chunk, 1500),
          "fault: offset at range last byte (inclusive end)");
    Check(!CHttpInputStream::FaultInjectionHits(1501, chunk, 1500),
          "fault: offset just before range start");

    // 未启用 / 退化输入
    Check(!CHttpInputStream::FaultInjectionHits(0, chunk, -1), "fault: offset<0 never hits");
    Check(!CHttpInputStream::FaultInjectionHits(0, 0, 0), "fault: zero-length range never hits");
    Check(!CHttpInputStream::FaultInjectionHits(0, -5, 0), "fault: negative length never hits");

    // 计数语义：对同一 offset 累计 N 次后放行（模拟 Fill 的循环）
    int injected = 0;
    const int wantCount = 3;
    for (int round = 0; round < 6; ++round)
    {
      const int64_t from = round * chunk; // 0, 1024, 2048, ...
      if (CHttpInputStream::FaultInjectionHits(from, chunk, offset) && injected < wantCount)
        ++injected;
    }
    // 只有 from=1024 那一轮覆盖 1500；重试同一个 Range 才会重复命中
    Check(injected == 1, "fault: single covering request hits once per pass",
          "injected=" + std::to_string(injected));

    // 重试同一 Range 三次 -> 命中三次后放行
    int retries = 0;
    for (int i = 0; i < 5; ++i)
    {
      if (CHttpInputStream::FaultInjectionHits(1024, chunk, offset) && retries < wantCount)
        ++retries;
    }
    Check(retries == wantCount, "fault: same range hits exactly syntheticFailureCount times",
          "retries=" + std::to_string(retries));
  }

  return g_failures;
}

// HLS 主清单剥离（issue #48）：服务端的转码主清单样例 + 边界。
// 判定必须只认 TYPE=SUBTITLES；AUDIO/CLOSED-CAPTIONS rendition 与引号里的逗号不能动。
int RunHlsPlaylistStripSelfTest()
{
  // 服务端真实形态（Xbox 日志/preset.m3u8 抓到的）：
  const std::string serverMaster =
      "#EXTM3U\n"
      "#EXT-X-VERSION:3\n"
      "#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID=\"subs\",NAME=\"SUBS\",DEFAULT=YES,FORCED=YES,"
      "AUTOSELECT=YES,URI=\"subtitle.m3u8\"\n"
      "#EXT-X-STREAM-INF:BANDWIDTH=100000,SUBTITLES=\"subs\"\n"
      "main.m3u8\n";
  Check(IsHlsMasterPlaylist(serverMaster), "strip: server master recognised as HLS master");
  const std::string stripped = StripSubtitleRenditions(serverMaster);
  Check(stripped.find("#EXT-X-MEDIA:TYPE=SUBTITLES") == std::string::npos,
        "strip: SUBTITLES rendition line removed");
  Check(stripped.find("SUBTITLES=\"subs\"") == std::string::npos,
        "strip: SUBTITLES attribute removed from STREAM-INF");
  Check(stripped.find("#EXT-X-STREAM-INF:BANDWIDTH=100000\n") != std::string::npos,
        "strip: STREAM-INF keeps other attributes");
  Check(stripped.find("main.m3u8\n") != std::string::npos, "strip: variant URI line preserved");
  Check(stripped.find("#EXT-X-VERSION:3\n") != std::string::npos, "strip: other lines preserved");
  Check(StripSubtitleRenditions(stripped) == stripped, "strip: idempotent");

  // PARSE：被剥掉的 rendition 能还原出来，URI 相对主清单绝对化
  std::vector<HlsSubtitleRendition> renditions;
  const bool parsed =
      ParseSubtitleRenditions(serverMaster, "http://192.168.1.10:45346/v/media/abc/preset.m3u8",
                              renditions);
  Check(parsed && renditions.size() == 1, "parse: one subtitle rendition");
  if (!renditions.empty())
  {
    Check(renditions[0].name == "SUBS", "parse: NAME");
    Check(renditions[0].isDefault && renditions[0].isForced && renditions[0].autoSelect,
          "parse: DEFAULT/FORCED/AUTOSELECT");
    Check(renditions[0].uri == "http://192.168.1.10:45346/v/media/abc/subtitle.m3u8",
          "parse: URI resolved against master", renditions[0].uri);
  }

  // AUDIO rendition 与 STREAM-INF 的属性顺序/引号内逗号：只删 SUBTITLES，其余原样
  const std::string mixed =
      "#EXTM3U\n"
      "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"eng\",LANGUAGE=\"en\",DEFAULT=YES,"
      "URI=\"audio.m3u8\"\n"
      "#EXT-X-MEDIA:TYPE=CLOSED-CAPTIONS,GROUP-ID=\"cc\",NAME=\"cc1\",INSTREAM-ID=\"CC1\"\n"
      "#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID=\"subs\",NAME=\"zh\",LANGUAGE=\"zh\",URI=\"zh.m3u8\"\n"
      "#EXT-X-STREAM-INF:BANDWIDTH=1000,CODECS=\"avc1.4d401f,mp4a.40.2\",AUDIO=\"aud\","
      "SUBTITLES=\"subs\",RESOLUTION=1280x720\n"
      "main.m3u8\n";
  const std::string mixedStripped = StripSubtitleRenditions(mixed);
  Check(mixedStripped.find("TYPE=AUDIO") != std::string::npos, "strip: AUDIO rendition kept");
  Check(mixedStripped.find("TYPE=CLOSED-CAPTIONS") != std::string::npos,
        "strip: CLOSED-CAPTIONS rendition kept");
  Check(mixedStripped.find("TYPE=SUBTITLES") == std::string::npos,
        "strip: SUBTITLES rendition dropped in mixed playlist");
  Check(mixedStripped.find("CODECS=\"avc1.4d401f,mp4a.40.2\"") != std::string::npos,
        "strip: quoted comma inside CODECS preserved");
  Check(mixedStripped.find("AUDIO=\"aud\",RESOLUTION=1280x720\n") != std::string::npos,
        "strip: remaining STREAM-INF attributes joined without dangling comma", mixedStripped);

  // 没有 SUBTITLES 的清单原样返回；媒体清单不被当成主清单
  Check(StripSubtitleRenditions(mixedStripped) == mixedStripped,
        "strip: playlist without SUBTITLES unchanged");
  const std::string mediaList = "#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXTINF:2.0,\n00000.vtt\n";
  Check(!IsHlsMasterPlaylist(mediaList), "strip: media playlist is not a master playlist");
  Check(IsHlsMasterPlaylist(serverMaster), "strip: master playlist recognised");
  Check(!IsHlsMasterPlaylist("#EXTM3U\nUNRELATED\n"), "strip: plain m3u8 is not a master playlist");
  Check(!IsHlsMasterPlaylist("not a playlist"), "strip: non-playlist text rejected");
  Check(!IsHlsMasterPlaylist("#EXTM3U\n#EXTINF:2.0,\n00000.ts\n"),
        "strip: single-variant media playlist rejected");

  // 纯音频主清单只有 AUDIO：不含 SUBTITLES，不应改写
  const std::string audioOnly =
      "#EXTM3U\n"
      "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"eng\",DEFAULT=YES,URI=\"a.m3u8\"\n"
      "#EXT-X-STREAM-INF:BANDWIDTH=1000,AUDIO=\"aud\"\nmain.m3u8\n";
  Check(StripSubtitleRenditions(audioOnly) == audioOnly, "strip: audio-only master unchanged");

  // URI 解析：绝对 URL / 根路径 / 相对路径
  Check(ResolveHlsUri("http://h:1/v/m/x/preset.m3u8", "sub.m3u8") == "http://h:1/v/m/x/sub.m3u8",
        "uri: relative");
  Check(ResolveHlsUri("http://h:1/v/m/x/preset.m3u8", "/abs/sub.m3u8") ==
            "http://h:1/abs/sub.m3u8",
        "uri: root-relative");
  Check(ResolveHlsUri("http://h:1/v/m/x/preset.m3u8", "http://other/sub.m3u8") ==
            "http://other/sub.m3u8",
        "uri: absolute untouched");
  Check(ResolveHlsUri("D:\\media\\x\\preset.m3u8", "sub.m3u8") == "D:\\media\\x\\sub.m3u8",
        "uri: local backslash");
  // 评审报告次要项：无路径 base / 网络路径引用 / 只有 query 的相对引用
  Check(ResolveHlsUri("http://h:1", "sub.m3u8") == "http://h:1/sub.m3u8",
        "uri: base without path");
  Check(ResolveHlsUri("http://h:1/v/m/x/preset.m3u8?sign=abc", "?sign=def") ==
            "http://h:1/v/m/x/preset.m3u8?sign=def",
        "uri: query-only reference");
  Check(ResolveHlsUri("https://h:1/v/m/x/preset.m3u8", "//cdn.example:443/v/sub.m3u8") ==
            "https://cdn.example:443/v/sub.m3u8",
        "uri: network-path reference");
  Check(ResolveHlsUri("http://h:1/v/m/x/preset.m3u8", "sub.m3u8?x=1") ==
            "http://h:1/v/m/x/sub.m3u8?x=1",
        "uri: relative with query");

  // 主清单预读：错误/EOF/超限/Seek 失败分开处理（issue #55 第 4 条）。
  {
    class CFakePlaylistInput : public IInputStream
    {
    public:
      CFakePlaylistInput(std::string name, std::string data, int failAfterBytes = -1,
                         size_t chunk = 4096, bool failSeek = false)
        : m_name(std::move(name)), m_data(std::move(data)), m_failAfterBytes(failAfterBytes),
          m_chunk(chunk), m_failSeek(failSeek)
      {
      }
      bool Open() override { return true; }
      void Close() override {}
      int Read(uint8_t* buf, int buf_size) override
      {
        if (m_failAfterBytes >= 0 && static_cast<int>(m_pos) >= m_failAfterBytes)
          return -1;
        if (m_pos >= m_data.size())
          return 0;
        size_t want = (std::min)(static_cast<size_t>(buf_size), m_chunk);
        want = (std::min)(want, m_data.size() - m_pos);
        if (m_failAfterBytes >= 0)
          want = (std::min)(want, static_cast<size_t>(m_failAfterBytes) - m_pos);
        if (want == 0)
          return -1;
        std::memcpy(buf, m_data.data() + m_pos, want);
        m_pos += want;
        return static_cast<int>(want);
      }
      int64_t Seek(int64_t offset, int whence) override
      {
        if (whence == DVDSTREAM_SEEK_POSSIBLE)
          return 1;
        if (whence == AVSEEK_SIZE)
          return static_cast<int64_t>(m_data.size());
        // 只让「复位到起点」失败：预读读完后 `ReadHlsPlaylistForStrip` 调的是
        // `Seek(0, SEEK_SET)`；`SEEK_CUR` 仍要能查当前位置（自测断言用它确认
        // 失败后位置停在预读推进到的位置，见下方「documented limitation」）。
        if (m_failSeek && whence == SEEK_SET)
          return -1;
        if (whence == SEEK_SET)
        {
          m_pos = static_cast<size_t>(std::max<int64_t>(0, offset));
          return static_cast<int64_t>(m_pos);
        }
        if (whence == SEEK_CUR)
        {
          m_pos = static_cast<size_t>(
              std::max<int64_t>(0, static_cast<int64_t>(m_pos) + offset));
          return static_cast<int64_t>(m_pos);
        }
        if (whence == SEEK_END)
        {
          m_pos = static_cast<size_t>(
              std::max<int64_t>(0, static_cast<int64_t>(m_data.size()) + offset));
          return static_cast<int64_t>(m_pos);
        }
        return -1;
      }
      int64_t GetLength() override { return static_cast<int64_t>(m_data.size()); }
      std::string& GetContent() override { return m_content; }
      std::string GetFileName() override { return m_name; }
      bool IsEOF() override { return m_pos >= m_data.size(); }
      void Abort() override {}
      int GetBlockSize() override { return 4096; }
      bool IsRealtime() override { return false; }

    private:
      std::string m_name;
      std::string m_content;
      std::string m_data;
      size_t m_pos{0};
      size_t m_chunk{4096};
      int m_failAfterBytes{-1};
      bool m_failSeek{false};
    };

    std::string out;
    CFakePlaylistInput ok("http://h:1/preset.m3u8", serverMaster);
    Check(ReadHlsPlaylistForStrip(ok, out) && out == serverMaster,
          "preread: complete master playlist read and rewound");
    Check(ok.Seek(0, SEEK_CUR) == 0, "preread: position reset to 0 after read");

    out.clear();
    CFakePlaylistInput readError("http://h:1/preset.m3u8", serverMaster, /*failAfterBytes*/ 24);
    Check(!ReadHlsPlaylistForStrip(readError, out) && out.empty(),
          "preread: read error (<0) is not treated as EOF (truncated playlist not used)");

    out.clear();
    std::string huge = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1,SUBTITLES=\"s\"\n";
    huge.append(2 * 1024 * 1024 + 17, 'x');
    CFakePlaylistInput tooLarge("http://h:1/preset.m3u8", huge, -1, 16 * 1024);
    Check(!ReadHlsPlaylistForStrip(tooLarge, out) && out.empty(),
          "preread: over 2 MB limit is rejected, not used as complete playlist");

    out.clear();
    CFakePlaylistInput seekFail("http://h:1/preset.m3u8", serverMaster, -1, 4096, true);
    Check(!ReadHlsPlaylistForStrip(seekFail, out) && out.empty(),
          "preread: Seek back failure rejects the playlist");
    // Seek 失败时流位置停在预读推进到的位置：调用方会退回原输入继续使用（已知限制）。
    Check(seekFail.Seek(0, SEEK_CUR) > 0,
          "preread: Seek back failure leaves position advanced (documented limitation)");

    out.clear();
    CFakePlaylistInput notPlaylist("http://h:1/preset.m3u8", "not an m3u8");
    Check(!ReadHlsPlaylistForStrip(notPlaylist, out), "preread: non-master text rejected");
  }

  return g_failures;
}

int RunAuthxSelfTest()
{
  // RFC 1321 的标准测试向量
  Check(KodiInput::Md5Hex("") == "d41d8cd98f00b204e9800998ecf8427e", "md5 empty");
  Check(KodiInput::Md5Hex("abc") == "900150983cd24fb0d6963f7d28e17f72", "md5 abc");
  Check(KodiInput::Md5Hex("message digest") == "f96b697d7cb7938d525a2f31aaf161d0",
        "md5 message digest");
  Check(KodiInput::Md5Hex(std::string(1000, 'a')) == "cabe45dcc9ae5b66ba86600cca6b8ba8",
        "md5 1000 x a");

  // 跨 64 字节块边界：55/56/63/64/65/119/120 是补位与双块最容易写错的位置。
  // 期望值来自 python hashlib.md5(b'x'*n).hexdigest()。
  Check(KodiInput::Md5Hex(std::string(55, 'x')) == "04364420e25c512fd958a70738aa8f72",
        "md5 55 bytes (padding fits one block)");
  Check(KodiInput::Md5Hex(std::string(56, 'x')) == "668a72d5ba17f08e62dabcafad6db14b",
        "md5 56 bytes (padding needs two blocks)");
  Check(KodiInput::Md5Hex(std::string(63, 'x')) == "7dc2ca208106a2f703567bdff99d8981",
        "md5 63 bytes");
  Check(KodiInput::Md5Hex(std::string(64, 'x')) == "c1bb4f81d892b2d57947682aeb252456",
        "md5 64 bytes (exact block)");
  Check(KodiInput::Md5Hex(std::string(65, 'x')) == "1bc932052302d074bdec39795fe00cf6",
        "md5 65 bytes (one tail byte)");
  Check(KodiInput::Md5Hex(std::string(119, 'x')) == "ab347a5f68c8a443cfcddc633f12c24f",
        "md5 119 bytes");
  Check(KodiInput::Md5Hex(std::string(120, 'x')) == "fb98667f98096de92620b64f46e1c5b5",
        "md5 120 bytes (two blocks + padding block)");

  // URL 解析：path 不含 query，query 按键名升序、值解码
  {
    const auto parsed = KodiInput::ParseUrl(
        "http://192.168.1.10:45346/v/api/v1/media/range/abc?quality_index=2&lan=zh-CN");
    Check(parsed.valid && parsed.host == "192.168.1.10" && parsed.port == 45346 &&
              parsed.path == "/v/api/v1/media/range/abc",
          "url parse host/port/path");
    Check(KodiInput::SortedQueryPayload(parsed.query) == "lan=zh-CN&quality_index=2",
          "query sorted by key");
  }

  // 中文值要 URL 解码后再参与签名（踩过的坑）
  Check(KodiInput::SortedQueryPayload("q=%E5%AD%A6%E7%94%9F") == "q=\xE5\xAD\xA6\xE7\x94\x9F",
        "query value percent-decoded");

  // 与 ui/services/Authx.cpp 的同一批固定向量（代码评审 P1-3：两份实现已分叉过）。
  // 任何一份改了排序/解码规则，这四条会有一边先红。
  Check(KodiInput::SortedQueryPayload("b=2&a=1") == "a=1&b=2", "sorted: 普通键值");
  Check(KodiInput::SortedQueryPayload("a%20b=1&a=2") == "a=2&a b=1", "sorted: 编码 key 先解码再排");
  Check(KodiInput::SortedQueryPayload("flag&a=1") == "a=1&flag", "sorted: 无值项不补等号");
  Check(KodiInput::SortedQueryPayload("") == "", "sorted: 空 query");
  Check(KodiInput::SortedQueryPayload("x=1&tag=b&tag=a") == "tag=b&tag=a&x=1",
        "sorted: 同名参数保持相对顺序");

  // 百分号解码的末尾边界：以 %XX 结尾也必须解出来（曾担心 `i + 2 < size` 少解一段，实测不会）
  Check(KodiInput::PercentDecode("a%20") == "a ", "percent decode: 尾部 %XX");
  Check(KodiInput::PercentDecode("a%2") == "a%2", "percent decode: 不完整的 %X 原样保留");

  // 签名串结构：apiKey_path_nonce_ts_md5(payload)_apiSecret
  {
    KodiInput::AuthxCredentials credentials;
    credentials.apiKey = "K";
    credentials.apiSecret = "S";
    const KodiInput::CAuthx authx(credentials);
    const std::string expected =
        KodiInput::Md5Hex("K_/v/api/v1/sys/config_n_123_" +
                          KodiInput::Md5Hex("") + "_S");
    Check(authx.BuildSign("/v/api/v1/sys/config", "n", "123", KodiInput::Md5Hex("")) == expected,
          "authx sign structure");
  }

  // 头格式：nonce=<6位>&timestamp=<毫秒>&sign=<32位小写 hex>
  {
    KodiInput::AuthxCredentials credentials;
    credentials.apiKey = "K";
    credentials.apiSecret = "S";
    const std::string header = KodiInput::CAuthx(credentials).Header("/v/api/v1/sys/config");

    const size_t noncePos = header.find("nonce=");
    const size_t tsPos = header.find("&timestamp=");
    const size_t signPos = header.find("&sign=");
    const bool ok = noncePos == 0 && tsPos != std::string::npos &&
                    signPos != std::string::npos && signPos > tsPos &&
                    header.size() - signPos - std::strlen("&sign=") == 32;
    Check(ok, "authx header shape");
    std::printf("       header: %s\n", header.c_str());
  }

  // 空口令时不出头（不能静默签出无效签名）
  Check(KodiInput::CAuthx().Header("/v/api/v1/x").empty(), "authx empty credentials -> no header");

  return g_failures;
}

// ---------------------------------------------------------------- 解封装

struct Stats
{
  int videoPackets{0};
  int audioPackets{0};
  int otherPackets{0};
  int64_t videoBytes{0};
  int64_t audioBytes{0};
  double firstPts{DVD_NOPTS_VALUE};
  double lastPts{0};
  double firstVideoPts{DVD_NOPTS_VALUE};
  double lastVideoPts{0};
  int streamChanges{0};
  int emptyPackets{0};
};

void AccountPacket(CDVDDemuxFFmpeg& demuxer, DemuxPacket* packet, Stats& stats)
{
  if (packet->iStreamId == DMX_SPECIALID_STREAMCHANGE)
  {
    ++stats.streamChanges;
    return;
  }
  if (packet->iSize == 0)
  {
    ++stats.emptyPackets;
    return;
  }

  CDemuxStream* stream = demuxer.GetStream(packet->iStreamId);
  if (!stream)
  {
    ++stats.otherPackets;
    return;
  }

  if (stream->type == STREAM_VIDEO)
  {
    ++stats.videoPackets;
    stats.videoBytes += packet->iSize;
    if (packet->pts != DVD_NOPTS_VALUE)
    {
      if (stats.firstVideoPts == DVD_NOPTS_VALUE)
        stats.firstVideoPts = packet->pts;
      stats.lastVideoPts = packet->pts;
    }
  }
  else if (stream->type == STREAM_AUDIO)
  {
    ++stats.audioPackets;
    stats.audioBytes += packet->iSize;
  }
  else
  {
    ++stats.otherPackets;
  }

  if (packet->pts != DVD_NOPTS_VALUE)
  {
    if (stats.firstPts == DVD_NOPTS_VALUE)
      stats.firstPts = packet->pts;
    if (packet->pts > stats.lastPts)
      stats.lastPts = packet->pts;
  }
}

void PrintStreams(CDVDDemuxFFmpeg& demuxer)
{
  for (CDemuxStream* stream : demuxer.GetStreams())
  {
    const char* typeName = "?";
    switch (stream->type)
    {
      case STREAM_VIDEO:
        typeName = "video";
        break;
      case STREAM_AUDIO:
        typeName = "audio";
        break;
      case STREAM_SUBTITLE:
        typeName = "subtitle";
        break;
      default:
        typeName = "other";
        break;
    }

    std::printf("  stream id=%d type=%s codec=%s lang=%s", stream->uniqueId, typeName,
                avcodec_get_name(stream->codec), stream->language.c_str());

    if (stream->type == STREAM_VIDEO)
    {
      const auto* video = static_cast<CDemuxStreamVideo*>(stream);
      std::printf(" %dx%d fps=%d/%d aspect=%.4f bitDepth=%d hdr=%d interlaced=%d", video->iWidth,
                  video->iHeight, video->iFpsRate, video->iFpsScale, video->fAspect,
                  video->bitDepth, static_cast<int>(video->hdr_type), video->interlaced ? 1 : 0);
      std::printf(" colorSpace=%d trc=%d primaries=%d range=%d", static_cast<int>(video->colorSpace),
                  static_cast<int>(video->colorTransferCharacteristic),
                  static_cast<int>(video->colorPrimaries), static_cast<int>(video->colorRange));
      std::printf(" mastering=%d light=%d", video->masteringMetaData ? 1 : 0,
                  video->contentLightMetaData ? 1 : 0);
    }
    else if (stream->type == STREAM_AUDIO)
    {
      const auto* audio = static_cast<CDemuxStreamAudio*>(stream);
      std::printf(" %dch %dHz blockAlign=%d bits=%d layout=%s", audio->iChannels,
                  audio->iSampleRate, audio->iBlockAlign, audio->iBitsPerSample,
                  audio->strAudioCodecName.c_str());
    }

    std::printf(" extradata=%d\n", stream->extraDataSize);
  }
}

int RunDemux(const std::string& url, bool isHttp, int seekMs)
{
  std::shared_ptr<IInputStream> input;
  if (isHttp)
  {
    KodiInput::HttpOptions options;
    // 自测源不带鉴权；真实链路由 App 注入 credentials/token
    input = std::make_shared<KodiInput::CHttpInputStream>(url, options);
  }
  else
  {
    input = std::make_shared<KodiInput::CFileInputStream>(url);
  }

  if (!input->Open())
  {
    std::printf("[FAIL] input open: %s\n", url.c_str());
    return 1;
  }
  std::printf("[INFO] input opened, length=%lld rangeSupported=%d\n",
              static_cast<long long>(input->GetLength()),
              isHttp ? static_cast<int>(
                           static_cast<KodiInput::CHttpInputStream*>(input.get())
                               ->IsRangeSupported())
                     : 1);

  CDVDDemuxFFmpeg demuxer;
  const auto openStart = std::chrono::steady_clock::now();
  if (!demuxer.Open(input, false))
  {
    std::printf("[FAIL] demuxer open\n");
    return 1;
  }
  const auto openMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - openStart)
                          .count();

  std::printf("[INFO] demuxer opened in %lld ms, duration=%d ms, streams=%d\n",
              static_cast<long long>(openMs), demuxer.GetStreamLength(), demuxer.GetNrOfStreams());
  PrintStreams(demuxer);

  if (isHttp)
  {
    std::printf("[INFO] http requests during open (= authx signings) = %d\n",
                static_cast<KodiInput::CHttpInputStream*>(input.get())->GetRequestCount());
  }

  // 可选：先 seek 再读（验证 seek 后的 Range 请求与时间戳）
  if (seekMs > 0)
  {
    double startpts = 0;
    const auto seekStart = std::chrono::steady_clock::now();
    const bool ok = demuxer.SeekTime(seekMs, true, &startpts);
    const auto seekMsTaken = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - seekStart)
                                 .count();
    std::printf("[INFO] SeekTime(%d) = %d, startpts=%.0f us, took %lld ms\n", seekMs, ok ? 1 : 0,
                startpts, static_cast<long long>(seekMsTaken));
    Check(ok, "seek succeeded");
    if (isHttp)
    {
      std::printf("[INFO] http requests after seek = %d\n",
                  static_cast<KodiInput::CHttpInputStream*>(input.get())->GetRequestCount());
    }
  }

  Stats stats;
  const auto readStart = std::chrono::steady_clock::now();
  int readSeconds = 0;

  // HTTP + seek 模式：任务要求「seek 后继续读包 10 秒不报错」，
  // 所以按播放时间（不是墙钟）截断：累计到 10 秒的 pts 就停。
  // 用墙钟会受下载速度影响，本地回环下几十毫秒就读完了，测不出东西。
  const bool windowed = isHttp && seekMs > 0;
  double windowStartPts = DVD_NOPTS_VALUE;

  while (true)
  {
    DemuxPacket* packet = demuxer.Read();
    if (!packet)
    {
      std::printf("[INFO] Read() returned nullptr (no packet available)\n");
      break;
    }

    AccountPacket(demuxer, packet, stats);

    const bool eof = packet->iSize == 0 && packet->iStreamId < 0;
    const double pts = packet->pts;
    CDVDDemuxUtils::FreeDemuxPacket(packet);

    if (eof)
      break;

    if (windowed && pts != DVD_NOPTS_VALUE)
    {
      if (windowStartPts == DVD_NOPTS_VALUE)
        windowStartPts = pts;
      else if ((pts - windowStartPts) / DVD_TIME_BASE >= 10.0)
      {
        readSeconds = 10;
        break;
      }
    }
  }

  const auto readMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - readStart)
                          .count();

  std::printf("\n[RESULT] videoPackets=%d audioPackets=%d other=%d streamChanges=%d empty=%d\n",
              stats.videoPackets, stats.audioPackets, stats.otherPackets, stats.streamChanges,
              stats.emptyPackets);
  std::printf("[RESULT] videoBytes=%lld audioBytes=%lld\n",
              static_cast<long long>(stats.videoBytes), static_cast<long long>(stats.audioBytes));
  std::printf("[RESULT] firstPts=%.0f lastPts=%.0f span=%.3f s\n", stats.firstPts, stats.lastPts,
              stats.lastPts > 0 ? (stats.lastPts - stats.firstPts) / DVD_TIME_BASE : 0.0);
  std::printf("[RESULT] firstVideoPts=%.0f lastVideoPts=%.0f span=%.3f s\n", stats.firstVideoPts,
              stats.lastVideoPts,
              stats.lastVideoPts > 0 ? (stats.lastVideoPts - stats.firstVideoPts) / DVD_TIME_BASE
                                     : 0.0);
  std::printf("[RESULT] readMs=%lld\n", static_cast<long long>(readMs));

  if (isHttp)
  {
    auto* http = static_cast<KodiInput::CHttpInputStream*>(input.get());
    std::printf("[RESULT] total http requests (= authx signings) = %d\n", http->GetRequestCount());
    std::printf("[RESULT] last http error = '%s'\n", http->GetLastError().c_str());
    if (windowed)
      std::printf("[RESULT] read window = %d s of playback time\n", readSeconds);

    // 每个 Range 请求各签一次：请求数必须等于签名数，且不能为 0
    Check(http->GetRequestCount() > 1, "more than one range request (= one signature each)");
    Check(http->GetLastError().empty(), "no http error during read");
  }

  demuxer.Dispose();
  input->Close();
  return 0;
}
} // namespace

namespace KodiDemuxSelfCheck
{
// 不要在这里写 main()。本文件被 vcxproj 的 `src\kodi\**\*.cpp` 收进 UWP 工程，
// 带 main() 会与 App.cpp 的 wWinMain 抢入口。真正的入口在
// obj\demux-selftest\DemuxSelfCheckMain.cpp（只给桌面自测用）。
int RunAuthx()
{
  return RunAuthxSelfTest() == 0 ? 0 : 1;
}

// t24：瞬时错误重试策略的纯逻辑验证（不需要网络、不需要起播放器）
int RunRetryPolicy()
{
  return RunRetryPolicySelfTest() == 0 ? 0 : 1;
}

// HLS 主清单字幕 rendition 剥离/解析的纯函数向量（issue #48）
int RunHlsPlaylistStrip()
{
  return RunHlsPlaylistStripSelfTest() == 0 ? 0 : 1;
}

int RunInput(const std::string& url, bool isHttp, int seekMs)
{
  return RunDemux(url, isHttp, seekMs);
}
} // namespace KodiDemuxSelfCheck

