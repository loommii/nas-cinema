// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega（GPL-2.0-or-later）。仅声明，无实现。
#pragma once

// 播放层共享基础类型。各模块一律 include 本文件，不许各自再定义一份。
// 对应 Kodi：
//   • 时间常量      cores/VideoPlayer/Interface/TimingConstants.h:11-25
//   • 矩形/点       utils/Geometry.h:22-...（CPointGen/CRectGen 的非模板化子集）
//   • 渲染枚举      cores/VideoSettings.h:21-100（EINTERLACEMETHOD/ESCALINGMETHOD）、cores/IPlayer.h:70-85（ERENDERFEATURE）
//   • RenderMethod  VideoRenderers/windows/RendererBase.h:41-55（RenderMethod/HDR_TYPE）
//   • StreamHdrType Interface/StreamInfo.h:...（HDR_TYPE_NONE/HDR10/DOLBYVISION/HLG）
//   • RESOLUTION    windowing/Resolution.h:18-24
//   • ViewMode      cores/VideoSettings.h:180-191
//   • RENDER_FLAG_* VideoRenderers/RenderFlags.h:12-32
//   • CRenderInfo   VideoRenderers/RenderInfo.h
//   • CVideoSettings cores/VideoSettings.h:198-... （只取播放需要的字段）

#include <cstdint>
#include <string>
#include <vector>

// ---------------------------------------------------------------- 时间

#define DVD_TIME_BASE 1000000
#define DVD_NOPTS_VALUE 0xFFF0000000000000

constexpr int64_t DVD_TIME_TO_MSEC(double x)
{
  return static_cast<int64_t>(x * 1000 / DVD_TIME_BASE);
}
constexpr double DVD_SEC_TO_TIME(double x)
{
  return x * DVD_TIME_BASE;
}
constexpr double DVD_MSEC_TO_TIME(double x)
{
  return x * DVD_TIME_BASE / 1000;
}

#define DVD_PLAYSPEED_PAUSE 0 // frame stepping
#define DVD_PLAYSPEED_NORMAL 1000

// 对应 Kodi 的 ADJUST_REFRESHRATE_*（Settings.h / Resolution.cpp:695）
#define ADJUST_REFRESHRATE_OFF 0
#define ADJUST_REFRESHRATE_ON_START 1
#define ADJUST_REFRESHRATE_ALWAYS 2

// ---------------------------------------------------------------- 几何

// 对应 Kodi utils/Geometry.h 的 CPointGen<float>。只保留移植代码用到的成员。
class CPoint
{
public:
  constexpr CPoint() = default;
  constexpr CPoint(float x_, float y_) : x(x_), y(y_) {}
  float x{0.0f};
  float y{0.0f};
};

// 对应 Kodi utils/Geometry.h 的 CRectGen<float>。
// 成员名必须是 x1/y1/x2/y2 —— WindowSystem、renderer、DXVA-HD 的 RECT 转换都靠它。
class CRect
{
public:
  constexpr CRect() = default;
  constexpr CRect(float l, float t, float r, float b) : x1(l), y1(t), x2(r), y2(b) {}

  constexpr float Width() const { return x2 - x1; }
  constexpr float Height() const { return y2 - y1; }

  void SetRect(float l, float t, float r, float b) { x1 = l; y1 = t; x2 = r; y2 = b; }
  void Intersect(const CRect& r);
  void Union(const CRect& r);
  bool IsEmpty() const { return Width() <= 0.0f || Height() <= 0.0f; }

  // 四个角，顺序：0 左上、1 右上、2 右下、3 左下（BaseRenderer::ReorderDrawPoints 依赖此约定）
  void GetQuad(CPoint (&points)[4]) const;
  void GetQuad(CPoint* points) const;

  constexpr bool operator==(const CRect& r) const
  {
    return x1 == r.x1 && y1 == r.y1 && x2 == r.x2 && y2 == r.y2;
  }
  constexpr bool operator!=(const CRect& r) const { return !(*this == r); }

  float x1{0.0f};
  float y1{0.0f};
  float x2{0.0f};
  float y2{0.0f};
};

// ---------------------------------------------------------------- 视图模式 / 渲染枚举

// cores/VideoSettings.h:180-191
enum ViewMode
{
  ViewModeNormal = 0,
  ViewModeZoom,
  ViewModeStretch4x3,
  ViewModeWideZoom,
  ViewModeStretch16x9,
  ViewModeOriginal,
  ViewModeCustom,
  ViewModeStretch16x9Nonlin,
  ViewModeZoom120Width,
  ViewModeZoom110Width
};

// cores/VideoSettings.h:21-41（只列 Windows/DXVA 路径会用到的，其余在实现时按 Kodi 补齐）
enum EINTERLACEMETHOD
{
  VS_INTERLACEMETHOD_NONE = 0,
  VS_INTERLACEMETHOD_AUTO = 1,
  VS_INTERLACEMETHOD_RENDER_BLEND = 2,
  VS_INTERLACEMETHOD_RENDER_WEAVE = 4,
  VS_INTERLACEMETHOD_RENDER_BOB = 6,
  VS_INTERLACEMETHOD_DEINTERLACE = 7,
  VS_INTERLACEMETHOD_DEINTERLACE_HALF = 16,
  VS_INTERLACEMETHOD_DXVA_AUTO = 32,
  VS_INTERLACEMETHOD_MAX
};

// cores/VideoSettings.h:78-100（同上，只列 DXVA 硬件缩放路径相关的）
enum ESCALINGMETHOD
{
  VS_SCALINGMETHOD_NEAREST = 0,
  VS_SCALINGMETHOD_LINEAR,
  VS_SCALINGMETHOD_BICUBIC_SOFTWARE,
  VS_SCALINGMETHOD_LANCZOS_SOFTWARE,
  VS_SCALINGMETHOD_SINC_SOFTWARE,
  VS_SCALINGMETHOD_DXVA_HARDWARE,
  VS_SCALINGMETHOD_AUTO,
  VS_SCALINGMETHOD_MAX
};

// cores/IPlayer.h:70-85
enum ERENDERFEATURE
{
  RENDERFEATURE_GAMMA,
  RENDERFEATURE_BRIGHTNESS,
  RENDERFEATURE_CONTRAST,
  RENDERFEATURE_NOISE,
  RENDERFEATURE_SHARPNESS,
  RENDERFEATURE_NONLINSTRETCH,
  RENDERFEATURE_ROTATION,
  RENDERFEATURE_STRETCH,
  RENDERFEATURE_ZOOM,
  RENDERFEATURE_VERTICAL_SHIFT,
  RENDERFEATURE_PIXEL_RATIO,
  RENDERFEATURE_POSTPROCESS,
  RENDERFEATURE_TONEMAP
};

// VideoRenderers/windows/RendererBase.h:41-47
enum RenderMethod
{
  RENDER_INVALID = 0,
  RENDER_DXVA = 1,
  RENDER_PS = 2,
  RENDER_SW = 3
};

// VideoRenderers/windows/RendererBase.h:49-58
// 与 StreamHdrType（解码/流头信息）区分：这个是渲染器当前状态。
// HDR_DOLBYVISION：22.0rc2 新增（#143 杜比视界输出）；帧经系统 DV MFT 整形为 display-referred RGB。
enum class HDR_TYPE
{
  HDR_INVALID = -1,
  HDR_NONE_SDR = 0,
  HDR_HDR10 = 1,
  HDR_HLG = 2,
  HDR_DOLBYVISION = 3
};

// utils/HDRCapabilities.h（22.0rc2，类无系统依赖所以放契约）：显示器 HDR 能力。
// 唯一生产者：IWindowSystem::GetDisplayHDRCapabilities()（上游 CWinSystemWin10.cpp:310-338 只填
// Dolby Vision；HDR10/HLG 的 Set* 目前无调用点，按上游保留 API）。OWS/桌面 UWP 恒全 false。
class CHDRCapabilities
{
public:
  CHDRCapabilities() = default;
  ~CHDRCapabilities() = default;

  bool SupportsHDR10() const { return m_hdr10; }
  bool SupportsHLG() const { return m_hlg; }
  bool SupportsHDR10Plus() const { return m_hdr10_plus; }
  bool SupportsDolbyVision() const { return m_dolby_vision; }

  void SetHDR10() { m_hdr10 = true; }
  void SetHLG() { m_hlg = true; }
  void SetHDR10Plus() { m_hdr10_plus = true; }
  void SetDolbyVision() { m_dolby_vision = true; }

private:
  bool m_hdr10 = false;
  bool m_hlg = false;
  bool m_hdr10_plus = false;
  bool m_dolby_vision = false;
};

// HDRStatus.h（Kodi 位于 xbmc/HDRStatus.h:10-18）。DeviceResources / RendererBase / 窗口系统共享。
enum class HDR_STATUS
{
  HDR_UNSUPPORTED = 0,
  HDR_OFF,
  HDR_ON,
  HDR_TOGGLE_FAILED
};

// Interface/StreamInfo.h（22.0rc2 增加 HDR10+ 与哨兵值 HDR_TYPE_COUNT）
enum class StreamHdrType
{
  HDR_TYPE_NONE = 0,
  HDR_TYPE_HDR10 = 1,
  HDR_TYPE_DOLBYVISION = 2,
  HDR_TYPE_HLG = 3,
  HDR_TYPE_HDR10PLUS = 4,
  HDR_TYPE_COUNT = 5
};

// 22.0 起 Kodi 把 RENDER_STEREO_MODE 宏改成 enum class RenderStereoMode（rendering/RenderSystemTypes.h:18-35）；
// 数值与 21.1 的 RENDER_STEREO_MODE_* 一致（OFF=0, SPLIT_HORIZONTAL=1, SPLIT_VERTICAL=2, ...）。
// CVideoSettings::m_StereoMode 是 int（设置序列化值），读时 static_cast<RenderStereoMode>(...)。
enum class RenderStereoMode
{
  OFF,
  SPLIT_HORIZONTAL,
  SPLIT_VERTICAL,
  ANAGLYPH_RED_CYAN,
  ANAGLYPH_GREEN_MAGENTA,
  ANAGLYPH_YELLOW_BLUE,
  INTERLACED,
  CHECKERBOARD,
  HARDWAREBASED,
  MONO,
  COUNT,

  // Pseudo modes
  AUTO = 100,
  UNDEFINED = 999,
};

// windowing/Resolution.h:18-24
enum RESOLUTION
{
  RES_INVALID = -1,
  RES_WINDOW = 15,
  RES_DESKTOP = 16,
  RES_CUSTOM = 16 + 1,
};

// VideoRenderers/RenderFlags.h:12-32（只列 RendererDXVA/DXVAHD 用到的）
#define RENDER_FLAG_BOT 0x01
#define RENDER_FLAG_TOP 0x02
#define RENDER_FLAG_BOTH (RENDER_FLAG_BOT | RENDER_FLAG_TOP)
#define RENDER_FLAG_FIELDMASK 0x03
#define RENDER_FLAG_FIELD0 0x80
#define RENDER_FLAG_FIELD1 0x100
#define RENDER_FLAG_NOOSD 0x04
#define RENDER_FLAG_NOLOCK 0x10
#define RENDER_FLAG_NOUNLOCK 0x20

// BaseRenderer.cpp:316-343 的立体模式判定只用到这四个宏
#define CONF_FLAGS_STEREO_MODE_MASK(a) ((a) & 0x007000)
#define CONF_FLAGS_STEREO_MODE_SBS 0x001000
#define CONF_FLAGS_STEREO_MODE_TAB 0x002000
#define CONF_FLAGS_STEREO_CADENCE(a) ((a) & 0x008000)
#define CONF_FLAGS_STEREO_CADANCE_LEFT_RIGHT 0x000000
#define CONF_FLAGS_STEREO_CADANCE_RIGHT_LEFT 0x008000

// ---------------------------------------------------------------- 分辨率信息

// windowing/Resolution.h：只保留播放几何需要的字段（Overscan 参与 SetViewMode，
// iScreenWidth/Height 是「屏幕像素」，iWidth/Height 是「校准后尺寸」）。
struct OVERSCAN
{
  int left{0};
  int top{0};
  int right{0};
  int bottom{0};
};

struct RESOLUTION_INFO
{
  int iWidth{0};
  int iHeight{0};
  int iScreenWidth{0};
  int iScreenHeight{0};
  bool bFullScreen{false};
  float fRefreshRate{0.0f};
  float fPixelRatio{1.0f};
  uint32_t dwFlags{0};
  int iSubtitles{0};
  OVERSCAN Overscan;
  OVERSCAN guiInsets;
  std::string strMode;   // "2560x1440 @ 59.94Hz" —— 日志与白名单匹配都用它
  std::string strOutput;
  std::string strId;
};

// ---------------------------------------------------------------- 渲染信息（渲染器 → RenderManager 的唯一输出）

// VideoRenderers/RenderInfo.h
struct CRenderInfo
{
  CRenderInfo() { max_buffer_size = 0; }
  uint32_t max_buffer_size;
  // 渲染器能吃的像素格式（对应 RendererBase.cpp:163-179 的清单）
  std::vector<int /*AVPixelFormat*/> formats;
  std::vector<EINTERLACEMETHOD> m_deintMethods;
};

// ---------------------------------------------------------------- 播放设置（只取播放逻辑真正读的字段）

// cores/VideoSettings.h:198-...；字段名与 Kodi 一致，便于移植时零改动。
// 对应 Kodi cores/VideoSettings.h:199-230 的 CVideoSettings；默认值逐字段对齐
// VideoSettings.cpp:15-46 的构造函数（t16 审计）。
// 默认值必须是 REINHARD（Kodi 同）：默认 0(=OFF) 会让 HDR 片源在 SDR 屏上不做色调映射，高光死白。
//
// 与 Kodi 的已知偏离（记在 contracts/CHANGELOG.md，未改是因为会破坏进行中的 render/player 代码）：
//   · m_ToneMapParam 仍是 std::string（Kodi 是 float）；render 侧已按字符串解析成 float。
//   · ETONEMAPMETHOD 枚举嵌在本结构体内、字段用 int（Kodi 是全局枚举 + 该枚举类型的字段）；
//     render 的 OutputShader.h 暂时自带一份全局同名枚举，等它改用契约时再合并。
struct CVideoSettings
{
  // 对应 VideoSettings.h:146-151
  enum ETONEMAPMETHOD
  {
    VS_TONEMAPMETHOD_OFF = 0,
    VS_TONEMAPMETHOD_REINHARD = 1,
    VS_TONEMAPMETHOD_ACES = 2,
    VS_TONEMAPMETHOD_HABLE = 3,
    VS_TONEMAPMETHOD_MAX
  };

  int m_InterlaceMethod{VS_INTERLACEMETHOD_AUTO}; // EINTERLACEMETHOD（Kodi 默认 AUTO）
  int m_ScalingMethod{VS_SCALINGMETHOD_LINEAR};   // ESCALINGMETHOD（Kodi 默认 LINEAR）
  int m_ViewMode{ViewModeNormal};                 // ViewMode
  float m_CustomZoomAmount{1.0f};
  float m_CustomPixelRatio{1.0f};
  float m_CustomVerticalShift{0.0f};
  bool m_CustomNonLinStretch{false};
  int m_AudioStream{-1};
  float m_VolumeAmplification{0.0f};
  int m_SubtitleStream{-1};
  float m_SubtitleDelay{0.0f};
  int m_subtitleVerticalPosition{0};
  bool m_subtitleVerticalPositionSave{false};
  bool m_SubtitleOn{true};
  float m_Brightness{50.0f};
  float m_Contrast{50.0f};
  float m_Gamma{20.0f};
  float m_NoiseReduction{0.0f};
  bool m_PostProcess{false};
  float m_Sharpness{0.0f};
  float m_AudioDelay{0.0f};
  int m_ResumeTime{0};
  int m_StereoMode{0};
  bool m_StereoInvert{false};
  int m_VideoStream{-1};
  int m_ToneMapMethod{VS_TONEMAPMETHOD_REINHARD}; // ETONEMAPMETHOD（Kodi 默认 REINHARD）
  std::string m_ToneMapParam{"1.0"};              // Kodi 是 float 1.0f（见上）
  int m_Orientation{0};
  int m_CenterMixLevel{0};
};
