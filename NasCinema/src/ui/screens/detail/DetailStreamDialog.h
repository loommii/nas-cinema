// SPDX-License-Identifier: AGPL-3.0-or-later
// 详情页「查看全部」播放信息弹窗（官方 `MediaStreamDialog` + `dialog_movies_stream.xml`）。
//
// 官方用 Leanback `VerticalGridView` + 4 个 Presenter（`C2175r8`）渲染一个 `List<Object>`：
// 分组标题是 String，三种流分别是 `VideoStream` / `AudioStream` / `SubtitleStream`。
// 我们立即绘制没有视图复用，保留的是同一套数据与行模型：`BuildStreamDialogRows()` 按官方
// `VideoInfoView.dispatchKeyEvent` 的顺序拼行（视频 → 音频 → 字幕，各组非空才插标题），
// 行文案逐字段对照 `C2175r8.c()`，几何对照 `dialog_movies_stream.xml` 与三个 `item_*_stream.xml`。
#pragma once

#include "ui/contracts/IVodApi.h"
#include "ui/framework/ScrollModel.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/detail/DetailParts.h"
#include "ui/screens/detail/DetailStyle.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace ui::screens::detail
{

// ---- 弹窗几何（dp，1dp = 1px）----
namespace stream_dialog
{
inline constexpr float kPanelW = 1225.0f;          // dialog_movies_stream 根 LinearLayout 宽 1225
inline constexpr float kPanelMarginV = 100.0f;     // layout_marginTop/Bottom 100
inline constexpr float kPanelPadH = 40.0f;         // paddingLeft/Right 40
inline constexpr float kListMarginBottom = 22.0f;  // list_view layout_marginBottom 22
inline constexpr float kPanelRadius = 16.0f;       // bg_dialog_movies_stream corners 16
inline constexpr float kPanelStroke = 1.0f;        // stroke 1dp border_border_0

inline constexpr float kRowPadH = 32.0f;           // item_*_stream paddingLeft/Right 32
inline constexpr float kRowPadV = 20.0f;           // paddingTop/Bottom 20
inline constexpr float kRowMarginBottom = 18.0f;   // layout_marginBottom 18
inline constexpr float kRowRadius = 16.0f;         // bg_dialog_media_stream corners 16
inline constexpr float kRowTitleGap = 8.0f;        // item1 layout_marginTop 8（标题下方）
inline constexpr float kRowTextSize = 24.0f;       // 行内 title / label / value 24sp
inline constexpr float kHeaderTextSize = 28.0f;    // 分组标题 28sp text_title
inline constexpr float kHeaderMarginTop = 40.0f;   // 分组标题 setMargins(0, 40, 0, 18)
inline constexpr float kHeaderMarginBottom = 18.0f;
inline constexpr float kDividerMarginH = 40.0f;    // view1/view2 layout_marginLeft/Right 40
inline constexpr float kDividerW = 1.0f;           // layout_width 1dp
inline constexpr float kDividerH = 64.0f;          // layout_height 64dp
inline constexpr float kScrollStep = 100.0f;       // MediaStreamDialog.q = 100，listView.o0(0, ±100)

// 官方 `bg_dialog_movies_stream` solid 色是 `@color/bg_pop_1` #cc2f3035。
inline constexpr Color kDialogBg = Color::FromBytes(0x2F, 0x30, 0x35, 0xCC);
} // namespace stream_dialog

struct StreamDialogCell
{
  std::wstring label;
  std::wstring value;
  float labelW = 0.0f;  // Layout 时量好：值文字从标签右侧起，不压标签
};

struct StreamDialogRow
{
  enum class Kind
  {
    Header,
    Video,
    Audio,
    Subtitle,
  };

  Kind kind = Kind::Header;
  std::wstring title;
  std::vector<StreamDialogCell> columns[3];
};

// 行文字格式化（官方 `AbstractC1454ik0.f/g` 与 `C2638wb0.a`）。
inline std::string StreamUpperAscii(std::string value)
{
  for (char& ch : value)
    if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 32);
  return value;
}

inline std::string StreamLowerAscii(std::string value)
{
  for (char& ch : value)
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 32);
  return value;
}

// `ik0.f(str)`：空 / "N/A" → "--"。
inline std::wstring StreamField(std::string const& value)
{
  if (value.empty() || value == "N/A") return L"--";
  return Wide(value);
}

// `ik0.g(str, suffix)`：空 / "N/A" → "--"，否则「值 + 空格 + 后缀」。
inline std::wstring StreamFieldWithSuffix(std::string const& value, wchar_t const* suffix)
{
  if (value.empty() || value == "N/A") return L"--";
  std::wstring out = Wide(value);
  out += L' ';
  out += suffix;
  return out;
}

// Java `Double.parseDouble(String.format("%.2f", v))` + `Double.toString`：去掉小数尾零但
// 至少保留一位（128.00 → 128.0，4.81 → 4.81）。官方码率串还要整体 toLowerCase。
inline std::string StreamJavaDouble(double value)
{
  char buffer[64] = {};
  std::snprintf(buffer, sizeof(buffer), "%.2f", value);
  std::string text = buffer;
  while (text.size() > 2 && text.back() == '0' && text[text.size() - 2] != '.') text.pop_back();
  return text;
}

// `C2638wb0.a(bps, false).toLowerCase()`：≥ 1 Mbps 取两位小数 + " mbps"，否则 " kbps"。
inline std::string StreamBitrateText(int64_t bps)
{
  const double raw = static_cast<double>(bps);
  const double mbps = raw / 1000000.0;
  if (mbps >= 1.0) return StreamLowerAscii(StreamJavaDouble(mbps) + " Mbps");
  return StreamLowerAscii(StreamJavaDouble(raw / 1000.0) + " Kbps");
}

// 官方 `C2175r8.c()` 三种流的字段拼法（值/标签顺序照 item_*_stream.xml）。
// 官方 Java 字符串直接拼 null 会显示 "null"（如视频标题 `resolutionType + ' ' + codec`），
// 这里按项目口径不还原该缺陷：缺项跳过，不显示 "null"。
inline std::wstring StreamJoin(std::vector<std::wstring> const& parts)
{
  std::wstring out;
  for (auto const& part : parts)
  {
    if (part.empty()) continue;
    if (!out.empty()) out += L' ';
    out += part;
  }
  return out.empty() ? L"--" : out;
}

using StreamLangNameFn = std::function<std::wstring(std::string const&)>;

// 行模型：与官方 `VideoInfoView.dispatchKeyEvent` 的装配顺序一致 —— 视频组、音频组、字幕组
// 各自非空时先插一行分组标题，再逐条插流。三组取的是 `MediaStreamInfoModel` 的全量列表
// （不按媒体文件过滤）。
inline std::vector<StreamDialogRow> BuildStreamDialogRows(MediaStreams const& streams,
                                                          StreamLangNameFn const& langName)
{
  std::vector<StreamDialogRow> rows;
  auto makeHeader = [](wchar_t const* title) {
    StreamDialogRow row;
    row.kind = StreamDialogRow::Kind::Header;
    row.title = title;
    return row;
  };
  auto displayLanguage = [&langName](std::string const& code, wchar_t const* unknown) {
    if (code.empty() || code == "und" || code == "N/A" || code == "zz-unknow")
      return std::wstring(unknown);
    if (langName) return langName(code);
    return Wide(code);
  };

  if (!streams.videoStreams.empty())
  {
    rows.push_back(makeHeader(L"视频"));
    for (auto const& video : streams.videoStreams)
    {
      StreamDialogRow row;
      row.kind = StreamDialogRow::Kind::Video;
      row.title = StreamJoin({Wide(video.resolutionType), Wide(video.codecName),
                              Wide(video.colorRangeType)});
      const std::wstring widthHeight =
          std::to_wstring(video.width) + L"*" + std::to_wstring(video.height);
      const std::wstring progressive = video.progressive == 1 ? L"否" : L"是";
      const std::wstring bps = video.hasBps ? Wide(StreamBitrateText(video.bps)) : L"--";
      const std::wstring bitDepth =
          video.hasBitDepth ? StreamFieldWithSuffix(std::to_string(video.bitDepth), L"bit")
                            : std::wstring();
      const std::wstring refs =
          video.hasRefs ? StreamFieldWithSuffix(std::to_string(video.refs), L"") : L"--";
      row.columns[0] = {
          {L"编码器：", StreamField(video.codecName)},
          {L"配置：", StreamField(video.profile)},
          {L"等级：", StreamField(video.level)},
          {L"分辨率：", widthHeight},
          {L"宽高比：", StreamField(video.displayAspectRatio)},
      };
      row.columns[1] = {
          {L"隔行扫描：", progressive},
          {L"帧率：", StreamField(video.rFrameRate)},
          {L"码率：", bps},
          {L"视频动态范围：", StreamField(StreamUpperAscii(video.colorRangeType))},
          {L"色彩原色：", StreamField(video.colorPrimaries)},
      };
      row.columns[2] = {
          {L"色彩空间：", StreamField(video.colorSpace)},
          {L"色彩转换：", StreamField(video.colorTransfer)},
          {L"位深度：", bitDepth},
          {L"像素格式：", StreamField(video.pixFmt)},
          {L"参考帧：", refs},
      };
      rows.push_back(std::move(row));
    }
  }

  if (!streams.audioStreams.empty())
  {
    rows.push_back(makeHeader(L"音频"));
    for (auto const& audio : streams.audioStreams)
    {
      StreamDialogRow row;
      row.kind = StreamDialogRow::Kind::Audio;
      row.title = StreamJoin({Wide(StreamUpperAscii(audio.codecName)), Wide(audio.channelLayout)});
      row.columns[0] = {
          {L"语言：", displayLanguage(audio.language, L"未知音频")},
          {L"编码器：", StreamField(StreamUpperAscii(audio.codecName))},
          {L"配置：", StreamField(audio.profile)},
      };
      row.columns[1] = {
          {L"布局：", StreamField(audio.channelLayout)},
          {L"声道：", audio.hasChannels ? StreamFieldWithSuffix(std::to_string(audio.channels), L"ch")
                                        : std::wstring()},
          {L"采样率：", StreamFieldWithSuffix(audio.sampleRate, L"Hz")},
      };
      row.columns[2] = {
          {L"码率：", StreamFieldWithSuffix(audio.bps, L"bit")},
          {L"默认：", audio.isDefault ? L"是" : L"否"},
      };
      rows.push_back(std::move(row));
    }
  }

  if (!streams.subtitleStreams.empty())
  {
    rows.push_back(makeHeader(L"字幕"));
    for (auto const& subtitle : streams.subtitleStreams)
    {
      StreamDialogRow row;
      row.kind = StreamDialogRow::Kind::Subtitle;
      const std::wstring language = displayLanguage(subtitle.language, L"未知字幕");
      row.title = subtitle.codecName.empty()
                      ? language
                      : language + L" (" + Wide(subtitle.codecName) + L")";
      row.columns[0] = {
          {L"语言：", language},
          {L"编码器：", StreamField(StreamUpperAscii(subtitle.codecName))},
      };
      row.columns[1] = {
          {L"默认：", subtitle.isDefault ? L"是" : L"否"},
          {L"强制：", subtitle.isForced ? L"是" : L"否"},
      };
      row.columns[2] = {
          {L"外部：", subtitle.isExternal ? L"是" : L"否"},
      };
      rows.push_back(std::move(row));
    }
  }
  return rows;
}

class StreamDialog
{
public:
  static constexpr char const* kModalId = "detail-stream-dialog";
  static constexpr char const* kFocusId = "detail-stream-dialog-body";

  void Open()
  {
    m_open = true;
    m_rowsReady = false;
    m_dirty = true;
    m_measured = false;
    m_rows.clear();
    m_layouts.clear();
    m_scroll = ScrollModel{};
    m_panel = Rect{};
    m_list = Rect{};
  }

  void Close() { m_open = false; }
  bool IsOpen() const { return m_open; }
  void Invalidate() { m_dirty = true; }

  void Update(double dtSeconds)
  {
    if (m_open) m_scroll.Update(dtSeconds);
  }

  // 方向键：官方 `MediaStreamDialog.dispatchKeyEvent` 上下直接让列表滚 100dp，左右吞掉
  // （弹窗里没有可聚焦条目，方向键不移动详情页焦点）。
  bool OnDirection(InputEvent const& ev)
  {
    if (!m_open) return false;
    if (ev.kind != InputKind::KeyDown && ev.kind != InputKind::Repeat) return false;
    switch (ev.key)
    {
    case Key::Up:
    case Key::DPadUp:
    case Key::LeftThumbUp:
      if (m_scroll.MaxOffset() > 0.5f) m_scroll.ScrollBy(-stream_dialog::kScrollStep);
      return true;
    case Key::Down:
    case Key::DPadDown:
    case Key::LeftThumbDown:
      if (m_scroll.MaxOffset() > 0.5f) m_scroll.ScrollBy(stream_dialog::kScrollStep);
      return true;
    case Key::Left:
    case Key::Right:
    case Key::DPadLeft:
    case Key::DPadRight:
    case Key::LeftThumbLeft:
    case Key::LeftThumbRight:
      return true;
    default:
      return false;
    }
  }

  void Layout(TextMetrics& tm, MediaStreams const& streams, StreamLangNameFn const& langName)
  {
    if (!m_open) return;
    if (!m_rowsReady || m_dirty)
    {
      m_rows = BuildStreamDialogRows(streams, langName);
      m_rowsReady = true;
      m_dirty = false;
    }
    if (!m_measured)
    {
      m_lineH = std::max(LineHeight(tm, RowTextStyle()), 1.0f);
      m_titleH = std::max(LineHeight(tm, RowTitleStyle()), 1.0f);
      m_headerH = std::max(LineHeight(tm, HeaderStyle()), 1.0f);
      m_measured = true;
    }

    // 面板固定尺寸：宽 1225、上下 margin 100（match_parent 减 margin → 880 高）。
    const float panelH = kDesignHeight - stream_dialog::kPanelMarginV * 2.0f;
    m_panel = Rect{(kDesignWidth - stream_dialog::kPanelW) * 0.5f,
                   stream_dialog::kPanelMarginV, stream_dialog::kPanelW, panelH};
    m_list = Rect{m_panel.x + stream_dialog::kPanelPadH, m_panel.y,
                  m_panel.w - stream_dialog::kPanelPadH * 2.0f,
                  m_panel.h - stream_dialog::kListMarginBottom};

    const float innerW = m_list.w - stream_dialog::kRowPadH * 2.0f;
    const float sepSpace = stream_dialog::kDividerW + stream_dialog::kDividerMarginH * 2.0f;
    const float colW = (innerW - sepSpace * 2.0f) / 3.0f;

    m_layouts.clear();
    float y = 0.0f;
    for (auto& row : m_rows)
    {
      for (auto& column : row.columns)
        for (auto& cell : column) cell.labelW = tm.MeasureText(cell.label, RowTextStyle()).w;

      RowLayout item;
      item.y = y;
      if (row.kind == StreamDialogRow::Kind::Header)
      {
        item.h = stream_dialog::kHeaderMarginTop + m_headerH + stream_dialog::kHeaderMarginBottom;
        item.textY = y + stream_dialog::kHeaderMarginTop;
        m_layouts.push_back(item);
        y = item.y + item.h;
      }
      else
      {
        float columnsH = 0.0f;
        for (auto const& column : row.columns)
          columnsH = std::max(columnsH, static_cast<float>(column.size()) * m_lineH);
        item.h = stream_dialog::kRowPadV + m_titleH + stream_dialog::kRowTitleGap + columnsH +
                 stream_dialog::kRowPadV;
        item.columnsH = columnsH;
        item.colW = colW;
        m_layouts.push_back(item);
        y = item.y + item.h + stream_dialog::kRowMarginBottom;
      }
    }
    m_scroll.SetExtents(m_list.h, std::max(m_list.h, y));
  }

  void Draw(IDrawContext& dc)
  {
    if (!m_open || !m_measured) return;
    dc.FillRect(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight}, color::scrim);
    dc.FillRoundedRect(m_panel, stream_dialog::kPanelRadius, stream_dialog::kDialogBg);
    dc.StrokeRoundedRect(m_panel, stream_dialog::kPanelRadius, stream_dialog::kPanelStroke,
                         style::borderBorder0);

    dc.PushClip(m_list);
    const float scroll = m_scroll.offset;
    const float innerX = m_list.x + stream_dialog::kRowPadH;
    const float innerW = m_list.w - stream_dialog::kRowPadH * 2.0f;
    const float sepSpace = stream_dialog::kDividerW + stream_dialog::kDividerMarginH * 2.0f;

    for (size_t i = 0; i < m_rows.size() && i < m_layouts.size(); ++i)
    {
      const StreamDialogRow& row = m_rows[i];
      const RowLayout& lay = m_layouts[i];
      const float top = m_list.y + lay.y - scroll;
      if (top + lay.h < m_list.y || top > m_list.Bottom()) continue;

      if (row.kind == StreamDialogRow::Kind::Header)
      {
        dc.DrawText(row.title, Rect{m_list.x, top + stream_dialog::kHeaderMarginTop, m_list.w, m_headerH},
                    HeaderStyle());
        continue;
      }

      dc.FillRoundedRect(Rect{m_list.x, top, m_list.w, lay.h - stream_dialog::kRowMarginBottom},
                         stream_dialog::kRowRadius, style::fillFill1);
      dc.DrawText(row.title, Rect{innerX, top + stream_dialog::kRowPadV, innerW, m_titleH},
                  RowTitleStyle());

      const float columnsTop =
          top + stream_dialog::kRowPadV + m_titleH + stream_dialog::kRowTitleGap;
      const float boxBottom = top + lay.h - stream_dialog::kRowPadV;
      float colX = innerX;
      for (int c = 0; c < 3; ++c)
      {
        if (c > 0)
        {
          const float sepX = colX - stream_dialog::kDividerMarginH -
                             stream_dialog::kDividerW * 0.5f;
          const float divH = std::min(stream_dialog::kDividerH, lay.columnsH);
          const float center = (columnsTop + boxBottom) * 0.5f;
          dc.FillRect(Rect{sepX, center - divH * 0.5f, stream_dialog::kDividerW, divH},
                      style::borderBorder0);
        }
        for (size_t r = 0; r < row.columns[c].size(); ++r)
        {
          const StreamDialogCell& cell = row.columns[c][r];
          const float y = columnsTop + static_cast<float>(r) * m_lineH;
          const TextStyle text = RowTextStyle();
          dc.DrawText(cell.label, Rect{colX, y, std::min(cell.labelW + 2.0f, lay.colW), m_lineH},
                      text);
          if (!cell.value.empty())
          {
            const float valueX = colX + std::min(cell.labelW + 8.0f, lay.colW);
            const float valueW = std::max(0.0f, colX + lay.colW - valueX);
            TextStyle valueStyle = text;
            valueStyle.hAlign = HAlign::Right;
            valueStyle.overflow = Overflow::Ellipsis;
            dc.DrawText(cell.value, Rect{valueX, y, valueW, m_lineH}, valueStyle);
          }
        }
        colX += lay.colW + sepSpace;
      }
    }
    dc.PopClip();
  }

  // 自测定位滚动/打开态用；与 ProfileDialog.StateText 同口径。
  std::string StateText() const
  {
    if (!m_open) return "streamdlg=closed";
    int headers = 0, videos = 0, audios = 0, subtitles = 0;
    for (auto const& row : m_rows)
    {
      switch (row.kind)
      {
      case StreamDialogRow::Kind::Header: ++headers; break;
      case StreamDialogRow::Kind::Video: ++videos; break;
      case StreamDialogRow::Kind::Audio: ++audios; break;
      case StreamDialogRow::Kind::Subtitle: ++subtitles; break;
      }
    }
    return "streamdlg=open rows=" + std::to_string(m_rows.size()) +
           " headers=" + std::to_string(headers) + " videos=" + std::to_string(videos) +
           " audios=" + std::to_string(audios) + " subtitles=" + std::to_string(subtitles) +
           " scroll=" + std::to_string(static_cast<int>(std::lround(m_scroll.offset))) +
           " max=" + std::to_string(static_cast<int>(std::lround(m_scroll.MaxOffset())));
  }

  // 自测断言行文案用：每个非空标题与单元格拼成一行文本。
  std::string DebugText() const
  {
    std::string out;
    for (auto const& row : m_rows)
    {
      if (!out.empty()) out += " ; ";
      out += Narrow(row.title);
      if (row.kind == StreamDialogRow::Kind::Header) continue;
      for (auto const& column : row.columns)
      {
        out += " | ";
        for (auto const& cell : column)
        {
          out += Narrow(cell.label);
          out += Narrow(cell.value);
          out += ' ';
        }
      }
    }
    return out;
  }

private:
  struct RowLayout
  {
    float y = 0.0f;
    float h = 0.0f;
    float textY = 0.0f;
    float columnsH = 0.0f;
    float colW = 0.0f;
  };

  static TextStyle RowTextStyle()
  {
    return Text(stream_dialog::kRowTextSize, color::textProse, 400.0f, HAlign::Left,
                VAlign::Middle, Overflow::Clip);
  }
  static TextStyle RowTitleStyle()
  {
    return Text(stream_dialog::kRowTextSize, style::textTitle, style::weightBold, HAlign::Left,
                VAlign::Middle, Overflow::Clip);
  }
  static TextStyle HeaderStyle()
  {
    return Text(stream_dialog::kHeaderTextSize, style::textTitle, 400.0f, HAlign::Left,
                VAlign::Middle, Overflow::Clip);
  }

  bool m_open = false;
  bool m_rowsReady = false;
  bool m_dirty = false;
  bool m_measured = false;
  std::vector<StreamDialogRow> m_rows;
  std::vector<RowLayout> m_layouts;
  ScrollModel m_scroll;
  Rect m_panel{};
  Rect m_list{};
  float m_lineH = 0.0f;
  float m_titleH = 0.0f;
  float m_headerH = 0.0f;
};

} // namespace ui::screens::detail
