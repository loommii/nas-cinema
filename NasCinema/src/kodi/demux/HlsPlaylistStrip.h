// SPDX-License-Identifier: AGPL-3.0-or-later
// HLS 主清单的字幕 rendition 剥离与解析：把 `EXT-X-MEDIA:TYPE=SUBTITLES` 从交给
// FFmpeg hls demuxer 的清单里拿掉，音视频主链不再同步读服务端懒生成的 .vtt 分片；
// 被拿掉的 rendition 由调用方另行保存在结构里，交给独立字幕旁路按播放位置取片。
//
// 为什么是纯函数：剥离与解析的规则（属性顺序、引号里的逗号、相对 URI）必须能
// 脱离 demuxer / 网络单测；`DemuxSelfCheck` 用服务端真实清单样例钉住行为。
#pragma once

#include <string>
#include <vector>

struct HlsSubtitleRendition
{
  std::string name;     // NAME 属性（显示名；无则为空）
  std::string language; // LANGUAGE 属性（无则为空，调用方按 "und" 处理）
  std::string uri;      // URI 属性展开后的绝对地址（相对主清单 URL 解析）
  bool isDefault{false};
  bool isForced{false};
  bool autoSelect{false};
};

// 任意 m3u8（主清单或媒体清单）：以 #EXTM3U 开头（允许 UTF-8 BOM 与行首空白）。
bool IsHlsPlaylist(const std::string& text);

// 主清单特征：#EXTM3U 开头且含 #EXT-X-STREAM-INF 或 #EXT-X-MEDIA。
// 媒体清单（#EXTINF 列表，如 main.m3u8 / subtitle.m3u8）返回 false，不改写。
bool IsHlsMasterPlaylist(const std::string& text);

// 删除 `#EXT-X-MEDIA:` 中 TYPE=SUBTITLES 的行，并从 `#EXT-X-STREAM-INF:` 行里删掉
// SUBTITLES="..."（或未加引号的 SUBTITLES=xxx）属性。其他行（含 AUDIO/CLOSED-CAPTIONS
// rendition、CODECS 带逗号的引号值）逐字节保留；行尾统一为 \n。
// 没有可删的内容时返回原样文本。
std::string StripSubtitleRenditions(const std::string& text);

// 解析主清单里所有的 TYPE=SUBTITLES rendition，按清单出现顺序追加到 out。
// uri 相对 baseUrl（主清单自身的绝对 URL/路径）展开成绝对地址；无 URI 的 rendition
// 跳过（HLS 规范要求字幕 rendition 必带 URI）。
bool ParseSubtitleRenditions(const std::string& original, const std::string& baseUrl,
                             std::vector<HlsSubtitleRendition>& out);

// 纯函数：把相对的 HLS URI 按 baseUrl 的目录展开成绝对地址。支持
// http(s):// 与本地路径（Windows 反斜杠 / POSIX 正斜杠）；已带 scheme 的原样返回。
std::string ResolveHlsUri(const std::string& baseUrl, const std::string& relative);

class IInputStream;

// 主清单预读（issue #55 第 4 条）：从 input 读完整清单并回到起点。只对 .m3u8/.m3u
// 路径生效；读取错误（Read 返回 <0）、超过 2 MB 上限或 Seek 复位失败都返回 false，
// 绝不用截断内容做剥离。返回 true 表示 original 是一份完整的主清单且含 SUBTITLES。
// 纯读取逻辑抽到这里是为了让 DemuxSelfCheck 用假输入流覆盖错误/EOF/超限分支。
bool ReadHlsPlaylistForStrip(IInputStream& input, std::string& original);
