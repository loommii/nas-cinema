// SPDX-License-Identifier: GPL-2.0-or-later
//
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlay.h（a 类：原样复制）。
// 22.0 对齐（#138 S5a）：DVDOverlayStereoView、m_stereoView、m_discMenu、operator==、SetDiscMenu/IsDiscMenu。
//
// 剪裁：无。字幕 overlay 的基类，纯数据 + 引用计数语义，player（产出）与
// render（消费）共用。所以放在 player/overlay/ 而不是 player/ 或 render/ 下 ——
// 否则 render 会反向依赖 player 的内部头。
#pragma once

#include <cmath>
#include <memory>
#include <stdexcept>
#include <vector>

enum DVDOverlayType
{
  DVDOVERLAY_TYPE_NONE    = -1,
  DVDOVERLAY_TYPE_SPU     = 1,
  DVDOVERLAY_TYPE_TEXT    = 2,
  DVDOVERLAY_TYPE_IMAGE   = 3,
  DVDOVERLAY_TYPE_SSA     = 4,
  DVDOVERLAY_TYPE_GROUP   = 5,
};

// 22.0 新增（DVDOverlay.h:26-32）：立体字幕拆成左右视图后，每条 overlay 标明自己属于哪一侧
enum class DVDOverlayStereoView
{
  BOTH,
  LEFT,
  RIGHT,
};

class CDVDOverlay : public std::enable_shared_from_this<CDVDOverlay>
{
public:
  explicit CDVDOverlay(DVDOverlayType type)
  {
    m_type = type;

    iPTSStartTime = 0LL;
    iPTSStopTime = 0LL;
    bForced = false;
    replace = false;
    m_textureid = 0;
    m_enableTextAlign = false;
    m_overlayContainerFlushable = true;
    m_setForcedMargins = false;
    m_discMenu = false;
    m_stereoView = DVDOverlayStereoView::BOTH;
  }

  CDVDOverlay(const CDVDOverlay& src) : std::enable_shared_from_this<CDVDOverlay>(src)
  {
    m_type        = src.m_type;
    iPTSStartTime = src.iPTSStartTime;
    iPTSStopTime  = src.iPTSStopTime;
    bForced       = src.bForced;
    replace = src.replace;
    m_textureid = 0;
    m_enableTextAlign = src.m_enableTextAlign;
    m_overlayContainerFlushable = src.m_overlayContainerFlushable;
    m_setForcedMargins = src.m_setForcedMargins;
    m_discMenu = src.m_discMenu;
    m_stereoView = src.m_stereoView;
  }

  virtual ~CDVDOverlay() = default;

  // 22.0 新增（DVDOverlay.h:68-77）：两条 overlay 是否「同一显示窗口」（同起点/终点/forced/replace/
  // 可 flush 标记）；VideoPlayerSubtitle 用它把连续的相同 overlay 合并成 CDVDOverlayGroup。
  bool operator==(const CDVDOverlay& other) const
  {
    constexpr double epsilon{0.1};
    return std::abs(iPTSStartTime - other.iPTSStartTime) < epsilon &&
           std::abs(iPTSStopTime - other.iPTSStopTime) < epsilon && bForced == other.bForced &&
           replace == other.replace &&
           m_overlayContainerFlushable == other.m_overlayContainerFlushable;
  }

  bool IsOverlayType(DVDOverlayType type) const { return (m_type == type); }

  /**
   * return a copy to VideoPlayerSubtitle in order to have hw resources cleared
   * after rendering
   */
  virtual std::shared_ptr<CDVDOverlay> Clone() { return shared_from_this(); }

  /*
   * \brief Enable the use of text alignment (left/center/right).
   */
  virtual void SetTextAlignEnabled(bool enable)
  {
    throw std::logic_error("EnableTextAlign method not implemented.");
  }

  /*
   * \brief Return true if the text alignment (left/center/right) is enabled otherwise false.
   */
  bool IsTextAlignEnabled() const { return m_enableTextAlign; }

  /*
   * \brief Allow/Disallow the overlay container to flush the overlay.
   */
  void SetOverlayContainerFlushable(bool isFlushable) { m_overlayContainerFlushable = isFlushable; }

  /*
   * \brief Return true when the overlay container can flush the overlay on flush events.
   */
  bool IsOverlayContainerFlushable() const { return m_overlayContainerFlushable; }

  /*
   * \brief Specify if the margins are handled by the subtitle codec/parser.
   */
  void SetForcedMargins(bool setForcedMargins) { m_setForcedMargins = setForcedMargins; }

  /*
   * \brief Return true if the margins are handled by the subtitle codec/parser.
   */
  bool IsForcedMargins() const { return m_setForcedMargins; }

  // 22.0 新增（DVDOverlay.h:118-128）：盘片菜单（DVD/BD 导航画出、由输入流管理）而非字幕；
  // 清字幕时不清它、显示时排在字幕上方。本项目没有盘片导航，字段照留（恒 false）。
  void SetDiscMenu(bool discMenu) { m_discMenu = discMenu; }
  bool IsDiscMenu() const { return m_discMenu; }

  double iPTSStartTime;
  double iPTSStopTime;
  bool bForced; // display, no matter what
  bool replace; // replace by next nomatter what stoptime it has
  unsigned long m_textureid;
  DVDOverlayStereoView m_stereoView;

protected:
  DVDOverlayType m_type;
  bool m_enableTextAlign;
  bool m_overlayContainerFlushable;
  bool m_setForcedMargins;
  bool m_discMenu;
};

using VecOverlays = std::vector<std::shared_ptr<CDVDOverlay>>;

class CDVDOverlayGroup : public CDVDOverlay
{
public:
  ~CDVDOverlayGroup() override = default;

  CDVDOverlayGroup()
    : CDVDOverlay(DVDOVERLAY_TYPE_GROUP)
  {
  }

  CDVDOverlayGroup(const CDVDOverlayGroup& src) : CDVDOverlay(src), m_overlays(src.m_overlays) {}
  VecOverlays m_overlays;
};
