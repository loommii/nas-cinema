// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega cores/VideoPlayer/DVDSubtitles/DVDSubtitlesLibass.h/.cpp（b 类：复制 + 补丁）。
//
// 已实现：事件管理（CreateTrack / CreateStyle / AddEvent / AppendTextToEvent /
// ChangeEventStopTime / DeleteEvents / FlushEvents / GetEvents / GetNrOfEvents / GetPlayResY）
// + RenderImage（ass_render_frame + ADAPTED 样式应用）+ ConfigureAssOverride（NATIVE 覆盖）。
// 22.0：RenderImage 去掉 updateStyle 参数，改为按「样式对象指针变化」决定是否 ApplyStyle
// （m_appliedStyle，见 .cpp）。
//
// 【与 Kodi 的偏离（全部）】
//  1. 字体配置 Configure() 用 libass 自带的 DirectWrite provider，不读 Kodi 的
//     CSettings / CSpecialProtocol / CDirectory（我们没有那套）。见 .cpp 的 Configure。
//  2. 日志用 kodi/platform/KodiLog.h 的 CLog（Kodi 用 utils/log.h，同名同语义）。
//  3. 锁用 contracts/Platform.h 的 CCriticalSection（Kodi 用 threads/CriticalSection.h，同名同语义）。
#pragma once

#include "kodi/contracts/Platform.h"
#include "kodi/player/subtitles/SubtitlesStyle.h"

#include <memory>

#include <ass/ass.h>
#include <ass/ass_types.h>

/** Wrapper for Libass **/

static constexpr int ASS_NO_ID = -1;

enum ASSSubType
{
  NATIVE = 0,
  ADAPTED
};

class CDVDSubtitlesLibass
{
public:
  CDVDSubtitlesLibass();
  ~CDVDSubtitlesLibass();

  /*!
  * \brief Configure libass. This method groups any configurations
  * that might change throughout the lifecycle of libass (e.g. fonts)
  */
  void Configure();

  /*!
  * \brief Render the track at a PTS
  * \param subStyle Applied when it is a different object from the last one applied, whether
  * or not anything is on screen; a new style is a new object
  * \return The images to draw, or nullptr when nothing is on screen
  */
  ASS_Image* RenderImage(double pts,
                         KODI::SUBTITLES::STYLE::renderOpts opts,
                         const std::shared_ptr<struct KODI::SUBTITLES::STYLE::style>& subStyle,
                         int* changes = nullptr);

  ASS_Event* GetEvents();

  /*!
  * \brief Get the number of events (subtitle entries) in the ASS track
  * \return The number of events in the ASS track
  */
  int GetNrOfEvents() const;

  /*!
  * \brief Decode Header of ASS/SSA, needed to properly decode
  * demux packets with DecodeDemuxPkt
  * \return True if success, false if error
  */
  bool DecodeHeader(char* data, int size);

  /*!
  * \brief Decode ASS/SSA demux packet (depends from DecodeHeader)
  * \return True if success, false if error
  */
  bool DecodeDemuxPkt(const char* data, int size, double start, double duration);

  /*!
  * \brief Create a new ASS track based on an SSA buffer
  * \return True if success, false if error
  */
  bool CreateTrack(char* buf, size_t size);

  /*!
  * \brief Flush buffered events
  */
  void FlushEvents();

  /*!
  * \brief Get PlayResY value
  * \return The PlayResY value of current track
  */
  int GetPlayResY();

protected:
  /*!
  * \brief Create a new empty ASS track
  * \return True if success, false if error
  */
  bool CreateTrack();

  /*!
  * \brief Create a new empty ASS style
  * \return True if success, false if error
  */
  bool CreateStyle();

  /*!
  * \brief Specify whether the subtitles are
  * native (loaded from ASS/SSA file or stream)
  * or adapted (converted from other types e.g. SubRip)
  */
  void SetSubtitleType(ASSSubType type) { m_subtitleType = type; }

  /*!
  * \brief Add an ASS event to show a subtitle on a specified time
  * \param text The subtitle text
  * \param startTime The PTS start time of the Event
  * \param stopTime The PTS stop time of the Event
  * \return Return the Event ID, otherwise ASS_NO_ID if fails
  */
  int AddEvent(const char* text, double startTime, double stopTime);

  /*!
  * \brief Add an ASS event to show a subtitle on a specified time
  * \param text The subtitle text
  * \param startTime The PTS start time of the Event
  * \param stopTime The PTS stop time of the Event
  * \param opts Subtitle options
  * \return Return the Event ID, otherwise ASS_NO_ID if fails
  */
  int AddEvent(const char* text,
               double startTime,
               double stopTime,
               KODI::SUBTITLES::STYLE::subtitleOpts* opts);

  /*!
  * \brief Append text to the specified event
  */
  void AppendTextToEvent(int eventId, const char* text);

  /*!
  * \brief Delete old events only if the total number of events reaches the threshold
  * \param nEvents The number of events to delete
  * \param threshold Start deleting only when the number of events is reached
  * \return The updated ID of the last Event, otherwise ASS_NO_ID if error or no events
  */
  int DeleteEvents(int nEvents, int threshold);

  /*!
  * \brief Change the stop time of an Event with the specified time
  * \param eventId The ASS Event ID
  * \param stopTime The PTS stop time
  */
  void ChangeEventStopTime(int eventId, double stopTime);

  friend class CSubtitlesAdapter;

private:
  void ConfigureAssOverride(const std::shared_ptr<struct KODI::SUBTITLES::STYLE::style>& subStyle,
                            ASS_Style* style);
  void ApplyStyle(const std::shared_ptr<struct KODI::SUBTITLES::STYLE::style>& subStyle,
                  const KODI::SUBTITLES::STYLE::renderOpts& opts);

  ASS_Library* m_library = nullptr;
  ASS_Track* m_track = nullptr;
  ASS_Renderer* m_renderer = nullptr;
  mutable CCriticalSection m_section;
  ASSSubType m_subtitleType{NATIVE};

  // 22.0：上次 ApplyStyle 的样式对象。RenderImage 按指针变化判断是否需要重新应用样式
  // （调用方每次改样式必须换一个新 style 对象，不能就地改同一个）。
  std::shared_ptr<const struct KODI::SUBTITLES::STYLE::style> m_appliedStyle;

  // 当前 ASS track 的默认样式 ID
  int m_currentDefaultStyleId{ASS_NO_ID};

  // 为 Kodi 用户配置的字幕样式分配的默认样式 ID
  int m_defaultKodiStyleId{ASS_NO_ID};
  std::string m_defaultFontFamilyName;
};
