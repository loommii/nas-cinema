// SPDX-License-Identifier: AGPL-3.0-or-later
// 播放 HUD：进度条按本地时钟插值，OnPosition 4–5 Hz 只做校准；
// 视频画面由 App/播放桥在 UI 之前渲染，本屏只画 HUD（背景透明）。
#include "ui/framework/Focus.h"
#include "ui/framework/Animator.h"
#include "ui/framework/LongPressGesture.h"
#include "ui/framework/ScrollModel.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AccountPrefs.h"
#include "ui/screens/AssetView.h"
#include "ui/screens/PlaybackSessionReporter.h"
#include "ui/screens/PlayerOverlays.h"
#include "ui/screens/SubtitleGate.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/SeekAccumulator.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/TextEllipsis.h"
#include "ui/screens/TextWrap.h"
#include "ui/screens/ViewTypeSwitcher.h"
#include "ui/services/SubtitleCoordinator.h"

#include "Log.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>

namespace ui::screens
{
namespace
{

// 官方 `TrimPlayerView` 的按键码在 UI 契约里的对应：快进/快退只看左右。
bool IsSeekLeft(Key key)
{
  return key == Key::DPadLeft || key == Key::LeftThumbLeft || key == Key::Left;
}
bool IsSeekRight(Key key)
{
  return key == Key::DPadRight || key == Key::LeftThumbRight || key == Key::Right;
}
bool IsSeekKey(Key key) { return IsSeekLeft(key) || IsSeekRight(key); }

// HUD 空闲自动收起：官方 5 s（`GestureController.AUTO_INTERVAL = 5000`，控制条倒计时同值）。
constexpr double kHudIdleSeconds = 5.0;
// 快进气泡在松键后残留 0.5 s（官方 `C1511jT.f(..., false)` 启动 500 ms CountDownTimer）。
constexpr double kSeekBubbleTailSeconds = 0.5;
// 进度条命中矩形：官方 `ll_seekbar` 高 48（`view_media_info.xml`），track 16 高居中。
// 纵向位置由 `view_trim_player.xml` 的约束链反推：tab_content(wrap=44) 贴底 →
// tab_view(64, marginBottom 16) → player_info_view(marginBottom 18) 的底 = 938；
// 其中 tv_time(42) 在 ll_seekbar(48) 之下 → 时间行 896..938，进度条 848..896（track 864..880）。
constexpr Rect kSeekBarHitRect{80.0f, 848.0f, 1760.0f, 48.0f};
constexpr float kProgressY = 864.0f;
constexpr float kProgressW = 1760.0f;
// 官方两条进度色：常态 `brand_active` #FF002D75、聚焦 `brand_default` #FF3374DB。
constexpr Color kProgressNormal = Color::FromBytes(0x00, 0x2D, 0x75);
constexpr Color kProgressFocused = Color::FromBytes(0x33, 0x74, 0xDB);
// track 底 `bg_progress_0` #59FFFFFF。
constexpr Color kProgressTrack = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x59);
// 气泡底 `bg_pop` #FF2F3035；字号 36、高 68、圆角 34、左右内边距 24、图标 60。
constexpr Color kBubbleBg = Color::FromBytes(0x2F, 0x30, 0x35);
// 续播提示条倒计时：官方 `close_s` 的默认文案是「关闭 5s」（`PlayerSwitchView`）。
constexpr double kResumeBarSeconds = 5.0;
// 暂停时的中央播放图标：官方 `iv_play_state` 是 180dp 的 `wrap_content`（图内含 Ø180 的
// 50% 黑圆盘 + 白色圆角三角），出现时走 500ms 线性动画：alpha 0→1、缩放 0→1.3→1.0。
constexpr float kPauseIconSize = 180.0f;
constexpr double kPauseIconPopSeconds = 0.5;
constexpr float kPauseIconPeak = 1.3f;
// 加载转圈：官方 `iv_loading` 是 `wrap_content` 的 `player_icon_loading`（xxxhdpi 400px =
// 100dp，150×150 视觉直径），四边约束居中；`C1511jT.e()` 启动 1000ms 线性旋转 0→360° 循环，
// `d()` 取消并把 rotation 归零。
constexpr float kLoadingIconSize = 100.0f;
constexpr double kLoadingPeriodSec = 1.0;
// 暂停请求发出后等桥回写 Paused 的窗口。桥由 worker 异步回写，窗口内 Info() 仍可能报
// Playing；这段里既不能把图标清掉（会整段丢图标），也不能无限等（暂停没生效就要撤）。
constexpr double kPauseIconArmSeconds = 0.5;
// 播完页自动连播倒计时：官方 3 s（`RunnableC1484j6` case 23 的 `postAtTime(..., 3000L)`）。
constexpr double kEndAutoNextSeconds = 3.0;
// 片尾跳过提示后到进结束页的延迟：官方 `getHandler().postDelayed(new Ha0(..., 3), 3500)`。
constexpr double kEndSkipDelaySeconds = 3.5;
// 官方结束页的三个按钮（`dialog_play_end.xml`）：80 高、圆角 62、左右 margin 20、间距 0。
constexpr float kEndButtonH = 80.0f;
constexpr float kEndButtonGap = 40.0f;

// ---- D 档：tab 抽屉（官方 `view_trim_player.xml` 的 `tab_content` / `tab_page_view`）----
// `C1511jT.a(true)`：tab_page_view 高度 0→444dp、300ms DecelerateInterpolator；
// tab_content 高度变化把整条控制区顶上去（tab_view 的 bottom = 1080 − (44+抽屉高) − 16）。
// 444 同时是 `resolution_container`（错误页「原画质」容器）的高度，即官方的抽屉高度。
constexpr float kDrawerH = 444.0f;
constexpr double kDrawerSeconds = 0.30;
// 抽屉内容的底边固定（1162 = 1080 − 44 − 444 的底），高度动画只裁顶部 —— 与官方
// 「子 View 底部锚定、高度变化」一致。
constexpr float kDrawerBottom = 1080.0f - 44.0f;
// 抽屉背景 `tab_page_view` 的 `#80000000`。
constexpr Color kDrawerBg = Color::FromBytes(0x00, 0x00, 0x00, 0x80);
// 官方倍速档位（`C1739m40.l0`）：0.5/0.75/1.0/1.25/1.5/1.75/2.0。
constexpr float kSpeeds[] = {0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 1.75f, 2.0f};
// 列表页（fragment_play_speed / fragment_audio 等）：`PlayerSelectListView` 宽 1150 居中、
// paddingTop/Bottom 40；行 80 高、行距 8（`setVerticalSpacing(8dp)`）。
constexpr float kDrawerListW = 1150.0f;
constexpr float kDrawerListPadY = 40.0f;
constexpr float kDrawerItemH = 80.0f;
constexpr float kDrawerItemGap = 8.0f;
// 行模板（官方 `view_list_tile.xml`，所有页共用）：左右 padding 36；标题 28sp 从 leading 后起排
// （padding 36 + 勾 32 + paddingStart 20 = 88），`ellipsize="end"`；trailing 24sp 贴右内边距、
// `ellipsize="middle"`、`maxWidth="500dp"`。官方不约束标题与 trailing 不相交（靠标题短），
// 这里按 trailing 实际宽度让出标题区，长描述才不会压住左侧语言名。
constexpr float kListTilePadX = 36.0f;
constexpr float kListTileTrailingMaxW = 500.0f;
constexpr float kListTileTitleX = 88.0f;
constexpr float kListTileTitleMaxW = 1000.0f;
constexpr float kListTileTitleGap = 20.0f;

// ---- 字幕页（官方 `fragment_subtitle.xml`）----
// 左列两个 400×80 入口「选择字幕」「调整字幕」；右侧列表从 lt_select 右边起、
// marginStart 40、上下 padding 40。左右 padding 80。
constexpr float kSubtitlePadX = 80.0f;
constexpr float kSubtitleTileW = 400.0f;
constexpr float kSubtitleTileH = 80.0f;
constexpr float kSubtitleTileTop = 40.0f;
constexpr float kSubtitleTileGap = 8.0f;
constexpr float kSubtitleListGapX = 40.0f;
// 关闭字幕的哨兵 guid（官方 `VideoDataController.CLOSE_SUBTITLE_RECORD_GUID`）。
// 进度上报在「用户关了字幕」时也写这个值，不是空串。
constexpr char const* kCloseSubtitleGuid = "_no_display_";
// 选集网格（`fragment_episode_list.xml` 的 `rl_episode_button`）：15 列、间距 18、
// 左右 padding 40、上 20；按钮 64 高（`item_episode_button` 外 margin 2）。
constexpr int kEpisodeCols = 15;
constexpr float kEpisodeCellH = 64.0f;
constexpr float kEpisodeCellGap = 18.0f;
constexpr float kEpisodePadX = 40.0f;
constexpr float kEpisodePadTop = 20.0f;
// 列表项「已选中」文字色 `brand_default`、tab 选中底 `bg_tab_selected_2`、边框 `border_border_0`。
constexpr Color kBrandDefault = Color::FromBytes(0x33, 0x74, 0xDB);
constexpr Color kTabSelectedBg = Color::FromBytes(0x52, 0x54, 0x59, 0xB2);
constexpr Color kDrawerBorder = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x14);
// ---- 跳过片头片尾时长设置（官方 `dialog_title_trailer_setting` / `dialog_title_trailer_picker`）----
// 设置框 800 宽、内边距 44/24/44/32；行高 98（TrimListTile）、按钮 250×68 圆角 40；
// 选择器 650×204 两列（245×68 胶囊、列距 24、行高 65）。
// 底色 `bg_subtitle_adjust_size` = `text_prose_fix` #CC101114，1dp `border_border_0` 描边、圆角 16。
// 警告条 `bg_title_trailer_war_tips` = `brand_default_light` #FF001942、圆角 8；图标/文字 `fn_text_brand` #FF0066FF。
constexpr float kTrailerDialogW = 800.0f;
constexpr float kTrailerDialogPadX = 44.0f;
constexpr float kTrailerDialogPadTop = 24.0f;
constexpr float kTrailerDialogPadBottom = 32.0f;
constexpr float kTrailerRowH = 98.0f;
constexpr float kTrailerBtnW = 250.0f;
constexpr float kTrailerBtnH = 68.0f;
constexpr float kTrailerPickerW = 650.0f;
constexpr float kTrailerPickerH = 204.0f;
constexpr float kTrailerPickerColW = 245.0f;
constexpr float kTrailerPickerColGap = 24.0f;
constexpr float kTrailerPickerItemH = 65.0f;
constexpr float kTrailerPickerSelectH = 68.0f;
constexpr int kTrailerMaxSeconds = 600;  // 片头/片尾上限 10 分钟（官方 `> 600` 判不可用）
constexpr Color kTrailerDialogBg = Color::FromBytes(0x10, 0x11, 0x14, 0xCC);
constexpr Color kTrailerWarnBg = Color::FromBytes(0x00, 0x19, 0x42);
constexpr Color kTrailerWarnInk = Color::FromBytes(0x00, 0x66, 0xFF);
constexpr wchar_t const* kIconAlertCircle = L"\uEABD";  // 官方 `icon_alert_circle`

// ---- 分辨率页（官方 `fragment_resoluion.xml` + `AX.java`）----
// 左列 2 个 tile（400×80，x=80，首行 y=40、间距 8）；右栏常规列表 `PlayerSelectListView`
// 宽 700（`CS.java` 的 `marginLayoutParams.width = u(700)`）居中于 fl_routine（780）。
// 高级页：左侧分组列表 700 宽（x=520），右侧码率列表贴父右（x=1260，宽 580）。
constexpr float kQualityTileX = 80.0f;
constexpr float kQualityTileW = 400.0f;
constexpr float kQualityTileH = 80.0f;
constexpr float kQualityTileGap = 8.0f;
constexpr float kQualityTileTop = 40.0f;
constexpr float kQualityRoutineX = 520.0f;
constexpr float kQualityRoutineW = 700.0f;
constexpr float kQualityGroupX = 520.0f;
constexpr float kQualityGroupW = 700.0f;
constexpr float kQualityChildX = 1260.0f;
constexpr float kQualityChildW = 580.0f;
// 图标字体：官方左列图标是 `player_icon_routine`（屏幕+九宫格）与 `player_icon_advanced`
// （齿轮），都是深色位图、由 `TrimListTile` 按状态 tint。我们的绘制层没有位图 tint，
// 用同形码位代替：四宫格（常规）/ 齿轮 outline（高级），颜色按 TrimListTile 的 selectColor 走。
inline constexpr wchar_t const* kIconQualityRoutine = L"";   // dashboard（四宫格）
inline constexpr wchar_t const* kIconQualityAdvanced = L"";  // settings 齿轮 outline

// tab 页标识（顺序照官方 `TT.java:24-51`，剧集时「选集」插在 0 位；云盘 tab 按官方
// `setCloudInfo`：有云盘且已有云盘项时插到末项前，否则追加到末尾）。
enum class TabPage
{
  Episode = 0,
  Resolution,
  Subtitle,
  Audio,
  Speed,
  Settings,
  Cloud,  // 云盘 tab（issue #95/#98）：图标 + 遮罩名；点开 = STRM 提示 / 网盘直连·NAS 代理弹窗
};

// 倍速跨会话保持（对齐官方 `VideoPlayEntity.speed`，`KT.a`）：本地 `player_speed_<槽位>` 记忆，
// 槽位 = play/info 的 parent_guid 非空取它（同季共享一条）、否则取 guid（电影等按条目）；
// 直播（LiveChannel）不读不写不记忆，始终 1.0x（官方 `C0839bi.u()`）。
// 恢复时机：play/info 回包后在 FinishStartWithPlayUrl 读记忆；OpenManagedPlayback 在
// OpenAsync 之后补发 SetSpeed —— OpenFile 会把倍速清回 1.0，必须排在 DoOpen 之后，
// 流未就绪时由 CVideoPlayer 的 m_pendingSpeed 在 CanSeek 打开后补发生效。

// 官方 tab 文案里的倍速写法是 Java `Float.toString`：1.5 → "1.5"、2.0 → "2.0"、
// 1.25 → "1.25"；1.0 时 tab 显示「倍速」（`TT.k()`）。列表项文案固定为
// `PlayerSpeedModel("1.0x", 1.0f)`，永远带 x。
std::wstring SpeedText(float speed)
{
  wchar_t buf[32] = {};
  swprintf_s(buf, L"%.2f", static_cast<double>(speed));
  std::wstring s = buf;
  while (s.size() > 3 && s.back() == L'0') s.pop_back();  // 1.50 → 1.5，但保留一位小数
  return s + L"x";
}
std::wstring SpeedLabel(float speed)
{
  return speed == 1.0f ? std::wstring(L"倍速") : SpeedText(speed);
}

class PlayerScreen final : public Screen, public ScreenProbe, public IPlaybackObserver
{
public:
  std::string_view Id() const override { return "player"; }
  char const* DebugName() const override { return "播放"; }
  std::string_view InitialFocusId() const override { return "player-surface"; }

  void OnEnter(ScreenContext& ctx, ScreenParams const& params) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_guid = params.guid;
    // 标题两行在 play/info 回包到达后按官方 `PlayerMediaInfoView` 重建；这里的入口值
    // 只做回包前的占位（官方 tab/信息区也是回包后才刷新）。
    m_title = Wide(params.title);
    m_entryTitle = m_title;  // 回包缺 item.title 时的兜底
    m_episodeLine.clear();
    m_episodeItemTitle.clear();
    m_episodeNumber = -1;
    m_seasonNumber = -1;
    m_playDurationSec = 0;
    // 「选集」的唯一判据是 play/info 的 parent_guid（官方 `C0839bi.s()` → `TT.java:38-41`），
    // 入口参数一概不看。季 guid 只能等回包（见 StartPlayback）：回包到达前抽屉默认落在
    // 「分辨率」，到达后若 parent_guid 非空再切到「选集」。
    m_seasonGuid.clear();
    m_playType.clear();
    m_currentIndex = params.index;
    // 本屏实例的会话起点是「直连」（play/info），转码标记要清掉；
    // SelectQuality 走 play/play 建了转码会话才会置 true（见 m_transcodeSession）。
    m_transcodeSession = false;
    // 剧名用于「下一集」的标题拼接（入口屏传 "剧名 · 集名"；没传就取分隔符前的部分）。
    m_seriesTitle = params.Get("series");
    if (m_seriesTitle.empty())
    {
      const size_t sep = params.title.find(" · ");
      if (sep != std::string::npos) m_seriesTitle = params.title.substr(0, sep);
    }
    // 详情页的显式音轨/字幕选择（见 DetailScreen::AttachStreamChoice）。
    // 空 = 没选过，用 play/info 的默认值。
    m_prefMediaGuid = params.Get("media");
    m_prefVideoGuid = params.Get("video");
    m_prefAudioGuid = params.Get("audio");
    m_prefSubtitleGuid = params.Get("subtitle");
    m_sessionSubtitleChoice.clear();
    // 会话内字幕覆盖（播放页退出时写入）作为缺省：TV/季详情等入口不经过
    // DetailScreen::AttachStreamChoice，不能把旧选择带回来（issue #56）。
    // 入口参数已带字幕时不再覆盖 —— 那是详情页刚手选或已换算过的会话选择。
    // 关闭哨兵本身有效、直接进 play/info；其余 guid 可能是已失效的旧轨（如外挂轨被
    // 服务端删除），入口阶段没有轨列表可校验，先存候选、等 stream/list 回来在
    // `MaybeResolveInitialSubtitle` 按列表匹配后再生效，不把未知 guid 发进 play/info
    // （issue #58 第 3 条）。
    if (m_prefSubtitleGuid.empty() && !m_guid.empty())
    {
      const std::string sessionChoice = ctx.watched.SubtitleChoice(m_guid);
      if (sessionChoice == kCloseSubtitleGuid)
        m_prefSubtitleGuid = sessionChoice;
      else if (!sessionChoice.empty())
        m_sessionSubtitleChoice = sessionChoice;
    }
    m_endPanel = false;
    m_endHasNext = false;
    m_endAutoNextRemain = 0.0;
    m_endSkipRemain = -1.0;
    m_endSkipToasted = false;
    m_endSkipCompleted = false;
    m_skipOpeningMs = 0;
    m_skipEndingMs = 0;
    m_hasPlayConfig = false;
    m_skipOpeningSec = 0;
    m_skipEndingSec = 0;
    m_trailerDialog = 0;
    m_trailerIsOpening = true;
    m_trailerDraftOpening = 0;
    m_trailerDraftEnding = 0;
    m_trailerPickerMinute = 0;
    m_trailerPickerSecond = 0;
    m_trailerBusy = false;
    m_endCover.reset();
    m_endCoverUrl.clear();
    m_resumeBarVisible = false;
    m_resumeBarRemain = 0.0;
    m_resumeFocusPending = false;
    m_pauseOnStartPending = false;
    m_pauseOnStartRetryAt = 0.0;
    // 原地切集不重建本屏实例（见 SwitchToEpisode），下面这一整块复位因此必须写全 ——
    // 「新实例自带默认值」只在 Replace 那条路上成立。
    m_endFocusPending = false;
    m_errorFocusDone = false;
    m_errorChooseQuality = false;
    m_errorQualityFocusPending = false;
    m_siblings.clear();
    m_url.clear();
    m_headers.clear();
    m_state = PlaybackState::Opening;
    m_error.clear();
    m_errorFocusDone = false;
    m_errorChooseQuality = false;
    m_errorQualityFocusPending = false;
    m_lastErrorCode = 0;
    m_retryResumeQuality = -1;
    m_retryResumeMs = 0;
    m_mediaReady = false;
    m_caching = false;
    m_loadingAngle = 0.0f;
    m_hudVisible = true;
    m_idleSeconds = 0.0;
    // 退出确认与左右键累计也随会话复位（同上：原地切集不重建实例）。
    m_backArmedAt = -1.0e9;
    m_exitHintRemain = 0.0;
    m_seekBubbleTargetMs = 0;
    m_seekBubbleForward = true;
    m_seekBubbleRemain = 0.0;
    m_seekDirty = false;
    m_positionMs = 0;
    m_durationMs = 0;
    m_bridgePositionMs = 0;
    m_startMs = 0;
    m_closed = false;
    m_record = PlayRecordReport{};
    m_record.itemGuid = m_guid;
    m_reporter.Begin(m_guid);
    // 抽屉随进页重置。倍速先置 1.0x，等 play/info 回包后按 (parent_guid, guid) 记忆恢复
    // （见文件头说明与 LoadSpeedPreference）。
    m_subPress.Reset();
    m_drawerOpen = false;
    m_drawerH = 0.0f;
    m_drawerRemain = 0.0;
    m_drawerFocusPending = false;
    m_speed = 1.0f;
    m_speedKey.clear();
    // 播放信息面板：官方是**全局**开关（`VideoGlobalEntity.isOpenPlayDetail`，缺省关），
    // 不是按片记忆 —— 打开过一次之后每次进播放页都会自动显示（直播除外，见 BuildTitleLines）。
    m_infoPanel = ReadBoolPref(ctx, "player_info_panel", false);
    // issue #104：转码视频编码（设置页「播放偏好」的本地偏好 `pref_video_encoder`：
    // 空 = 自动 / "hevc" / "h264"）。只影响新建转码会话的 play/play；缺省空 = 不传字段（官方同款）。
    m_videoEncoder.clear();
    {
      std::string stored;
      if (ctx.services.Storage().GetString("pref_video_encoder", stored) &&
          (stored == "hevc" || stored == "h264"))
        m_videoEncoder = stored;
    }
    // 播放信息面板的数据随会话复位：`stream/list` 的回包按 guid 重拉，转码统计属于上一个
    // 会话（playLink 都变了），不能带进来。
    m_streams = ui::MediaStreams{};
    m_mediaInfo = ui::PlaybackMediaInfo{};
    m_mediaInfoValid = false;
    m_transcode = ui::TranscodeStatis{};
    m_transcodeRequested = false;
    m_transcodePending = false;
    m_transcodeAt = 0.0;
    m_infoTickAt = 0.0;
    // 设置页：右栏显示哪个 tile 的内容（官方 `YQ` 焦点驱动）。默认 tile 要等
    // `play/info` 的 `type` 到达后才能定（官方 `Q()` 也是拿到 PlayInfoModel 才跑），
    // 所以这里只置「未定」，首次布局设置页时再按 `SettingsDefaultTile()` 落。
    m_settingsTile = 1;
    m_settingsDefaulted = false;
    m_settingsUserPicked = false;
    // 自动连播开关：官方 `KT.d()`（`VideoPlayEntity.autoNext`，按视频 guid）。
    // 缺省 = 开（官方 `KT.d()` 的 null 视作 true）。与画面比例一样每次进会话重读。
    m_autoNext = true;
    {
      std::string stored;
      if (ctx.services.Storage().GetString("player_autonext_" + m_guid, stored))
        m_autoNext = stored != "0";
    }
    // 画面比例按视频 guid 记忆（官方 Room 的 `VideoPlayEntity.aspectRatio`；
    // 这里是 LocalState 键 `player_aspect_<guid>`，语义等价）。每次进会话都重读并同步给桥 ——
    // 桥的设定值跨会话保留，不重发会把上一部片的比例带进来。
    m_aspectRatio = 0;
    {
      std::string stored;
      if (ctx.services.Storage().GetString("player_aspect_" + m_guid, stored))
      {
        const int value = std::atoi(stored.c_str());
        if (value == 4 || value == 5 || value == 6) m_aspectRatio = value;
      }
    }
    ctx.playback.SetAspectRatio(m_aspectRatio);
    // 解码方式按视频 guid 记忆（issue #103；官方 `VideoPlayEntity.decoder`：缺省/0 = 硬解、1 = 软解）。
    // 每次进会话都重读并同步给桥；真正的 codecOptions 在下次 CreateVideoCodec 前读取。
    m_decodePreferenceSoft = false;
    m_decodeSwitchPending = false;
    m_decodeSwitchTargetSoft = false;
    {
      std::string stored;
      if (ctx.services.Storage().GetString("player_decode_" + m_guid, stored))
        m_decodePreferenceSoft = stored == "1";
    }
    ctx.playback.SetDecodingMode(m_decodePreferenceSoft);
    // 高级设置（issue #130）：声道与图像显示都是全局偏好（官方 `VideoGlobalEntity`），
    // 每次进会话重读并下发给桥（桥写进程级全局状态）。声道缺省 1 = 环绕声（保持现状），
    // 图像显示缺省 0 = 自动。
    m_audioChannelMode = 1;
    {
      std::string stored;
      if (ctx.services.Storage().GetString("player_audio_channel", stored))
        m_audioChannelMode = stored == "0" ? 0 : 1;
    }
    m_videoDisplayMode = 0;
    {
      std::string stored;
      if (ctx.services.Storage().GetString("player_video_display", stored))
      {
        const int value = std::atoi(stored.c_str());
        // 0 自动 / 1 SDR / 2 HDR / 3 杜比视界（#143 起第 4 档解禁）
        if (value == 1 || value == 2 || value == 3) m_videoDisplayMode = value;
      }
    }
    // 音频直通（#142）：官方 `PlayerAudioPassSwitchModel` 三档（0 关闭 / 1 自动 / 2 强制开启），
    // 全局偏好，缺省 0 = 关闭（官方默认）。每次进会话重读并下发给桥。
    m_audioPassthroughMode = 0;
    {
      std::string stored;
      if (ctx.services.Storage().GetString("player_audio_passthrough", stored))
      {
        const int value = std::atoi(stored.c_str());
        if (value == 1 || value == 2) m_audioPassthroughMode = value;
      }
    }
    m_advTab = 0;
    ctx.playback.SetAudioChannelMode(m_audioChannelMode);
    ctx.playback.SetAudioPassthroughMode(m_audioPassthroughMode);
    ctx.playback.SetVideoDisplayMode(m_videoDisplayMode);
    // 字幕样式：字号与距底是**全局**（官方 `VideoGlobalEntity.subtitleFontScale` /
    // `.subtitleMargin`），偏移**按片**（`VideoPlayEntity.subtitleOffset`）。每次进会话
    // 都重读再下发；桥会缓存，并在每次 OpenFile 之后自动重放（换档/换集不丢）。
    m_subtitleFontScale = 100;
    m_subtitleMarginV = 30;
    m_subtitleOffsetMs = 0;
    {
      std::string stored;
      if (ctx.services.Storage().GetString("subtitle_font_scale", stored))
      {
        const int value = std::atoi(stored.c_str());
        for (int allowed : kFontScales)
        {
          if (value != allowed) continue;
          m_subtitleFontScale = value;
          break;
        }
      }
      if (ctx.services.Storage().GetString("subtitle_margin_v", stored))
      {
        const int value = std::atoi(stored.c_str());
        if (value >= 20 && value <= 972) m_subtitleMarginV = value;
      }
      if (ctx.services.Storage().GetString("player_sub_offset_" + m_guid, stored))
      {
        const int value = std::atoi(stored.c_str());
        if (value >= -60000 && value <= 60000) m_subtitleOffsetMs = value;
      }
    }
    ApplySubtitleStyle();
    // 回包前不知道有没有选集：先落「分辨率」，parent_guid 到达后由 StartPlayback 回调切换。
    m_drawerTab = TabPage::Resolution;
    // 分辨率页：档位随会话重置（列表在第一次打开该 tab 时拉，见 LayoutQualityPage）。
    m_qualities.clear();
    m_qualityLoaded = false;
    m_qualityLoading = false;
    m_qualityFailed = false;
    m_qualityAdvanced = false;
    m_activeQuality = 0;
    m_qualityGroupIndex = 0;
    m_qualityBusy = false;
    m_originalResolution.clear();
    m_originalBitrate = 0;
    // issue #95/#97：云盘直连/服务器流信息随会话复位（/stream 回包后重新填）。
    m_cloudInfo = CloudStorageInfo{};
    m_serverHeaders.clear();
    m_directLinkQualities.clear();
    m_directLinkMode = false;
    m_proxyUrl.clear();
    m_proxyHeaders.clear();
    m_playModeOpen = false;
    // 字幕轨随会话复位：拉取在 play/info 回包之后（见 OnEnter 末尾），原地切集时旧集的轨
    // 会一直留在面板里直到新回包到达，所以先清空。
    // 空态提示只在「确实加载过且一条都没有」时显示（`m_subtitlesLoaded`），
    // 回包到达前不会闪「当前没有字幕可设置」。
    m_subtitleTracks.clear();
    m_subtitlesLoaded = false;
    m_subtitlesForMediaGuid.clear();
    m_subtitleLoading = false;
    m_subtitleLoadFailed = false;
    m_openIssued = false;
    m_subtitleGuidFromServer.clear();
    m_playInfoArrived = false;
    m_subtitle.Reset();
    m_subtitleOps.clear();
    m_subtitleResetInFlight = 0;
    m_subtitleResetOp = 0;
    m_subtitleFallbackTried = false;
    m_subtitleUserPickedThisSession = false;
    m_audioTracks.clear();
    m_prevAudioTracks.clear();
    m_audioLoaded = false;
    m_audioSelected = -1;
    m_audioGuidFromServer.clear();
    m_audioUserPicked = false;
    m_audioBusy = false;
    m_streamsMediaGuid.clear();
    m_langNames.clear();
    // 派生列表跟着 m_qualities 一起清：只清源数组会留下一组指向空数组的下标，
    // LayoutQualityPage 会拿它们去索引 m_qualities（越界）。
    m_qualityRows.clear();
    m_qualityGroups.clear();
    m_drawerFocusId.clear();
    m_drawerItemContent.clear();
    m_drawerItemRects.clear();
    m_drawerItemIds.clear();
    m_drawerScroll = ScrollModel{};
    m_drawerScrollTab = TabPage::Settings;
    m_seek = SeekAccumulator{};
    // 选集视图（playlist:setting）：官方 `C0517Tp` 默认卡片 `r0=true`，异步读账号回显。
    m_epCardMode = true;
    m_epPrefSeq = 0;
    m_epPrefRequested = false;
    m_posterCache.clear();
    m_epPosterFailed.clear();

    {
      std::lock_guard<std::mutex> lock(m_observerMutex);
      m_observerQueue = &Host().Messages();
      m_observerToken = m_token;
    }
    ctx.playback.SetObserver(this);

    FnTv::Log("UI 播放：进入 %s", m_guid.c_str());
    if (m_guid.empty())
    {
      m_error = "没有可播放的条目";
      m_state = PlaybackState::Error;
      return;
    }

    // 进程被系统回收后回来：打开到续播点后先暂停，等用户按 A 继续（issue #30）。
    // 恢复模式同时跳过续播条的抢焦点（见 StartPlayback 回调），否则第一次 A 只会关提示条。
    m_pauseOnStartPending = params.Get("restore") == "1";
    m_pauseOnStartRetryAt = 0.0;

    // 未完成的播放记录：被系统杀掉时 OnLeave 不会执行，记录因此留存；
    // 下一次干净退出（OnLeave）会删掉它。冷启动恢复只认这份记录。
    WritePendingPlay(ctx);

    // 上报档位与字幕轨都来自 `stream/list`，它按媒体文件过滤（官方
    // `MediaStreamInfoModel.subtitleData(guid)`）。`media_guid` 只有 `play/info` 回包里有，
    // 但上报首帧在回包当帧就要发、等不了 —— 先按「首个视频流所属的文件」拉一次
    // （服务端 play/info 默认也选 files[0]，两者通常一致）；`StartPlayback` 发现
    // play/info 选了别的文件时会按它重拉（见那里的说明）。
    // 同季列表要等 play/info 的 `parent_guid`，仍走 StartPlayback。
    LoadRecordResolution(ctx, m_guid, std::string());
    LoadSubtitles(ctx, m_guid, std::string());
    LoadAudioTracks(ctx, m_guid, std::string());
    LoadLanguageNames(ctx);
    StartPlayback(ctx);
  }

  // 语言码 → 中文名（官方 `SK.w` → `/tag/iso6392`）。表拉一次就缓存在 VodApiImpl
  // （落盘 `lang.json`），这里只把结果落到本屏，供字幕行渲染。失败不影响功能：
  // `LanguageName` 会退回内置常见语种。
  void LoadLanguageNames(ScreenContext& ctx)
  {
    if (!m_langNames.empty()) return;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.GetLanguageTableAsync(
        [this, queue, token, epoch](ApiResult result,
                                    std::map<std::string, std::string> names) {
          queue->Post(0, [this, token, epoch, result, names = std::move(names)]() {
            if (!token->alive || epoch != m_epoch) return;
            if (!result.transportOk || result.code != 0 || names.empty()) return;
            m_langNames = std::move(names);
            FnTv::Log("UI 播放：语言表 %zu 条", m_langNames.size());
          });
        });
  }

  // 官方 `C0839bi.s()`：`play/info` 的 `parent_guid` 非空 = 这是某一季里的一集，
  // tab 条第 0 位插入「选集」（`TT.java:38-41`）。m_seasonGuid 只由回包写入，
  // 入口参数不参与（官方 `Yh0.A` 只传 guid）。
  bool HasEpisodeTab() const { return !m_seasonGuid.empty(); }

  // 官方 `TrimPlayerView.setCloudInfo` 的条件：云盘信息存在且有直连档位（`Oh0.G`）才出云盘 tab。
  bool HasCloudTab() const
  {
    return m_cloudInfo.present && !m_directLinkQualities.empty();
  }

  // 当前 tab 顺序（官方 `TT` 的 items 数组）：剧集时前置「选集」；STRM 时移除「分辨率」
  // （官方 `TrimPlayerView.J()` 对 `isStrmType` 删 `id_resolution`）；有云盘 tab 时追加到末尾
  // （官方 `setCloudInfo` 的 `f(ut)`）。
  std::vector<TabPage> TabOrder() const
  {
    std::vector<TabPage> order;
    if (HasEpisodeTab()) order.push_back(TabPage::Episode);
    if (!m_cloudInfo.isStrm()) order.push_back(TabPage::Resolution);
    order.push_back(TabPage::Subtitle);
    order.push_back(TabPage::Audio);
    order.push_back(TabPage::Speed);
    order.push_back(TabPage::Settings);
    // 官方 `setCloudInfo`：首次无云盘项时 `f(ut)` 追加到末尾（已有云盘项才是 `j(size-1, ut)` 替换，
    // 本实现每次会话只设一次，等价追加）。
    if (HasCloudTab()) order.push_back(TabPage::Cloud);
    return order;
  }

  std::wstring TabLabel(TabPage page) const
  {
    switch (page)
    {
    case TabPage::Episode: return L"选集";
    case TabPage::Resolution: return L"分辨率";
    case TabPage::Subtitle: return L"字幕";
    case TabPage::Audio: return L"音频";
    case TabPage::Speed: return SpeedLabel(m_speed);
    case TabPage::Settings: return L"设置";
    case TabPage::Cloud: return CloudTabLabel();
    }
    return {};
  }

  // 官方 `CloudStorageInfoModel.getMaskName()`：STRM 返回空串（纯图标 tab）；
  // 1 字 → `*`；2 字 → `首*`；≥3 字 → `首 + *×min(len-2,3) + 尾`；空 → `*`。
  std::wstring CloudTabLabel() const
  {
    if (!m_cloudInfo.present || m_cloudInfo.isStrm()) return std::wstring();
    const std::wstring raw = Wide(m_cloudInfo.cloudNickName);
    if (raw.empty()) return L"*";
    if (raw.size() == 1) return L"*";
    if (raw.size() == 2) return raw.substr(0, 1) + L"*";
    const size_t stars = std::min<size_t>(raw.size() - 2, 3);
    return raw.substr(0, 1) + std::wstring(stars, L'*') + raw.substr(raw.size() - 1);
  }

  // 云盘 tab 宽度：STRM（遮罩名为空）64；其它 = 12 + 图标 40 + 10 + 文字宽 + 16（下限 64）。
  float CloudTabWidth(TextMetrics& tm) const
  {
    const std::wstring mask = CloudTabLabel();
    if (mask.empty()) return 64.0f;
    const TextStyle style = Text(32.0f, style::textTitle, style::weightBold);
    return std::max(64.0f, 12.0f + 40.0f + 10.0f + tm.MeasureText(mask, style).w + 16.0f);
  }

  // 取播放地址并起播。错误页的「重试」也走这里（官方 `PlayerErrorView` 的
  // retry 回调重新 `play/info`），所以从 OnEnter 里抽出来。
  void StartPlayback(ScreenContext& ctx)
  {
    m_error.clear();
    m_state = PlaybackState::Opening;
    m_openIssued = false;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    // 官方 `PlayerActivity.C()`（PlayerActivity.java:165-218）：把详情页选定的四个 guid
    // 连同 item_guid 一起交给 `play/info`。服务端只在带 `media_guid` 时才采纳
    // `subtitle_guid`/`audio_guid`（实测：只带 item 或 item+sub 会被忽略，回包仍是记忆值），
    // 所以详情页必须把 media_guid 一起带上来。
    // 详情页没给（直接起播、继续观看）就留空，服务端用自己的默认值。
    ui::PlayInfoRequest request;
    request.itemGuid = guid;
    request.mediaGuid = m_prefMediaGuid;
    request.videoGuid = m_prefVideoGuid;
    request.audioGuid = m_prefAudioGuid;
    request.subtitleGuid = m_prefSubtitleGuid;
    // 心跳上报要写回用户这次的选择，不能写回包的值：`play/info` 不持久化，
    // 回包是服务端的旧记忆。官方也是读 `VideoDataController.getSubtitleGuid()`
    // （起播时由 `C0725aU` 用本次请求/回包的 guid 填好），不是直接读 PlayInfoModel。
    const ui::PlayInfoRequest requested = request;
    ctx.vod.GetPlayUrlAsync(request, [this, queue, token, epoch, guid,
                                      requested](ApiResult result, PlayUrl url) {
      queue->Post(0, [this, queue, token, epoch, guid, requested, result,
                      url = std::move(url)]() {
        if (!token->alive || epoch != m_epoch || guid != m_guid) return;
        if (!result.transportOk)
        {
          m_error = "网络不可用";
          m_state = PlaybackState::Error;
          DropPendingPlayForFailedOpen();
          return;
        }
        if (result.code != 0 || url.url.empty())
        {
          m_error = "获取播放地址失败（code=" + std::to_string(result.code) + "）";
          m_state = PlaybackState::Error;
          DropPendingPlayForFailedOpen();
          return;
        }
        m_startMs = url.startMs;
        m_url = url.url;
        m_headers = url.headers;
        m_hasPlayConfig = url.hasPlayConfig;
        m_skipOpeningSec = url.skipOpeningSec;
        m_skipEndingSec = url.skipEndingSec;
        m_playDurationSec = url.durationSec;
        // 进度上报的会话字段优先用本次请求带上去的值：`play/info` 不持久化，
        // 回包是服务端旧记忆；拿回包写心跳等于把用户刚选的轨覆盖回旧值
        // （官方 `PlayerViewModel.v()` 读的是 `VideoDataController.getSubtitleGuid()`，
        // 那个值在起播时已由本次选择填好）。请求里为空的字段才采用回包值。
        // play_link 用相对路径（官方 `buildOriginalLink`），服务端只认这个形态。
        m_record.mediaGuid = !requested.mediaGuid.empty() ? requested.mediaGuid : url.mediaGuid;
        m_record.videoGuid = !requested.videoGuid.empty() ? requested.videoGuid : url.videoGuid;
        m_record.audioGuid = !requested.audioGuid.empty() ? requested.audioGuid : url.audioGuid;
        m_record.subtitleGuid =
            !requested.subtitleGuid.empty() ? requested.subtitleGuid : url.subtitleGuid;
        m_record.directLinkAudioIndex = url.directLinkAudioIndex;
        if (!url.mediaGuid.empty())
          m_record.playLink = "/v/api/v1/media/range/" + url.mediaGuid;
        // play/info 选的媒体文件与 OnEnter 预拉时假设的不同（多文件条目里服务端可能选
        // 第二个文件），就按它的 media_guid 重拉一次档位与字幕轨；相同则复用预拉结果。
        // 【顺序不变量】先把 m_streamsMediaGuid 设成重拉的目标文件，再发请求 ——
        // 三条加载线的回调都以「streams.mediaGuid == m_streamsMediaGuid」为接受条件
        // （否则丢弃），所以预拉无论先到后到都会被挡住、重拉的回包必然被接受，
        // 与网络到达顺序无关。删掉这行前置赋值就退回「先到先得」的竞态（评审 P0-1 同类问题）。
        if (!url.mediaGuid.empty() && url.mediaGuid != m_streamsMediaGuid)
        {
          m_streamsMediaGuid = url.mediaGuid;
          LoadRecordResolution(Host().Context(), m_guid, url.mediaGuid);
          LoadSubtitles(Host().Context(), m_guid, url.mediaGuid);
          LoadAudioTracks(Host().Context(), m_guid, url.mediaGuid);
        }
        else if (m_subtitleLoadFailed)
        {
          m_subtitleLoadFailed = false;
          LoadSubtitles(Host().Context(), m_guid, m_streamsMediaGuid);
        }
        // play/info 给的是直连地址：本会话不是转码会话（切档时 selectQuality 据此选路径）。
        m_transcodeSession = false;
        // issue #95/#97：官方 `PlayerViewModel.q()` 在 play/info 之后按 media_guid 调
        // `/v/api/v1/stream` 决定能不能走云盘直连外链；这里链式发一次，回包后再真正打开。
        // 官方 `q(z=false)` 在 `play/info` 之后发（不是并发），保证 media_guid 是 play/info 选的那个文件。
        const std::string mediaGuidForStream = m_record.mediaGuid;
        // url 原先在 queue->Post 的外层回调里按值传入，这里要再往外传一层：
        // 拷一份给 GetPlayStreamInfoAsync 的回调（不必 move，字符串很短）。
        const PlayUrl playUrl = url;
        MessageQueue* const postQueue = queue;
        Host().Context().vod.GetPlayStreamInfoAsync(
            mediaGuidForStream,
            [this, postQueue, token, epoch, guid, playUrl, requested, mediaGuidForStream](
                ApiResult streamResult, PlayStreamInfo info) {
              postQueue->Post(0, [this, token, epoch, guid, playUrl, requested, mediaGuidForStream,
                                  streamResult, info = std::move(info)]() {
                if (!token->alive || epoch != m_epoch || guid != m_guid) return;
                ApplyStreamInfoAndOpen(Host().Context(), playUrl, streamResult, info,
                                       mediaGuidForStream, requested);
              });
            });
      });
    });
  }

  // 偏好键：`trim_cloud_play_<cloud_storage_type>`（官方 `C2299se.b`，缺省 true）。
  static std::string CloudDirectPrefKey(int cloudStorageType)
  {
    return "trim_cloud_play_" + std::to_string(cloudStorageType);
  }

  // 按 `/v/api/v1/stream` 回包决定起播方式并打开（issue #95/#97）。
  // 直连条件（官方 `Oh0.G` + `C2299se.b`）：`direct_link_qualities` 非空，且 STRM 恒直连、
  // 其他云盘类型看偏好（缺省 true）。`/stream` 失败/旧服务端不支持时静默回退 `media/range`；
  // `-7015`（STRM 无转码权限）按官方 `TrimPlayerView.N` 给专有文案并进错误页（官方 `JL` 的
  // `errorCode == -7015` 分支同样不给 data、直接回错误页文案）。
  void ApplyStreamInfoAndOpen(ScreenContext& ctx, ui::PlayUrl const& url,
                              ApiResult const& streamResult, ui::PlayStreamInfo const& info,
                              std::string const& mediaGuidForStream,
                              ui::PlayInfoRequest const& requested)
  {
    m_cloudInfo = info.cloud;
    m_serverHeaders = info.headers;
    m_directLinkQualities = info.directLinkQualities;
    m_proxyUrl = url.url;
    m_proxyHeaders = url.headers;
    m_directLinkMode = false;
    if (streamResult.transportOk && streamResult.code == -7015)
    {
      m_error = "暂无权限播放此 STRM 文件中的链接。请联系管理员开通权限。";
      m_state = PlaybackState::Error;
      m_openIssued = false;
      return;
    }
    if (streamResult.transportOk && streamResult.code == 0 &&
        !info.directLinkQualities.empty())
    {
      bool direct = info.cloud.isStrm();
      if (!direct && info.cloud.present)
      {
        std::string pref;
        const bool stored = ctx.services.Storage().GetString(
            CloudDirectPrefKey(info.cloud.cloudStorageType), pref);
        direct = !stored || pref != "0";
      }
      if (direct)
      {
        m_directLinkMode = true;
        m_url = info.directLinkQualities.front().url;
        m_headers = info.headers;  // 服务端给的 header；不带本服务端 token/Authx/Cookie
      }
    }
    if (!m_directLinkMode)
    {
      // 现状路径：`media/range` + play/info 的会话头（Authorization + Cookie: mode=relay）。
      // 直连档位保留在 m_directLinkQualities：云盘 tab 要一直在（可随时切回网盘直连）。
      m_url = url.url;
      m_headers = url.headers;
    }
    FnTv::Log("UI 播放：流信息 media=%s cloud=%d(strm=%d) direct=%d 外链档位=%zu 头=%zu",
              mediaGuidForStream.c_str(), info.cloud.cloudStorageType,
              info.cloud.isStrm() ? 1 : 0, m_directLinkMode ? 1 : 0,
              info.directLinkQualities.size(), m_headers.size());
    if (m_directLinkMode) FillQualitiesFromDirectLink();
    // STRM 移除「分辨率」tab：抽屉若已停在分辨率（/stream 回包前默认页），切到第一个可用 tab。
    if (m_cloudInfo.isStrm() && m_drawerTab == TabPage::Resolution)
    {
      const std::vector<TabPage> order = TabOrder();
      if (!order.empty()) m_drawerTab = order.front();
    }
    // 之后沿用原回调里的剩余流程：标题 / 选集 / 片头片尾 / 起播。
    FinishStartWithPlayUrl(ctx, url, requested);
  }

  // 直连模式下把 `direct_link_qualities` 填进分辨率页的档位表（首项 = 原画，官方
  // `setOriginalQuality(true)`）。`play/quality` 是服务端转码档位，直连时不用。
  void FillQualitiesFromDirectLink()
  {
    m_qualities.clear();
    for (const auto& d : m_directLinkQualities)
    {
      PlayQuality q;
      q.resolution = d.resolution;
      q.bitrate = d.bitrate;
      q.progressive = d.progressive;
      q.isM3u8 = d.isM3u8;
      q.url = d.url;
      m_qualities.push_back(std::move(q));
    }
    m_qualityLoaded = true;
    m_qualityLoading = false;
    m_qualityFailed = false;
    RebuildQualityRows();
  }

  // play/info 回包到达后的剩余流程（标题 / 选集 / 片头片尾 / 起播）。从 StartPlayback
  // 原回调里抽出来，`/stream` 回包后由 ApplyStreamInfoAndOpen 调用。
  void FinishStartWithPlayUrl(ScreenContext& ctx, PlayUrl const& url,
                              PlayInfoRequest const& requested)
  {
    // 标题两行按官方 `PlayerMediaInfoView.setMediaInfo`（PlayerMediaInfoView.java:55-110）：
    //   剧集：大标题 = item.tv_title（剧名）；上一行 = [第N季 · ]第N集 · 集名；
    //   非剧集：大标题 = item.title，没有上一行；
    //   直播：没有上一行（官方把 tv_episode 设为 gone）。
    BuildTitleLines(url);
    // 「选集」的唯一判据（官方 `C0839bi.s()`）：`parent_guid` 非空 → 季里的一集，
    // 补 tab、拉同季、默认抽屉页切「选集」。入口参数不参与，空值就是不显示。
    m_seasonGuid = url.parentGuid;
    // 倍速记忆（官方 `KT.a` 载入实体）：拿到 play/info 才能按 parent_guid 决定槽位；
    // 直播不记忆、强制 1.0x（官方 `C0839bi.u()` 的 LiveChannel 判定）。
    LoadSpeedPreference(ctx);
    if (!m_seasonGuid.empty())
    {
      if (!m_epPrefRequested)
      {
        m_epPrefRequested = true;
        LoadEpisodeViewPreference(Host().Context());
      }
      LoadSiblings(Host().Context());
      // 抽屉还没开过才改默认页：用户已经开始操作了就别把他手里的 tab 抽走。
      if (!m_drawerOpen) m_drawerTab = TabPage::Episode;
    }
    // 片头/片尾跳过（官方 `C0839bi.f()` / `h()`）：三个条件缺一不可 ——
    // 设置值 >0（片尾另需 >=3）、片头+片尾不超过「时长−5」、时长未知时按有效处理。
    const int64_t durationMs = static_cast<int64_t>(url.durationSec) * 1000;
    const bool skipValid =
        durationMs <= 0 ||
        static_cast<int64_t>(url.skipOpeningSec + url.skipEndingSec) * 1000 <=
            durationMs - 5000;
    m_skipOpeningMs =
        (skipValid && url.skipOpeningSec > 0) ? static_cast<int64_t>(url.skipOpeningSec) * 1000 : 0;
    m_skipEndingMs =
        (skipValid && url.skipEndingSec >= 3) ? static_cast<int64_t>(url.skipEndingSec) * 1000 : 0;
    m_endSkipRemain = -1.0;
    m_endSkipToasted = false;
    // 起播位置 = max(续播点, 有效片头)（官方 `C0839bi.y(true)`）；`startTimestamp` 本身
    // 已在 services 里做过「看完重播从 0 起」的夹逼。
    const int64_t effectiveStartMs = std::max(url.startMs, m_skipOpeningMs);
    m_startMs = effectiveStartMs;
    // 官方 `TrimPlayerView.java:843-858`：片头生效且就是实际起点时只给一条「已自动跳过片头」，
    // 否则若真有续播点才弹续播提示条（纯跳过片头不弹）。
    if (m_skipOpeningMs > 0 && effectiveStartMs == m_skipOpeningMs)
    {
      Host().ShowToast(L"已自动跳过片头");
      FnTv::Log("UI 播放：自动跳过片头 %d 秒", url.skipOpeningSec);
    }
    else if (url.startMs > 0)
    {
      m_resumeBarVisible = true;
      m_resumeBarRemain = kResumeBarSeconds;
      // 恢复会话（冷启动回播放页）不把焦点交给提示条：用户回来第一下按 A
      // 应当继续播放，而不是「关闭提示条」（提示条 5 s 后自己关）。
      m_resumeFocusPending = !m_pauseOnStartPending;
    }
    m_subtitleGuidFromServer =
        !requested.subtitleGuid.empty() ? requested.subtitleGuid : url.subtitleGuid;
    m_audioGuidFromServer = !requested.audioGuid.empty() ? requested.audioGuid : url.audioGuid;
    const int startAudioIndex = ResolveEmbeddedIndexByGuid(m_audioGuidFromServer, /*audio*/ true);
    m_playInfoArrived = true;
    FnTv::Log("UI 播放：起播选音轨 请求=%s 回包=%s（用 %s）→ 起播音轨号 %d", requested.audioGuid.c_str(),
              url.audioGuid.c_str(), m_audioGuidFromServer.c_str(), startAudioIndex);
    // 播放地址、记住的字幕 guid 已到齐；还缺轨类型时这里只登记等待，不打开播放器。
    // 错误页「重试」续体：之前停在转码档时直接按原档位重建转码会话；失败再退回直连打开。
    if (m_retryResumeQuality > 0)
      ResumeRetryQuality(ctx, startAudioIndex);
    else
      TryOpenPlannedPlayback(ctx, startAudioIndex);
    ApplyServerAudioSelection();
  }

  // 播放页标题两行（官方 `PlayerMediaInfoView.setMediaInfo`，PlayerMediaInfoView.java:55-110）。
  // 数据来自 play/info 的 `item`；入口参数只在回包到达前做占位。
  //   剧集：大标题 = tv_title（剧名）；上一行 = [第N季 · ]第N集 · 集名
  //         （季前缀只在 number_of_seasons > 1 时出现；-1 = 未知季、0 = 特别篇；
  //           集号 -1 = 未知集）。
  //   非剧集：大标题 = item.title，没有上一行。
  //   直播：同非剧集，上一行强制清空（官方把 tv_episode 设为 gone）。
  void BuildTitleLines(PlayUrl const& url)
  {
    // 官方判 `item.type`；services 已按「顶层 type → item.type」合并，值等价。
    // 设置页的「连播」tile 可见性也用它（官方 `C0722aR.Q()`：仅 Episode/Video 显示）。
    m_playType = url.type;
    m_seasonNumber = url.seasonNumber;
    const bool isEpisode = url.type == "Episode";
    const bool isLive = url.type == "LiveChannel";
    // 播放信息面板：官方 `floatInfoView.setVisibility(isOpenPlayDetail() && !isLiveChannel)` ——
    // 直播永不自动显示。开关是全局设置（`VideoGlobalEntity.isOpenPlayDetail`，缺省关），
    // 而 `type` 要等 play/info 回来才知道，所以在这里补一次判定。
    if (isLive) SetInfoPanel(false);
    const std::wstring itemTitle = Wide(url.itemTitle);
    if (isEpisode)
    {
      m_title = Wide(url.tvTitle);
      if (m_title.empty()) m_title = itemTitle;  // 服务端没给 tv_title 时退回集名
      std::wstring line;
      if (url.numberOfSeasons > 1)
      {
        if (url.seasonNumber == -1)
          line += L"未知季";
        else if (url.seasonNumber == 0)
          line += L"特别篇";
        else
          line += L"第 " + std::to_wstring(url.seasonNumber) + L" 季";
        line += L" · ";
      }
      if (url.episodeNumber != -1)
        line += L"第 " + std::to_wstring(url.episodeNumber) + L" 集";
      else
        line += L"未知集";
      if (!line.empty()) line += L" · ";
      line += itemTitle;
      m_episodeLine = std::move(line);
      // 结束页名字用集名（`<集号>.<集名>`），非剧集保持空 → 用大标题。
      m_episodeItemTitle = itemTitle;
      m_episodeNumber = url.episodeNumber;
    }
    else
    {
      m_title = itemTitle.empty() ? m_entryTitle : itemTitle;
      m_episodeLine.clear();
      m_episodeItemTitle.clear();
      m_episodeNumber = -1;
      (void)isLive;  // 直播与非剧集同一分支（官方只额外显示「直播中」徽标，本屏 HUD 未做）
    }
    // 剧名（下一集标题拼接用）：剧集取 tv_title，其它取影片名。
    if (isEpisode && !url.tvTitle.empty()) m_seriesTitle = url.tvTitle;
    FnTv::Log("UI 播放：标题「%s」/「%s」", Narrow(m_title).c_str(),
              Narrow(m_episodeLine).c_str());
  }

  void LoadSiblings(ScreenContext& ctx)
  {
    if (m_seasonGuid.empty()) return;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.GetEpisodesAsync(
        m_seasonGuid,
        [this, queue, token, epoch, season = m_seasonGuid](ApiResult result,
                                                           std::vector<EpisodeItem> eps) {
          queue->Post(0, [this, token, epoch, season, result, eps = std::move(eps)]() {
            if (!token->alive || epoch != m_epoch || season != m_seasonGuid) return;
            if (!result.transportOk || result.code != 0) return;
            m_siblings = std::move(eps);
            // 当前集在季里的下标一律按 guid 反查（官方 `C0839bi.d()` / `C0517Tp` 也按 guid
            // 定位当前集）：入口 index 只对「从详情/选集进」可靠，入口参数已不参与判定。
            const int index = IndexOfSibling(m_guid);
            if (index >= 0) m_currentIndex = index;
            FnTv::Log("UI 播放：同季剧集 %zu 条（下个视频用）", m_siblings.size());
          });
        });
  }

  // 官方 `C0839bi.d()`：在剧集数组里找当前 guid 的下一项；没有就返回空。
  EpisodeItem const* NextEpisode() const
  {
    for (size_t i = 0; i + 1 < m_siblings.size(); ++i)
    {
      if (m_siblings[i].guid == m_guid) return &m_siblings[i + 1];
    }
    return nullptr;
  }

  // 当前集在同季数组里的下标；不在列表里返回 -1（选集网格的默认焦点用）。
  int IndexOfSibling(std::string const& guid) const
  {
    for (size_t i = 0; i < m_siblings.size(); ++i)
    {
      if (m_siblings[i].guid == guid) return static_cast<int>(i);
    }
    return -1;
  }

  // 上报的 resolution/bitrate 取 `stream/list` 的视频流（官方 `VideoDataController` 的
  // resolution 也是档位串，不是 `resolution_type` 的 "4k"）。失败就不带这两个字段，
  // 不阻塞起播。`mediaGuid` 是当前媒体文件（空 = 首个视频流的文件）。
  void LoadRecordResolution(ScreenContext& ctx, std::string const& guid,
                            std::string const& mediaGuid)
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.GetMediaStreamsForMediaAsync(
        guid, mediaGuid,
        [this, queue, token, epoch, guid](ApiResult result, MediaStreams streams) {
          queue->Post(0, [this, token, epoch, guid, result, streams = std::move(streams)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (!result.transportOk || result.code != 0) return;
            // 预拉（按首个文件）与 play/info 后的重拉会并发，晚到的预拉结果不能覆盖
            // 已按正确文件落地的档位。
            if (!m_streamsMediaGuid.empty() && streams.mediaGuid != m_streamsMediaGuid) return;
            if (m_streamsMediaGuid.empty()) m_streamsMediaGuid = streams.mediaGuid;
            m_streams = streams;  // 播放信息面板的列 A/C/D/E 要用
            m_record.resolution = ResolutionTag(streams.videoHeight);
            m_record.bitrate = streams.videoBps;
            // 分辨率页的「原画」档：官方 `C1264gb.e()` 的判据是「等于 qualities 首项」，
            // 这里用 stream/list 的源流高度/码率等价表达（服务端 qualities 首项就是源流）。
            m_originalResolution = m_record.resolution;
            m_originalBitrate = m_record.bitrate;
            FnTv::Log("UI 播放：上报档位 %s / %d bps", m_record.resolution.c_str(),
                      m_record.bitrate);
          });
        });
  }

  // 字幕轨列表（官方 `C0839bi.l` 的简化版）：
  //   · 取 `stream/list` 的 `subtitle_streams`（与 `LoadRecordResolution` 同一接口）；
  //   · 只保留当前媒体文件的轨（官方 `MediaStreamInfoModel.subtitleData(mediaGuid)`）——
  //     多文件条目不过滤就会出现两两重复的「中文 (默认)」；
  //   · 内置在前、外挂在后（官方按 `isExternal` 排序）；
  //   · 「关闭」项不入列表，由 UI 固定补在最前（官方把它插在「添加字幕」后）。
  void LoadSubtitles(ScreenContext& ctx, std::string const& guid, std::string const& mediaGuid)
  {
    // 新请求从清空旧列表开始：换媒体文件后，旧文件已加载/已失败的状态不能让起播规划误用。
    // loadGen 还会挡住旧请求迟到回包（即使它恰好带回同一个 mediaGuid）。
    m_subtitleLoading = true;
    m_subtitlesLoaded = false;
    m_subtitlesForMediaGuid.clear();
    m_subtitleLoadFailed = false;
    m_subtitleTracks.clear();
    const unsigned loadGen = ++m_subtitleLoadGen;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.GetMediaStreamsForMediaAsync(
        guid, mediaGuid,
        [this, queue, token, epoch, guid, mediaGuid, loadGen](ApiResult result,
                                                              MediaStreams streams) {
          queue->Post(0, [this, token, epoch, guid, mediaGuid, loadGen, result,
                          streams = std::move(streams)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (loadGen != m_subtitleLoadGen) return;
            if (!result.transportOk || result.code != 0)
            {
              m_subtitleLoading = false;
              m_subtitlesLoaded = false;
              m_subtitlesForMediaGuid.clear();
              m_subtitleLoadFailed = true;
              MaybeResolveInitialSubtitle();
              return;
            }
            // 预拉（按首个文件）与 play/info 后的重拉会并发：晚到的预拉结果不能覆盖
            // 已按正确文件落地的字幕轨（判定键与 `LoadRecordResolution` 共用）。
            if ((!mediaGuid.empty() && streams.mediaGuid != mediaGuid) ||
                (!m_streamsMediaGuid.empty() && streams.mediaGuid != m_streamsMediaGuid))
            {
              FnTv::Log("UI 播放：丢弃不属于目标媒体的字幕列表（请求=%s 回包=%s 目标=%s）",
                        mediaGuid.c_str(), streams.mediaGuid.c_str(), m_streamsMediaGuid.c_str());
              m_subtitleLoading = false;
              m_subtitleLoadFailed = true;
              MaybeResolveInitialSubtitle();
              return;
            }
            if (m_streamsMediaGuid.empty()) m_streamsMediaGuid = streams.mediaGuid;
            m_streams = streams;  // 播放信息面板的列 A/C/D/E 要用
            m_subtitleLoading = false;
            // `StreamOption` 只带显示信息，字幕轨的完整字段要另取。这里用
            // `subtitleOptions` 的 guid 回填最小可用集（index 由下面的单独请求补）。
            m_subtitleTracks.clear();
            for (auto const& option : streams.subtitleOptions)
            {
              SubtitleTrack track;
              track.guid = option.guid;
              // `option.label` 是语言（VodApi 已按官方口径取 language，不是 title）。
              track.language = option.label;
              // `option.detail` 是纯格式名（srt/ass/sup…），外挂下载要用它拼文件名。
              track.format = option.detail;
              // 服务端 title 单独留着，供右侧说明拼在 format 后面（官方 `CS.java:448-484`）。
              track.title = option.title;
              track.index = option.index;
              track.isExternal = option.isExternal;
              track.isDefault = option.isDefault;
              // 图像轨判定（官方 `SubtitleStream.isPgs()`：codec 命中或 is_bitmap）：
              // 调整页/偏移/长按删除都读 `track.isPgs`，不回填就整条门控失效。
              track.codecName = option.codecName;
              track.isBitmap = option.isBitmap;
              track.isPgs = track.codecName == "hdmv_pgs_subtitle" || track.isBitmap;
              m_subtitleTracks.push_back(std::move(track));
            }
            // 内置在前、外挂在后（官方 `C0897cP` case 7 按 isExternal 排序）。
            std::stable_sort(m_subtitleTracks.begin(), m_subtitleTracks.end(),
                             [](SubtitleTrack const& a, SubtitleTrack const& b) {
                               return !a.isExternal && b.isExternal;
                             });
            m_subtitlesLoaded = true;
            m_subtitlesForMediaGuid = streams.mediaGuid;
            m_subtitleLoadFailed = false;
            // 列表只更新数据目录；选中态由 Coordinator 按稳定 guid/轨号解析，行号不参与所有权。
            MaybeResolveInitialSubtitle();
            FnTv::Log("UI 播放：字幕轨 %zu 条，%s", m_subtitleTracks.size(),
                      m_subtitle.DebugString().c_str());
          });
        });
  }

  // 音频轨列表（官方 `C0839bi.l()` 的音频分支 + `C1488j8.Q()`）：
  //   · 取 `stream/list` 的 `audio_streams`（与字幕同一次请求）；
  //   · 只保留当前媒体文件的轨（官方 `MediaStreamInfoModel.audioData(mediaGuid)` 同规则）；
  //   · 不排序、无「关闭」项（官方按服务端顺序直出）。
  // 选中态：`isSelected` → `audio_guid` → 第一条（`C1488j8.java:56-79`）。
  // 直连非原画的 `direct_link_audio_streams` 分支本服务端不可达，不做。
  void LoadAudioTracks(ScreenContext& ctx, std::string const& guid, std::string const& mediaGuid)
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.GetMediaStreamsForMediaAsync(
        guid, mediaGuid,
        [this, queue, token, epoch, guid](ApiResult result, MediaStreams streams) {
          queue->Post(0, [this, token, epoch, guid, result, streams = std::move(streams)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (!result.transportOk || result.code != 0) return;
            if (!m_streamsMediaGuid.empty() && streams.mediaGuid != m_streamsMediaGuid) return;
            if (m_streamsMediaGuid.empty()) m_streamsMediaGuid = streams.mediaGuid;
            m_streams = streams;  // 播放信息面板的列 A/C/D/E 要用
            m_audioTracks = streams.audioOptions;
            m_audioLoaded = true;
            // 同字幕：用户已手选过就按 guid 重定位，否则回 -1 交给回包规则（评审 P1-2）。
            const int prevSelected = m_audioSelected;
            const std::string prevGuid =
                (m_audioUserPicked && prevSelected >= 0 &&
                 prevSelected < static_cast<int>(m_prevAudioTracks.size()))
                    ? m_prevAudioTracks[static_cast<size_t>(prevSelected)].guid
                    : std::string();
            m_audioSelected = -1;
            if (!prevGuid.empty())
            {
              for (size_t i = 0; i < m_audioTracks.size(); ++i)
                if (m_audioTracks[i].guid == prevGuid)
                {
                  m_audioSelected = static_cast<int>(i);
                  break;
                }
            }
            m_prevAudioTracks = m_audioTracks;
            ApplyServerAudioSelection();
            FnTv::Log("UI 播放：音频轨 %zu 条，选中 %d", m_audioTracks.size(), m_audioSelected);
          });
        });
  }

  // 起播选音轨（官方 `C0839bi.a()` + `TrimPlayerView` case 3 → `setAudio(item)`）：
  //   · 回包 `audio_guid` 非空 → 按 guid 找轨；
  //   · 找不到 → 第一条 `is_default`；
  //   · 再找不到 → 第一条。
  // 两条异步线（轨列表 / play/info 回包）到齐才执行；用户手动选过就不再覆盖。
  void ApplyServerAudioSelection()
  {
    if (!m_playInfoArrived || !m_audioLoaded || m_audioUserPicked) return;
    if (m_audioTracks.empty()) return;
    int index = -1;
    if (!m_audioGuidFromServer.empty())
    {
      for (size_t i = 0; i < m_audioTracks.size(); ++i)
      {
        if (m_audioTracks[i].guid == m_audioGuidFromServer)
        {
          index = static_cast<int>(i);
          break;
        }
      }
    }
    if (index < 0)
    {
      for (size_t i = 0; i < m_audioTracks.size(); ++i)
      {
        if (m_audioTracks[i].isDefault)
        {
          index = static_cast<int>(i);
          break;
        }
      }
    }
    if (index < 0) index = 0;
    m_audioSelected = index;
    const StreamOption& track = m_audioTracks[static_cast<size_t>(index)];
    // 只改 audioGuid：`direct_link_audio_index` 在官方心跳里取的是 play/info 的
    // `PlayInfoModel.directLinkAudioIndex`（`PlayerViewModel.v`），客户端切轨不写它。
    m_record.audioGuid = track.guid;
    FnTv::Log("UI 播放：按回包选音轨 guid=%s → 轨 %d（内嵌号 %d）", m_audioGuidFromServer.c_str(),
              index, track.index);
    // 直连播放：客户端切轨。转码会话的新会话已由服务端按 audio_guid 出流，不用再切。
    if (track.index >= 0 && !m_transcodeSession)
      Host().Context().playback.SelectAudio(track.index);
  }

  // 官方 `PlayerActivity.F(AudioStream)` 的 A/C 两支（B 支本服务端不可达）：
  //   · 直连（原画）→ 纯客户端 `selectTrack(index)`（播放层关流→开流→trickplay seek 回位）；
  //   · 转码会话 → `media/p` + `resetAudio`，成功后同 URL 重开并 seek 回原位。
  void SelectAudio(int index)
  {
    if (index < 0 || index >= static_cast<int>(m_audioTracks.size())) return;
    if (m_audioBusy) return;
    if (index == m_audioSelected) return;  // 官方 `Intrinsics.areEqual(j0, item)` 去重
    const StreamOption track = m_audioTracks[static_cast<size_t>(index)];
    const int prevIndex = m_audioSelected;
    m_audioUserPicked = true;
    m_audioSelected = index;
    m_record.audioGuid = track.guid;

    if (m_transcodeSession && !m_record.playLink.empty())
    {
      const int64_t keepMs = std::max<int64_t>(0, m_positionMs);
      auto token = m_token;
      const unsigned epoch = m_epoch;
      MessageQueue* queue = &Host().Messages();
      const std::string guid = m_guid;
      m_audioBusy = true;
      Host().Context().vod.ResetAudioAsync(
          m_record.playLink, keepMs, track.index,
          [this, queue, token, epoch, guid, index, prevIndex, keepMs](ApiResult result,
                                                                      SubtitleResetResult reset) {
            queue->Post(0, [this, token, epoch, guid, index, prevIndex, keepMs, result, reset]() {
              // 【不能碰已析构的屏】闭包捕获裸 this，屏 Pop 后会在帧末 DrainRetired 析构；
              // 所有异步续体都先查 token->alive 再碰 this，这里不能例外。
              if (!token->alive) return;
              // 【busy 清零放在 epoch/guid 检查之前】epoch/guid 变了说明本屏已换了会话，
              // 但屏幕还活着、这次请求的 busy 必须解除，否则切换按钮永久失灵（评审 P2-1）。
              // 要防的是「切集/重进后旧请求回包」卡住 busy；队列满把消息挤掉时闭包
              // 根本不会执行，不是这里能解决的。
              m_audioBusy = false;
              if (epoch != m_epoch || guid != m_guid) return;
              if (!result.transportOk)
              {
                Host().ShowToast(L"网络不可用");
                RevertAudioPick(prevIndex);
                return;
              }
              // 官方 `C0999dU` 的成功回调把 updateM3U8 强制覆盖成 TRUE 再重载
              // （`ResetMediaModel.copy$default(..., Boolean.TRUE, ...)`），不按服务端原值分支。
              if (!reset.ok)
              {
                Host().ShowToast(L"切换音频失败");
                FnTv::Log("UI 播放：resetAudio 失败（code=%d idx=%d）", result.code, index);
                RevertAudioPick(prevIndex);
                return;
              }
              FnTv::Log("UI 播放：resetAudio succ（idx=%d updateM3u8=%d），重读清单", index,
                        reset.updateM3u8 ? 1 : 0);
              // 服务端重写了清单；播放器要重读一遍（ffmpeg 不做热重载）。与官方
              // `setVideoPath` 同 URL 分支一致：整体重置 + 同 URL 重开 + seek 回原位。
              PrepareReopen(keepMs);
              Host().Context().playback.CloseAsync();
              ReopenManagedPlayback(keepMs);
            });
          });
      return;
    }

    if (track.index >= 0)
    {
      // 【反馈时序】桥只把命令投到 worker、立即返回，是否受理要到 worker 上才知道
      // （评审 P1-3）。所以这里不承诺「已切换」，等播放层预览体现轨道变化；
      // 找不到轨（index 非法）时 worker 会记日志，用户仍可改选其他轨。
      Host().Context().playback.SelectAudio(track.index);
      Host().ShowToast(L"正在切换音频");
    }
    else
      Host().ShowToast(L"该音轨没有内嵌轨道号");
  }

  // 转码切换失败时回到之前的选中项（音频 guid 一并回退，别让心跳带上没生效的轨）。
  void RevertAudioPick(int prevIndex)
  {
    if (prevIndex < 0 || prevIndex >= static_cast<int>(m_audioTracks.size())) return;
    m_audioSelected = prevIndex;
    m_record.audioGuid = m_audioTracks[static_cast<size_t>(prevIndex)].guid;
  }

  // 外挂格式白名单（判据在 `SubtitleGate.h`，供自测直接验证）。
  static bool IsTextSubtitleFormat(SubtitleTrack const& track)
  {
    return ui::IsSupportedTextSubtitleFormat(track.format);
  }

  // 转码会话的内置字幕能不能显示。
  // 【收敛点】转码档的字幕由服务端出 WebVTT（`preset.m3u8` 的 `EXT-X-MEDIA:TYPE=SUBTITLES`），
  // 播放层已接 WebVTT 处理器（`OverlayCodecWebVTT`），能正常显示 —— 所以这里返回 true。
  // 留成一个函数而不是删掉判据：若某台服务端的 HLS 不带字幕流，只改这一处即可退回判否。
  bool TranscodeSubtitlePlayable() const { return true; }

  // 本地能力闸门：这条轨在当前会话里能不能显示。判否时不落勾、不写进度上报。
  // 与官方不同：官方不做选轨前判定（靠服务端 errno 事后 toast），我们本地能判就本地判。
  bool JudgedUnplayable(SubtitleTrack const& track) const
  {
    if (track.isExternal)
      return !IsTextSubtitleFormat(track);  // 外挂：格式不支持，避免白下载
    // 内置轨：转码会话按上面收敛点的能力判；直连一律交给播放层，失败走回执。
    return !TranscodeSubtitlePlayable() && m_transcodeSession;
  }

  static ui::SubtitleTarget SubtitleTargetForTrack(SubtitleTrack const& track)
  {
    ui::SubtitleTarget t;
    if (track.isExternal)
    {
      t.kind = ui::SubtitleTargetKind::External;
      t.guid = track.guid;
      t.format = track.format;
    }
    else
    {
      t.kind = ui::SubtitleTargetKind::Embedded;
      t.guid = track.guid;
      t.streamId = track.index;
    }
    return t;
  }

  static bool SameSubtitleTarget(ui::SubtitleTarget const& a, ui::SubtitleTarget const& b)
  {
    if (a.kind != b.kind) return false;
    if (a.kind == ui::SubtitleTargetKind::Closed) return true;
    if (a.kind == ui::SubtitleTargetKind::External) return a.guid == b.guid;
    if (a.kind == ui::SubtitleTargetKind::Embedded)
      return !a.guid.empty() || !b.guid.empty() ? a.guid == b.guid : a.streamId == b.streamId;
    return false;
  }

  int FindSubtitleTrackIndex(ui::SubtitleTarget const& target) const
  {
    for (size_t i = 0; i < m_subtitleTracks.size(); ++i)
    {
      const SubtitleTrack& t = m_subtitleTracks[i];
      if (target.kind == ui::SubtitleTargetKind::External && t.isExternal &&
          t.guid == target.guid)
        return static_cast<int>(i);
      if (target.kind == ui::SubtitleTargetKind::Embedded && !t.isExternal)
      {
        if (!target.guid.empty() && t.guid == target.guid) return static_cast<int>(i);
        if (target.guid.empty() && t.index == target.streamId) return static_cast<int>(i);
      }
    }
    return -1;
  }

  int SubtitleDisplayIndex() const
  {
    const ui::SubtitleSnapshot s = m_subtitle.Snapshot();
    const ui::SubtitleTarget& target = s.pending ? s.pendingTarget : s.applied;
    return FindSubtitleTrackIndex(target);
  }

  bool SubtitleDisplayVisible() const
  {
    const ui::SubtitleSnapshot s = m_subtitle.Snapshot();
    const ui::SubtitleTarget& target = s.pending ? s.pendingTarget : s.applied;
    return target.kind == ui::SubtitleTargetKind::Embedded ||
           target.kind == ui::SubtitleTargetKind::External ||
           target.kind == ui::SubtitleTargetKind::Auto;
  }

  void SyncSubtitleRecordFromCoordinator()
  {
    const ui::SubtitleTarget applied = m_subtitle.Snapshot().applied;
    if (applied.kind == ui::SubtitleTargetKind::Closed)
      m_record.subtitleGuid = kCloseSubtitleGuid;
    else if (!applied.guid.empty())
      m_record.subtitleGuid = applied.guid;
  }

  // 记住每个已发意图请求的目标；旧意图即使被新意图取代，仍可能已经真实生效，
  // 回执要用它同步 applied（但绝不能拿它完成当前 pending）。
  ui::SubtitleTarget SubtitleTargetForOp(uint64_t op, ui::SubtitleTarget const& fallback) const
  {
    auto it = m_subtitleOps.find(op);
    return it == m_subtitleOps.end() ? fallback : it->second;
  }

  ui::SubtitleTarget ResolveActualSubtitleTarget(uint64_t op, int index,
                                                  ui::SubtitleTarget const& fallback) const
  {
    if (index == -1) return ui::SubtitleTarget::Closed();
    if (index == -2)
    {
      ui::SubtitleTarget target = SubtitleTargetForOp(op, fallback);
      if (target.kind == ui::SubtitleTargetKind::External) return target;
      // 老接口没有意图上下文时，仍以外挂类型作为可识别结果。
      target.kind = ui::SubtitleTargetKind::External;
      return target;
    }
    for (const auto& t : m_subtitleTracks)
    {
      if (!t.isExternal && t.index == index) return SubtitleTargetForTrack(t);
    }
    ui::SubtitleTarget target = SubtitleTargetForOp(op, fallback);
    if (target.kind == ui::SubtitleTargetKind::Auto)
    {
      // Auto 没有服务端轨号：Auto 选中 HLS 合成流时回执的是 demux 内部号（9000+），
      // 不能顶替列表轨号。保持 Auto 本身，重开/换档时继续按候选动态兜底。
      return target;
    }
    if (target.kind == ui::SubtitleTargetKind::Embedded)
    {
      target.streamId = index;
      return target;
    }
    ui::SubtitleTarget embedded;
    embedded.kind = ui::SubtitleTargetKind::Embedded;
    embedded.streamId = index;
    return embedded;
  }

  uint64_t SetSubtitleDesired(ui::SubtitleTarget target)
  {
    const uint64_t op = m_subtitle.SetDesired(target);
    m_subtitleOps[op] = target;
    const ui::SubtitleSnapshot snap = m_subtitle.Snapshot();
    if (snap.sessionId != 0)
      Host().Context().playback.SupersedeSubtitle(snap.sessionId, op);
    return op;
  }

  // 所有实际打开播放器的入口（首次、失效重开、换档、切转码音轨）都从这里走：
  // 会话号由桥分配并立即激活，Coordinator 只接收它；再以 Disabled 托管打开。
  bool OpenManagedPlayback(int64_t startMs, int audioIndex)
  {
    auto& playback = Host().Context().playback;
    const uint64_t session = playback.BeginPlaybackSession();
    if (session == 0) return false;
    // 新会话 = 流还没就绪：加载转圈的条件里 `!m_mediaReady` 这一半从这里起算，
    // 直到播放层 OnPlaybackReady 回执（AVStarted：解封装 + 首组流同步）才清。
    m_mediaReady = false;
    m_caching = false;
    m_loadingAngle = 0.0f;
    m_subtitle.BeginPlayback(session);
    m_subtitleOps.clear();
    const ui::SubtitleSnapshot beginSnap = m_subtitle.Snapshot();
    if (beginSnap.pending)
    {
      m_subtitleOps[beginSnap.pendingOpId] = beginSnap.pendingTarget;
      playback.SupersedeSubtitle(session, beginSnap.pendingOpId);
    }
    m_subtitleResetInFlight = 0;
    m_subtitleResetOp = 0;
    m_subtitleFallbackTried = false;
    m_subtitleUserPickedThisSession = false;
    m_openIssued = true;
    FnTv::Log("UI 播放：托管打开 sid=%llu（%s）", static_cast<unsigned long long>(session),
              m_subtitle.DebugString().c_str());
    if (!playback.OpenAsync(m_url, m_headers, startMs, session, ui::SubtitleStartMode::Disabled, -1,
                            audioIndex, m_directLinkMode))
    {
      m_openIssued = false;
      m_subtitle.EndPlayback();
      return false;
    }
    // 倍速恢复（对齐官方 STATE_PREPARED 的应用时机）：必须等 OpenAsync 把 DoOpen 投到 worker
    // 之后再发 —— OpenFile 会把倍速清回 1.0，提前发会被清掉；这条 SetSpeed 排在 DoOpen 之后，
    // 流未就绪时记进 CVideoPlayer 的 m_pendingSpeed，CanSeek 打开后由 UpdatePlayState 补发。
    if (std::abs(m_speed - 1.0f) > 0.001f) playback.SetSpeed(m_speed);
    MaybeResolveInitialSubtitle();
    PumpSubtitleActions();
    return true;
  }

  std::string ExternalSubtitleFileNameFor(ui::SubtitleTarget const& target) const
  {
    std::string ext = target.format.empty() ? "srt" : target.format;
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return "sub-" + target.guid + "." + ext;
  }

  // 字幕列表与 play/info 回来后才决定首次期望。列表失败不拦视频：交给 Auto 兜底；
  // 记住的 guid 不在当前媒体列表里则回退默认并提示，绝不把失效 guid 当已生效。
  void MaybeResolveInitialSubtitle()
  {
    const ui::SubtitleSnapshot snap = m_subtitle.Snapshot();
    if (!m_playInfoArrived || m_openIssued == false || m_subtitleUserPickedThisSession ||
        snap.desired.kind != ui::SubtitleTargetKind::None)
      return;
    const bool listCurrent = m_subtitlesLoaded && !m_subtitlesForMediaGuid.empty() &&
                             (m_streamsMediaGuid.empty() ||
                              m_subtitlesForMediaGuid == m_streamsMediaGuid);
    if (!listCurrent && !m_subtitleLoadFailed) return; // 还在路上

    ui::SubtitleTarget chosen; // None = 尚未决定，由后面的规则解析
    bool notifyBadMemory = false;
    if (m_subtitleLoadFailed || !listCurrent)
    {
      // 轨列表不可用：候选无法校验，一并丢弃（避免残留在下一次重试规划时被采用）。
      m_sessionSubtitleChoice.clear();
      chosen = ui::SubtitleTarget::Auto();
      FnTv::Log("UI 播放：字幕信息不可用（wanted=%s）→ Auto 兜底",
                m_subtitleGuidFromServer.c_str());
    }
    else
    {
      // 会话字幕覆盖候选（入口只存了非哨兵 guid）：按当前轨列表校验，命中才作为
      // 起播期望，否则忽略并回到服务端记忆/默认规则（issue #58 第 3 条）。
      std::string wanted = m_subtitleGuidFromServer;
      if (!m_sessionSubtitleChoice.empty())
      {
        bool known = false;
        for (const auto& track : m_subtitleTracks)
          if (track.guid == m_sessionSubtitleChoice)
          {
            known = true;
            break;
          }
        if (known)
          wanted = m_sessionSubtitleChoice;
        else
          FnTv::Log("UI 播放：会话字幕覆盖 %s 不在当前轨列表，忽略",
                    m_sessionSubtitleChoice.c_str());
      }
      m_sessionSubtitleChoice.clear();
      if (wanted == kCloseSubtitleGuid)
      {
        chosen = ui::SubtitleTarget::Closed();
      }
      else
      {
        int found = -1;
        if (!wanted.empty())
        {
          for (size_t i = 0; i < m_subtitleTracks.size(); ++i)
            if (m_subtitleTracks[i].guid == wanted)
            {
              found = static_cast<int>(i);
              break;
            }
        }
        if (found >= 0)
        {
          const SubtitleTrack& t = m_subtitleTracks[static_cast<size_t>(found)];
          if (t.isExternal)
            chosen = SubtitleTargetForTrack(t);
          else if (t.index >= 0)
            chosen = SubtitleTargetForTrack(t);
          else
          {
            FnTv::Log("UI 播放：记住的字幕轨 guid=%s 没有内嵌轨号 → 回退默认", wanted.c_str());
            found = -1;
          }
        }
        if (chosen.kind == ui::SubtitleTargetKind::None)
        {
          if (!wanted.empty() && found < 0)
          {
            notifyBadMemory = true;
            FnTv::Log("UI 播放：记住的字幕轨 guid=%s 不在当前列表（media=%s）→ 回退默认",
                      wanted.c_str(), m_subtitlesForMediaGuid.c_str());
          }
          const int fallback = DefaultSubtitleIndex();
          if (fallback >= 0 && fallback < static_cast<int>(m_subtitleTracks.size()))
            chosen = SubtitleTargetForTrack(m_subtitleTracks[static_cast<size_t>(fallback)]);
          else
            chosen = (!wanted.empty() && wanted != kCloseSubtitleGuid)
                         ? ui::SubtitleTarget::Closed()
                         : ui::SubtitleTarget::Closed();
        }
      }
    }
    if (chosen.kind == ui::SubtitleTargetKind::None) chosen = ui::SubtitleTarget::Closed();
    SetSubtitleDesired(chosen);
    if (notifyBadMemory) Host().ShowToast(L"记住的字幕轨不可用，已切换默认字幕");
    FnTv::Log("UI 播放：起播字幕意图 resolved（%s）", m_subtitle.DebugString().c_str());
    PumpSubtitleActions();
  }

  void DispatchSubtitleApply(ui::SubtitleTarget const& target, uint64_t op,
                             std::string const& path)
  {
    if (!m_subtitle.MarkStage(op, ui::SubtitleStage::Applying)) return;
    const ui::SubtitleSnapshot snap = m_subtitle.Snapshot();
    ui::SubtitleCommand cmd;
    cmd.sessionId = snap.sessionId;
    cmd.seq = snap.seq;
    cmd.opId = op;
    if (target.kind == ui::SubtitleTargetKind::Closed)
      cmd.kind = ui::SubtitleCommandKind::Close;
    else if (target.kind == ui::SubtitleTargetKind::Embedded)
    {
      cmd.kind = ui::SubtitleCommandKind::Embedded;
      cmd.streamId = target.streamId;
    }
    else if (target.kind == ui::SubtitleTargetKind::External)
    {
      cmd.kind = ui::SubtitleCommandKind::External;
      cmd.path = path;
    }
    else
      cmd.kind = ui::SubtitleCommandKind::Auto;
    FnTv::Log("UI 播放：下发字幕命令 op=%llu seq=%llu kind=%d stream=%d path=%s",
              static_cast<unsigned long long>(op),
              static_cast<unsigned long long>(cmd.seq), static_cast<int>(cmd.kind),
              cmd.streamId, cmd.path.c_str());
    Host().Context().playback.ApplySubtitle(cmd);
  }

  void StartSubtitleDownload(ui::SubtitleTarget const& target, uint64_t op)
  {
    const std::string fileName = ExternalSubtitleFileNameFor(target);
    if (target.guid.empty())
    {
      HandleSubtitleFailure(op, "外挂字幕没有 guid", L"字幕下载失败，请重试");
      return;
    }
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    Host().ShowToast(L"正在下载外挂字幕…");
    FnTv::Log("UI 播放：开始下载外挂字幕 op=%llu guid=%s",
              static_cast<unsigned long long>(op), target.guid.c_str());
    Host().Context().vod.FetchSubtitleFileAsync(
        target.guid, [this, queue, token, epoch, guid, op, target, fileName](
                         ApiResult result, std::vector<uint8_t> bytes) {
          queue->Post(0, [this, token, epoch, guid, op, target, fileName, result,
                          bytes = std::move(bytes)]() {
            if (!token->alive || epoch != m_epoch) return;
            // 跨视频/切集（guid 已变）：迟到回包直接丢弃，不落盘也不提示 —— 那是别的
            // 视频的字幕，缓存下来只会占空间。同一视频里选择已变时才只落盘缓存（下次
            // 选中即命中），失败静默丢弃，不弹提示也不回滚当前新的选择（issue #53）。
            if (guid != m_guid) return;
            const bool stale = !m_subtitle.IsCurrent(op);
            if (!result.transportOk || result.code != 0 || bytes.empty())
            {
              if (stale)
              {
                FnTv::Log("UI 播放：丢弃过期外挂下载失败回包 op=%llu（当前 %llu）",
                          static_cast<unsigned long long>(op),
                          static_cast<unsigned long long>(m_subtitle.CurrentOp()));
                return;
              }
              FnTv::Log("UI 播放：外挂字幕下载失败（op=%llu code=%d，%zu 字节）",
                        static_cast<unsigned long long>(op), result.code, bytes.size());
              Host().ShowToast(L"字幕下载失败，请重试");
              HandleSubtitleFailure(op, "外挂字幕下载失败", L"");
              return;
            }
            if (!Host().Context().services.Storage().WriteFileBinary(fileName, bytes))
            {
              if (stale) return;
              Host().ShowToast(L"字幕写入失败");
              HandleSubtitleFailure(op, "外挂字幕写入失败", L"");
              return;
            }
            if (stale)
            {
              FnTv::Log("UI 播放：外挂字幕已落盘但选择已变，仅缓存 op=%llu file=%s",
                        static_cast<unsigned long long>(op), fileName.c_str());
              return;
            }
            const std::string folder = Host().Context().services.Storage().LocalFolderPath();
            if (folder.empty())
            {
              HandleSubtitleFailure(op, "无法定位本地目录", L"无法定位本地目录，字幕未能加载");
              return;
            }
            FnTv::Log("UI 播放：外挂字幕已落盘 op=%llu file=%s，交播放层安装",
                      static_cast<unsigned long long>(op), fileName.c_str());
            DispatchSubtitleApply(target, op, folder + "\\" + fileName);
          });
        });
  }

  void StartTranscodeSubtitleReset(ui::SubtitleTarget const& target, uint64_t op)
  {
    if (!m_subtitle.MarkStage(op, ui::SubtitleStage::Resetting)) return;
    m_subtitleResetInFlight = op;
    const int64_t keepMs = std::max<int64_t>(0, m_positionMs);
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    const int streamId = target.streamId;
    Host().Context().vod.ResetSubtitleAsync(
        m_record.playLink, keepMs, streamId,
        [this, queue, token, epoch, guid, op, streamId, target](ApiResult result,
                                                                 SubtitleResetResult reset) {
          queue->Post(0, [this, token, epoch, guid, op, streamId, target, result, reset]() {
            if (!token->alive) return;
            if (m_subtitleResetInFlight == op) m_subtitleResetInFlight = 0;
            if (epoch != m_epoch || guid != m_guid) return;
            if (!m_subtitle.IsCurrent(op))
            {
              FnTv::Log("UI 播放：丢弃过期 resetSubtitle 回包 op=%llu（当前 %llu）",
                        static_cast<unsigned long long>(op),
                        static_cast<unsigned long long>(m_subtitle.CurrentOp()));
              PumpSubtitleActions();
              return;
            }
            if (!result.transportOk)
            {
              HandleSubtitleFailure(op, "resetSubtitle 网络不可用", L"网络不可用");
              return;
            }
            if (!reset.ok)
            {
              Host().ShowToast(result.code == 68157448 ? L"所选字幕解码失败，请切换其他字幕"
                                                       : L"切换字幕失败");
              FnTv::Log("UI 播放：resetSubtitle 失败（op=%llu code=%d idx=%d）",
                        static_cast<unsigned long long>(op), result.code, streamId);
              HandleSubtitleFailure(op, "resetSubtitle 被服务端拒绝", L"");
              return;
            }
            FnTv::Log("UI 播放：resetSubtitle 成功 op=%llu idx=%d updateM3u8=%d，重开 HLS 字幕旁路流",
                      static_cast<unsigned long long>(op), streamId, reset.updateM3u8 ? 1 : 0);
            if (m_subtitleResetOp == op) m_subtitleResetOp = 0;
            DispatchSubtitleApply(target, op, {});
          });
        });
  }

  // 字幕适配层只按 Coordinator 快照推进当前 pending；不直接改选中态/记录。
  // 不在这里等 mediaReady：播放层会把早到的内置/关闭命令暂存到 demuxer 打开后、
  // 在每个包进入前消费，避免等 AVStarted 期间把小文件的前几段字幕包读丢。
  void PumpSubtitleActions()
  {
    const ui::SubtitleSnapshot s = m_subtitle.Snapshot();
    if (!s.pending || s.stage != ui::SubtitleStage::Queued) return;
    const uint64_t op = s.pendingOpId;
    const ui::SubtitleTarget target = s.pendingTarget;
    if (target.kind == ui::SubtitleTargetKind::Closed ||
        target.kind == ui::SubtitleTargetKind::Auto)
    {
      DispatchSubtitleApply(target, op, {});
      return;
    }
    if (target.kind == ui::SubtitleTargetKind::Embedded)
    {
      if (!target.guid.empty() || target.streamId >= 0)
      {
        // 只有用户在当前转码会话里改选内置轨时才需要 resetSubtitle；重开/切档时
        // 服务端会话已带了同一 subtitle_guid，直接重开 HLS 旁路即可。
        if (m_transcodeSession && !m_record.playLink.empty() && m_subtitleResetOp == op)
        {
          if (m_subtitleResetInFlight != 0) return; // 等旧 reset 回包，再按最新意图发
          StartTranscodeSubtitleReset(target, op);
        }
        else
          DispatchSubtitleApply(target, op, {});
      }
      else
        HandleSubtitleFailure(op, "内嵌字幕没有有效轨号", L"该字幕没有内嵌轨道号");
      return;
    }
    if (target.kind == ui::SubtitleTargetKind::External)
    {
      const std::string fileName = ExternalSubtitleFileNameFor(target);
      std::string existing;
      const bool cached = Host().Context().services.Storage().ReadFile(fileName, existing) &&
                          !existing.empty();
      if (cached)
      {
        const std::string folder = Host().Context().services.Storage().LocalFolderPath();
        if (folder.empty())
        {
          HandleSubtitleFailure(op, "无法定位本地目录", L"无法定位本地目录，字幕未能加载");
          return;
        }
        FnTv::Log("UI 播放：外挂缓存命中 op=%llu file=%s",
                  static_cast<unsigned long long>(op), fileName.c_str());
        DispatchSubtitleApply(target, op, folder + "\\" + fileName);
      }
      else
      {
        if (!m_subtitle.MarkStage(op, ui::SubtitleStage::Downloading)) return;
        StartSubtitleDownload(target, op);
      }
    }
  }

  int DefaultSubtitleIndexExcluding(ui::SubtitleTarget const& excluded) const
  {
    for (size_t i = 0; i < m_subtitleTracks.size(); ++i)
    {
      const auto& t = m_subtitleTracks[i];
      if (t.isDefault && !t.isExternal && t.index >= 0 && !JudgedUnplayable(t) &&
          !SameSubtitleTarget(SubtitleTargetForTrack(t), excluded))
        return static_cast<int>(i);
    }
    for (size_t i = 0; i < m_subtitleTracks.size(); ++i)
    {
      const auto& t = m_subtitleTracks[i];
      if (!t.isExternal && t.index >= 0 && !JudgedUnplayable(t) &&
          !SameSubtitleTarget(SubtitleTargetForTrack(t), excluded))
        return static_cast<int>(i);
    }
    return -1;
  }

  void TrySubtitleFallback(ui::SubtitleTarget const& failed)
  {
    if (m_subtitleUserPickedThisSession) return;
    const int fallback = DefaultSubtitleIndexExcluding(failed);
    if (fallback < 0 || fallback >= static_cast<int>(m_subtitleTracks.size())) return;
    const ui::SubtitleTarget target = SubtitleTargetForTrack(m_subtitleTracks[static_cast<size_t>(fallback)]);
    const uint64_t op = SetSubtitleDesired(target);
    m_subtitleFallbackTried = true;
    if (m_transcodeSession && target.kind == ui::SubtitleTargetKind::Embedded)
      m_subtitleResetOp = op;
    FnTv::Log("UI 播放：首次字幕失败，回退默认可播轨 op=%llu guid=%s（failed=%s）",
              static_cast<unsigned long long>(op), target.guid.c_str(), failed.guid.c_str());
    PumpSubtitleActions();
  }

  void HandleSubtitleFailure(uint64_t op, std::string const& logMessage,
                             std::wstring const& toast)
  {
    const ui::SubtitleSnapshot before = m_subtitle.Snapshot();
    if (!m_subtitle.IsCurrent(op)) return;
    const ui::SubtitleTarget failed = before.pendingTarget;
    const bool mayFallback =
        !before.sessionHasSuccess && !m_subtitleUserPickedThisSession && !m_subtitleFallbackTried;
    if (!m_subtitle.AckFailed(op, logMessage)) return;
    if (m_subtitleResetOp == op) m_subtitleResetOp = 0;
    SyncSubtitleRecordFromCoordinator();
    FnTv::Log("UI 播放：字幕操作失败 op=%llu target=%s（%s），applied 保持 %s",
              static_cast<unsigned long long>(op), failed.guid.c_str(), logMessage.c_str(),
              m_subtitle.DebugString().c_str());
    if (!toast.empty()) Host().ShowToast(toast);
    if (mayFallback && failed.kind != ui::SubtitleTargetKind::Closed)
      TrySubtitleFallback(failed);
  }

  // 官方 `PlayerPage.xaml.cs:514-521` 的档位映射：服务端词表是 2160/1080/720/480/360。
  static std::string ResolutionTag(int height)
  {
    if (height >= 2000) return "2160";
    if (height >= 1000) return "1080";
    if (height >= 700) return "720";
    if (height >= 500) return "480";
    if (height > 0) return "360";
    return std::string();
  }

  void OnLeave(ScreenContext& ctx) override
  {
    // 退出补发放在拆桥之前：官方 onDestroy 先 `v(false)` 再释放播放器（PlayerActivity）。
    // 位置用桥给的最后权威值（HUD 的 m_positionMs 是本地插值，误差到 400 ms 级；
    // CloseAndPop 已先关桥时 Info 可能归零，所以只看 OnPosition 留下的快照）。
    const int64_t exitMs = m_bridgePositionMs > 0 ? m_bridgePositionMs : m_positionMs;
    const int finalTs = m_reporter.FinalTick(exitMs);
    if (finalTs > 0)
    {
      // 本次播放已有进度，不能再沿用旧的「已看」覆盖：手工标已看后重新播放，
      // 服务端会恢复成未看并记录新进度，旧覆盖却会让详情一直判成「播放」。
      ctx.watched.Set(m_guid, false);
      // 乐观更新本次会话的进度覆盖：回详情页的 `item/{guid}` 刷新可能抢在最后的
      // `play/record` 落库之前返回，拿旧 `watched_ts` 覆盖按钮文案（评审 #8）。
      ctx.watched.SetProgress(m_guid, finalTs);
    }
    // 会话内记住本次实际生效的字幕选择：播完退出时 FinalTick 不补发 play/record，
    // 服务端可能仍是旧值；详情页返回时用它覆盖旧记忆，避免重新起播把字幕带回来（issue #56）。
    // 只在有确认过的字幕状态（sessionHasSuccess）时记录，取址失败/未起播退出不能写成关闭；
    // 播完时 OnEnded 已 EndPlayback（sessionId 归零），所以按成功标记判，不按 sessionId。
    const ui::SubtitleSnapshot subtitleSnap = m_subtitle.Snapshot();
    if (subtitleSnap.sessionHasSuccess)
    {
      SyncSubtitleRecordFromCoordinator();
      if (!m_guid.empty() && !m_record.subtitleGuid.empty())
        ctx.watched.SetSubtitleChoice(m_guid, m_record.subtitleGuid);
    }
    SendRecord(ctx, finalTs);
    m_reporter.Begin(std::string());  // 防止同一屏实例再次离开时重复补发
    {
      std::lock_guard<std::mutex> lock(m_observerMutex);
      m_observerToken.reset();
      m_observerQueue = nullptr;
    }
    ctx.playback.SetObserver(nullptr);
    if (!m_closed)
    {
      ctx.playback.CloseAsync();
      m_closed = true;
    }
    // 模态设置框可能还开着就离开/切集：PopModal 与状态一起收，避免残留到下一个会话。
    if (m_trailerDialog != 0)
    {
      m_trailerDialog = 0;
      m_trailerBusy = false;
      Host().Focus().PopModal();
    }
    if (m_playModeOpen)
    {
      m_playModeOpen = false;
      Host().Focus().PopModal();
    }
    if (m_token) m_token->alive = false;
    ++m_epoch;
    ++m_epPrefSeq;
    m_subPress.Reset();
    m_subtitle.EndPlayback();
    m_subtitleResetInFlight = 0;
    m_subtitleResetOp = 0;
    // 干净退出：删掉未完成的播放记录，下次冷启动不再恢复（被系统杀掉时走不到这里）。
    ClearPendingPlay(ctx);
    FnTv::Log("UI 播放：离开（closed=%d）", m_closed ? 1 : 0);
  }

  // ---- 未完成的播放记录（issue #30，冷启动恢复的唯一依据）----
  //
  // 单键行式：guid / title / series / index / host / user / media / video / audio / subtitle。
  // 为什么单键：LocalSettings 每个键一次独立写入，没有事务；被系统杀掉可能停在两次写入之间，
  // 分键存会留下「guid 是新的、标题还是旧的」这类混合记录。
  // 不存播放位置：位置由服务端 `play/record` 心跳保证（15 s + 关键动作），比本地记录新。
  static std::string SanitizeLine(std::string text)
  {
    for (char& c : text)
      if (c == '\r' || c == '\n') c = ' ';
    return text;
  }

  // 生效的轨道 guid：会话落地后以 `m_record`（play/info 回包 + 用户切轨的权威值）为准，
  // 回包未到时退回入口参数 `m_pref*`（详情页带进来的那组）。只写 `m_pref*` 会漏掉
  // 「用户在播放页里切过轨」——恢复时音轨/字幕会退回进屏时的旧选择。
  static std::string const& EffectiveGuid(std::string const& current, std::string const& pref)
  {
    return current.empty() ? pref : current;
  }

  std::string BuildPendingPlay(ScreenContext& ctx)
  {
    std::string record = SanitizeLine(m_guid);
    record += '\n' + SanitizeLine(Narrow(m_title));
    record += '\n' + SanitizeLine(m_seriesTitle);
    record += '\n' + std::to_string(m_currentIndex);
    record += '\n' + SanitizeLine(ctx.session.Host());
    record += '\n' + SanitizeLine(ctx.session.User());
    record += '\n' + SanitizeLine(EffectiveGuid(m_record.mediaGuid, m_prefMediaGuid));
    record += '\n' + SanitizeLine(EffectiveGuid(m_record.videoGuid, m_prefVideoGuid));
    record += '\n' + SanitizeLine(EffectiveGuid(m_record.audioGuid, m_prefAudioGuid));
    record += '\n' + SanitizeLine(EffectiveGuid(m_record.subtitleGuid, m_prefSubtitleGuid));
    return record;
  }

  void WritePendingPlay(ScreenContext& ctx)
  {
    m_pendingPlayRecord = BuildPendingPlay(ctx);
    ctx.services.Storage().SetString("pending_play", m_pendingPlayRecord);
  }

  // 记录要跟着会话走：play/info 回包补全标题/轨道、用户在播放页里切轨之后，
  // 下次被系统杀掉再恢复时必须带最后的选择。每帧比对一次、变了才落盘 ——
  // LocalSettings 是同步 IO，每帧写会把播放拖慢。
  void RefreshPendingPlay(ScreenContext& ctx)
  {
    // 错误态没有可恢复的会话：取址失败时记录已被主动清掉（见 DropPendingPlayForFailedOpen），
    // 这里不许把它写回来，否则每次冷启动都会被带回同一个错误页。
    if (m_guid.empty() || !m_error.empty() || m_state == PlaybackState::Error) return;
    std::string record = BuildPendingPlay(ctx);
    if (record == m_pendingPlayRecord) return;
    m_pendingPlayRecord = std::move(record);
    ctx.services.Storage().SetString("pending_play", m_pendingPlayRecord);
  }

  void ClearPendingPlay(ScreenContext& ctx)
  {
    ctx.services.Storage().Remove("pending_play");
    m_pendingPlayRecord.clear();
  }

  // 取播放地址失败 = 没有可恢复的会话。留着记录会让下次冷启动直接落回错误页；
  // 清掉后回首页，条目还在「继续观看」里。重试成功时 RefreshPendingPlay 会重新写入。
  void DropPendingPlayForFailedOpen()
  {
    ClearPendingPlay(Host().Context());
    FnTv::Log("UI 播放：取址失败，已清除未完成记录");
  }

  void Frame(ScreenContext& ctx, double dtSeconds) override
  {
    // 单调时钟：退出确认的 2 秒窗口与提示倒计时都用它，不依赖系统时间（可离线自测）。
    m_nowSeconds += dtSeconds;
    UpdateSubPress(dtSeconds);
    // 所有字幕推进都从 Coordinator 快照派生；帧内兜底重试（如等待媒体就续后发起）。
    PumpSubtitleActions();
    // 抽屉高度动画（官方 `C1511jT.a()`：ValueAnimator 300ms DecelerateInterpolator，
    // 0↔444dp）。用剩余时间做进度，等价于官方按 animatedFraction 收尾。
    if (m_drawerRemain > 0.0)
    {
      m_drawerRemain = std::max(0.0, m_drawerRemain - dtSeconds);
      const float t = 1.0f - static_cast<float>(m_drawerRemain / kDrawerSeconds);
      // DecelerateInterpolator(1.0f) = 1−(1−t)²（AOSP 默认 factor 1.0）。
      const float eased = Animator::EaseOutQuad(t);
      m_drawerH = m_drawerOpen ? kDrawerH * eased : kDrawerH * (1.0f - eased);
      if (m_drawerRemain <= 0.0) m_drawerH = m_drawerOpen ? kDrawerH : 0.0f;
    }
    // 抽屉滚动：推进动画；焦点在抽屉内时把该项滚进视口（官方 PlayerSelectListView
    // 的焦点滚动，`EnsureItemVisible`）。
    m_drawerScroll.Update(dtSeconds);
    if (m_drawerOpen)
    {
      const std::string& focused = Host().Focus().FocusedId();
      // 官方 tab 页切换是焦点驱动的（`C0866c2` 的 OnChildAttach → `FragmentTabView.a`）：
      // tab 条上焦点换到哪一项，抽屉内容就跟到哪一页，不需要按 A。
      if (focused.rfind("player-tab-", 0) == 0)
      {
        const int index = std::atoi(focused.c_str() + 11);
        const std::vector<TabPage> order = TabOrder();
        // 官方云盘 tab 只进 tab adapter，不进 `FragmentTabView` 的 fragment 列表：
        // 焦点落到云盘 tab 时 `FragmentTabView.a(..., i)` 下标越界直接返回，抽屉保持上一页。
        // 若把它当普通页切过去，会落到没有内容的兜底页（显示「当前版本不支持在此切换」）。
        if (index >= 0 && index < static_cast<int>(order.size()) &&
            order[static_cast<size_t>(index)] != TabPage::Cloud &&
            order[static_cast<size_t>(index)] != m_drawerTab)
        {
          m_drawerTab = order[static_cast<size_t>(index)];
          m_drawerFocusPending = false;
        }
      }
      // 分辨率页的「常规 / 高级」也是焦点驱动（官方 `AX` 的 setOnFocusListener）：
      // 焦点落到左列哪个 tile，右栏就切到哪个列表。
      if (focused.rfind("player-res-tile-", 0) == 0)
      {
        const bool advanced = focused == "player-res-tile-1";
        if (advanced != m_qualityAdvanced)
        {
          m_qualityAdvanced = advanced;
          m_drawerScroll = ScrollModel{};
        }
      }
      // 设置页左列 tile ↔ 右栏：官方 `YQ` 把切换挂在 `setOnFocusListener` 上 ——
      // 焦点到达「画面比例」tile 就显示它的选项列表，离开就收起（切 tile 是焦点副作用，
      // 不是按 A 确认）。
      if (focused.rfind("player-set-", 0) == 0)
      {
        const int tile = std::atoi(focused.c_str() + 11);
        if (tile != m_settingsTile)
        {
          m_settingsTile = tile;
          m_settingsUserPicked = true;  // 之后不再按 play/info 的 type 重算默认 tile
          m_drawerScroll = ScrollModel{};
        }
      }
      // 高级设置（issue #130 / #142）：焦点落到中列「图像显示 / 声道 / 音频直通」→ 右列换对应选项列表。
      // 焦点驱动（官方 `setOnFocusListener`），不是按 A 确认。
      if (focused == AdvItemId(0) || focused == AdvItemId(1) || focused == AdvItemId(2))
      {
        const int tab = focused == AdvItemId(0) ? 0 : (focused == AdvItemId(1) ? 1 : 2);
        if (tab != m_advTab)
        {
          m_advTab = tab;
          m_drawerScroll = ScrollModel{};
        }
      }
      // 高级页：焦点落到分组行 → 右列换该组的码率列表（官方 `C0866c2` case 2）。
      if (focused.rfind("player-res-group-", 0) == 0)
      {
        const int group = std::atoi(focused.c_str() + 17);
        if (group >= 0 && group < static_cast<int>(m_qualityGroups.size()) &&
            group != m_qualityGroupIndex)
        {
          m_qualityGroupIndex = group;
        }
      }
      if (!focused.empty() && focused != m_drawerFocusId)
      {
        m_drawerFocusId = focused;
        for (auto const& item : m_drawerItemContent)
        {
          if (item.first != focused) continue;
          m_drawerScroll.EnsureItemVisible(item.second, kDrawerItemH);
          break;
        }
      }
    }
    if (m_exitHintRemain > 0.0)
      m_exitHintRemain = std::max(0.0, m_exitHintRemain - dtSeconds);
    if (m_seekBubbleRemain > 0.0)
      m_seekBubbleRemain = std::max(0.0, m_seekBubbleRemain - dtSeconds);
    // 续播提示条：5 s 倒计时到点自动关（官方 `close_s` 文案即倒计时）。
    if (m_resumeBarVisible && !m_drawerOpen)
    {
      m_resumeBarRemain = std::max(0.0, m_resumeBarRemain - dtSeconds);
      if (m_resumeBarRemain <= 0.0)
      {
        m_resumeBarVisible = false;
        FnTv::Log("UI 播放：续播提示条自动关闭");
      }
    }
    // 播完页：3 s 后自动播下一集（官方 `postAtTime(..., 3000L)`）。
    // 下一集为空时不动（官方此时也会停在结束页）。
    if (m_endPanel && m_endAutoNextRemain > 0.0)
    {
      m_endAutoNextRemain -= dtSeconds;
      if (m_endAutoNextRemain <= 0.0)
      {
        m_endAutoNextRemain = 0.0;
        if (NextEpisode())
        {
          StartNextEpisode();
          // 切集把本屏的会话整个换掉了（OnLeave + OnEnter）：本帧余下的逻辑都按旧会话
          // 算，必须立刻退出，否则 `ctx.playback.Info()` 读到的是刚关掉的旧桥。
          return;
        }
      }
    }

    // 片尾自动跳过（官方 `TrimPlayerView.syncTime`）：剩 `3s..skipEnding` 时提示
    // 「即将自动跳过片尾」（有下一集时后缀「并自动播放<集名>」），3.5 s 后按自然播完处理
    // （`Ha0` case 3 → `completionListener()`，进入结束页；连播与否由结束页决定）。
    // 一次性：触发后不再重复；暂停/后退到区间外不会撤销官方那只 postDelayed。
    if (m_skipEndingMs > 0 && !m_endSkipToasted && !m_endPanel &&
        m_state == PlaybackState::Playing && m_durationMs > 0)
    {
      const int64_t remainingMs = m_durationMs - m_positionMs;
      if (remainingMs >= 3000 && remainingMs <= m_skipEndingMs)
      {
        m_endSkipToasted = true;
        m_endSkipRemain = kEndSkipDelaySeconds;
        // 文案照官方两条字符串拼：「即将自动跳过片尾」+「并自动播放%s」（`getNextName()`）。
        std::wstring text = L"即将自动跳过片尾";
        if (EpisodeItem const* next = NextEpisode())
        {
          std::wstring name = Wide(next->title);
          if (next->index > 0) name = std::to_wstring(next->index) + L"." + name;
          text += L"并自动播放" + name;
        }
        Host().ShowToast(std::move(text));
        FnTv::Log("UI 播放：进入片尾（剩 %lld 秒 <= 片尾 %lld 秒），%.1f 秒后进入结束页",
                  static_cast<long long>(remainingMs / 1000),
                  static_cast<long long>(m_skipEndingMs / 1000), kEndSkipDelaySeconds);
      }
    }
    if (m_endSkipRemain > 0.0)
    {
      m_endSkipRemain -= dtSeconds;
      if (m_endSkipRemain <= 0.0)
      {
        m_endSkipRemain = 0.0;
        if (!m_endPanel)
        {
          // 官方 `completionListener()` 会先 `stop()`/`reset()` 播放器再弹结束页：
          // 这里也先关流，否则结束页出来之后音轨还在后面继续播。暂停状态下同样执行
          // （官方那只 postDelayed 不因暂停撤销）。
          if (!m_closed)
          {
            Host().Context().playback.CloseAsync();
            m_closed = true;
          }
          ShowEndPanel();
        }
      }
    }

    // 按住累计：只推进时长（档位随之上调）；KeyUp 丢失时由 Stuck() 兜底提交。
    if (m_seek.Active())
    {
      m_seek.Tick(dtSeconds);
      if (m_seek.Stuck()) CommitSeek("按住超时");
    }

    const PlaybackInfo info = ctx.playback.Info();
    m_state = info.state;
    m_durationMs = info.durationMs;
    // 缓冲态：Kodi 的 `CACHESTATE_FULL/INIT`（等数据 / 等流线程出包）经桥的
    // `PlaybackInfo::caching` 报上来。起播就绪前由 `!m_mediaReady` 覆盖（那段时间
    // Kodi 还没进 CACHESTATE），就绪后播放中卡住/seek 等由这里覆盖。
    m_caching = info.caching;
    // 加载转圈：仅在「会话未就绪 或 播放层在缓冲」时转；隐藏时角度归零（官方
    // `C1511jT.d()` 的 setRotation(0)），下次显示从 0 起转。
    if (LoadingVisible())
      m_loadingAngle = static_cast<float>(
          std::fmod(m_loadingAngle + 6.283185307179586 * dtSeconds / kLoadingPeriodSec,
                    6.283185307179586));
    else
      m_loadingAngle = 0.0f;

    // 未完成记录随会话同步（回包补全标题/轨道、用户切轨都走这里），变了才落盘。
    RefreshPendingPlay(ctx);

    // 恢复会话：打开到续播点后先暂停，等用户按 A 继续（issue #30）。
    // 桥的 Pause() 在 Opening 期会被丢（SetSpeed(0) 在 CanPause()==false 时早退），
    // 所以进入 Playing 后按 0.3 s 节流重发，直到状态真的回写为 Paused。
    // 不能用 TogglePause：暂停图标已亮时它是「继续」；也不能用 SetBackgroundPaused：
    // 它不是 latch，且每次 DoOpen 都会被重置。
    if (m_pauseOnStartPending)
    {
      if (m_state == PlaybackState::Paused)
      {
        m_pauseOnStartPending = false;
        FnTv::Log("UI 播放：恢复后已暂停（按 A 继续）");
      }
      else if (m_openIssued && (m_state == PlaybackState::Stopped ||
                                m_state == PlaybackState::Error))
      {
        // 恢复失败（条目被删/取流失败）：清掉意图，别让脏 flag 影响后续会话。
        // 必须等本会话真正发过 Open 再判：play/info → /stream 两条异步链还没回来时，
        // 桥里留着上一会话的 Stopped/Error，提前清会把「恢复后先暂停」的意图抹掉。
        m_pauseOnStartPending = false;
      }
      else if (m_state == PlaybackState::Playing && m_nowSeconds >= m_pauseOnStartRetryAt)
      {
        ctx.playback.Pause();
        m_pauseOnStartRetryAt = m_nowSeconds + 0.3;
      }
    }

    // 播放信息面板 / 解码方式页：1 Hz 取一次播放层快照（缓冲时长每秒都在变，没必要每帧读锁）。
    if ((m_infoPanel ||
         (m_drawerOpen && m_drawerTab == TabPage::Settings &&
          (m_settingsTile == 2 || m_settingsTile == 3))) &&
        m_nowSeconds - m_infoTickAt >= 1.0)
    {
      m_infoTickAt = m_nowSeconds;
      PlaybackMediaInfo media;
      if (ctx.playback.MediaInfo(media))
      {
        m_mediaInfo = std::move(media);
        m_mediaInfoValid = true;
      }
    }
    // 解码切换的结果由会话就绪事件（OnPlaybackReady / AVStarted）驱动，不跟 1 Hz 刷新节奏走。
    if (m_decodeSwitchPending) EvaluateDecodingSwitch(ctx);

    // 转码统计：面板可见 + 转码会话时，打开即取一次、之后每 30 秒重发。
    if (m_infoPanel && m_transcodeSession && !m_record.playLink.empty() &&
        (m_transcodePending || m_nowSeconds - m_transcodeAt >= 30.0))
      RequestTranscodeStatis(ctx);

    if (info.state == PlaybackState::Playing)
    {
      // 本地插值（Info 每帧读；OnPosition 只做校准）。
      m_positionMs += static_cast<int64_t>(dtSeconds * 1000.0 * std::max(0.01f, info.speed));
      if (info.positionMs > 0 && std::llabs(m_positionMs - info.positionMs) > 400)
        m_positionMs = info.positionMs;
      if (m_durationMs > 0) m_positionMs = std::min(m_positionMs, m_durationMs);
    }
    else if (info.state == PlaybackState::Paused || info.state == PlaybackState::Stopped)
    {
      m_positionMs = info.positionMs;
    }

    // 进度上报节拍（规则见 PlaybackSessionReporter，文件头说明了为什么独立成文件）。
    // 这里用 Info() 的即时值：暂停/恢复/seek 当帧动作、当帧判定，不依赖下一帧镜像。
    const auto outcome = m_reporter.Tick(dtSeconds, info.state, info.positionMs, info.durationMs,
                                         m_seekDirty);
    m_seekDirty = false;
    SendRecord(ctx, outcome.reportTs);
    // 片尾跳过会把「播完」提前到片尾区间起点：官方 `Ha0` case 3 走 `completionListener()`，
    // 与自然播完同一条路（写 item/watched、进结束页）。用一次性的 `m_endSkipCompleted`
    // 守住「只发一次」—— 不能拿 `m_endSkipToasted` 当条件，它要一直保持到离开本屏。
    const bool endedBySkip = m_endSkipToasted && !m_endSkipCompleted;
    if (outcome.completed || endedBySkip)
    {
      if (endedBySkip)
      {
        m_endSkipCompleted = true;
        // 走片尾跳过：补一次「播完」的标记（reporter 内部只允许一次）。
        m_reporter.MarkCompleted();
        FnTv::Log("UI 播放：片尾跳过，按播完处理");
      }
      // 官方播完走 item/watched（C1428iU），不是 record 带 watched=1；失败只记日志。
      FnTv::Log("UI 播放：播完，标记已看 %s", m_guid.c_str());
      const std::string guid = m_guid;
      MessageQueue* queue = &Host().Messages();
      ScreenHost* host = &Host();
      // 写会话覆盖层不依赖播放页还活着：用户可能在回包前就退出结束页。
      // 已看落库后把旧进度写成 0 墓碑；若期间已有新播放写入不同进度，不覆盖它。
      const int progressBefore = ctx.watched.Progress(guid);
      ctx.vod.SetWatchedAsync(guid, true, [guid, queue, host, progressBefore](ApiResult result) {
        if (!result.transportOk || result.code != 0 || !result.dataTrue)
        {
          FnTv::Log("UI 播放：已看写入未确认（guid=%s transport=%d code=%d）", guid.c_str(),
                    result.transportOk ? 1 : 0, result.code);
          return;
        }
        // 服务端确认后再写会话覆盖层：返回首页/媒体库时卡片眼睛立刻是对的
        // （覆盖层规则见 IWatchedState.h）。
        queue->Post(0, [host, guid, progressBefore]() {
          IWatchedState& watched = host->Context().watched;
          watched.Set(guid, true);
          if (watched.Progress(guid) == progressBefore) watched.SetProgress(guid, 0);
        });
      });
    }

    if (m_hudVisible && info.state == PlaybackState::Playing && !m_drawerOpen &&
        !m_seek.Active() && m_trailerDialog == 0)
    {
      m_idleSeconds += dtSeconds;
      if (m_idleSeconds > kHudIdleSeconds)
      {
        m_hudVisible = false;
        // 截图不一定抓得到 UI 叠层（视频是硬件平面），所以 HUD 的显隐必须留日志，
        // 否则「按键有没有唤出 HUD」只能靠猜。
        FnTv::Log("UI 播放：HUD 自动隐藏（空闲 %.1f 秒）", m_idleSeconds);
      }
    }
    if (m_error.empty() && info.state == PlaybackState::Error) m_error = "播放错误";
    // 出错/结束页会盖住全屏：模式弹窗若还开着要一并关掉（否则焦点还在模态作用域里，
    // 重试后 Layout 又会把它画回来）。
    if (!m_error.empty() && m_playModeOpen) ClosePlayModeDialog();

    // 暂停图标的 500ms 弹入：只在真的处于暂停时推进。
    // 桥的状态由 worker 异步回写，暂停请求发出后的头一两帧 `Info()` 仍可能是 Playing。
    // 那时候直接清标志会把刚出现的图标自己抹掉（worker 一忙就整段丢图标），所以：
    //   · 等到 Paused → 记为「已确认」，之后状态再离开才清（播放层自己恢复/流结束）；
    //   · 窗口内始终没回写 → 认定暂停没生效，清掉图标并留一行日志。
    if (m_pauseIcon)
    {
      if (m_state == PlaybackState::Paused)
      {
        m_pauseIconConfirmed = true;
        m_pauseIconAnim = std::min(kPauseIconPopSeconds, m_pauseIconAnim + dtSeconds);
      }
      else if (m_pauseIconConfirmed)
      {
        m_pauseIcon = false;
        m_pauseIconConfirmed = false;
      }
      else
      {
        m_pauseIconGrace -= dtSeconds;
        if (m_pauseIconGrace <= 0.0)
        {
          m_pauseIcon = false;
          FnTv::Log("UI 播放：暂停未生效（%.2f s 内未回写 Paused）", kPauseIconArmSeconds);
        }
      }
    }
    // 系统暂停（窗口失活）也会让播放层停在 Paused，但没有经过 TogglePause、没人点亮图标：
    // 回前台现在保持暂停（不自动恢复），画面上必须看得出「按 A 继续」，否则就是黑屏放着。
    // 只在「暂停不是用户按出来的」时补：icon 已经亮着的那条由上面的块管。
    else if (m_state == PlaybackState::Paused && m_lastState != PlaybackState::Paused &&
             !m_pauseIcon)
    {
      m_pauseIcon = true;
      m_pauseIconConfirmed = true;
      m_pauseIconAnim = kPauseIconPopSeconds;
    }
    m_lastState = m_state;
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    // ---- 错误页 / 播完页：整页覆盖，只注册自己的按钮 ----
    if (m_endPanel)
    {
      LayoutEndPanel();
      if (m_endFocusPending)
      {
        m_endFocusPending = false;
        Host().Focus().SetFocusById(m_endHasNext ? "player-end-next" : "player-end-exit");
      }
      return;
    }
    if (!m_error.empty())
    {
      if (m_errorChooseQuality)
      {
        if (m_drawerH > 0.5f)
        {
          LayoutDrawer();
          if (m_errorQualityFocusPending)
          {
            m_errorQualityFocusPending = false;
            Host().Focus().SetFocusById("player-res-tile-0");
          }
        }
        return;
      }
      if (!m_errorFocusDone)
      {
        m_errorFocusDone = true;
        Host().Focus().SetFocusById("player-error-retry");
      }
      LayoutErrorPage();
      return;
    }
    m_errorFocusDone = false;

    // 搜索字幕对话框是模态层：只注册它自己的项（页面项仍注册但下层不可达）。
    // 必须每帧注册 —— `BeginFrame` 会清空 m_frame，只在打开时注册一次下一帧就丢了。
    if (m_subSearchOpen)
    {
      LayoutSubtitleSearch();
      return;
    }
    // 调整字幕对话框（模态层，同样每帧注册）。
    if (m_subAdjustDialog != 0)
    {
      LayoutSubtitleAdjust();
      return;
    }
    // 其余字幕模态层（长按删除 / 添加字幕三按钮 / NAS 文件浏览器）。
    if (m_subDeleteOpen)
    {
      LayoutSubDeleteDialog();
      return;
    }
    if (m_subAddActionOpen)
    {
      LayoutAddSubtitleAction();
      return;
    }
    // 网盘文件播放方式弹窗（issue #95/#98，模态层，每帧注册）。
    if (m_playModeOpen)
    {
      LayoutPlayModeDialog();
      return;
    }
    if (m_trailerDialog != 0)
    {
      LayoutTrailerDialog();
      return;
    }
    if (m_nasBrowseOpen)
    {
      LayoutNasBrowse();
      return;
    }

    // 播放信息区：官方 `player_info_view` 可聚焦（`PlayerInfoView.setFocusable(true)`），
    // HUD 可见时的默认落点；A 在其上 = 暂停/继续。矩形取「标题+集标题」那块（底 844，
    // 停在进度条上方），这样 DOWN 能按几何落到 seekbar、UP 能回来；不自绘焦点框。
    // 抽屉展开时随控制区上移（与官方约束链一致），否则会与抽屉重叠、方向键乱跳。
    Host().Focus().Add("player-surface",
                       Rect{80.0f, 700.0f - m_drawerH, 1400.0f, 144.0f}, true,
                       [this]() { TogglePause(); }, {}, -1.0f);

    // 几何全部从官方布局的约束链反推（`view_trim_player.xml` + `view_media_info.xml`），
    // 不靠截图量：tab_content(44) 贴底 → tab_view(64, mb16) 956..1020 →
    // player_info_view(mb18) 底=938 → tv_time(42) 896..938 → ll_seekbar(48) 848..896 →
    // track(16) 864..880 → 标题行贴 848。
    // 那批「模拟器实测」数字来自我们自己的构建（tab 文案还是「原画」），不能当官方依据。
    //
    // 抽屉展开时：`tab_content` 高度从 44 涨到 44+444，整条控制区（tab_view 及其上一切）
    // 同步上移 m_drawerH（官方是约束链自然上推）。开合动画在 Frame 里推进。
    const float lift = m_drawerH;
    m_tabRects.clear();
    // 官方 tab 是 `TvHorizontalGridView`（`marginStart 36`、`horizontalSpacing 32`、高 64），
    // 条目 `minWidth 180 / padding 44`：宽度 = max(180, 文案宽 + 88)。
    // 「分辨率」3 字 96+88=184，其余 2 字 64+88=152→180；x 逐项累加。
    // tab 条数随「选集」插入从 5 变 6；文案宽度够用的前提下最小宽 180（倍速标签
    // 在非 1.0 时是「1.5x」这类 4 字符，仍 < 180，不用另算）。
    {
      const std::vector<TabPage> order = TabOrder();
      const float y = 956.0f - lift;
      float x = 36.0f;
      for (TabPage page : order)
      {
        // 云盘 tab 宽度按图标 + 遮罩名算（官方 `TT.g` 的云盘分支；STRM 纯图标 64×64）。
        const float w = page == TabPage::Cloud
                            ? CloudTabWidth(tm)
                            : (page == TabPage::Resolution ? 184.0f : 180.0f);
        m_tabRects.push_back(Rect{x, y, w, 64.0f});
        x += w + 32.0f;
      }
    }
    if (m_hudVisible)
    {
      // seekbar：官方 `seekBar` 是 focusable 的，矩形取 48 高（`ll_seekbar` 高 48）便于命中。
      // 抽屉展开时也随控制区上移。
      const Rect seekRect{80.0f, kSeekBarHitRect.y - lift, kSeekBarHitRect.w, kSeekBarHitRect.h};
      Host().Focus().Add("player-seekbar", seekRect, true,
                         [this]() { /* A 在进度条上不提交（官方松键提交） */ }, {}, -1.0f);
      for (size_t i = 0; i < m_tabRects.size(); ++i)
        AddTabFocus("player-tab-" + std::to_string(i), static_cast<int>(i), m_tabRects[i]);
    }
    // 抽屉内容：官方 tab_page_view（`#80000000`，底 44）。打开时按当前 tab 注册列表项。
    if (m_drawerH > 0.5f) LayoutDrawer();
    // 续播提示条：官方两个按钮（「从头开始」「关闭 5s」），显示期间抢焦点。
    if (m_resumeBarVisible) LayoutResumeBar();
    // 播放信息浮层不是模态层（官方不挡控制条）：只把自己的「关闭」按钮加进来，
    // 面板开着也能继续用方向键操作 HUD。
    if (m_infoPanel) LayoutInfoPanel();
  }

  // 抽屉内容（官方 `FragmentTabView` + 各 `AbstractC2283sS` 页）：
  //   · 倍速（fragment_play_speed）：`PlayerSelectListView` 1150 宽居中，7 行文字；
  //   · 分辨率（fragment_resoluion）：左列「常规 / 高级」两个 400×80 tile，右栏档位列表；
  //   · 选集（fragment_episode_list 的按钮网格）：15 列，集号按钮 64 高；
  //   · 音频（fragment_audio）：`PlayerSelectListView` 1150 宽居中，直接一条列表；
  //   · 字幕（fragment_subtitle）：左列「选择/调整」入口 + 右列表；
  //   · 设置：官方是「连播 / 画面比例 / 播放信息 / 解码方式 / 高级」五项。
  //     连播与播放信息已有运行行为（结束页自动连播、HUD 信息区），这里提供
  //     「播放信息」这一项（等价官方 `lt_video_info` 的 popup，只读）。
  void LayoutDrawer()
  {
    // 抽屉可见区域：底锚在 1080−44，高度 m_drawerH（向上长）。
    const float top = kDrawerBottom - m_drawerH;
    m_drawerRect = Rect{0.0f, top, kDesignWidth, m_drawerH};
    m_drawerItemRects.clear();
    m_drawerItemIds.clear();
    m_drawerItemContent.clear();
    // 切页/首开时重置滚动（官方每个 fragment 各自有列表，换页不会共享滚动位置）。
    if (m_drawerTab != m_drawerScrollTab)
    {
      m_drawerScrollTab = m_drawerTab;
      m_drawerScroll = ScrollModel{};
    }
    // 设置页默认 tile（官方 `C0722aR.Q()`）：要等 play/info 的 `type` 到达（官方 `Q()`
    // 也是拿到 PlayInfoModel 才跑）。回包前不动 —— 否则网络慢时用户先打开设置页，
    // 剧集会错误地默认停在「画面比例」而不是「连播」（评审 P1-1）。
    // 用户已手切 tile 时不再落定（官方 `Q()` 也只在 fragment 初始化时跑一次）。
    if (m_drawerTab == TabPage::Settings && !m_settingsDefaulted && !m_settingsUserPicked &&
        m_playInfoArrived)
    {
      m_settingsDefaulted = true;
      m_settingsTile = SettingsDefaultTile();
      // 焦点可能还停在旧默认（画面比例）：不跟过去，下一帧的「焦点跟随」会把
      // m_settingsTile 又改回 1 并标成用户手切，默认落定等于没生效（评审 P1-1）。
      // 只在焦点确实在设置页左列时抢焦点，别把用户从别处拽走。
      const std::string& focused = Host().Focus().FocusedId();
      if (focused.rfind("player-set-", 0) == 0 && focused != "player-set-" + std::to_string(m_settingsTile))
        Host().Focus().SetFocusById("player-set-" + std::to_string(m_settingsTile));
    }
    switch (m_drawerTab)
    {
    case TabPage::Speed:
      LayoutSpeedList();
      break;
    case TabPage::Resolution:
      LayoutQualityPage();
      break;
    case TabPage::Episode:
      LayoutEpisodeGrid();
      break;
    case TabPage::Settings:
      LayoutSettingsList();
      break;
    case TabPage::Subtitle:
      LayoutSubtitlePage();
      break;
    case TabPage::Audio:
      LayoutAudioPage();
      break;
    default:
      break;  // 其余页在 Phase 1 没有内容（设置页有，见上）
    }
    if (m_drawerFocusPending)
    {
      m_drawerFocusPending = false;
      switch (m_drawerTab)
      {
      case TabPage::Speed:
        Host().Focus().SetFocusById(SpeedItemId(CurrentSpeedIndex()));
        break;
      case TabPage::Episode:
      {
        // m_currentIndex 是季内集号（index），抽屉条目按 m_siblings 下标排；
        // 找不到当前集（继续播放直起等）时退回下标 0。
        int index = 0;
        for (size_t i = 0; i < m_siblings.size(); ++i)
        {
          if (m_siblings[i].guid == m_guid)
          {
            index = static_cast<int>(i);
            break;
          }
        }
        Host().Focus().SetFocusById(EpisodeItemId(index));
        break;
      }
      case TabPage::Settings: Host().Focus().SetFocusById("player-set-" + std::to_string(m_settingsTile)); break;
      case TabPage::Subtitle:
        // 官方 `C2774y60.V()`：进字幕页时焦点送进当前子页的第一项（骨架首行是「添加字幕」）。
        // 调整页在「不支持调整」时不注册焦点，此时停在 tab 条（不给死开关）。
        if (!m_subtitleAdjustPage) Host().Focus().SetFocusById("player-sub-add");
        else if (SubtitleAdjustable()) Host().Focus().SetFocusById("player-sub-adjust-0");
        break;
      case TabPage::Audio:
        // 官方 `C1488j8.V()`：`audioListView.requestFocus()` 定位到当前选中项。
        // 没有可聚焦项（轨列表空/加载中）时停在 tab 条，不给死开关。
        if (!m_audioTracks.empty()) Host().Focus().SetFocusById(AudioItemId(std::max(0, m_audioSelected)));
        break;
      default: break;
      }
    }
  }

  static std::string QualityRowId(int qualityIndex)
  {
    return "player-res-row-" + std::to_string(qualityIndex);
  }
  static std::string QualityGroupId(int groupIndex)
  {
    return "player-res-group-" + std::to_string(groupIndex);
  }
  static std::string QualityChildId(int groupIndex, int qualityIndex)
  {
    return "player-res-child-" + std::to_string(groupIndex) + "-" + std::to_string(qualityIndex);
  }

  // 常规页的行：按分辨率去重、每个分辨率保留最高码率（官方 `AX.Y()` 的 linkedHashMap），
  // 保序。行元素是 m_qualities 的下标。
  void RebuildQualityRows()
  {
    m_qualityRows.clear();
    m_qualityGroups.clear();
    for (int i = 0; i < static_cast<int>(m_qualities.size()); ++i)
    {
      const PlayQuality& q = m_qualities[i];
      bool merged = false;
      for (size_t r = 0; r < m_qualityRows.size(); ++r)
      {
        if (m_qualities[m_qualityRows[r]].resolution != q.resolution) continue;
        if (q.bitrate > m_qualities[m_qualityRows[r]].bitrate) m_qualityRows[r] = i;
        merged = true;
        break;
      }
      if (!merged) m_qualityRows.push_back(i);

      QualityGroup* group = nullptr;
      for (auto& g : m_qualityGroups)
      {
        if (g.resolution == q.resolution)
        {
          group = &g;
          break;
        }
      }
      if (!group)
      {
        m_qualityGroups.push_back(QualityGroup{});
        group = &m_qualityGroups.back();
        group->resolution = q.resolution;
        group->progressive = q.progressive;
      }
      group->qualityIndices.push_back(i);
    }
    // 「原画」= 服务端列表首项（官方 `C1264gb.e()` 与 `AX.Y()` 的判据）。
    m_activeQuality = 0;
    m_qualityGroupIndex = QualityGroupOf(0);
  }

  int QualityGroupOf(int qualityIndex) const
  {
    for (size_t g = 0; g < m_qualityGroups.size(); ++g)
    {
      for (int index : m_qualityGroups[g].qualityIndices)
      {
        if (index == qualityIndex) return static_cast<int>(g);
      }
    }
    return 0;
  }

  // 分辨率页（官方 `fragment_resoluion.xml`）：
  //   左列两个 tile（`lt_routine` 常规 / `lt_advanced` 高级），右栏按模式换列表：
  //   常规 = 每分辨率一行（`view_routine`，700 宽），高级 = 分辨率分组（`view_advanced_list`）
  //   + 该组的码率列表（`view_advanced_list_child`）。
  //   空/加载中都画官方 EmptyView 的文案（`stream_analysis` = 视频信息解析中...）。
  void LayoutQualityPage()
  {
    if (!m_qualityLoaded && !m_qualityLoading && !m_record.mediaGuid.empty()) StartLoadQualities();
    const float padY = 40.0f;
    const float rowStep = kDrawerItemH + kDrawerItemGap;
    // 先定滚动范围（AddDrawerItem 用当帧 offset 算屏幕坐标，必须在加项之前落位）。
    float contentH = 0.0f;
    if (!m_qualityRows.empty())
    {
      if (!m_qualityAdvanced)
      {
        contentH = static_cast<float>(m_qualityRows.size()) * rowStep - kDrawerItemGap;
      }
      else if (m_qualityGroupIndex >= 0 &&
               m_qualityGroupIndex < static_cast<int>(m_qualityGroups.size()))
      {
        const float groupH = static_cast<float>(m_qualityGroups.size()) * rowStep - kDrawerItemGap;
        const float childH =
            static_cast<float>(m_qualityGroups[m_qualityGroupIndex].qualityIndices.size()) *
                rowStep -
            kDrawerItemGap;
        contentH = std::max(groupH, childH);
      }
    }
    m_drawerScroll.SetExtents(kDrawerH - padY * 2.0f, contentH);
    // 左列 tile：x=80、400×80，首行 40、间距 8。切「常规 / 高级」是焦点驱动的
    // （官方 `setOnFocusListener`），A 在 tile 上没有动作。
    for (int i = 0; i < 2; ++i)
    {
      AddDrawerItem("player-res-tile-" + std::to_string(i), kQualityTileX,
                    padY + static_cast<float>(i) * (kQualityTileH + kQualityTileGap),
                    kQualityTileW, kQualityTileH, []() {});
    }
    if (m_qualityRows.empty()) return;  // 空态/加载中：只有左列 tile
    if (!m_qualityAdvanced)
    {
      for (size_t r = 0; r < m_qualityRows.size(); ++r)
      {
        const int qualityIndex = m_qualityRows[r];
        const bool original = r == 0;
        AddDrawerItem(QualityRowId(qualityIndex), kQualityRoutineX,
                      padY + static_cast<float>(r) * rowStep, kQualityRoutineW, kDrawerItemH,
                      [this, qualityIndex, original]() { SelectQuality(qualityIndex, original); });
      }
    }
    else
    {
      for (size_t g = 0; g < m_qualityGroups.size(); ++g)
      {
        const int group = static_cast<int>(g);
        AddDrawerItem(QualityGroupId(group), kQualityGroupX,
                      padY + static_cast<float>(g) * rowStep, kQualityGroupW, kDrawerItemH,
                      [this, group]() {
                        // 官方 `C1594kQ` case 6 / `AX.Z`：分组行点击只切右侧列表
                        // （`Z` 对非 PlayQualityModel 直接 return，真正的切换在焦点监听里）。
                        if (group != m_qualityGroupIndex) m_qualityGroupIndex = group;
                      });
      }
      if (m_qualityGroupIndex >= 0 && m_qualityGroupIndex < static_cast<int>(m_qualityGroups.size()))
      {
        auto const& indices = m_qualityGroups[m_qualityGroupIndex].qualityIndices;
        for (size_t r = 0; r < indices.size(); ++r)
        {
          const int qualityIndex = indices[r];
          const bool original = m_qualityGroupIndex == 0 && r == 0;
          AddDrawerItem(QualityChildId(m_qualityGroupIndex, qualityIndex), kQualityChildX,
                        padY + static_cast<float>(r) * rowStep, kQualityChildW, kDrawerItemH,
                        [this, qualityIndex, original]() { SelectQuality(qualityIndex, original); });
        }
      }
    }
  }

  // 拉清晰度档位（官方 `POST /v/api/v1/play/quality`，`KL.b()` 的首次拉取时机）。
  // media_guid 来自 play/info；没有它就不发（起播还没回包时由下一帧重试）。
  void StartLoadQualities()
  {
    m_qualityLoading = true;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    const std::string mediaGuid = m_record.mediaGuid;
    Host().Context().vod.GetPlayQualitiesAsync(
        mediaGuid, [this, queue, token, epoch, guid, mediaGuid](ApiResult result,
                                                                std::vector<PlayQuality> qualities) {
          queue->Post(0, [this, token, epoch, guid, mediaGuid, result,
                          qualities = std::move(qualities)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            m_qualityLoading = false;
            m_qualityLoaded = true;
            if (!result.transportOk || result.code != 0)
            {
              m_qualityFailed = true;
              FnTv::Log("UI 播放：清晰度列表失败（transport=%d code=%d）", result.transportOk ? 1 : 0,
                        result.code);
              return;
            }
            m_qualityFailed = false;
            m_qualities = std::move(qualities);
            RebuildQualityRows();
            FnTv::Log("UI 播放：清晰度档位 %zu 个（media=%s）", m_qualities.size(),
                      mediaGuid.c_str());
          });
        });
  }

  // 切清晰度（官方 `AX.Z` → `G()` → `C1264gb.f()`）。原画（列表首项）回 play/info 的
  // 直连地址（media/range，走 play/play 的 original 分支）；其余档位取 HLS 的 play_link
  // 后重开播放。位置靠 start_timestamp + 重开后 seek：HLS 转码流从 0 出片（实测）。
  // 转码档之间原地切：`media.resetQuality` 让服务端重写同一条 `preset.m3u8`，不新建转码
  // 会话。改走 play/play 会每次生成新 hash 的新会话、服务端冷启动，表现为切档后黑屏 /
  // 分片拉不到（实机 0.1.0.133 复现）。清单变了仍需重开一次播放器读新清单（我们的解封装器
  // 不做实时重载），但复用的是同一条会话，冷启动没了。
  void SelectQuality(int qualityIndex, bool isOriginal)
  {
    if (m_qualityBusy) return;
    if (qualityIndex < 0 || qualityIndex >= static_cast<int>(m_qualities.size())) return;
    // 官方 `AX.Z`：点当前项直接返回（分辨率+码率+auto 全相同）。
    if (qualityIndex == m_activeQuality) return;
    const PlayQuality quality = m_qualities[qualityIndex];
    if (m_record.mediaGuid.empty())
    {
      Host().ShowToast(L"切换分辨率失败");
      return;
    }
    m_qualityBusy = true;
    const int64_t keepMs = std::max<int64_t>(0, m_positionMs);
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;

    // issue #95/#97：云盘直连档位——直接换该档外链重开，不走 play/play / resetQuality
    // （官方 `getDirectLinkPlayUrl` 用 `direct_link_qualities` 的 url；CLOUD115 非原画追加
    // `audio_track`，主路径下 audio_track 跟随 `direct_link_audio_index`）。
    if (m_directLinkMode && !quality.url.empty())
    {
      std::string directUrl = quality.url;
      if (m_cloudInfo.cloudStorageType == 3 && qualityIndex != 0)
      {
        int audioTrack = m_record.directLinkAudioIndex;
        if (m_audioSelected >= 0 && m_audioSelected < static_cast<int>(m_audioTracks.size()) &&
            m_audioTracks[static_cast<size_t>(m_audioSelected)].index >= 0)
          audioTrack = m_audioTracks[static_cast<size_t>(m_audioSelected)].index;
        if (audioTrack >= 0)
        {
          directUrl += (directUrl.find('?') == std::string::npos ? "?" : "&");
          directUrl += "audio_track=" + std::to_string(audioTrack);
        }
      }
      m_qualityBusy = false;
      m_activeQuality = qualityIndex;
      m_qualityGroupIndex = QualityGroupOf(qualityIndex);
      m_url = directUrl;
      m_record.resolution = quality.resolution;
      m_record.bitrate = static_cast<int>(quality.bitrate);
      // 进度上报的 play_link 仍是 media/range（官方 `getRecordPlayLink` 的 original 分支）。
      PrepareReopen(keepMs);
      FnTv::Log("UI 播放：直连切档 %s / %lld → 外链档位", quality.resolution.c_str(),
                static_cast<long long>(quality.bitrate));
      Host().Context().playback.CloseAsync();
      ReopenManagedPlayback(keepMs);
      return;
    }

    // 从已有转码会话切到另一个转码档：原地 resetQuality，再用同一个 url 重开。
    // 用显式状态，不用 URL 前缀当状态机（代码评审 P1-2）：`play_link` 说不定哪天
    // 变成绝对地址（VodApi 的 original 分支就明确处理过 `front() != '/'`），
    // 那时 `rfind("/v/media/", 0)` 恒 false，每次切档都会退回「新建转码会话」的冷启动路径。
    const bool inPlace = !isOriginal && m_transcodeSession;
    if (inPlace)
    {
      // startTimestamp 照官方 `C1264gb.f()` 传当前播放位置（秒）。实测服务端不据此
      // 决定从哪出片（main.m3u8 恒为 #EXT-X-MEDIA-SEQUENCE:0），保留它是为了与官方
      // 请求形态一致、并在服务端将来支持时自动生效；真正的进度恢复靠重开后的 seek。
      Host().Context().vod.ResetPlayQualityAsync(
          m_record.playLink, keepMs, quality.resolution, quality.bitrate,
          [this, queue, token, epoch, guid, qualityIndex, keepMs, quality](ApiResult result,
                                                                          QualityResetResult reset) {
            queue->Post(0, [this, token, epoch, guid, qualityIndex, keepMs, quality, result,
                            reset]() {
              if (!token->alive || epoch != m_epoch || guid != m_guid) return;
              m_qualityBusy = false;
              if (!result.transportOk)
              {
                Host().ShowToast(L"网络不可用");
                return;
              }
              if (!reset.ok)
              {
                Host().ShowToast(L"切换分辨率失败");
                FnTv::Log("UI 播放：resetQuality 失败（code=%d res=%s update=%d）", result.code,
                          quality.resolution.c_str(), reset.updateM3u8 ? 1 : 0);
                return;
              }
              // 【不要用 updateM3u8 判断成败】官方 `C0999dU` 的成功回调把该字段强制覆盖成
              // TRUE 再交给 `B()`（`ResetMediaModel.copy$default(..., Boolean.TRUE, 15, ...)`），
              // 即「只要 code==0 就当需要重载」，从不按服务端原值分支（同结论）。
              // 实测：同一 play_link 连切时，服务端命中缓存会回 updateM3u8=false，
              // 而结果完全正常。把它当失败判据会误报「切换分辨率失败」（实机）。
              FnTv::Log("UI 播放：resetQuality succ（res=%s updateM3u8=%d），重读清单",
                        quality.resolution.c_str(), reset.updateM3u8 ? 1 : 0);
              // 服务端重写了清单；播放器要重读一遍。url 不变（同一个 preset.m3u8）。
              m_activeQuality = qualityIndex;
              m_qualityGroupIndex = QualityGroupOf(qualityIndex);
              m_record.resolution = quality.resolution;
              m_record.bitrate = static_cast<int>(quality.bitrate);
              PrepareReopen(keepMs);
              FnTv::Log("UI 播放：resetQuality %s / %lld（updateM3u8=%d）playLink=%s，重读清单",
                        quality.resolution.c_str(), static_cast<long long>(quality.bitrate),
                        reset.updateM3u8 ? 1 : 0, m_record.playLink.c_str());
              Host().Context().playback.CloseAsync();
              ReopenManagedPlayback(keepMs);
            });
          });
      return;
    }

    // `play/play` 的 `video_guid` 是必填（缺了服务端回 1001 System busy）。从首页「继续播放」
    // 卡直接进电影时不经过详情页，`play/info` 回包的 `video_guid` 是空串；`stream/list` 的
    // 视频流就是同一个视频流，由 `RequestPlayStream` 用 `m_streams.videoGuid` 补上。
    RequestPlayStream(qualityIndex, isOriginal, keepMs, quality,
                      [this, qualityIndex, isOriginal, keepMs,
                       quality](ApiResult const& result, PlayStream const& stream, bool fellBack) {
                        m_qualityBusy = false;
                        if (fellBack)
                        {
                          if (!result.transportOk)
                          {
                            Host().ShowToast(L"网络不可用");
                            return;
                          }
                          if (result.code != 0 || stream.url.empty())
                          {
                            Host().ShowToast(L"切换分辨率失败");
                            FnTv::Log("UI 播放：回退自动编码仍失败（code=%d res=%s）", result.code,
                                      quality.resolution.c_str());
                            return;
                          }
                          Host().ShowToast(L"当前视频编码不可用，已回退为自动");
                          ApplySelectedStream(qualityIndex, isOriginal, keepMs, quality, stream,
                                              std::string());
                          return;
                        }
                        if (!result.transportOk)
                        {
                          Host().ShowToast(L"网络不可用");
                          return;
                        }
                        if (result.code != 0 || stream.url.empty())
                        {
                          // -7015 = STRM 无转码权限（官方 `trim_error_no_strm_per` 的专有文案）。
                          Host().ShowToast(stream.noStrmPermission
                                               ? L"暂无权限播放此 STRM 文件中的链接。请联系管理员开通权限。"
                                               : L"切换分辨率失败");
                          FnTv::Log("UI 播放：切清晰度失败（code=%d res=%s）", result.code,
                                    quality.resolution.c_str());
                          return;
                        }
                        ApplySelectedStream(qualityIndex, isOriginal, keepMs, quality, stream,
                                            isOriginal ? std::string() : m_videoEncoder);
                      });
  }

  // 新建转码会话（或原画档直连）的统一请求入口（`SelectQuality` 与错误页重试共用，
  // issue #104 评审：两处必须保持同一套 video_guid 补全 + 8192/68157457 编码回退）。
  // `done(result, stream, fellBack)` 在 `token/epoch/guid` 校验通过后回调；`fellBack` 表示
  // 本次结果是「服务端拒绝编码后自动回退空 encoder」的重试结果。
  void RequestPlayStream(int qualityIndex, bool isOriginal, int64_t keepMs,
                         PlayQuality const& quality,
                         std::function<void(ApiResult const&, PlayStream const&, bool)> done)
  {
    m_qualityBusy = true;
    if (m_record.videoGuid.empty() && !m_streams.videoGuid.empty())
    {
      m_record.videoGuid = m_streams.videoGuid;
      FnTv::Log("UI 播放：video_guid 缺失，用 stream/list 补上（%s）", m_streams.videoGuid.c_str());
    }
    const std::shared_ptr<AsyncToken> token = m_token;
    const unsigned epoch = m_epoch;
    const std::string guid = m_guid;
    const std::string encoder = isOriginal ? std::string() : m_videoEncoder;
    MessageQueue* queue = &Host().Messages();
    Host().Context().vod.GetPlayStreamAsync(
        m_record.mediaGuid, m_record.videoGuid, m_record.audioGuid, m_record.subtitleGuid,
        isOriginal ? std::string() : quality.resolution, isOriginal ? 0 : quality.bitrate, keepMs,
        encoder,
        [this, queue, token, epoch, guid, quality, encoder, keepMs, done = std::move(done)](
            ApiResult result, PlayStream stream) {
          queue->Post(0, [this, token, epoch, guid, quality, encoder, keepMs, done, result,
                          stream = std::move(stream)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            // issue #104：只带编码参数的首次请求被服务端拒（8192 TRIM_ERROR_PARAM_ERROR /
            // 68157457 TRIM_ERROR_GPU_UNSUPPORT_QUALITY）→ 回退一次「不传 video_encoder」。
            if (result.transportOk && (result.code == 8192 || result.code == 68157457) &&
                !encoder.empty())
            {
              FnTv::Log("UI 播放：play/play 拒绝 video_encoder=%s（code=%d），回退自动重试",
                        encoder.c_str(), result.code);
              MessageQueue* retryQueue = &Host().Messages();
              Host().Context().vod.GetPlayStreamAsync(
                  m_record.mediaGuid, m_record.videoGuid, m_record.audioGuid,
                  m_record.subtitleGuid, quality.resolution, quality.bitrate, keepMs, std::string(),
                  [this, retryQueue, token, epoch, guid, done](ApiResult retryResult,
                                                                PlayStream retryStream) {
                    retryQueue->Post(0, [this, token, epoch, guid, done, retryResult,
                                         retryStream = std::move(retryStream)]() {
                      if (!token->alive || epoch != m_epoch || guid != m_guid) return;
                      done(retryResult, retryStream, true);
                    });
                  });
              return;
            }
            done(result, stream, false);
          });
        });
  }

  // issue #104：play/play 成功后的统一落地（首次与回退重试共用）。
  void ApplySelectedStream(int qualityIndex, bool isOriginal, int64_t keepMs,
                           PlayQuality const& quality, PlayStream const& stream,
                           std::string const& encoder)
  {
    m_activeQuality = qualityIndex;
    m_qualityGroupIndex = QualityGroupOf(qualityIndex);
    m_url = stream.url;
    // 会话状态：play/play 的非 original 分支 = 新建了转码会话（下一个转码档可以原地切）；
    // 原画档是 media/range 直连，下一次切到转码档要重新 play/play 建会话。
    m_transcodeSession = !isOriginal && !stream.playLink.empty();
    // 进度上报跟着换档：play_link 原画用 media/range（官方 `getRecordPlayLink` 的
    // original 分支），转码用 play/play 的 play_link 相对路径。
    m_record.playLink = isOriginal ? "/v/api/v1/media/range/" + m_record.mediaGuid
                                   : stream.playLink;
    // 换档 = 换会话（playLink 变了）：上一个会话的转码统计整列作废。少了这步，
    // 面板会一直显示上一档的「转码播放 / 列 B / 覆盖码率」；切回原画时轮询还会停掉，
    // 错数据永不自愈。面板开着就按新会话立刻重取（直连会话的自检在 Request 里挡掉）。
    m_transcode = ui::TranscodeStatis{};
    m_transcodeRequested = false;
    m_transcodePending = m_infoPanel && m_transcodeSession;
    m_transcodeAt = m_nowSeconds;
    m_record.resolution = isOriginal ? m_originalResolution : quality.resolution;
    m_record.bitrate = isOriginal ? m_originalBitrate : static_cast<int>(quality.bitrate);
    PrepareReopen(keepMs);
    FnTv::Log("UI 播放：切清晰度 %s / %lld → %s（video_encoder=%s）", quality.resolution.c_str(),
              static_cast<long long>(quality.bitrate), stream.url.c_str(),
              encoder.empty() ? "auto" : encoder.c_str());
    Host().Context().playback.CloseAsync();
    ReopenManagedPlayback(keepMs);
  }

  // 「分辨率」档位的显示名（官方 `C2638wb0.f(res, progressive)`）：带 K 的原样大写，
  // progressive 时补 P，否则大写。原画行显示「原始画质」（`original_quality`）。
  static std::wstring QualityLabel(std::string const& resolution, bool progressive)
  {
    std::string upper = resolution;
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (upper.find('K') != std::string::npos) return Wide(upper);
    if (progressive) return Wide(resolution + "P");
    return Wide(upper);
  }

  // 码率的人类化写法（官方 `C2638wb0.a(bitrate, true)`）：≥1 Mbps 取整数 Mbps，否则 Kbps。
  static std::wstring BitrateLabel(int64_t bitrate)
  {
    if (bitrate <= 0) return L"";
    const double mbps = static_cast<double>(bitrate) / 1000000.0;
    const long long rounded =
        static_cast<long long>(std::llround(mbps >= 1.0 ? mbps : static_cast<double>(bitrate) / 1000.0));
    return std::to_wstring(rounded) + (mbps >= 1.0 ? L" Mbps" : L" Kbps");
  }

  // 抽屉列表项：contentY 是内容坐标（0 = 视口顶），屏幕 y = 抽屉顶 + padding + contentY − offset。
  // 注册焦点用屏幕坐标（与其它屏的滚动约定一致：滚动由布局算好，不做 PushTransform）。
  // 返回屏幕矩形：个别页面要在 Layout 之外单独绘制某个项（如字幕页左列两个入口），
  // 必须用这里换算过的坐标 —— 按内容坐标自己算会画到抽屉外面去。
  Rect AddDrawerItem(std::string id, float x, float contentY, float w, float h,
                     std::function<void()> activate, std::function<void(bool)> onFocus = {},
                     std::function<bool(Key)> onDirection = {})
  {
    const float screenY = kDrawerBottom - m_drawerH + contentY - m_drawerScroll.offset;
    const Rect r{x, screenY, w, h};
    m_drawerItemRects.push_back(r);
    m_drawerItemIds.push_back(id);
    m_drawerItemContent.emplace_back(id, contentY);
    Host().Focus().Add(id, r, true, std::move(activate), std::move(onFocus), -1.0f, {}, false,
                       1.0f, ZoomTiming::Leanback, std::move(onDirection));
    return r;
  }

  // 只画、不注册焦点的项（设置页未接项）：方向键可达性只按已注册项判断，
  // 否则「首行 UP 关抽屉」会被不可聚焦的占位项骗过（见 OnInput 的 hasAbove）。
  void AddDrawerItemInert(std::string id, float x, float contentY, float w, float h)
  {
    const float screenY = kDrawerBottom - m_drawerH + contentY - m_drawerScroll.offset;
    m_drawerItemRects.push_back(Rect{x, screenY, w, h});
    m_drawerItemIds.push_back(std::move(id));
  }

  int CurrentSpeedIndex() const
  {
    for (int i = 0; i < static_cast<int>(std::size(kSpeeds)); ++i)
      if (std::abs(kSpeeds[i] - m_speed) < 0.001f) return i;
    return 2;  // 1.0
  }
  static std::string SpeedItemId(int index) { return "player-speed-" + std::to_string(index); }
  static std::string EpisodeItemId(int index) { return "player-ep-" + std::to_string(index); }

  // 倍速列表：`PlayerSelectListView` 1150 宽、paddingTop 40、行 80、间距 8。
  // 7 行总高 608 > 444，官方列表可滚动；这里用 ScrollModel（焦点项自动滚进视口）。
  void LayoutSpeedList()
  {
    const float contentH =
        static_cast<float>(std::size(kSpeeds)) * (kDrawerItemH + kDrawerItemGap) - kDrawerItemGap;
    m_drawerScroll.SetExtents(kDrawerH - kDrawerListPadY * 2.0f, contentH);
    const float x = (kDesignWidth - kDrawerListW) * 0.5f;
    for (int i = 0; i < static_cast<int>(std::size(kSpeeds)); ++i)
    {
      const int index = i;
      AddDrawerItem(SpeedItemId(i), x,
                    kDrawerListPadY + static_cast<float>(i) * (kDrawerItemH + kDrawerItemGap),
                    kDrawerListW, kDrawerItemH, [this, index]() { SelectSpeed(index); });
    }
  }

  // 选集抽屉（官方 `fragment_episode_list.xml`）：
  //   · 头部一行 72 高、marginTop 20：最右 ViewTypeSwitcher（marginStart 28）；左右 padding 40。
  //   · 卡片模式（官方 `rl_episode`）：item_episode_card_small 304 宽、海报 175 高 + 标题 28sp、
  //     时间 24sp；抽屉里排 4 列网格（官方是横向列表，抽屉内改成网格便于方向键直达）。
  //   · 编号模式（`rl_episode_button`）：15 列、间距 18、格子 64 高（item_episode_button）。
  //   · 两种模式共用 m_siblings（当前季）；超出可视高度时纵向滚动。
  void LayoutEpisodeGrid()
  {
    // 头部行：切换器贴右（paddingEnd 40 → x = 1920 − 40 − 106 = 1774），内容顶 = kEpisodePadTop。
    // 与 AddDrawerItem 同一换算：屏幕坐标 = 抽屉顶 + 内容坐标 − 滚动偏移；绘制与焦点共用。
    const viewtype::Layout screenLayout = EpisodeViewLayoutScreen();
    Host().Focus().Add(viewtype::CardId("player-ep-vt-"), screenLayout.card, true,
                       [this]() { SelectEpisodeView(true); }, {}, -1.0f);
    Host().Focus().Add(viewtype::ButtonId("player-ep-vt-"), screenLayout.button, true,
                       [this]() { SelectEpisodeView(false); }, {}, -1.0f);
    const float contentTop = kEpisodePadTop + viewtype::kContainerH + 20.0f;
    if (m_epCardMode)
    {
      constexpr int cols = 4;
      constexpr float cardW = 304.0f;
      constexpr float posterH = 175.0f;
      constexpr float textH = 96.0f;
      constexpr float gapX = 28.0f;
      constexpr float gapY = 28.0f;
      const int rows = (static_cast<int>(m_siblings.size()) + cols - 1) / cols;
      const float contentH =
          rows > 0 ? contentTop + static_cast<float>(rows) * (posterH + textH + gapY) : 0.0f;
      m_drawerScroll.SetExtents(kDrawerH - kEpisodePadTop, contentH);
      for (size_t i = 0; i < m_siblings.size(); ++i)
      {
        const int col = static_cast<int>(i) % cols;
        const int row = static_cast<int>(i) / cols;
        const std::string guid = m_siblings[i].guid;
        AddDrawerItem(EpisodeItemId(static_cast<int>(i)),
                      kEpisodePadX + static_cast<float>(col) * (cardW + gapX),
                      contentTop + static_cast<float>(row) * (posterH + textH + gapY), cardW,
                      posterH + textH, [this, guid]() { SwitchEpisode(guid); });
      }
      return;
    }
    const float cellW =
        (kDesignWidth - kEpisodePadX * 2.0f - static_cast<float>(kEpisodeCols - 1) * kEpisodeCellGap) /
        static_cast<float>(kEpisodeCols);
    const int rows =
        (static_cast<int>(m_siblings.size()) + kEpisodeCols - 1) / kEpisodeCols;
    const float contentH = rows > 0
                               ? contentTop + static_cast<float>(rows) * (kEpisodeCellH + kEpisodeCellGap)
                               : 0.0f;
    m_drawerScroll.SetExtents(kDrawerH - kEpisodePadTop, contentH);
    for (size_t i = 0; i < m_siblings.size(); ++i)
    {
      const int col = static_cast<int>(i) % kEpisodeCols;
      const int row = static_cast<int>(i) / kEpisodeCols;
      const std::string guid = m_siblings[i].guid;
      AddDrawerItem(EpisodeItemId(static_cast<int>(i)),
                    kEpisodePadX + static_cast<float>(col) * (cellW + kEpisodeCellGap),
                    contentTop + static_cast<float>(row) * (kEpisodeCellH + kEpisodeCellGap),
                    cellW, kEpisodeCellH,
                    [this, guid]() { SwitchEpisode(guid); });
    }
  }

  // 选集抽屉头部切换器的屏幕坐标（RenderEpisodeGrid 与 LayoutEpisodeGrid 共用一份）。
  viewtype::Layout EpisodeViewLayoutScreen() const
  {
    const Point origin{kDesignWidth - kEpisodePadX - viewtype::kContainerW,
                       kDrawerBottom - m_drawerH + kEpisodePadTop - m_drawerScroll.offset};
    return viewtype::ComputeLayout(origin);
  }

  // 选集卡片海报（304×175 展示，按 600×340 取图）；结果回投 UI 线程并校验 token。
  // 失败不能永久钉死：缓存条目只在成功时写入，失败记次数、冷却 2 秒后允许重试，
  // 最多 3 次（与首页 EnsurePoster 同一策略；否则一次网络抖动该集海报本会话内永不重试）。
  void EnsureEpisodePoster(std::string const& url)
  {
    if (url.empty() || m_posterCache.count(url) != 0 ||
        m_epPosterInFlight.count(url) != 0)
      return;
    auto failed = m_epPosterFailed.find(url);
    if (failed != m_epPosterFailed.end())
    {
      if (failed->second.attempts >= kEpPosterMaxAttempts) return;
      if (m_nowSeconds - failed->second.atClock < kEpPosterRetryCooldownSec) return;
    }
    m_epPosterInFlight.insert(url);
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    Host().Context().services.Posters().Request(
        url, 600, 340, [this, queue, token, url](std::shared_ptr<IBitmap> bitmap) {
          queue->Post(0, [this, token, url, bitmap = std::move(bitmap)]() {
            if (!token->alive) return;
            m_epPosterInFlight.erase(url);
            if (!bitmap)
            {
              EpPosterFailure& record = m_epPosterFailed[url];
              ++record.attempts;
              record.atClock = m_nowSeconds;
              return;
            }
            m_epPosterFailed.erase(url);
            m_posterCache[url] = std::move(bitmap);
          });
        });
  }

  // 读 / 写 `playlist:setting` 的 view_type（官方 `C0517Tp.s0` / `C1198fl.m`）。
  // 写失败静默（`Yf` case 24 空操作），只记日志。
  void LoadEpisodeViewPreference(ScreenContext& ctx)
  {
    const uint64_t seq = ++m_epPrefSeq;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    accountpref::LoadListPreference(
        ctx, queue, accountpref::PlaylistKey(),
        [this, queue, token, epoch, seq](services::accountsettings::ListPreference pref,
                                         bool hasValue) {
          queue->Post(0, [this, token, epoch, seq, pref, hasValue]() {
            if (!token->alive || epoch != m_epoch || seq != m_epPrefSeq || !hasValue) return;
            const bool card = services::accountsettings::Normalized(pref.viewType) != "button";
            if (card != m_epCardMode)
            {
              m_epCardMode = card;
              FnTv::Log("UI 播放：playlist:setting 回显 view_type=%s", pref.viewType.c_str());
            }
          });
        });
  }

  void SelectEpisodeView(bool cardMode)
  {
    if (m_epCardMode == cardMode) return;
    ++m_epPrefSeq;  // 作废在飞的 LoadEpisodeViewPreference，迟到的账号回显不能盖掉手动切换
    m_epCardMode = cardMode;
    const std::string value = cardMode ? "card" : "button";
    FnTv::Log("UI 播放：选集视图 -> %s", value.c_str());
    accountpref::UpdateListPreference(
        Host().Context(), &Host().Messages(), accountpref::PlaylistKey(), "view_type", value,
        [value](bool ok) {
          if (!ok) FnTv::Log("UI 播放：playlist:setting 保存失败（%s）", value.c_str());
        });
  }

  // 设置页（官方 `fragment_play_setting.xml` 的左列选项；已接「画面比例」与「播放信息」）。
  // 官方 `C0722aR.Q()`：只有 `item.type` 是 `"Episode"` / `"Video"` 才显示「连播」tile，
  // 其它类型（电影、直播…）直接 `setVisibility(8)` —— 左列从 5 项变 4 项，整体上移
  // （LinearLayout 行为）。我们照此按可见项排版，行 id 仍用原始逻辑下标 0..4，
  // 「画面比例」恒为 `player-set-1`、「播放信息」恒为 `player-set-2`。
  bool ShowAutoNextTile() const
  {
    return m_playType == "Episode" || m_playType == "Video";
  }

  // 官方 `C0722aR.Y()`：左列 tile 0 在 Episode 且 `play_config != null` 时改叫「连播/片头片尾」，
  // 右栏在「自动连播」下方多出「跳过片头片尾」提示 + 两行设置入口（issue #86）。
  bool ShowTitleTrailer() const { return m_playType == "Episode" && m_hasPlayConfig; }

  // 已接的设置项：连播（0，仅 Episode/Video 可见）、画面比例（1）、播放信息（2）、解码方式（3）、
  // 高级（4）。「高级」中列三项：图像显示四档（issue #130 / #143，含杜比视界）、声道两档、
  // 音频直通三档（issue #142，官方 `PlayerAudioPassSwitchModel`）。
  static bool SettingsRowEnabled(int index) { return index <= 4; }

  // 进设置 tab 的默认 tile（官方 `C0722aR.Q()` 的 `r0`）：连播可见时落 0（连播），
  // 否则落「画面比例」（`aR.2.smali:410`、`:538`）。
  int SettingsDefaultTile() const { return ShowAutoNextTile() ? 0 : 1; }

  // 画面比例选项（官方 `PlayerAspectRatioModel`，顺序与取值都不是 0..3：
  // 默认=0、4:3=5、16:9=4、21:9=6；`C0722aR.java:496-509`）。
  static constexpr int kAspectValues[4] = {0, 5, 4, 6};
  static const wchar_t* AspectLabel(int i)
  {
    static const wchar_t* kLabels[4] = {L"默认", L"4:3", L"16:9", L"21:9"};
    return (i >= 0 && i < 4) ? kLabels[i] : L"";
  }
  static std::string AspectItemId(int index)
  {
    return "player-aspect-" + std::to_string(index);
  }

  static std::string DecodeItemId(int index)
  {
    return "player-decode-" + std::to_string(index);
  }

  // 高级设置（issue #130）子页：中列 3 项 + 右列选项（官方 `list_view_advance_setting_layout`）。
  // 宽度 1320 按官方两列等分（各 640 + 40 间距），x = 520 / 1200。
  static constexpr float kAdvListX = 520.0f;
  static constexpr float kAdvDetailX = 1200.0f;
  static constexpr float kAdvColW = 640.0f;
  // 图像显示提示 `video_display_tips` 26sp、右列 640 宽折 3 行，每行 34，下面 marginTop 10。
  static constexpr float kAdvHintTop = 40.0f;
  static constexpr float kAdvHintLineH = 34.0f;
  static constexpr float kAdvHintH = 3.0f * kAdvHintLineH;
  static constexpr float kAdvDetailTop = kAdvHintTop + kAdvHintH + 10.0f;
  // 右列选项行高 64（官方 `tv_video_display_switch` 高 240 ≈ 4 行、每行 60；取 64 让
  // 4 行选项连同上方 3 行提示一起落在 444 的抽屉视口内，末尾 432 < 444）。
  static constexpr float kAdvOptionH = 64.0f;
  static std::string AdvItemId(int index) { return "player-adv-" + std::to_string(index); }
  static std::string AdvOptionId(int tab, int index)
  {
    return "player-adv-opt-" + std::to_string(tab) + "-" + std::to_string(index);
  }
  // 音频直通（#142）：官方 `PlayerAudioPassSwitchModel` 的三档（0 关闭 / 1 自动 / 2 强制开启）
  // 在右列的展示顺序是 auto(1) → open(2) → close(0)；文案取官方字符串
  // `auto`/`audio_passthrough_type_open`/`audio_passthrough_type_close`。
  static constexpr int kPassthroughValues[3] = {1, 2, 0};
  static int PassthroughOptionIndex(int mode) { return mode == 1 ? 0 : (mode == 2 ? 1 : 2); }
  static const wchar_t* PassthroughLabel(int mode)
  {
    return mode == 1 ? L"自动" : (mode == 2 ? L"强制开启" : L"关闭");
  }

  // 选中态优先取播放层实际生效值（官方优先 `isVideoDecoder()`），但只有会话就绪后
  // 的快照才算数——重建期间读到的可能是上一会话的解码器；未就绪回落偏好。
  bool DecodingSelectionSoft() const
  {
    if (m_mediaInfoValid && m_mediaReady) return !m_mediaInfo.hwDecode;
    return m_decodePreferenceSoft;
  }

  void LayoutSettingsList()
  {
    const bool showAuto = ShowAutoNextTile();
    const int count = showAuto ? 5 : 4;
    float contentH = static_cast<float>(count) * (kDrawerItemH + kDrawerItemGap) - kDrawerItemGap;
    // 连播右栏带「跳过片头片尾」时内容比左列高（提示行 + 两行），滚动范围按右栏算，
    // 否则焦点落到第二行时会被裁掉（issue #86）。
    if (m_settingsTile == 0 && ShowTitleTrailer())
    {
      const float trailerBottom = 96.0f + (kDrawerItemH + kDrawerItemGap) * 2.0f + 36.0f + 36.0f +
                                  20.0f + (kDrawerItemH + kDrawerItemGap) * 2.0f - kDrawerItemGap;
      if (trailerBottom > contentH) contentH = trailerBottom;
    }
    // 高级（issue #130 / #143）图像显示右列有 4 行选项（含杜比视界），内容比左列高时按右列算。
    if (m_settingsTile == 4 && m_advTab == 0)
    {
      const float advBottom =
          kAdvDetailTop + (kAdvOptionH + kDrawerItemGap) * 4.0f - kDrawerItemGap;
      if (advBottom > contentH) contentH = advBottom;
    }
    m_drawerScroll.SetExtents(kDrawerH, contentH);
    int row = 0;
    for (int i = 0; i < 5; ++i)
    {
      if (i == 0 && !showAuto) continue;  // 非剧集/视频：隐藏「连播」tile
      const std::string id = "player-set-" + std::to_string(i);
      const float contentY =
          40.0f + static_cast<float>(row) * (kDrawerItemH + kDrawerItemGap);
      ++row;
      if (!SettingsRowEnabled(i))
      {
        AddDrawerItemInert(id, 80.0f, contentY, 400.0f, kDrawerItemH);
        continue;
      }
      // 左列 tile 在 A 上都没有动作：官方 `qh0.1` 的点击分派只处理右栏选项，
      // 右栏切换是焦点驱动的（官方 `YQ` 的 setOnFocusListener）。
      // 只有「高级」需要显式右方向：中列列表顶部与左列 tile 页面对不齐，按几何就近会跳错列
      // （官方 `G9` 在 lt_advanced 的右键里直接 `p0.requestFocus()`）。
      std::function<bool(Key)> tileDir;
      if (i == 4)
      {
        tileDir = [this](Key key) {
          if (key != Key::DPadRight && key != Key::LeftThumbRight && key != Key::Right)
            return false;
          Host().Focus().SetFocusById(AdvItemId(m_advTab));
          return true;
        };
      }
      AddDrawerItem(id, 80.0f, contentY, 400.0f, kDrawerItemH, []() {}, {}, std::move(tileDir));
    }
    // 右栏：焦点所在 tile 的内容区（x=520 起、marginStart 40、占满剩余宽度 1320）。
    // 连播（官方 `scroll_view_auto_and_title`）：提示「自动连播」+ 开启/关闭两行
    // （`；提示行在 Render 里画，行从 96 起 —— 官方 hint 36 高 + marginTop 20）。
    // 官方的「跳过片头片尾」区块只在 `type==Episode && play_config != null` 时出现（`Y()`），
    // 它点开的是时长对话框，C++ 侧尚未移植，这里不画死开关。
    if (m_settingsTile == 0)
    {
      AddDrawerItem("player-auto-open", 520.0f, 96.0f, 1320.0f, kDrawerItemH,
                    [this]() { SelectAutoNext(true); });
      AddDrawerItem("player-auto-close", 520.0f, 96.0f + (kDrawerItemH + kDrawerItemGap),
                    1320.0f, kDrawerItemH, [this]() { SelectAutoNext(false); });
      // 官方 `fragment_play_setting.xml` 的 `list_view_title_trailer_hint`（marginTop 36、28sp）
      // + `list_view_title_trailer`（marginTop 20、行高 80、间距 8）：两行「片头时长 / 片尾时长」。
      if (ShowTitleTrailer())
      {
        const float hintTop = 96.0f + (kDrawerItemH + kDrawerItemGap) * 2.0f + 36.0f;
        const float listTop = hintTop + 36.0f + 20.0f;
        AddDrawerItem("player-trailer-opening", 520.0f, listTop, 1320.0f, kDrawerItemH,
                      [this]() { OpenTrailerSetting(true); });
        AddDrawerItem("player-trailer-ending", 520.0f, listTop + (kDrawerItemH + kDrawerItemGap),
                      1320.0f, kDrawerItemH, [this]() { OpenTrailerSetting(false); });
      }
    }
    if (m_settingsTile == 1)
    {
      for (int i = 0; i < 4; ++i)
      {
        const int value = kAspectValues[i];
        AddDrawerItem(AspectItemId(i), 520.0f,
                      40.0f + static_cast<float>(i) * (kDrawerItemH + kDrawerItemGap), 1320.0f,
                      kDrawerItemH, [this, value]() { SelectAspectRatio(value); });
      }
    }
    if (m_settingsTile == 2)
    {
      // 播放信息：提示「在屏幕上显示播放信息」+ 开启/关闭两行（官方 `video_info_group`）。
      // 行 id 不能叫 `player-info-close` —— 那是面板自己右上角那个关闭按钮的 id。
      AddDrawerItem("player-info-switch-open", 520.0f, 96.0f, 1320.0f, kDrawerItemH,
                    [this]() { SelectInfoPanel(true); });
      AddDrawerItem("player-info-switch-close", 520.0f, 96.0f + (kDrawerItemH + kDrawerItemGap),
                    1320.0f, kDrawerItemH, [this]() { SelectInfoPanel(false); });
    }
    if (m_settingsTile == 3)
    {
      // 解码方式（issue #103）：与画面比例同宽的右栏列表，顺序固定「硬解 → 软解」。
      AddDrawerItem(DecodeItemId(0), 520.0f, 40.0f, 1320.0f, kDrawerItemH,
                    [this]() { SelectDecodingMode(false); });
      AddDrawerItem(DecodeItemId(1), 520.0f, 40.0f + (kDrawerItemH + kDrawerItemGap), 1320.0f,
                    kDrawerItemH, [this]() { SelectDecodingMode(true); });
    }
    if (m_settingsTile == 4)
    {
      // 高级设置（issue #130 / #142 / #143）：中列三项「图像显示 / 声道 / 音频直通」全部可用；
      // 图像显示四档（自动 / SDR / HDR / 杜比视界）按官方顺序全部可聚焦。
      const int tab = (m_advTab >= 0 && m_advTab <= 2) ? m_advTab : 0;
      for (int i = 0; i < 3; ++i)
      {
        const float y = 40.0f + static_cast<float>(i) * (kDrawerItemH + kDrawerItemGap);
        const std::string id = AdvItemId(i);
        AddDrawerItem(id, kAdvListX, y, kAdvColW, kDrawerItemH, []() {}, {},
                      [this, i](Key key) {
                        if (key == Key::DPadLeft || key == Key::LeftThumbLeft ||
                            key == Key::Left)
                        {
                          Host().Focus().SetFocusById("player-set-4");
                          return true;
                        }
                        if (key == Key::DPadRight || key == Key::LeftThumbRight ||
                            key == Key::Right)
                        {
                          const int opt =
                              i == 0 ? ((m_videoDisplayMode >= 0 && m_videoDisplayMode <= 3)
                                            ? m_videoDisplayMode
                                            : 0)
                                     : (i == 1 ? (m_audioChannelMode == 0 ? 0 : 1)
                                               : PassthroughOptionIndex(m_audioPassthroughMode));
                          Host().Focus().SetFocusById(AdvOptionId(i, opt));
                          return true;
                        }
                        // 中列上下显式走相邻项（越界吞掉，不走几何）。
                        if (key == Key::DPadUp || key == Key::LeftThumbUp || key == Key::Up)
                        {
                          if (i > 0) Host().Focus().SetFocusById(AdvItemId(i - 1));
                          return true;
                        }
                        if (key == Key::DPadDown || key == Key::LeftThumbDown || key == Key::Down)
                        {
                          if (i < 2) Host().Focus().SetFocusById(AdvItemId(i + 1));
                          return true;
                        }
                        return false;
                      });
      }
      if (tab == 0)
      {
        // 图像显示：自动 / SDR / HDR / 杜比视界（#143 第 4 档解禁）。顺序与取值照官方
        // `PlayerVideoDisplaySwitchModel`（0 自动 / 1 SDR / 2 HDR / 3 杜比视界）。
        for (int i = 0; i < 4; ++i)
        {
          const float y =
              kAdvDetailTop + static_cast<float>(i) * (kAdvOptionH + kDrawerItemGap);
          const std::string id = AdvOptionId(0, i);
          AddDrawerItem(id, kAdvDetailX, y, kAdvColW, kAdvOptionH,
                        [this, i]() { SelectVideoDisplayMode(i); }, {},
                        [this, i](Key key) {
                          if (key == Key::DPadLeft || key == Key::LeftThumbLeft ||
                              key == Key::Left)
                          {
                            Host().Focus().SetFocusById(AdvItemId(0));
                            return true;
                          }
                          // 上下行显式走相邻选项（首行上/末行下吞掉）。
                          // 不交给几何：行高 64 时首行底边与左列 tile 顶边恰好齐平，
                          // FocusManager 的纵向最近行会按 major=0 跳到左列（同列横向远的也算）。
                          if (key == Key::DPadUp || key == Key::LeftThumbUp || key == Key::Up)
                          {
                            if (i > 0) Host().Focus().SetFocusById(AdvOptionId(0, i - 1));
                            return true;
                          }
                          if (key == Key::DPadDown || key == Key::LeftThumbDown || key == Key::Down)
                          {
                            if (i < 3) Host().Focus().SetFocusById(AdvOptionId(0, i + 1));
                            return true;
                          }
                          return false;
                        });
        }
      }
      else if (tab == 1)
      {
        // 声道：立体声 / 环绕声（官方 `PlayerAudioChannelMode`：0 立体声 / 1 环绕声）。
        for (int i = 0; i < 2; ++i)
        {
          const float y = 40.0f + static_cast<float>(i) * (kAdvOptionH + kDrawerItemGap);
          AddDrawerItem(AdvOptionId(1, i), kAdvDetailX, y, kAdvColW, kAdvOptionH,
                        [this, i]() { SelectAudioChannelMode(i); }, {},
                        [this, i](Key key) {
                          if (key == Key::DPadLeft || key == Key::LeftThumbLeft ||
                              key == Key::Left)
                          {
                            Host().Focus().SetFocusById(AdvItemId(1));
                            return true;
                          }
                          // 上下行显式走相邻选项（两行之外吞掉，同样不走几何）。
                          if (key == Key::DPadUp || key == Key::LeftThumbUp || key == Key::Up)
                          {
                            if (i > 0) Host().Focus().SetFocusById(AdvOptionId(1, i - 1));
                            return true;
                          }
                          if (key == Key::DPadDown || key == Key::LeftThumbDown || key == Key::Down)
                          {
                            if (i < 1) Host().Focus().SetFocusById(AdvOptionId(1, i + 1));
                            return true;
                          }
                          return false;
                        });
        }
      }
      else
      {
        // 音频直通（#142）：自动 / 强制开启 / 关闭。列表顺序与取值照官方
        // `PlayerAudioPassSwitchModel`（数据列表 auto=1、open=2、close=0；文案 `auto` /
        // `audio_passthrough_type_open`=强制开启 / `audio_passthrough_type_close`=关闭）。
        for (int i = 0; i < 3; ++i)
        {
          const float y = 40.0f + static_cast<float>(i) * (kAdvOptionH + kDrawerItemGap);
          const int mode = kPassthroughValues[i];
          AddDrawerItem(AdvOptionId(2, i), kAdvDetailX, y, kAdvColW, kAdvOptionH,
                        [this, mode]() { SelectAudioPassthroughMode(mode); }, {},
                        [this, i](Key key) {
                          if (key == Key::DPadLeft || key == Key::LeftThumbLeft ||
                              key == Key::Left)
                          {
                            Host().Focus().SetFocusById(AdvItemId(2));
                            return true;
                          }
                          // 上下行显式走相邻选项（三行之外吞掉，不走几何）。
                          if (key == Key::DPadUp || key == Key::LeftThumbUp || key == Key::Up)
                          {
                            if (i > 0) Host().Focus().SetFocusById(AdvOptionId(2, i - 1));
                            return true;
                          }
                          if (key == Key::DPadDown || key == Key::LeftThumbDown || key == Key::Down)
                          {
                            if (i < 2) Host().Focus().SetFocusById(AdvOptionId(2, i + 1));
                            return true;
                          }
                          return false;
                        });
        }
      }
    }
  }

  // 自动连播开关（官方 `PlayerAutoSwitchModel`：开启 / 关闭，选中写 `VideoPlayEntity.autoNext`，
  // 按视频 guid —— 我们落 LocalState `player_autonext_<guid>`：「1」= 开、「0」= 关、
  // 缺省 = 开（官方 `KT.d()` 的 null 视作 true）。
  // 与播完行为的关系照官方 `TrimPlayerView` 的完成分支：`zD = KT.d()` 为真时
  // `postAtTime(..., 3000L)` 自动切下一集；为假时停在结束页，只留「下个视频」按钮。
  // 不重启播放器、没有网络请求（官方 `qh0.1.java:11412-11554`）。
  void SelectAutoNext(bool enabled)
  {
    if (enabled == m_autoNext) return;
    m_autoNext = enabled;
    Host().Context().services.Storage().SetString("player_autonext_" + m_guid,
                                                  enabled ? "1" : "0");
    // 结束页已经弹出时才切换：立刻按新值起/停倒计时。
    if (m_endPanel && m_endHasNext)
      m_endAutoNextRemain = enabled ? kEndAutoNextSeconds : 0.0;
    FnTv::Log("UI 播放：自动连播 -> %s（已落盘 player_autonext_%s）", enabled ? "开启" : "关闭",
              m_guid.c_str());
  }

  // 画面比例：写本地（官方 `KT.f` 写 Room 的 `VideoPlayEntity.aspectRatio`，按视频 guid；
  // 我们没有 Room，用 LocalState 键 `player_aspect_<guid>` 等价替代），再通知桥改几何。
  // 不重启播放器、没有网络请求（官方 `qh0.1.java:1986-2008`）。
  void SelectAspectRatio(int value)
  {
    if (value != 4 && value != 5 && value != 6) value = 0;
    if (value == m_aspectRatio) return;
    m_aspectRatio = value;
    Host().Context().services.Storage().SetString("player_aspect_" + m_guid,
                                                  std::to_string(value));
    Host().Context().playback.SetAspectRatio(value);
    FnTv::Log("UI 播放：画面比例 -> %d（已落盘 player_aspect_%s）", value, m_guid.c_str());
  }

  // 解码方式（issue #103）：CODEC_FORCE_SOFTWARE 只在视频流 Open() 读取，因此不是热切；
  // 先记目标并更新桥标志，再按当前位置整体重开（与官方 rePlay 同形态）。
  void SelectDecodingMode(bool forceSoftware)
  {
    if (m_decodeSwitchPending) return;
    if (DecodingSelectionSoft() == forceSoftware) return;
    if (m_url.empty())
    {
      // 首次取流地址还没回来：没有流可重开。只保存偏好并下发桥，play/info 回包后
      // TryOpenPlannedPlayback 打开时就按新档位建解码器（评审发现 2：空地址重开会
      // 以失败的错误页盖住随后成功播放的画面）。
      m_decodePreferenceSoft = forceSoftware;
      Host().Context().playback.SetDecodingMode(forceSoftware);
      Host().Context().services.Storage().SetString("player_decode_" + m_guid,
                                                    forceSoftware ? "1" : "0");
      FnTv::Log("UI 播放：解码方式 -> %s（取流地址未就绪，只保存偏好，不重开）",
                forceSoftware ? "软解" : "硬解");
      return;
    }
    m_decodeSwitchPending = true;
    m_decodeSwitchTargetSoft = forceSoftware;
    Host().Context().playback.SetDecodingMode(forceSoftware);
    const int64_t keepMs = std::max<int64_t>(0, m_positionMs);
    FnTv::Log("UI 播放：切换解码方式 -> %s，保进度 %lld ms 重开",
              forceSoftware ? "软解" : "硬解", static_cast<long long>(keepMs));
    PrepareReopen(keepMs);
    Host().Context().playback.CloseAsync();
    ReopenManagedPlayback(keepMs);
    if (m_state == PlaybackState::Error || !m_error.empty()) FinishDecodingSwitch(false);
  }

  void FinishDecodingSwitch(bool success)
  {
    const bool targetSoft = m_decodeSwitchTargetSoft;
    const bool actualSoft = m_mediaInfoValid ? !m_mediaInfo.hwDecode : targetSoft;
    m_decodeSwitchPending = false;
    if (success)
    {
      m_decodePreferenceSoft = targetSoft;
      Host().Context().services.Storage().SetString("player_decode_" + m_guid,
                                                    targetSoft ? "1" : "0");
      Host().ShowToast(targetSoft ? L"切换为软解成功" : L"切换为硬解成功");
      FnTv::Log("UI 播放：解码方式 -> %s（实际=%s，已落盘 player_decode_%s）",
                targetSoft ? "软解" : "硬解", actualSoft ? "软解" : "硬解", m_guid.c_str());
      return;
    }
    // 失败不覆盖偏好；把桥也恢复到原偏好，避免后续重开继续沿用失败的本次尝试。
    Host().Context().playback.SetDecodingMode(m_decodePreferenceSoft);
    Host().ShowToast(targetSoft ? L"切换为软解失败" : L"切换为硬解失败");
    if (m_drawerOpen) Host().Focus().SetFocusById("player-set-3");
    FnTv::Log("UI 播放：解码方式切换失败（目标=%s，实际=%s，保留偏好=%s）",
              targetSoft ? "软解" : "硬解", actualSoft ? "软解" : "硬解",
              m_decodePreferenceSoft ? "软解" : "硬解");
  }

  void EvaluateDecodingSwitch(ScreenContext& ctx)
  {
    if (!m_decodeSwitchPending) return;
    // 重开失败走错误页（桥只回调 OnError，`m_state` 不一定是 Error）；此时清掉 pending，
    // 否则 decodebusy 永久为 1、后续切档全被挡住。
    if (m_state == PlaybackState::Error || !m_error.empty())
    {
      FinishDecodingSwitch(false);
      return;
    }
    // 就绪边界是 OnPlaybackReady（AVStarted）：CVideoPlayer::OpenFile() 一返回就报 Playing，
    // 此时新视频解码器还没创建，CProcessInfo 里仍是上一会话的档位（issue #103 实机
    // 切软解立刻误报「切换为软解失败」的根因）。就绪后直接取一次最新快照判实际解码器。
    if (!m_mediaReady) return;
    PlaybackMediaInfo media;
    if (!ctx.playback.MediaInfo(media)) return;  // 渲染锁忙：下一帧再取
    m_mediaInfo = media;
    m_mediaInfoValid = true;
    m_infoTickAt = m_nowSeconds;
    FinishDecodingSwitch((!media.hwDecode) == m_decodeSwitchTargetSoft);
  }

  // 高级设置（issue #130）：声道与图像显示都要在 sink Initialize / 渲染器 Configure 读取，
  // 不是热切 —— 写全局偏好后按当前位置整体重开（与官方 `rePlay()` 同形态）。
  void SelectAudioChannelMode(int mode)
  {
    if (mode != 0 && mode != 1) mode = 1;
    if (mode == m_audioChannelMode) return;
    m_audioChannelMode = mode;
    Host().Context().services.Storage().SetString("player_audio_channel", std::to_string(mode));
    Host().Context().playback.SetAudioChannelMode(mode);
    if (m_url.empty())
    {
      // 取流地址未就绪（首播 play/info 在途）：只保存偏好、通知桥，不重开（评审发现 2）。
      FnTv::Log("UI 播放：声道 -> %s（取流地址未就绪，只保存偏好，不重开）",
                mode == 0 ? "立体声" : "环绕声");
      return;
    }
    const int64_t keepMs = std::max<int64_t>(0, m_positionMs);
    FnTv::Log("UI 播放：声道 -> %s，保进度 %lld ms 重开", mode == 0 ? "立体声" : "环绕声",
              static_cast<long long>(keepMs));
    PrepareReopen(keepMs);
    Host().Context().playback.CloseAsync();
    ReopenManagedPlayback(keepMs);
  }

  static const char* VideoDisplayName(int mode)
  {
    return mode == 1 ? "SDR" : (mode == 2 ? "HDR" : (mode == 3 ? "杜比视界" : "自动"));
  }

  void SelectVideoDisplayMode(int mode)
  {
    // #143：四档（0 自动 / 1 SDR / 2 HDR / 3 杜比视界）；其它值按自动
    if (mode < 1 || mode > 3) mode = 0;
    if (mode == m_videoDisplayMode) return;
    m_videoDisplayMode = mode;
    Host().Context().services.Storage().SetString("player_video_display", std::to_string(mode));
    Host().Context().playback.SetVideoDisplayMode(mode);
    if (m_url.empty())
    {
      // 同声道：加载期只保存偏好，随后 play/info 回包打开时按新偏好 Configure。
      FnTv::Log("UI 播放：图像显示 -> %s（取流地址未就绪，只保存偏好，不重开）",
                VideoDisplayName(mode));
      return;
    }
    const int64_t keepMs = std::max<int64_t>(0, m_positionMs);
    FnTv::Log("UI 播放：图像显示 -> %s，保进度 %lld ms 重开", VideoDisplayName(mode),
              static_cast<long long>(keepMs));
    PrepareReopen(keepMs);
    Host().Context().playback.CloseAsync();
    ReopenManagedPlayback(keepMs);
  }

  // 音频直通（#142，官方 `PlayerAudioPassSwitchModel`：0 关闭 / 1 自动 / 2 强制开启）。
  // 与声道/图像显示一样是「重开才生效」的全局偏好（官方 `setAudioPassthrough` 后 `rePlay()`）：
  // 写全局偏好、通知桥，再按当前位置整体重开；取流地址未就绪时只存偏好不重开。
  void SelectAudioPassthroughMode(int mode)
  {
    if (mode != 1 && mode != 2) mode = 0;
    if (mode == m_audioPassthroughMode) return;
    m_audioPassthroughMode = mode;
    Host().Context().services.Storage().SetString("player_audio_passthrough", std::to_string(mode));
    Host().Context().playback.SetAudioPassthroughMode(mode);
    if (m_url.empty())
    {
      FnTv::Log("UI 播放：音频直通 -> %s（取流地址未就绪，只保存偏好，不重开）",
                mode == 1 ? "自动" : (mode == 2 ? "强制开启" : "关闭"));
      return;
    }
    const int64_t keepMs = std::max<int64_t>(0, m_positionMs);
    FnTv::Log("UI 播放：音频直通 -> %s，保进度 %lld ms 重开",
              mode == 1 ? "自动" : (mode == 2 ? "强制开启" : "关闭"),
              static_cast<long long>(keepMs));
    PrepareReopen(keepMs);
    Host().Context().playback.CloseAsync();
    ReopenManagedPlayback(keepMs);
  }

  // ---------------- issue #86：跳过片头片尾时长设置（官方 `TitleTrailerSettingDialog`）----------------
  // 官方用两个 Dialog + 共享可变 `PlayConfig` + 事件总线（`O20`/`G10` + `notifyDataSetChanged`）
  // 在设置框、分秒选择器和右栏列表之间同步。这里用同一份值类型草稿 + 每帧从成员重算：
  //   · `m_trailerDialog`：0 关 / 1 设置框 / 2 分秒选择器（单一模态作用域，切换时只换状态）；
  //   · 警告、灰态、时长文案都是草稿的纯函数，保存成功后改成员即可，下一帧自动刷新。

  int TrailerDurationSec() const
  {
    // 官方 `TitleTrailerSettingDialog.j()` / `C0839bi.c()`：播放器时长优先，回包未到时用
    // play/info 的 item.duration 兜底。
    if (m_durationMs > 0) return static_cast<int>(m_durationMs / 1000);
    return m_playDurationSec;
  }

  static std::wstring TrailerFmtDuration(int seconds)
  {
    if (seconds < 0) seconds = 0;
    const int h = seconds / 3600;
    const int m = (seconds % 3600) / 60;
    const int sec = seconds % 60;
    if (h > 0)
      return std::to_wstring(h) + L" 小时 " + std::to_wstring(m) + L" 分 " +
             std::to_wstring(sec) + L" 秒";
    if (m > 0) return std::to_wstring(m) + L" 分 " + std::to_wstring(sec) + L" 秒";
    // 官方 `TitleTrailerSettingDialog.k()` 的 else 分支也用 `_m_s`（「0 分 S 秒」）。
    return std::to_wstring(m) + L" 分 " + std::to_wstring(sec) + L" 秒";
  }

  // 当前设置框是否可把「当前时间」一键写进草稿：片头看已播、片尾看剩余，均 <= 10 分钟
  // （官方 `TitleTrailerSettingDialog.k()` 的 `z`）。
  bool TrailerPlayedAvailable() const
  {
    const int dur = TrailerDurationSec();
    const int pos = std::max(0, static_cast<int>(m_positionMs / 1000));
    if (m_trailerIsOpening) return pos <= kTrailerMaxSeconds;
    return dur - pos <= kTrailerMaxSeconds;
  }

  // 官方 `TitleTrailerSettingDialog.l(PlayConfig)` 的两条警告：单条超过片长 / 片头+片尾超过片长。
  wchar_t const* TrailerWarnText() const
  {
    const int dur = TrailerDurationSec();
    if (dur <= 0) return nullptr;
    if (m_trailerIsOpening)
    {
      if (m_trailerDraftOpening > dur) return L"超过视频时长";
    }
    else if (m_trailerDraftEnding > dur)
    {
      return L"超过视频时长";
    }
    if (m_trailerDraftEnding + m_trailerDraftOpening > dur) return L"片头片尾相加超过视频时长";
    return nullptr;
  }

  std::wstring TrailerPlayedTitle() const
  {
    const int dur = TrailerDurationSec();
    const int pos = std::max(0, static_cast<int>(m_positionMs / 1000));
    if (m_trailerIsOpening) return L"当前播放时间：" + TrailerFmtDuration(pos);
    return L"当前播放剩余时间：" + TrailerFmtDuration(std::max(0, dur - pos));
  }

  // 官方 `CH.onShow` 的 `movie_title_effect_range`：`《 剧名 》`，Episode 再补「第 N 季」
  // （<0 未知季 / ==0 特别篇 / >0 第 N 季）。
  std::wstring TrailerEffectText() const
  {
    std::wstring tv = m_seriesTitle.empty() ? m_title : Wide(m_seriesTitle);
    std::wstring out = L"生效范围: 《 " + tv + L" 》";
    if (m_playType == "Episode")
    {
      out += L"\t";
      if (m_seasonNumber < 0)
        out += L"未知季";
      else if (m_seasonNumber == 0)
        out += L"特别篇";
      else
        out += L"第 " + std::to_wstring(m_seasonNumber) + L" 季";
    }
    return out;
  }

  void OpenTrailerSetting(bool isOpening)
  {
    if (m_trailerDialog != 0) return;
    m_trailerDialog = 1;
    m_trailerIsOpening = isOpening;
    m_trailerDraftOpening = m_skipOpeningSec;
    m_trailerDraftEnding = m_skipEndingSec;
    m_trailerBusy = false;
    Host().Focus().PushModal("player-trailer");
    // 官方 onShow：当前时间可用 → 落「当前播放时间」行，否则落「自定义」。
    Host().Focus().SetFocusById(TrailerPlayedAvailable() ? "player-trailer-played"
                                                         : "player-trailer-custom");
    FnTv::Log("UI 播放：打开片头片尾设置（%s）草稿 %d/%d", isOpening ? "片头" : "片尾",
              m_trailerDraftOpening, m_trailerDraftEnding);
  }

  void CloseTrailerSetting()
  {
    if (m_trailerDialog != 1) return;
    m_trailerDialog = 0;
    Host().Focus().PopModal();
  }

  void ClickTrailerPlayed()
  {
    if (!TrailerPlayedAvailable())
    {
      Host().ShowToast(m_trailerIsOpening ? L"不支持超过 10 分钟的片头"
                                          : L"不支持超过 10 分钟的片尾");
      return;
    }
    const int dur = TrailerDurationSec();
    const int pos = std::max(0, static_cast<int>(m_positionMs / 1000));
    if (m_trailerIsOpening)
      m_trailerDraftOpening = pos;
    else
      m_trailerDraftEnding = std::max(0, dur - pos);
  }

  // 点「自定义」：进分秒选择器。官方先算一个初始秒数：草稿为 0 时，片头取当前已播、片尾取
  // 当前剩余（均须 < 10 分钟），否则从 0 开始（`TitleTrailerSettingDialog.onClick` 的 i）。
  void OpenTrailerPicker()
  {
    if (m_trailerDialog != 1) return;
    const int dur = TrailerDurationSec();
    const int pos = std::max(0, static_cast<int>(m_positionMs / 1000));
    const int cur = m_trailerIsOpening ? m_trailerDraftOpening : m_trailerDraftEnding;
    int total = cur;
    if (total <= 0)
    {
      if (m_trailerIsOpening)
        total = pos < kTrailerMaxSeconds ? pos : 0;
      else
      {
        const int remain = dur - pos;
        total = (remain < kTrailerMaxSeconds) ? std::max(0, remain) : 0;
      }
    }
    total = std::max(0, total);
    // 官方滚轮分钟列只有 0..9（50 行重复），分钟值按 10 取模（CH.onShow 定位到 252+分）。
    m_trailerPickerMinute = (total / 60) % 10;
    m_trailerPickerSecond = total % 60;
    m_trailerDialog = 2;
    Host().Focus().SetFocusById("player-trailer-minute");
    FnTv::Log("UI 播放：片头片尾选择器 %d:%02d", m_trailerPickerMinute, m_trailerPickerSecond);
  }

  void CloseTrailerPicker()
  {
    if (m_trailerDialog != 2) return;
    // 选择器关闭 = 回到设置框（官方 dismiss → O20 → `titleTrailerSettingDialog.show()`，
    // onShow 重新决定落点）。
    m_trailerDialog = 1;
    Host().Focus().SetFocusById(TrailerPlayedAvailable() ? "player-trailer-played"
                                                         : "player-trailer-custom");
  }

  void ConfirmTrailerPicker()
  {
    if (m_trailerDialog != 2) return;
    const int total = m_trailerPickerMinute * 60 + m_trailerPickerSecond;
    if (m_trailerIsOpening)
      m_trailerDraftOpening = total;
    else
      m_trailerDraftEnding = total;
    CloseTrailerPicker();
  }

  void AdjustTrailerPicker(int col, int delta)
  {
    if (col == 0)
      m_trailerPickerMinute = (m_trailerPickerMinute + delta + 10) % 10;
    else
      m_trailerPickerSecond = (m_trailerPickerSecond + delta + 60) % 60;
  }

  // 保存成功后就地更新本会话的 play_config（官方 `C2257s6`：写回全局 `PlayInfoModel`
  // 的 playConfig，并通知设置页列表刷新；这里重算跳过毫秒，下次片尾/起播即生效）。
  void ApplySkipConfig()
  {
    const int64_t durationMs = static_cast<int64_t>(m_playDurationSec) * 1000;
    const bool skipValid =
        durationMs <= 0 ||
        static_cast<int64_t>(m_skipOpeningSec + m_skipEndingSec) * 1000 <= durationMs - 5000;
    m_skipOpeningMs =
        (skipValid && m_skipOpeningSec > 0) ? static_cast<int64_t>(m_skipOpeningSec) * 1000 : 0;
    m_skipEndingMs =
        (skipValid && m_skipEndingSec >= 3) ? static_cast<int64_t>(m_skipEndingSec) * 1000 : 0;
  }

  // 提交草稿（官方 `TitleTrailerSettingDialog.onClick` → `AbstractC2123qb0.c` → `VB.x`）：
  // `keepDialog` = 重置分支（成功不关框、只刷新）；确定分支成功才关框。
  // 失败 toast 服务端 msg（空则「设置失败」），草稿保留供用户重试。
  void SubmitTrailerConfig(bool keepDialog)
  {
    if (m_trailerBusy || m_trailerDialog != 1) return;
    PlayConfig config;
    config.guid = m_seasonGuid;
    config.skipOpeningSec = m_trailerDraftOpening;
    config.skipEndingSec = m_trailerDraftEnding;
    const bool isOpening = m_trailerIsOpening;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    const std::string guid = m_guid;
    MessageQueue* queue = &Host().Messages();
    m_trailerBusy = true;
    Host().Context().vod.SetPlayConfigAsync(
        config, [this, queue, token, epoch, guid, config, keepDialog, isOpening](
                    ApiResult result) {
          queue->Post(0, [this, token, epoch, guid, config, keepDialog, isOpening, result]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            m_trailerBusy = false;
            if (!result.transportOk || result.code != 0)
            {
              std::wstring msg = Wide(result.message);
              if (msg.empty()) msg = L"设置失败";
              Host().ShowToast(msg);
              FnTv::Log("UI 播放：保存片头片尾失败（transport=%d code=%d）",
                        result.transportOk ? 1 : 0, result.code);
              return;
            }
            m_hasPlayConfig = true;
            m_skipOpeningSec = config.skipOpeningSec;
            m_skipEndingSec = config.skipEndingSec;
            ApplySkipConfig();
            const wchar_t* okText = isOpening ? L"跳过片头设置成功" : L"跳过片尾设置成功";
            if (!keepDialog) CloseTrailerSetting();
            Host().ShowToast(okText);
            FnTv::Log("UI 播放：保存片头片尾 guid=%s opening=%d ending=%d（%s）",
                      config.guid.c_str(), config.skipOpeningSec, config.skipEndingSec,
                      keepDialog ? "重置" : "确定");
          });
        });
  }

  struct TrailerSettingLayout
  {
    Rect panel{};
    Rect title{};
    Rect effect{};
    Rect warn{};
    Rect duration{};
    Rect played{};
    Rect custom{};
    Rect reset{};
    Rect confirm{};
    bool hasWarn = false;
  };

  TrailerSettingLayout TrailerLayout() const
  {
    TrailerSettingLayout out;
    const float contentW = kTrailerDialogW - 2.0f * kTrailerDialogPadX;
    // 高度先按内容链算：title(32sp≈44) → effect(24sp≈34) → border(1, mt24) → [warn(44, mt26)]
    // → duration(40sp≈56, mt26) → played(98, mt26) → custom(98, mt26) → buttons(68, mt26) → pad32。
    const wchar_t* warnText = TrailerWarnText();
    out.hasWarn = warnText != nullptr && *warnText != 0;
    float y = kTrailerDialogPadTop + 44.0f + 34.0f + 24.0f + 1.0f;
    if (out.hasWarn) y += 26.0f + 44.0f;
    y += 26.0f + 56.0f;
    y += 26.0f + kTrailerRowH;
    y += 26.0f + kTrailerRowH;
    y += 26.0f + kTrailerBtnH;
    const float panelH = y + kTrailerDialogPadBottom;
    out.panel = Rect{(kDesignWidth - kTrailerDialogW) * 0.5f,
                     (kDesignHeight - panelH) * 0.5f, kTrailerDialogW, panelH};
    const float x = out.panel.x + kTrailerDialogPadX;
    float cy = out.panel.y + kTrailerDialogPadTop;
    out.title = Rect{x, cy, contentW, 44.0f};
    cy += 44.0f;
    out.effect = Rect{x, cy, contentW, 34.0f};
    cy += 34.0f + 24.0f + 1.0f;
    if (out.hasWarn)
    {
      cy += 26.0f;
      out.warn = Rect{x, cy, contentW, 44.0f};
      cy += 44.0f;
    }
    cy += 26.0f;
    out.duration = Rect{x, cy, contentW, 56.0f};
    cy += 56.0f + 26.0f;
    out.played = Rect{x, cy, contentW, kTrailerRowH};
    cy += kTrailerRowH + 26.0f;
    out.custom = Rect{x, cy, contentW, kTrailerRowH};
    cy += kTrailerRowH + 26.0f;
    const float btnX = x + (contentW - (kTrailerBtnW * 2.0f + 12.0f)) * 0.5f;
    out.reset = Rect{btnX, cy, kTrailerBtnW, kTrailerBtnH};
    out.confirm = Rect{btnX + kTrailerBtnW + 12.0f, cy, kTrailerBtnW, kTrailerBtnH};
    return out;
  }

  // 分秒选择器几何（`dialog_title_trailer_picker.xml`）：650×204 居中、两列 245 宽、列距 24、
  // 选中带 245×68 垂直居中；行高 65。
  void TrailerPickerRects(Rect& panel, Rect& minuteCol, Rect& secondCol, Rect& minuteBand,
                          Rect& secondBand) const
  {
    panel = Rect{(kDesignWidth - kTrailerPickerW) * 0.5f,
                 (kDesignHeight - kTrailerPickerH) * 0.5f, kTrailerPickerW, kTrailerPickerH};
    const float totalW = kTrailerPickerColW * 2.0f + kTrailerPickerColGap;
    const float x0 = panel.x + (kTrailerPickerW - totalW) * 0.5f;
    minuteCol = Rect{x0, panel.y, kTrailerPickerColW, kTrailerPickerH};
    secondCol = Rect{x0 + kTrailerPickerColW + kTrailerPickerColGap, panel.y, kTrailerPickerColW,
                     kTrailerPickerH};
    const float bandY = panel.y + (kTrailerPickerH - kTrailerPickerSelectH) * 0.5f;
    minuteBand = Rect{minuteCol.x, bandY, kTrailerPickerColW, kTrailerPickerSelectH};
    secondBand = Rect{secondCol.x, bandY, kTrailerPickerColW, kTrailerPickerSelectH};
  }

  void LayoutTrailerDialog()
  {
    if (m_trailerDialog == 1)
    {
      const TrailerSettingLayout L = TrailerLayout();
      Host().Focus().AddModal("player-trailer-played", L.played, true,
                              [this]() { ClickTrailerPlayed(); }, {}, -1.0f, {}, false,
                              style::focusZoomXXSmall, ZoomTiming::Leanback);
      Host().Focus().AddModal("player-trailer-custom", L.custom, true,
                              [this]() { OpenTrailerPicker(); }, {}, -1.0f, {}, false,
                              style::focusZoomXXSmall, ZoomTiming::Leanback);
      Host().Focus().AddModal("player-trailer-reset", L.reset, true,
                              [this]() {
                                // 官方 Reset：只把当前对话框对应的字段写 0（另一项保持草稿值），
                                // 立即提交、成功不关框。
                                if (m_trailerIsOpening)
                                  m_trailerDraftOpening = 0;
                                else
                                  m_trailerDraftEnding = 0;
                                SubmitTrailerConfig(true);
                              },
                              {}, -1.0f, {}, false, style::focusZoomXXSmall,
                              ZoomTiming::Leanback);
      Host().Focus().AddModal("player-trailer-confirm", L.confirm, true,
                              [this]() { SubmitTrailerConfig(false); }, {}, -1.0f, {}, false,
                              style::focusZoomXXSmall, ZoomTiming::Leanback);
      return;
    }
    // 选择器：两列各一个焦点块；上下改值（循环），左右切列（焦点几何），A 确认。
    Rect panel, minuteCol, secondCol, minuteBand, secondBand;
    TrailerPickerRects(panel, minuteCol, secondCol, minuteBand, secondBand);
    auto dirHandler = [this](int col) {
      return [this, col](Key key) {
        if (key == Key::DPadUp || key == Key::LeftThumbUp || key == Key::Up)
        {
          AdjustTrailerPicker(col, -1);
          return true;
        }
        if (key == Key::DPadDown || key == Key::LeftThumbDown || key == Key::Down)
        {
          AdjustTrailerPicker(col, 1);
          return true;
        }
        return false;
      };
    };
    Host().Focus().AddModal(
        "player-trailer-minute", minuteCol, true, [this]() { ConfirmTrailerPicker(); }, {},
        -1.0f, {}, false, 1.0f, ZoomTiming::Leanback, dirHandler(0));
    Host().Focus().AddModal(
        "player-trailer-second", secondCol, true, [this]() { ConfirmTrailerPicker(); }, {},
        -1.0f, {}, false, 1.0f, ZoomTiming::Leanback, dirHandler(1));
  }

  void RenderTrailerDialog(IDrawContext& dc)
  {
    // Dialog 默认 dimAmount 0.5（官方 `BaseComponentDialog` 的 `window.setDimAmount`）→ 50% 黑。
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, color::scrim);
    if (m_trailerDialog == 2)
    {
      Rect panel, minuteCol, secondCol, minuteBand, secondBand;
      TrailerPickerRects(panel, minuteCol, secondCol, minuteBand, secondBand);
      dc.FillRoundedRect(panel, 16.0f, kTrailerDialogBg);
      dc.StrokeRoundedRect(panel, 16.0f, 1.0f, style::borderBorder0);
      const Rect cols[2] = {minuteCol, secondCol};
      const Rect bands[2] = {minuteBand, secondBand};
      const wchar_t* units[2] = {L"分", L"秒"};
      const int values[2] = {m_trailerPickerMinute, m_trailerPickerSecond};
      const char* ids[2] = {"player-trailer-minute", "player-trailer-second"};
      const int mods[2] = {10, 60};
      for (int c = 0; c < 2; ++c)
      {
        const bool colFocused = Host().Focus().IsFocused(ids[c]);
        const Rect& band = bands[c];
        dc.FillRoundedRect(band, 34.0f,
                           colFocused ? style::bgTabFocus : Color::FromBytes(0xFF, 0xFF, 0xFF, 0x1A));
        dc.PushClip(cols[c]);
        // 滚轮：选中项居中，上下各露出 2 行（行高 65，循环取值）。
        for (int k = -2; k <= 2; ++k)
        {
          const int val = ((values[c] + k) % mods[c] + mods[c]) % mods[c];
          const float rowCy = band.y + band.h * 0.5f + static_cast<float>(k) * kTrailerPickerItemH;
          const Rect row{cols[c].x, rowCy - kTrailerPickerItemH * 0.5f, cols[c].w,
                         kTrailerPickerItemH};
          if (k == 0)
          {
            const Color ink = colFocused ? style::textTitleFix : style::textDesc;
            TextStyle num = Text(28.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
            TextStyle unit = Text(26.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
            const std::wstring n = std::to_wstring(val);
            const Size nSize = dc.MeasureText(n, num);
            const Size uSize = dc.MeasureText(units[c], unit);
            const float groupW = nSize.w + 4.0f + uSize.w;
            const float gx = cols[c].x + (cols[c].w - groupW) * 0.5f;
            dc.DrawText(n, Rect{gx, row.y, nSize.w + 2.0f, row.h}, num);
            dc.DrawText(units[c], Rect{gx + nSize.w + 4.0f, row.y, uSize.w + 4.0f, row.h}, unit);
          }
          else
          {
            TextStyle dim = Text(28.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
            dc.DrawText(std::to_wstring(val), row, dim);
          }
        }
        dc.PopClip();
      }
      return;
    }

    const TrailerSettingLayout L = TrailerLayout();
    dc.FillRoundedRect(L.panel, 16.0f, kTrailerDialogBg);
    dc.StrokeRoundedRect(L.panel, 16.0f, 1.0f, style::borderBorder0);
    // 标题 32sp text_title；副标题 24sp text_prose。
    dc.DrawText(m_trailerIsOpening ? L"片头时长" : L"片尾时长", L.title,
                Text(32.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle));
    dc.DrawText(TrailerEffectText(), L.effect,
                Text(24.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Middle));
    // 分隔线：官方 `title_trailer_setting_border` 1dp `border_border_1`（放在 effect 下方 24）。
    dc.FillRect(Rect{L.panel.x + kTrailerDialogPadX, L.effect.Bottom() + 24.0f,
                     L.panel.w - 2.0f * kTrailerDialogPadX, 1.0f},
                style::borderBorder1);
    if (L.hasWarn)
    {
      dc.FillRoundedRect(L.warn, 8.0f, kTrailerWarnBg);
      IconStyle warnIcon{32.0f, kTrailerWarnInk};
      dc.DrawIcon(kIconAlertCircle, Rect{L.warn.x + 16.0f, L.warn.y + (L.warn.h - 32.0f) * 0.5f,
                                         32.0f, 32.0f},
                  warnIcon);
      dc.DrawText(TrailerWarnText(),
                  Rect{L.warn.x + 16.0f + 32.0f + 6.0f, L.warn.y,
                       L.warn.w - 54.0f, L.warn.h},
                  Text(26.0f, kTrailerWarnInk, 400.0f, HAlign::Left, VAlign::Middle));
    }
    // 当前设置值（40sp text_prose，居中）：min 分 sec 秒（官方 l() 只取分/秒）。
    {
      const int cur = m_trailerIsOpening ? m_trailerDraftOpening : m_trailerDraftEnding;
      const int m = (cur % 3600) / 60;
      const int s = cur % 60;
      const std::wstring dur =
          std::to_wstring(m) + L" 分 " + std::to_wstring(s) + L" 秒";
      dc.DrawText(dur, L.duration,
                  Text(40.0f, color::textProse, 400.0f, HAlign::Center, VAlign::Middle));
    }
    // 两行 TrimListTile：当前播放时间/剩余时间（不可用时整体置灰）、自定义。
    const bool playedOn = Host().Focus().IsFocused("player-trailer-played");
    const bool playedAvail = TrailerPlayedAvailable();
    {
      const Rect& r = L.played;
      dc.FillRoundedRect(r, 16.0f, playedOn ? style::bgTabFocus : style::fillFill2);
      const Color ink = playedOn ? (playedAvail ? style::textTitleFix : Color::FromBytes(0x10, 0x11, 0x14, 0x59))
                                 : (playedAvail ? color::textProse : Color::FromBytes(0xFF, 0xFF, 0xFF, 0x59));
      dc.DrawText(TrailerPlayedTitle(), Rect{r.x + 36.0f, r.y, r.w - 72.0f - 200.0f, r.h},
                  Text(28.0f, ink, 400.0f, HAlign::Left, VAlign::Middle));
      const wchar_t* trailing = m_trailerIsOpening ? L"设为片头" : L"设为片尾";
      dc.DrawText(trailing, Rect{r.x + 36.0f, r.y, r.w - 72.0f - 32.0f, r.h},
                  Text(24.0f, ink, 400.0f, HAlign::Right, VAlign::Middle));
    }
    {
      const Rect& r = L.custom;
      const bool focused = Host().Focus().IsFocused("player-trailer-custom");
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      const Color ink = focused ? style::textTitleFix : color::textProse;
      dc.DrawText(L"自定义", Rect{r.x + 36.0f, r.y, r.w - 72.0f - 80.0f, r.h},
                  Text(28.0f, ink, 400.0f, HAlign::Left, VAlign::Middle));
      IconStyle arrow;
      arrow.size = 36.0f;
      arrow.color = ink;
      dc.DrawIcon(kIconArrowRight,
                  Rect{r.Right() - 36.0f - 32.0f - 36.0f, r.y + (r.h - 36.0f) * 0.5f, 36.0f,
                       36.0f},
                  arrow);
    }
    // 底部两枚 250×68 圆角 40 胶囊：重置 / 确定（常态 bg_tab_default #CC2F3035 + text_desc，
    // 聚焦 text_title #FFFFFF + text_title_fix）。
    auto drawBtn = [&](Rect const& r, char const* id, wchar_t const* label) {
      const bool focused = Host().Focus().IsFocused(id);
      dc.FillRoundedRect(r, 40.0f,
                         focused ? style::bgTabFocus : style::bgTabDefault);
      dc.DrawText(label, r,
                  Text(26.0f, focused ? style::textTitleFix : style::textDesc, 400.0f,
                       HAlign::Center, VAlign::Middle));
    };
    drawBtn(L.reset, "player-trailer-reset", L"重置");
    drawBtn(L.confirm, "player-trailer-confirm", L"确定");
  }

  // 字幕页（官方 `fragment_subtitle.xml` + `C2774y60.java:106-290`）。
  // 左列两个入口互斥：选中「选择字幕」→ 右侧显示字幕列表；选中「调整字幕」→ 右侧显示
  // 「调整位置/大小/偏移/重置」四行。当前字幕不支持调整时，右侧整体换成一行说明
  // （官方 `enableView`），且不注册焦点 —— 不给死开关。
  void LayoutSubtitlePage()
  {
    const float tileX = kSubtitlePadX;
    const float contentY0 = kSubtitleTileTop;

    const float listX = kSubtitlePadX + kSubtitleTileW + kSubtitleListGapX;
    const float listW = kDesignWidth - listX - kSubtitlePadX;

    // 左列两个入口（400×80，间距 8）。两种子页都存在，注册在分支之前。
    // 它们是独立列表、不随右栏滚动（官方 `fragment_subtitle.xml` 的 lt_* 不在 lv_select 里），
    // 所以按屏幕坐标直接注册（`AddDrawerItem` 会套用右栏的滚动偏移）。
    // 「焦点即切右栏」（官方 `setOnFocusListener`，没有点击语义），A 键不做事。
    const float fixedY = kDrawerBottom - m_drawerH + contentY0;
    auto addFixedTile = [&](std::string id, float y, std::function<void(bool)> onFocus,
                            std::function<bool(Key)> onDirection) {
      const Rect r{tileX, y, kSubtitleTileW, kSubtitleTileH};
      m_drawerItemRects.push_back(r);
      m_drawerItemIds.push_back(id);
      m_drawerItemContent.emplace_back(id, contentY0);
      Host().Focus().Add(id, r, true, []() {}, std::move(onFocus), -1.0f, {}, false, 1.0f,
                         ZoomTiming::Leanback, std::move(onDirection));
      return r;
    };
    m_subtitleTileRects[0] =
        addFixedTile("player-sub-tab-select", fixedY,
                     [this](bool focused) {
                       if (focused) m_subtitleAdjustPage = false;
                     },
                     [this](Key key) {
                       if (key != Key::DPadRight && key != Key::LeftThumbRight && key != Key::Right)
                         return false;
                       // 没有真实轨时列表里只有「添加字幕」行，「关闭」行不注册（官方同语义）。
                       if (m_subtitleTracks.empty())
                         Host().Focus().SetFocusById("player-sub-add");
                       else
                       {
                         const int index = SubtitleDisplayIndex();
                         Host().Focus().SetFocusById(SubtitleItemId(index));
                       }
                       return true;
                     });
    m_subtitleTileRects[1] =
        addFixedTile("player-sub-tab-adjust", fixedY + kSubtitleTileH + kSubtitleTileGap,
                     [this](bool focused) {
                       if (focused) m_subtitleAdjustPage = true;
                     },
                     [this](Key key) {
                       if (key != Key::DPadRight && key != Key::LeftThumbRight && key != Key::Right)
                         return false;
                       if (SubtitleAdjustable()) Host().Focus().SetFocusById("player-sub-adjust-0");
                       return true;
                     });

    if (!m_subtitleAdjustPage)
    {
      // 选择字幕列表骨架（官方 `C0839bi.l()` + `Q()`）：
      //   [0] 添加字幕 → [1] 关闭 → 内置轨 → 「长按编辑外挂字幕」提示 → 外挂轨。
      // 提示行是 inert（不可聚焦，只画标签），只在有外挂轨时出现。
      // 「关闭」行只在有真实轨时插入（官方 `Q()` 用 `k()` 判断：无真实轨就 remove）；
      // 「添加字幕」行永远在，删光字幕后仍要能从列表里再加。
      const bool hasExternal = std::any_of(
          m_subtitleTracks.begin(), m_subtitleTracks.end(),
          [](SubtitleTrack const& t) { return t.isExternal; });
      const bool hasTracks = !m_subtitleTracks.empty();
      // 行序：0=添加、（有轨时）1=关闭、其后是轨；提示行插在第一个外挂轨前。
      // 轨迹下标一律以行 id 末尾的数字为准（`SubtitleItemId`），不按行序推算 ——
      // 无轨时行序与下标不再是固定偏移。
      const int rows = static_cast<int>(m_subtitleTracks.size()) + (hasTracks ? 1 : 0) + 1 +
                       (hasExternal ? 1 : 0);
      const float contentH =
          static_cast<float>(rows) * (kDrawerItemH + kDrawerItemGap) - kDrawerItemGap;
      m_drawerScroll.SetExtents(kDrawerH - kDrawerListPadY * 2.0f, contentH);

      // 右列表按内容坐标（随滚动）。
      float rowY = kDrawerListPadY;
      auto nextRow = [&]() {
        const float y = rowY;
        rowY += kDrawerItemH + kDrawerItemGap;
        return y;
      };
      AddDrawerItem("player-sub-add", listX, nextRow(), listW, kDrawerItemH,
                    [this]() { OnAddSubtitleClicked(); });
      if (hasTracks)
      {
        AddDrawerItem(SubtitleItemId(-1), listX, nextRow(), listW, kDrawerItemH,
                      [this]() { SelectSubtitle(-1); });
      }
      bool hintAdded = false;
      for (int i = 0; i < static_cast<int>(m_subtitleTracks.size()); ++i)
      {
        if (m_subtitleTracks[static_cast<size_t>(i)].isExternal && !hintAdded)
        {
          AddDrawerItemInert("player-sub-hint-edit", listX, nextRow(), listW, kDrawerItemH);
          hintAdded = true;
        }
        AddDrawerItem(SubtitleItemId(i), listX, nextRow(), listW, kDrawerItemH,
                      [this, i]() { SelectSubtitle(i); });
      }
      return;
    }

    // 调整字幕：不支持调整时只画一行说明、不注册焦点。
    if (!SubtitleAdjustable())
    {
      m_drawerScroll.SetExtents(kDrawerH - kDrawerListPadY * 2.0f, 0.0f);
      return;
    }
    constexpr int kAdjustRows = 4;
    const float contentH = static_cast<float>(kAdjustRows) * (kDrawerItemH + kDrawerItemGap) -
                           kDrawerItemGap;
    m_drawerScroll.SetExtents(kDrawerH - kDrawerListPadY * 2.0f, contentH);
    for (int i = 0; i < kAdjustRows; ++i)
    {
      const int index = i;
      AddDrawerItem("player-sub-adjust-" + std::to_string(i), listX,
                    kDrawerListPadY + static_cast<float>(i) * (kDrawerItemH + kDrawerItemGap),
                    listW, kDrawerItemH, [this, index]() { ActivateSubtitleAdjust(index); });
    }
  }

  // 字幕轨的行 id：-1 = 关闭项，>=0 = `m_subtitleTracks` 下标。
  // 前缀必须和 tab 入口 / 调整项区分开（"player-sub-" 会同时匹配
  // "player-sub-tab-select" 与 "player-sub-adjust-N"，之前在这里 stoi 抛异常崩过）。
  static std::string SubtitleItemId(int index)
  {
    return "player-subrow-" + std::to_string(index);
  }

  // 音频列表（`fragment_audio.xml`）：`PlayerSelectListView` 1150 宽居中、上下 padding 40，
  // 行 80 高、行距 8。没有关闭项、没有左列入口，整页就是一张列表。
  static std::string AudioItemId(int index) { return "player-audirow-" + std::to_string(index); }

  void LayoutAudioPage()
  {
    const float contentH = static_cast<float>(m_audioTracks.size()) * (kDrawerItemH + kDrawerItemGap) -
                           (m_audioTracks.empty() ? 0.0f : kDrawerItemGap);
    m_drawerScroll.SetExtents(kDrawerH - kDrawerListPadY * 2.0f, contentH);
    const float x = (kDesignWidth - kDrawerListW) * 0.5f;
    for (int i = 0; i < static_cast<int>(m_audioTracks.size()); ++i)
    {
      const int index = i;
      AddDrawerItem(AudioItemId(i), x,
                    kDrawerListPadY + static_cast<float>(i) * (kDrawerItemH + kDrawerItemGap),
                    kDrawerListW, kDrawerItemH, [this, index]() { SelectAudio(index); });
    }
  }

  // 当前字幕能否调位置/大小/偏移（官方 `C2774y60.f0()`）：
  //   · 没选字幕（关闭）→ 不能；
  //   · 内置图像字幕（PGS）→ 直连原画会话可以（渲染器已有图像路径，见
  //     `CSubtitleRenderer::RenderImageOverlay`）；转码会话不允许（官方同：HLS 里没有
  //     字幕流，PGS 只可能出现在直连）。
  bool SubtitleAdjustable() const
  {
    const int selected = SubtitleDisplayIndex();
    if (selected < 0 || selected >= static_cast<int>(m_subtitleTracks.size())) return false;
    const SubtitleTrack& track = m_subtitleTracks[static_cast<size_t>(selected)];
    if (track.isPgs && !track.isExternal)
      return !m_transcodeSession;
    return true;
  }

  // 偏移只对外挂（非图像）字幕开放：官方 `C2774y60` 里内置轨与 PGS 都只弹
  // 「当前字幕不支持调整偏移」、不开对话框（内置轨改偏移要重开流重同步）。
  bool SubtitleOffsetAdjustable() const
  {
    if (!SubtitleAdjustable()) return false;
    const SubtitleTrack& track = m_subtitleTracks[static_cast<size_t>(SubtitleDisplayIndex())];
    return track.isExternal && !track.isPgs;
  }

  void SelectSubtitle(int index)
  {
    const ui::SubtitleSnapshot snap = m_subtitle.Snapshot();
    auto isCurrentTarget = [&snap](ui::SubtitleTarget const& target, bool& pending) {
      if (snap.pending && SameSubtitleTarget(snap.pendingTarget, target))
      {
        pending = true;
        return true;
      }
      pending = false;
      return !snap.pending && SameSubtitleTarget(snap.applied, target);
    };
    if (index < 0)
    {
      bool pending = false;
      if (isCurrentTarget(ui::SubtitleTarget::Closed(), pending))
      {
        Host().ShowToast(L"已关闭字幕");
        return;
      }
      m_subtitleUserPickedThisSession = true;
      m_subtitleResetOp = 0;
      const uint64_t op = SetSubtitleDesired(ui::SubtitleTarget::Closed());
      FnTv::Log("UI 播放：用户关闭字幕 op=%llu（%s）",
                static_cast<unsigned long long>(op), m_subtitle.DebugString().c_str());
      PumpSubtitleActions();
      Host().ShowToast(L"已关闭字幕");
      return;
    }
    if (index >= static_cast<int>(m_subtitleTracks.size())) return;
    const SubtitleTrack& track = m_subtitleTracks[static_cast<size_t>(index)];
    const ui::SubtitleTarget target = SubtitleTargetForTrack(track);
    bool pending = false;
    if (isCurrentTarget(target, pending)) return;
    // 【先判后落】本地能判出放不出的轨，在改选中态之前就拒绝：不落勾、不写进度上报。
    // 否则坏轨会被 `play/record` 记住，下次起播又撞同一条。
    if (JudgedUnplayable(track))
    {
      Host().ShowToast(L"所选字幕解码失败，请切换其他字幕");
      FnTv::Log("UI 播放：字幕轨被本地闸门拒绝（transcode=%d ext=%d fmt=%s）",
                m_transcodeSession ? 1 : 0,
                track.isExternal ? 1 : 0, track.format.c_str());
      return;
    }
    if (!track.isExternal && track.index < 0)
    {
      Host().ShowToast(L"该字幕没有内嵌轨道号");
      return;
    }
    m_subtitleUserPickedThisSession = true;
    m_subtitleResetOp = 0;
    const uint64_t op = SetSubtitleDesired(target);
    if (m_transcodeSession && !track.isExternal && track.index >= 0)
      m_subtitleResetOp = op; // 运行中转码会话改语言才需要通知服务端重出 .vtt
    FnTv::Log("UI 播放：用户选择字幕 index=%d op=%llu（%s）", index,
              static_cast<unsigned long long>(op), m_subtitle.DebugString().c_str());
    PumpSubtitleActions();
  }

  int CurrentAudioStreamIndex() const
  {
    if (m_audioSelected < 0 || m_audioSelected >= static_cast<int>(m_audioTracks.size()))
      return -1;
    return m_audioTracks[static_cast<size_t>(m_audioSelected)].index;
  }

  // 把服务端 guid 解析成播放层要的内嵌轨道号（demux uniqueId）；解析不到返回 -1。
  // 起播时字幕/音轨列表可能还没到（预拉与 play/info 是两条异步线），此时返回 -1，
  // 起播由托管方式打开，字幕期望在列表与回包到齐后由 Coordinator 解析一次。
  int ResolveEmbeddedIndexByGuid(std::string const& guid, bool audio = false) const
  {
    if (guid.empty() || guid == kCloseSubtitleGuid) return -1;
    if (audio)
    {
      for (auto const& t : m_audioTracks)
        if (t.guid == guid && t.index >= 0) return t.index;
      return -1;
    }
    for (auto const& t : m_subtitleTracks)
      if (t.guid == guid && t.index >= 0) return t.index;
    return -1;
  }

  // 默认规则只用于“没有记住的字幕”或字幕元数据不可用；返回列表里可实际打开的一条。
  // 外挂不在这里直接选：没有明确偏好时不该顺手触发下载。
  int DefaultSubtitleIndex() const
  {
    for (size_t i = 0; i < m_subtitleTracks.size(); ++i)
    {
      const auto& t = m_subtitleTracks[i];
      if (t.isDefault && !t.isExternal && t.index >= 0 && !JudgedUnplayable(t))
        return static_cast<int>(i);
    }
    for (size_t i = 0; i < m_subtitleTracks.size(); ++i)
    {
      const auto& t = m_subtitleTracks[i];
      if (!t.isExternal && t.index >= 0 && !JudgedUnplayable(t))
        return static_cast<int>(i);
    }
    return -1;
  }

  // 播放地址已拿到后唯一的开播入口。视频起播不再等待字幕列表：先以托管方式打开，
  // 轨元数据到达后由 Coordinator 解析期望并等媒体就绪再应用。
  void TryOpenPlannedPlayback(ScreenContext&, int startAudioIndex)
  {
    if (m_openIssued) return;
    if (!OpenManagedPlayback(m_startMs, startAudioIndex))
    {
      m_error = "播放器未能开始打开视频";
      m_state = PlaybackState::Error;
      return;
    }
    // 打开成功 = 新会话已发出：清掉此前可能残留的错误页状态（评审发现 2：加载期误重开
    // 失败留下的错误页不能盖在随后成功播放的画面上）。
    if (!m_error.empty() || m_state == PlaybackState::Error)
    {
      m_error.clear();
      m_errorFocusDone = false;
      m_errorChooseQuality = false;
      m_errorQualityFocusPending = false;
      m_lastErrorCode = 0;
      if (m_state == PlaybackState::Error) m_state = PlaybackState::Opening;
    }
    FnTv::Log("UI 播放：播放器已按托管方式打开（%s）", m_subtitle.DebugString().c_str());
  }
  // 在线搜索字幕（官方 `SearchSubtitleDialog` + `dialog_search_subtitle.xml`）：
  // 居中 1260×940、圆角 48；顶部标题（当前文件名）+ 语言下拉（300×60）+ 分隔线 +
  // 结果列表（行 92 高：文件名 28sp + 「下载量：N」24sp + 右侧下载/已下载图标）。
  void OpenSubtitleSearch()
  {
    m_subSearchOpen = true;
    m_subSearchResults.clear();
    m_subSearchRects.clear();
    m_subSearchPanel = Rect{(kDesignWidth - 1260.0f) * 0.5f, (1080.0f - 940.0f) * 0.5f, 1260.0f,
                            940.0f};
    m_subSearchLangRect = Rect{m_subSearchPanel.x + m_subSearchPanel.w - 40.0f - 300.0f,
                               m_subSearchPanel.y + 40.0f, 300.0f, 60.0f};
    Host().Focus().PushModal("player-subsearch");
    // 条目本身在 LayoutSubtitleSearch 里每帧注册（模态层必须每帧重建）。
    RunSubtitleSearch();
  }

  // 「添加字幕」入口（官方 `OK.java` 的 add 分支）：非管理员直接进搜索；
  // 管理员弹 `AddSubtitleActionDialog` 三按钮（搜索 / 添加 NAS 文件 / 取消）。
  // admin 标记要异步取（/user/info），首次点进来时拉一次并缓存。
  void OnAddSubtitleClicked()
  {
    if (m_isAdmin >= 0)
    {
      if (m_isAdmin == 1)
        OpenAddSubtitleAction();
      else
        OpenSubtitleSearch();
      return;
    }
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    Host().Context().vod.GetUserInfoAsync(
        [this, queue, token, epoch, guid](ApiResult result, UserInfo info) {
          queue->Post(0, [this, token, epoch, guid, result, info]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            // 取不到就按非管理员处理（进搜索），不阻塞入口。
            m_isAdmin = (result.transportOk && result.code == 0 && info.admin) ? 1 : 0;
            if (m_isAdmin == 1)
              OpenAddSubtitleAction();
            else
              OpenSubtitleSearch();
          });
        });
  }

  void OpenAddSubtitleAction()
  {
    m_subAddActionOpen = true;
    m_subAddActionPanel = Rect{(kDesignWidth - 504.0f) * 0.5f, (1080.0f - 360.0f) * 0.5f,
                               504.0f, 360.0f};
    Host().Focus().PushModal("player-subaddaction");
    Host().Focus().SetFocusById("player-subadd-search");
  }

  void CloseAddSubtitleAction()
  {
    if (!m_subAddActionOpen) return;
    m_subAddActionOpen = false;
    Host().Focus().PopModal();
  }

  // 「网盘文件播放方式」弹窗（官方 `dialog_select_play_mode.xml`）：656 宽、圆角 48、
  // bg_pop_3 #eb2b2d33、1dp border_border_1、padding 40；标题 40sp 居中；
  // 分隔线 1dp（上下各 40）；云盘行（图标 70 + 昵称 32sp + VIP 标 56）；提示 26sp（上下 24/40）；
  // 两项卡片：padding 24/12、圆角 16、fill_fill_2 常态 / btn_focus(白) 聚焦、间距 24；
  // 卡内 27sp 粗标题 + 24sp 说明 + 右侧 34sp 勾。
  void LayoutPlayModeDialog()
  {
    const float kPanelW = 656.0f;
    const float kPad = 40.0f;
    const float kTitleH = 56.0f;
    const float kLineGap = 40.0f;
    const float kCloudRowH = 70.0f;
    const float kTipH = 78.0f;  // 26sp 说明最长 2 行（官方 wrap_content 自然换行）
    const float kItemH = 96.0f;  // 27sp 粗 + 24sp 说明（两行）+ 上下 12
    const float kGap = 24.0f;
    const float totalH =
        kPad + kTitleH + kLineGap + 1.0f + kLineGap + kCloudRowH + 24.0f + kTipH + 40.0f +
        kItemH + kGap + kItemH + kPad;
    m_playModePanel = Rect{(kDesignWidth - kPanelW) * 0.5f, (kDesignHeight - totalH) * 0.5f,
                           kPanelW, totalH};
    float y = m_playModePanel.y + kPad + kTitleH + kLineGap + 1.0f + kLineGap + kCloudRowH +
              24.0f + kTipH + 40.0f;
    const float itemX = m_playModePanel.x + kPad;
    const float itemW = kPanelW - kPad * 2.0f;
    m_playModeDirectRect = Rect{itemX, y, itemW, kItemH};
    m_playModeProxyRect = Rect{itemX, y + kItemH + kGap, itemW, kItemH};
    Host().Focus().AddModal("player-playmode-direct", m_playModeDirectRect, true,
                            [this]() { ChoosePlayMode(true); }, {}, -1.0f);
    Host().Focus().AddModal("player-playmode-proxy", m_playModeProxyRect, true,
                            [this]() { ChoosePlayMode(false); }, {}, -1.0f);
  }

  void RenderPlayModeDialog(IDrawContext& dc)
  {
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::dialogScrim);
    const Rect& p = m_playModePanel;
    dc.FillRoundedRect(p, 48.0f, Color::FromBytes(0x2B, 0x2D, 0x33, 0xEB));
    dc.StrokeRoundedRect(p, 48.0f, 1.0f, style::borderBorder1);
    const float pad = 40.0f;
    const float x = p.x + pad;
    const float w = p.w - pad * 2.0f;
    float y = p.y + pad;
    TextStyle title = Text(40.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Middle);
    dc.DrawText(L"网盘文件播放方式", Rect{x, y, w, 56.0f}, title);
    y += 56.0f + 40.0f;
    dc.FillRect(Rect{x, y, w, 1.0f}, Color::FromBytes(0xFF, 0xFF, 0xFF, 0x26));
    y += 1.0f + 40.0f;

    // 云盘行：图标 70 + 昵称 32sp + VIP 标 56 宽。
    float cx = x;
    char const* iconAsset = CloudIconAsset(m_cloudInfo);
    std::shared_ptr<IBitmap> icon = iconAsset ? Asset(Host().Context(), iconAsset) : nullptr;
    if (icon)
    {
      dc.DrawBitmap(icon, Rect{cx, y, 70.0f, 70.0f}, Rect{});
      cx += 70.0f;
    }
    TextStyle name = Text(32.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
    const std::wstring nick = Wide(m_cloudInfo.cloudNickName);
    if (!nick.empty())
    {
      const float nw = dc.MeasureText(nick, name).w;
      dc.DrawText(nick, Rect{cx + 16.0f, y, nw + 8.0f, 70.0f}, name);
      cx += 16.0f + nw + 16.0f;
    }
    std::shared_ptr<IBitmap> vip =
        Asset(Host().Context(), m_cloudInfo.isVip ? kAssetCloudVip : kAssetCloudNoVip);
    if (vip) dc.DrawBitmap(vip, Rect{cx, y + (70.0f - 42.0f) * 0.5f, 84.0f, 42.0f}, Rect{});
    y += 70.0f + 24.0f;
    TextStyle tip = Text(26.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Top, Overflow::Wrap);
    dc.DrawText(L"播放速度、画质等功能取决于网盘方规则。如遇播放异常，可尝试切换播放方式。",
                Rect{x, y, w, 78.0f}, tip);

    // 两项卡片：常态 fill_fill_2 #14ffffff；聚焦白底深字（官方 selector）。
    struct Item
    {
      char const* id;
      wchar_t const* label;
      wchar_t const* desc;
      bool direct;
      Rect rect;
      bool recommended;
    };
    const Item items[] = {
        {"player-playmode-direct", L"网盘直连播放", L"速度较快、省流", true, m_playModeDirectRect,
         true},
        {"player-playmode-proxy", L"NAS 代理播放", L"色调或音频异常时可尝试切换", false,
         m_playModeProxyRect, false},
    };
    const bool currentDirect = CloudDirectPrefEnabled();
    for (auto const& it : items)
    {
      const bool focused = Host().Focus().IsFocused(it.id);
      dc.FillRoundedRect(it.rect, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      const Color titleCol = focused ? style::textTitleFix : style::textTitle;
      const Color descCol = focused ? style::textDescFix : style::textDesc;
      const float tx = it.rect.x + 24.0f;
      TextStyle label = Text(27.0f, titleCol, style::weightBold, HAlign::Left, VAlign::Middle);
      dc.DrawText(it.label, Rect{tx, it.rect.y + 12.0f, it.rect.w - 48.0f, 36.0f}, label);
      if (it.recommended)
      {
        // 「推荐」小标（bg_select_play_mode_tag：brand #ff3374db 圆角 8、20sp 粗）。
        const std::wstring tag = L"推荐";
        TextStyle tagStyle = Text(20.0f, style::textTitle, style::weightBold);
        const float tagW = dc.MeasureText(tag, tagStyle).w + 16.0f;
        const float labelW = dc.MeasureText(it.label, label).w;
        const Rect tagRect{tx + labelW + 14.0f, it.rect.y + 20.0f, tagW, 28.0f};
        dc.FillRoundedRect(tagRect, 8.0f, Color::FromBytes(0x33, 0x74, 0xDB));
        dc.DrawText(tag, tagRect, Text(20.0f, style::textTitle, style::weightBold, HAlign::Center,
                                       VAlign::Middle));
      }
      TextStyle desc = Text(24.0f, descCol, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(it.desc, Rect{tx, it.rect.y + 48.0f, it.rect.w - 48.0f, 36.0f}, desc);
      // 右侧勾（当前生效的模式）；官方 `iv_nas_direct_select` / `iv_nas_proxy_select`。
      // 勾用图标字体（深色位图在未聚焦的深色卡片上看不见）；颜色随聚焦切换：
      // 聚焦白底用 text_title_fix，未聚焦深底用 text_title。
      if (it.direct == currentDirect)
      {
        IconStyle is{34.0f, focused ? style::textTitleFix : style::textTitle};
        dc.DrawIcon(kIconCheck, Rect{it.rect.Right() - 24.0f - 34.0f,
                                     it.rect.y + (it.rect.h - 34.0f) * 0.5f, 34.0f, 34.0f},
                    is);
      }
    }
  }

  // 每帧注册三按钮（官方 `dialog_add_subtitle_action.xml`：504 宽、标题 32sp、
  // 按钮 440 宽 66 高，搜索/添加间距 16、取消间距 32）。
  void LayoutAddSubtitleAction()
  {
    const Rect& p = m_subAddActionPanel;
    const float btnX = p.x + 32.0f;
    const float btnW = 440.0f;
    const float top = p.y + 48.0f + 48.0f + 43.0f;
    Host().Focus().AddModal("player-subadd-search", Rect{btnX, top, btnW, 66.0f}, true,
                            [this]() {
                              CloseAddSubtitleAction();
                              OpenSubtitleSearch();
                            },
                            {}, -1.0f);
    Host().Focus().AddModal("player-subadd-nas", Rect{btnX, top + 66.0f + 16.0f, btnW, 66.0f},
                            true,
                            [this]() {
                              CloseAddSubtitleAction();
                              OpenNasBrowse();
                            },
                            {}, -1.0f);
    Host().Focus().AddModal("player-subadd-cancel", Rect{btnX, top + 66.0f * 2.0f + 16.0f + 32.0f,
                                                         btnW, 66.0f},
                            true, [this]() { CloseAddSubtitleAction(); }, {}, -1.0f);
  }

  void RenderAddSubtitleAction(IDrawContext& dc)
  {
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, Color::FromBytes(0, 0, 0, 0x99));
    dc.FillRoundedRect(m_subAddActionPanel, 24.0f, style::popBg);
    TextStyle title = Text(32.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Middle);
    dc.DrawText(L"添加字幕",
                Rect{m_subAddActionPanel.x, m_subAddActionPanel.y + 48.0f, m_subAddActionPanel.w,
                     48.0f},
                title);
    // 与 LayoutAddSubtitleAction 同一份几何（搜索 66 高、间距 16；取消前再空 32）。
    const float btnX = m_subAddActionPanel.x + 32.0f;
    const float btnW = 440.0f;
    const float top = m_subAddActionPanel.y + 48.0f + 48.0f + 43.0f;
    struct Row
    {
      char const* id;
      wchar_t const* label;
      Rect rect;
    };
    const Row rows[] = {
        {"player-subadd-search", L"搜索字幕", Rect{btnX, top, btnW, 66.0f}},
        {"player-subadd-nas", L"添加 NAS 字幕文件", Rect{btnX, top + 66.0f + 16.0f, btnW, 66.0f}},
        {"player-subadd-cancel", L"取消",
         Rect{btnX, top + 66.0f * 2.0f + 16.0f + 32.0f, btnW, 66.0f}},
    };
    for (auto const& row : rows)
    {
      const bool focused = Host().Focus().IsFocused(row.id);
      dc.FillRoundedRect(row.rect, 33.0f, focused ? style::bgTabFocus : style::fillFill2);
      TextStyle t = Text(28.0f, focused ? style::textTitleFix : style::textTitle, 400.0f,
                         HAlign::Center, VAlign::Middle);
      dc.DrawText(row.label, row.rect, t);
    }
  }

  // ---- NAS 字幕文件浏览器（官方 `NasSubtitleFileRootView`，`server/path` 逐层列目录）----
  // 起点是当前媒体文件所在目录（`stream/list` 的 `path`）；取不到就从根开始。
  void OpenNasBrowse()
  {
    m_nasBrowseOpen = true;
    m_nasEntries.clear();
    m_nasRects.clear();
    m_nasPanel = Rect{(kDesignWidth - 900.0f) * 0.5f, (1080.0f - 800.0f) * 0.5f, 900.0f, 800.0f};
    m_nasPath.clear();
    const std::string& filePath = m_streams.filePath;
    if (!filePath.empty())
    {
      const size_t pos = filePath.find_last_of("/\\");
      if (pos != std::string::npos)
        m_nasPath = filePath.substr(0, pos);
    }
    Host().Focus().PushModal("player-nasbrowse");
    LoadNasDir(m_nasPath);
  }

  void CloseNasBrowse()
  {
    if (!m_nasBrowseOpen) return;
    m_nasBrowseOpen = false;
    m_nasEntries.clear();
    m_nasRects.clear();
    Host().Focus().PopModal();
  }

  void LoadNasDir(std::string const& path)
  {
    m_nasLoading = true;
    m_nasEntries.clear();
    m_nasRects.clear();
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    Host().Context().vod.ListServerPathAsync(
        path, [this, queue, token, epoch, guid, path](ApiResult result,
                                                      std::vector<IVodApi::ServerDirEntry> entries) {
          queue->Post(0, [this, token, epoch, guid, path, result,
                          entries = std::move(entries)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            m_nasLoading = false;
            if (!result.transportOk || result.code != 0)
            {
              Host().ShowToast(L"目录加载失败");
              FnTv::Log("UI 播放：NAS 目录加载失败 %s（code=%d）", path.c_str(), result.code);
              return;
            }
            m_nasPath = path;
            m_nasEntries = std::move(entries);
            // 官方按文件名排序、目录在前。
            std::stable_sort(m_nasEntries.begin(), m_nasEntries.end(),
                             [](IVodApi::ServerDirEntry const& a, IVodApi::ServerDirEntry const& b) {
                               if (a.isDir != b.isDir) return a.isDir;
                               return a.filename < b.filename;
                             });
            FnTv::Log("UI 播放：NAS 目录 %s → %zu 项", path.c_str(), m_nasEntries.size());
            if (!m_nasEntries.empty())
              Host().Focus().SetFocusById("player-nas-item-0");
            else
              Host().Focus().SetFocusById("player-nas-up");
          });
        });
  }

  void ActivateNasEntry(size_t index)
  {
    if (index >= m_nasEntries.size()) return;
    const IVodApi::ServerDirEntry entry = m_nasEntries[index];
    if (entry.isDir)
    {
      LoadNasDir(entry.path);
      return;
    }
    if (m_nasMarkPath == entry.path) return;
    m_nasMarkPath = entry.path;
    const std::string mediaGuid = m_record.mediaGuid;
    if (mediaGuid.empty())
    {
      Host().ShowToast(L"还没有拿到 media_guid，无法添加");
      m_nasMarkPath.clear();
      return;
    }
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    Host().ShowToast(L"正在添加字幕…");
    Host().Context().vod.MarkNasSubtitleAsync(
        mediaGuid, entry.path,
        [this, queue, token, epoch, guid](ApiResult result, SubtitleTrack track) {
          queue->Post(0, [this, token, epoch, guid, result, track = std::move(track)]() {
            m_nasMarkPath.clear();
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (!result.transportOk || result.code != 0 || track.guid.empty())
            {
              Host().ShowToast(L"添加字幕失败");
              FnTv::Log("UI 播放：NAS 字幕标记失败（code=%d）", result.code);
              return;
            }
            m_subtitleTracks.push_back(track);
            const int newIndex = static_cast<int>(m_subtitleTracks.size()) - 1;
            CloseNasBrowse();
            Host().ShowToast(L"字幕已添加");
            FnTv::Log("UI 播放：NAS 字幕已添加 %s", track.guid.c_str());
            SelectSubtitle(newIndex);
          });
        });
  }

  void LayoutNasBrowse()
  {
    Host().Focus().AddModal("player-nas-up",
                            Rect{m_nasPanel.x + 40.0f, m_nasPanel.y + 40.0f, 200.0f, 60.0f},
                            true,
                            [this]() {
                              if (m_nasPath.empty())
                              {
                                CloseNasBrowse();
                                return;
                              }
                              const size_t pos = m_nasPath.find_last_of("/\\");
                              std::string parent =
                                  pos == std::string::npos ? std::string() : m_nasPath.substr(0, pos);
                              LoadNasDir(parent);
                            },
                            {}, 12.0f);
    Host().Focus().AddModal("player-nas-close",
                            Rect{m_nasPanel.Right() - 240.0f, m_nasPanel.y + 40.0f, 200.0f, 60.0f},
                            true, [this]() { CloseNasBrowse(); }, {}, 12.0f);
    const float listTop = m_nasPanel.y + 40.0f + 60.0f + 24.0f;
    const float rowH = 76.0f;
    for (size_t i = 0; i < m_nasEntries.size(); ++i)
    {
      const Rect r{m_nasPanel.x + 40.0f, listTop + static_cast<float>(i) * rowH,
                   m_nasPanel.w - 80.0f, rowH - 8.0f};
      if (i < m_nasRects.size()) m_nasRects[i] = r;
      else m_nasRects.push_back(r);
      const size_t index = i;
      Host().Focus().AddModal("player-nas-item-" + std::to_string(i), r, true,
                              [this, index]() { ActivateNasEntry(index); }, {}, 12.0f);
    }
  }

  void RenderNasBrowse(IDrawContext& dc)
  {
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, Color::FromBytes(0, 0, 0, 0x99));
    dc.FillRoundedRect(m_nasPanel, 32.0f, style::popBg);
    TextStyle title = Text(28.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(m_nasPath.empty() ? L"NAS 文件" : Wide(m_nasPath),
                Rect{m_nasPanel.x + 40.0f, m_nasPanel.y + 40.0f, 500.0f, 60.0f}, title);
    auto drawButton = [&](const char* id, Rect r, const wchar_t* label) {
      const bool focused = Host().Focus().IsFocused(id);
      dc.FillRoundedRect(r, 12.0f, focused ? style::bgTabFocus : style::fillFill2);
      TextStyle t = Text(24.0f, focused ? style::textTitleFix : style::textTitle, 400.0f,
                         HAlign::Center, VAlign::Middle);
      dc.DrawText(label, r, t);
    };
    drawButton("player-nas-up",
               Rect{m_nasPanel.x + 40.0f, m_nasPanel.y + 40.0f, 200.0f, 60.0f},
               m_nasPath.empty() ? L"关闭" : L"上一级");
    drawButton("player-nas-close",
               Rect{m_nasPanel.Right() - 240.0f, m_nasPanel.y + 40.0f, 200.0f, 60.0f}, L"关闭");
    if (m_nasLoading)
    {
      TextStyle hint = Text(26.0f, style::textTips, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"加载中…", Rect{m_nasPanel.x, m_nasPanel.y + 400.0f, m_nasPanel.w, 60.0f}, hint);
      return;
    }
    if (m_nasEntries.empty())
    {
      TextStyle hint = Text(26.0f, style::textTips, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"这个目录下没有可用的字幕文件",
                  Rect{m_nasPanel.x, m_nasPanel.y + 400.0f, m_nasPanel.w, 60.0f}, hint);
      return;
    }
    for (size_t i = 0; i < m_nasEntries.size() && i < m_nasRects.size(); ++i)
    {
      const Rect& r = m_nasRects[i];
      const bool focused = Host().Focus().IsFocused("player-nas-item-" + std::to_string(i));
      dc.FillRoundedRect(r, 12.0f, focused ? style::bgTabFocus : style::fillFill2);
      const Color ink = focused ? style::textTitleFix : style::textTitle;
      const IVodApi::ServerDirEntry& e = m_nasEntries[i];
      IconStyle icon;
      icon.size = 32.0f;
      icon.color = ink;
      dc.DrawIcon(e.isDir ? kIconFolder : kIconDownload,
                  Rect{r.x + 24.0f, r.y + (r.h - 32.0f) * 0.5f, 32.0f, 32.0f}, icon);
      TextStyle name = Text(26.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(Wide(e.filename), Rect{r.x + 80.0f, r.y, r.w - 100.0f, r.h}, name);
    }
  }

  // ---- 长按删除外挂字幕（官方 `SubtitleDeleteDialog`，仅 `isExternal && !isPgs` 可删）----
  // 长按计时由帧 dt 推进（LongPressGesture）：到点立即打开删除框。目标在按下时已锁定
  // （`player-subrow-N`），按住期间只剩该行仍可删时才动作。
  void UpdateSubPress(double dtSeconds)
  {
    if (m_subDeleteOpen) return;
    if (!m_subPress.Frame(dtSeconds)) return;
    const int index = DeletableSubtitleRow(m_subPress.Target());
    if (index < 0) return;
    FnTv::Log("UI 播放：长按外挂字幕行 %s", m_subPress.Target().c_str());
    OpenSubDeleteDialog(index);
  }

  // 外挂字幕行（`player-subrow-N`，isExternal && !isPgs）在 `m_subtitleTracks` 里的下标；
  // 其它焦点（关闭行/内置轨/添加字幕等）返回 -1。
  int DeletableSubtitleRow(std::string const& focusedId) const
  {
    if (focusedId.rfind("player-subrow-", 0) != 0) return -1;
    const int index = std::atoi(focusedId.c_str() + 14);
    if (index < 0 || index >= static_cast<int>(m_subtitleTracks.size())) return -1;
    const SubtitleTrack& track = m_subtitleTracks[static_cast<size_t>(index)];
    return (track.isExternal && !track.isPgs) ? index : -1;
  }

  void OpenSubDeleteDialog(int index)
  {
    if (index < 0 || index >= static_cast<int>(m_subtitleTracks.size())) return;
    const SubtitleTrack& track = m_subtitleTracks[static_cast<size_t>(index)];
    if (!track.isExternal || track.isPgs) return;
    m_subDeleteOpen = true;
    m_subDeleteIndex = index;
    m_subDeletePanel = Rect{(kDesignWidth - 534.0f) * 0.5f, (1080.0f - 389.0f) * 0.5f, 534.0f,
                            389.0f};
    Host().Focus().PushModal("player-subdelete");
    Host().Focus().SetFocusById("player-subdelete-confirm");
  }

  void CloseSubDeleteDialog()
  {
    if (!m_subDeleteOpen) return;
    m_subDeleteOpen = false;
    m_subDeleteIndex = -1;
    Host().Focus().PopModal();
  }

  // `subtitle/del` 的 `label`（官方 `SubtitleDeleteDialog`：`subtitle.getLanguageName()`，
  // 是**已解析的显示名**，不是 ISO 码，也不带「 - 外挂」——那是行文本才拼的）。
  // 轨道结构上的 `languageName` 播放页没填，按同一套规则解析；未知语言官方回
  // 「未知字幕」，不发空串。
  std::string SubtitleDeleteLabel(SubtitleTrack const& t) const
  {
    std::wstring lang = Wide(t.languageName);
    if (lang.empty()) lang = LanguageName(t.language);
    if (lang.empty()) lang = L"未知字幕";
    return Narrow(lang);
  }

  void ConfirmSubDelete()
  {
    m_subPress.Reset();
    if (m_subDeleteIndex < 0 || m_subDeleteIndex >= static_cast<int>(m_subtitleTracks.size()))
    {
      CloseSubDeleteDialog();
      return;
    }
    const int index = m_subDeleteIndex;
    const SubtitleTrack track = m_subtitleTracks[static_cast<size_t>(index)];
    CloseSubDeleteDialog();
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    Host().Context().vod.DeleteSubtitleAsync(
        track.guid, SubtitleDeleteLabel(track),
        [this, queue, token, epoch, guid, index, track](ApiResult result) {
          queue->Post(0, [this, token, epoch, guid, index, track, result]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (!result.transportOk || result.code != 0)
            {
              Host().ShowToast(L"删除字幕失败");
              FnTv::Log("UI 播放：删除字幕失败（code=%d）", result.code);
              return;
            }
            if (index >= 0 && index < static_cast<int>(m_subtitleTracks.size()) &&
                m_subtitleTracks[static_cast<size_t>(index)].guid == track.guid)
            {
              const ui::SubtitleTarget removed = SubtitleTargetForTrack(track);
              const ui::SubtitleSnapshot snap = m_subtitle.Snapshot();
              const bool current =
                  SameSubtitleTarget(snap.applied, removed) ||
                  (snap.pending && SameSubtitleTarget(snap.pendingTarget, removed));
              m_subtitleTracks.erase(m_subtitleTracks.begin() + index);
              // 当前轨被删：通过 Coordinator 明确关闭；记录要等关闭回执后才更新。
              if (current)
              {
                m_subtitleUserPickedThisSession = true;
                m_subtitleResetOp = 0;
                const uint64_t op = SetSubtitleDesired(ui::SubtitleTarget::Closed());
                FnTv::Log("UI 播放：删除当前字幕 %s → 关闭 op=%llu", track.guid.c_str(),
                          static_cast<unsigned long long>(op));
                PumpSubtitleActions();
              }
            }
            Host().ShowToast(L"字幕已删除");
            FnTv::Log("UI 播放：字幕已删除 %s", track.guid.c_str());
          });
        });
  }

  // 每帧注册（官方 `dialog_subtitle_delete.xml`：标题 24sp + 文件名 28sp 粗体最多 2 行 +
  // 分隔线 + 删除/取消两个 68dp 胶囊）。
  void LayoutSubDeleteDialog()
  {
    const Rect& p = m_subDeletePanel;
    m_subDeleteConfirmRect = Rect{p.x + 32.0f, p.y + p.h - 32.0f - 68.0f * 2.0f - 6.0f,
                                  p.w - 64.0f, 68.0f};
    m_subDeleteCancelRect = Rect{p.x + 32.0f, p.y + p.h - 32.0f - 68.0f, p.w - 64.0f, 68.0f};
    Host().Focus().AddModal("player-subdelete-confirm", m_subDeleteConfirmRect, true,
                            [this]() { ConfirmSubDelete(); }, {}, 34.0f);
    Host().Focus().AddModal("player-subdelete-cancel", m_subDeleteCancelRect, true,
                            [this]() { CloseSubDeleteDialog(); }, {}, 34.0f);
  }

  void RenderSubDeleteDialog(IDrawContext& dc)
  {
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, Color::FromBytes(0, 0, 0, 0x99));
    dc.FillRoundedRect(m_subDeletePanel, 24.0f, style::popBg);
    TextStyle title = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
    dc.DrawText(L"删除字幕", Rect{m_subDeletePanel.x, m_subDeletePanel.y + 32.0f,
                                  m_subDeletePanel.w, 36.0f},
                title);
    std::wstring name;
    if (m_subDeleteIndex >= 0 &&
        m_subDeleteIndex < static_cast<int>(m_subtitleTracks.size()))
    {
      const SubtitleTrack& t = m_subtitleTracks[static_cast<size_t>(m_subDeleteIndex)];
      name = SubtitleRowTitle(t);
      if (!t.title.empty()) name = Wide(t.title);
    }
    TextStyle sub = Text(28.0f, style::textDesc, style::weightBold, HAlign::Center, VAlign::Middle);
    dc.DrawText(name,
                Rect{m_subDeletePanel.x + 32.0f, m_subDeletePanel.y + 32.0f + 36.0f + 24.0f,
                     m_subDeletePanel.w - 64.0f, 40.0f},
                sub);
    dc.FillRect(Rect{m_subDeletePanel.x + 32.0f, m_subDeletePanel.y + 389.0f - 32.0f - 68.0f * 2.0f - 6.0f - 29.0f,
                     m_subDeletePanel.w - 64.0f, 1.0f},
                style::fillFill3);
    auto drawCapsule = [&](const char* id, Rect r, const wchar_t* label, bool danger) {
      const bool focused = Host().Focus().IsFocused(id);
      dc.FillRoundedRect(
          r, 34.0f,
          focused ? (danger ? Color::FromBytes(0xBF, 0x00, 0x23) : style::bgTabFocus)
                  : style::fillFill2);
      TextStyle t = Text(26.0f, focused && !danger ? style::textTitleFix : style::textTitle, 400.0f,
                         HAlign::Center, VAlign::Middle);
      dc.DrawText(label, r, t);
    };
    drawCapsule("player-subdelete-confirm", m_subDeleteConfirmRect, L"删除", true);
    drawCapsule("player-subdelete-cancel", m_subDeleteCancelRect, L"取消", false);
  }


  void CloseSubtitleSearch()
  {
    if (!m_subSearchOpen) return;
    m_subSearchOpen = false;
    m_subSearchRects.clear();
    m_subSearchResults.clear();
    Host().Focus().PopModal();
  }

  // 官方只有 zh-CN / en 两项（`AbstractC2440uD.a`）。
  void ToggleSubSearchLanguage()
  {
    m_subSearchLan = (m_subSearchLan == "zh-CN") ? "en" : "zh-CN";
    RunSubtitleSearch();
  }

  void RunSubtitleSearch()
  {
    const std::string mediaGuid = m_record.mediaGuid;
    if (mediaGuid.empty())
    {
      Host().ShowToast(L"还没有拿到 media_guid，无法搜索");
      return;
    }
    m_subSearchLoading = true;
    m_subSearchResults.clear();
    m_subSearchRects.clear();
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    const std::string lan = m_subSearchLan;
    Host().Context().vod.SearchSubtitlesAsync(
        mediaGuid, lan,
        [this, queue, token, epoch, guid, lan](ApiResult result, std::string lanResult,
                                               std::vector<SubtitleSearchResult> items) {
          queue->Post(0, [this, token, epoch, guid, lan, result, lanResult,
                          items = std::move(items)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (lanResult != m_subSearchLan) return;  // 语言已切换，丢弃旧结果
            m_subSearchLoading = false;
            if (!result.transportOk || result.code != 0)
            {
              FnTv::Log("UI 播放：字幕搜索失败（code=%d）", result.code);
              return;
            }
            m_subSearchResults = std::move(items);
            FnTv::Log("UI 播放：字幕搜索 %s → %zu 条", lan.c_str(), m_subSearchResults.size());
            // 结果行的焦点注册由 LayoutSubtitleSearch 每帧做；这里只负责选中第一项。
            if (!m_subSearchResults.empty())
              Host().Focus().SetFocusById("player-subsearch-item-0");
          });
        });
  }

  void DownloadSearchResult(size_t index)
  {
    if (index >= m_subSearchResults.size()) return;
    const SubtitleSearchResult item = m_subSearchResults[index];
    if (item.trimId.empty())
    {
      Host().ShowToast(L"这条字幕没有 trim_id，无法下载");
      return;
    }
    const std::string mediaGuid = m_record.mediaGuid;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    Host().ShowToast(L"正在下载字幕…");
    Host().Context().vod.DownloadSubtitleAsync(
        mediaGuid, item.trimId,
        [this, queue, token, epoch, guid](ApiResult result, SubtitleTrack track) {
          queue->Post(0, [this, token, epoch, guid, result, track = std::move(track)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (!result.transportOk || result.code != 0 || track.guid.empty())
            {
              Host().ShowToast(L"下载字幕失败，请重试");
              FnTv::Log("UI 播放：下载字幕失败（code=%d）", result.code);
              return;
            }
            // 服务端返回的字幕轨直接并入列表（官方 `C1310h4` case 20 同做法）。
            m_subtitleTracks.push_back(track);
            const int newIndex = static_cast<int>(m_subtitleTracks.size()) - 1;
            CloseSubtitleSearch();
            Host().ShowToast(L"字幕已下载");
            FnTv::Log("UI 播放：字幕已下载 %s", track.guid.c_str());
            SelectSubtitle(newIndex);
          });
        });
  }

  // 调整字幕对话框（官方四个独立 Dialog）：
  //   1 位置  —— 贴右 316×300，上下键实时调（无确认按钮）
  //   2 大小  —— 贴右 260×520，5 档列表
  //   3 偏移  —— 贴右 437×300，左右键 ±100ms
  //   4 重置  —— 居中 534 宽，「重置 / 取消」两个胶囊
  void LayoutSubtitleAdjust()
  {
    constexpr float kMargin = 40.0f;
    switch (m_subAdjustDialog)
    {
    case 1:  // 位置
      m_subAdjustPanel = Rect{kDesignWidth - kMargin - 316.0f, (1080.0f - 300.0f) * 0.5f, 316.0f,
                              300.0f};
      // 整个面板一个焦点目标，方向键由 onDirection 处理（官方 dispatchKeyEvent 同理）。
      Host().Focus().AddModal("player-subadjust-body", m_subAdjustPanel, true, [this]() {},
                              {}, 16.0f, {}, false, 1.0f, ZoomTiming::Leanback,
                              [this](Key key) {
                                if (key == Key::DPadUp || key == Key::LeftThumbUp || key == Key::Up)
                                {
                                  m_subAdjustDir = 1;
                                  NudgeSubtitlePosition(true);
                                  return true;
                                }
                                if (key == Key::DPadDown || key == Key::LeftThumbDown || key == Key::Down)
                                {
                                  m_subAdjustDir = 2;
                                  NudgeSubtitlePosition(false);
                                  return true;
                                }
                                return false;
                              });
      break;
    case 3:  // 偏移
      m_subAdjustPanel = Rect{kDesignWidth - kMargin - 437.0f, (1080.0f - 300.0f) * 0.5f, 437.0f,
                              300.0f};
      Host().Focus().AddModal("player-subadjust-body", m_subAdjustPanel, true, [this]() {},
                              {}, 16.0f, {}, false, 1.0f, ZoomTiming::Leanback,
                              [this](Key key) {
                                // 官方整段调整包在「箭头缩放动画没在跑」的判据里，效果是
                                // 每 200ms 最多响应一次（按住不飙数字）。
                                if (m_nowSeconds - m_subAdjustLastOffsetAt < 0.2) return true;
                                if (key == Key::DPadRight || key == Key::LeftThumbRight || key == Key::Right)
                                {
                                  m_subAdjustLastOffsetAt = m_nowSeconds;
                                  m_subAdjustDir = 2;
                                  NudgeSubtitleOffset(true);
                                  return true;
                                }
                                if (key == Key::DPadLeft || key == Key::LeftThumbLeft || key == Key::Left)
                                {
                                  m_subAdjustLastOffsetAt = m_nowSeconds;
                                  m_subAdjustDir = 1;
                                  NudgeSubtitleOffset(false);
                                  return true;
                                }
                                return false;
                              });
      break;
    case 2:  // 大小
    {
      m_subAdjustPanel = Rect{kDesignWidth - kMargin - 260.0f, (1080.0f - 520.0f) * 0.5f, 260.0f,
                              520.0f};
      m_subAdjustRows.clear();
      // 官方 `lv_size` 撑满 520-40-40=440：5×80 + 4×10 正好填满，左右各 24。
      constexpr float kRowH = 80.0f;
      constexpr float kRowStep = 90.0f;
      const float top = m_subAdjustPanel.y + 40.0f;
      for (int i = 0; i < 5; ++i)
      {
        const Rect r{m_subAdjustPanel.x + 24.0f, top + static_cast<float>(i) * kRowStep,
                     m_subAdjustPanel.w - 48.0f, kRowH};
        m_subAdjustRows.push_back(r);
        const int scale = kFontScales[i];
        // 点击即生效，但**不关闭**对话框（官方只 `setSelectItem`，可连续对比档位）。
        Host().Focus().AddModal("player-subadjust-scale-" + std::to_string(i), r, true,
                                [this, scale]() {
                                  m_subtitleFontScale = scale;
                                  ApplySubtitleStyle();
                                  SaveSubtitleStyle();
                                },
                                {}, 12.0f);
      }
      break;
    }
    default:  // 4 重置
    {
      // 官方高度由内容撑开：padding 32×2 + 标题 34 + 24 + 说明 72 + 28 + 分隔线 1 + 24
      // + 按钮 68 + 6 + 68 = 389。原先固定 320 把两个按钮挤成重叠（间隔 -64）。
      constexpr float kPanelH = 389.0f;
      m_subAdjustPanel = Rect{(kDesignWidth - 534.0f) * 0.5f, (kDesignHeight - kPanelH) * 0.5f,
                              534.0f, kPanelH};
      m_subAdjustRows.clear();
      const Rect confirm{m_subAdjustPanel.x + 32.0f, m_subAdjustPanel.y + 215.0f,
                         m_subAdjustPanel.w - 64.0f, 68.0f};
      const Rect cancel{m_subAdjustPanel.x + 32.0f, m_subAdjustPanel.y + 289.0f,
                        m_subAdjustPanel.w - 64.0f, 68.0f};
      m_subAdjustRows.push_back(confirm);
      m_subAdjustRows.push_back(cancel);
      Host().Focus().AddModal("player-subadjust-confirm", confirm, true,
                              [this]() {
                                m_subtitleFontScale = 100;
                                m_subtitleMarginV = 30;
                                m_subtitleOffsetMs = 0;
                                ApplySubtitleStyle();
                                SaveSubtitleStyle();
                                CloseSubtitleAdjust();
                                Host().ShowToast(L"操作成功");
                              },
                              {}, 34.0f);
      Host().Focus().AddModal("player-subadjust-cancel", cancel, true,
                              [this]() { CloseSubtitleAdjust(); }, {}, 34.0f);
      break;
    }
    }
  }

  void RenderSubtitleAdjust(IDrawContext& dc)
  {
    // 官方三个贴右对话框与重置都是 `dimAmount=0`：不压暗视频、也没有黑遮罩。
    // 调位置时官方还会在屏幕上显示一条水平基线（`HorizontalLineView`）辅助对齐，关掉即消失。
    if (m_subAdjustDialog == 1)
    {
      const float baselineY = kDesignHeight - static_cast<float>(m_subtitleMarginV);
      // 基线要能在画面上看清（官方 `HorizontalLineView` 的颜色未在资源里确认），
      // 取 30% 白，而不是对话框分隔线那种 8%。
      dc.FillRect(Rect{0.0f, baselineY, kDesignWidth, 1.0f},
                  Color::FromBytes(0xFF, 0xFF, 0xFF, 0x4D));
    }
    dc.FillRoundedRect(m_subAdjustPanel, 16.0f, style::popBg);
    dc.StrokeRoundedRect(m_subAdjustPanel, 16.0f, 1.0f, Color::FromBytes(0xFF, 0xFF, 0xFF, 0x26));

    switch (m_subAdjustDialog)
    {
    case 1:  // 位置
    {
      const Rect& p = m_subAdjustPanel;
      // 上箭头（180° 旋转）+ 提示 + 下箭头（官方 iv_up/iv_down + subtitle_adjust_position_tips）。
      // 被按下的方向染品牌色，另一侧回 `text_prose`（官方 `setImageTintList`）。
      TextStyle up = Text(60.0f, m_subAdjustDir == 1 ? style::textBrand : style::textDesc, 400.0f,
                          HAlign::Center, VAlign::Middle);
      TextStyle down = Text(60.0f, m_subAdjustDir == 2 ? style::textBrand : style::textDesc, 400.0f,
                            HAlign::Center, VAlign::Middle);
      dc.DrawText(L"︿", Rect{p.x, p.y + 40.0f, p.w, 60.0f}, up);
      TextStyle tips = Text(28.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"按上下调整字幕位置",
                  Rect{p.x + 20.0f, p.y + 132.0f, p.w - 40.0f, 36.0f}, tips);
      dc.DrawText(L"﹀", Rect{p.x, p.y + 200.0f, p.w, 60.0f}, down);
      break;
    }
    case 3:  // 偏移
    {
      const Rect& p = m_subAdjustPanel;
      // 官方 `tv_offset`（60sp 粗体）+ 独立的「s」（32sp、marginTop 10），整组水平居中。
      TextStyle big = Text(60.0f, style::textTitle, style::weightBold, HAlign::Left,
                           VAlign::Middle);
      TextStyle unit = Text(32.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
      const std::wstring value = OffsetText(m_subtitleOffsetMs);
      const Size numSize = dc.MeasureText(value, big);
      const Size unitSize = dc.MeasureText(L"s", unit);
      const float groupW = numSize.w + 2.0f + unitSize.w;
      const float groupX = p.x + (p.w - groupW) * 0.5f;
      dc.DrawText(value, Rect{groupX, p.y + 48.0f, numSize.w + 2.0f, 80.0f}, big);
      dc.DrawText(L"s", Rect{groupX + numSize.w + 2.0f, p.y + 58.0f, unitSize.w + 4.0f,
                             40.0f},
                  unit);
      TextStyle left = Text(40.0f, m_subAdjustDir == 1 ? style::textBrand : style::textDesc, 400.0f,
                            HAlign::Center, VAlign::Middle);
      TextStyle right = Text(40.0f, m_subAdjustDir == 2 ? style::textBrand : style::textDesc,
                             400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"‹", Rect{p.x + 48.0f, p.y + 48.0f, 60.0f, 80.0f}, left);
      dc.DrawText(L"›", Rect{p.Right() - 108.0f, p.y + 48.0f, 60.0f, 80.0f}, right);
      // 分隔线用 `border_border_0`（官方 `view_divider`），位于数字块与提示之间。
      dc.FillRect(Rect{p.x + 48.0f, p.y + 170.0f, p.w - 96.0f, 1.0f}, style::borderBorder0);
      TextStyle tips = Text(32.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"按左右调整时间偏移",
                  Rect{p.x + 20.0f, p.y + 212.0f, p.w - 40.0f, 40.0f}, tips);
      break;
    }
    case 2:  // 大小
    {
      for (size_t i = 0; i < m_subAdjustRows.size() && i < 5; ++i)
      {
        const Rect& r = m_subAdjustRows[i];
        const bool focused =
            Host().Focus().IsFocused("player-subadjust-scale-" + std::to_string(i));
        const bool selected = kFontScales[i] == m_subtitleFontScale;
        dc.FillRoundedRect(r, 12.0f, focused ? style::bgTabFocus : style::fillFill2);
        const Color ink = focused ? style::textTitleFix : style::textTitle;
        TextStyle s = Text(28.0f, ink, 400.0f, HAlign::Center, VAlign::Middle);
        dc.DrawText(std::to_wstring(kFontScales[i]) + L"%", r, s);
        if (selected)
        {
          IconStyle check;
          check.size = 24.0f;
          check.color = ink;
          dc.DrawIcon(kIconCheck, Rect{r.x + 8.0f, r.y + (r.h - 24.0f) * 0.5f, 24.0f, 24.0f},
                      check);
        }
      }
      break;
    }
    default:  // 4 重置
    {
      const Rect& p = m_subAdjustPanel;
      // 与官方 `dialog_subtitle_reset.xml` 的顺序一致：标题(24sp) → 说明(28sp 粗体，两行)
      // → 分隔线 → 「重置」/「取消」两个 68 高胶囊（间距 6）。
      TextStyle title = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"重置字幕设置", Rect{p.x, p.y + 32.0f, p.w, 34.0f}, title);
      TextStyle tips = Text(28.0f, style::textDesc, style::weightBold, HAlign::Center,
                            VAlign::Middle);
      dc.DrawText(L"字幕位置、大小和字幕偏移都将恢复为默认状态",
                  Rect{p.x + 32.0f, p.y + 90.0f, p.w - 64.0f, 80.0f}, tips);
      dc.FillRect(Rect{p.x + 32.0f, p.y + 190.0f, p.w - 64.0f, 1.0f}, style::borderBorder0);
      const char* ids[] = {"player-subadjust-confirm", "player-subadjust-cancel"};
      const wchar_t* labels[] = {L"重置", L"取消"};
      for (size_t i = 0; i < 2 && i < m_subAdjustRows.size(); ++i)
      {
        const Rect& r = m_subAdjustRows[i];
        const bool focused = Host().Focus().IsFocused(ids[i]);
        dc.FillRoundedRect(r, 34.0f, focused ? style::bgTabFocus : style::fillFill2);
        TextStyle s = Text(26.0f, focused ? style::textTitleFix : style::textDesc, 400.0f,
                           HAlign::Center, VAlign::Middle);
        dc.DrawText(labels[i], r, s);
      }
      break;
    }
    }
  }

  // 搜索对话框的每帧焦点注册（官方 `SearchSubtitleDialog.l()`）。
  void LayoutSubtitleSearch()
  {
    Host().Focus().AddModal("player-subsearch-lang", m_subSearchLangRect, true,
                            [this]() { ToggleSubSearchLanguage(); }, {}, 12.0f);
    Host().Focus().AddModal(
        "player-subsearch-close",
        Rect{m_subSearchPanel.x + 40.0f, m_subSearchPanel.y + 40.0f, 200.0f, 60.0f}, true,
        [this]() { CloseSubtitleSearch(); }, {}, 12.0f);
    const float listTop = m_subSearchPanel.y + 40.0f + 60.0f + 40.0f + 1.0f;
    const float rowH = 92.0f;
    for (size_t i = 0; i < m_subSearchResults.size(); ++i)
    {
      const Rect r{m_subSearchPanel.x + 40.0f, listTop + static_cast<float>(i) * rowH,
                   m_subSearchPanel.w - 80.0f, rowH};
      if (i < m_subSearchRects.size()) m_subSearchRects[i] = r;
      else m_subSearchRects.push_back(r);
      const size_t index = i;
      Host().Focus().AddModal("player-subsearch-item-" + std::to_string(i), r, true,
                              [this, index]() { DownloadSearchResult(index); }, {}, 12.0f);
    }
  }

  void RenderSubtitleSearch(IDrawContext& dc)
  {
    // 遮罩 + 面板（官方 `bg_search_subtitle_dialog`：圆角 48、`bg_pop_3` + 2dp 描边）。
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, Color::FromBytes(0, 0, 0, 0x99));
    dc.FillRoundedRect(m_subSearchPanel, 48.0f, style::popBg);
    dc.StrokeRoundedRect(m_subSearchPanel, 48.0f, 2.0f, Color::FromBytes(0xFF, 0xFF, 0xFF, 0x26));

    // 标题（当前文件名）+ 语言下拉
    TextStyle title = Text(32.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Middle);
    std::wstring heading = L"搜索字幕";
    dc.DrawText(heading, Rect{m_subSearchPanel.x + 40.0f, m_subSearchPanel.y + 40.0f, 700.0f, 60.0f},
                title);
    const bool langFocused = Host().Focus().IsFocused("player-subsearch-lang");
    dc.FillRoundedRect(m_subSearchLangRect, 12.0f,
                       langFocused ? style::bgTabFocus : style::fillFill2);
    TextStyle langStyle = Text(28.0f, langFocused ? style::textTitleFix : style::textTitle, 400.0f,
                               HAlign::Center, VAlign::Middle);
    dc.DrawText(m_subSearchLan == "zh-CN" ? L"简体中文" : L"English", m_subSearchLangRect,
                langStyle);

    // 分隔线
    const float lineY = m_subSearchPanel.y + 40.0f + 60.0f + 40.0f;
    dc.FillRect(Rect{m_subSearchPanel.x + 40.0f, lineY, m_subSearchPanel.w - 80.0f, 1.0f},
                style::fillFill3);

    if (m_subSearchLoading)
    {
      TextStyle hint = Text(28.0f, style::textTips, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"搜索中…",
                  Rect{m_subSearchPanel.x, m_subSearchPanel.y + 400.0f, m_subSearchPanel.w, 60.0f},
                  hint);
      return;
    }
    if (m_subSearchResults.empty())
    {
      TextStyle hint = Text(28.0f, style::textTips, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"没有找到字幕",
                  Rect{m_subSearchPanel.x, m_subSearchPanel.y + 400.0f, m_subSearchPanel.w, 60.0f},
                  hint);
      return;
    }

    for (size_t i = 0; i < m_subSearchResults.size() && i < m_subSearchRects.size(); ++i)
    {
      const Rect& r = m_subSearchRects[i];
      const bool focused = Host().Focus().IsFocused("player-subsearch-item-" + std::to_string(i));
      if (focused) dc.FillRoundedRect(r, 12.0f, style::bgTabFocus);
      const Color ink = focused ? style::textTitleFix : style::textTitle;
      const Color sub = focused ? style::textDescFix : style::textDesc;
      const SubtitleSearchResult& item = m_subSearchResults[i];
      TextStyle name = Text(28.0f, ink, style::weightBold, HAlign::Left, VAlign::Middle);
      dc.DrawText(Wide(item.filename), Rect{r.x + 24.0f, r.y + 8.0f, r.w - 100.0f, 40.0f}, name);
      // 「下载量：N」+ 剧集时追加「(点击为其他集下载相似字幕)」（官方 `VZ.i`）
      std::wstring desc = L"下载量：" + std::to_wstring(item.downloadCount);
      if (item.isExisting && item.type == "Episode") desc += L"    (点击为其他集下载相似字幕)";
      TextStyle d = Text(24.0f, sub, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(desc, Rect{r.x + 24.0f, r.y + 48.0f, r.w - 100.0f, 32.0f}, d);
      // 右侧：已下载显示勾，否则显示下载图标
      IconStyle icon;
      icon.size = 36.0f;
      icon.color = ink;
      dc.DrawIcon(item.isExisting ? kIconCheck : kIconDownload,
                  Rect{r.Right() - 60.0f, r.y + (r.h - 36.0f) * 0.5f, 36.0f, 36.0f}, icon);
    }
  }

  // 调整字幕的四个入口（官方 `fragment_subtitle.xml:11-14` 的顺序：位置/大小/偏移/重置）。
  // 每一项都打开一个独立对话框（不是内联循环）。
  void ActivateSubtitleAdjust(int index)
  {
    // 偏移：内置轨 / PGS 只提示、不开对话框（官方 `subtitles_not_support_adjustment_offset`）。
    if (index == 2 && !SubtitleOffsetAdjustable())
    {
      Host().ShowToast(L"当前字幕不支持调整偏移");
      return;
    }
    m_subAdjustDialog = index + 1;  // 1 位置 / 2 大小 / 3 偏移 / 4 重置
    m_subAdjustDir = 0;
    m_subAdjustLastOffsetAt = -1.0;
    m_subAdjustRows.clear();
    Host().Focus().PushModal("player-subadjust");
    // 条目在 LayoutSubtitleAdjust 里每帧注册（模态层不能只注册一次）。
    switch (m_subAdjustDialog)
    {
    case 2:
      // 大小：5 档列表，焦点落在当前档
      for (int i = 0; i < 5; ++i)
        if (kFontScales[i] == m_subtitleFontScale)
        {
          Host().Focus().SetFocusById("player-subadjust-scale-" + std::to_string(i));
          break;
        }
      break;
    case 4:
      Host().Focus().SetFocusById("player-subadjust-confirm");
      break;
    default:
      // 位置/偏移：无行可聚焦，方向键由 onDirection 直接处理（官方 dispatchKeyEvent）。
      Host().Focus().SetFocusById("player-subadjust-body");
      break;
    }
  }

  void CloseSubtitleAdjust()
  {
    if (m_subAdjustDialog == 0) return;
    m_subAdjustDialog = 0;
    m_subAdjustRows.clear();
    Host().Focus().PopModal();
  }

  // 位置/偏移的上下左右键（官方 `dispatchKeyEvent`：上下 = 位置 ±10dp，左右 = 偏移 ±100ms）。
  void NudgeSubtitlePosition(bool up)
  {
    m_subtitleMarginV += up ? 10 : -10;
    // 官方 clamp：下限 `mLineMargin` = dip2px(20dp)，上限屏高×0.9。
    if (m_subtitleMarginV < 20) m_subtitleMarginV = 20;
    if (m_subtitleMarginV > 972) m_subtitleMarginV = 972;  // 1080×0.9，官方上限
    ApplySubtitleStyle();
    SaveSubtitleStyle();
  }

  void NudgeSubtitleOffset(bool forward)
  {
    m_subtitleOffsetMs += forward ? 100 : -100;
    if (m_subtitleOffsetMs > 60000) m_subtitleOffsetMs = 60000;
    if (m_subtitleOffsetMs < -60000) m_subtitleOffsetMs = -60000;
    ApplySubtitleStyle();
    SaveSubtitleStyle();
  }

  void ApplySubtitleStyle()
  {
    Host().Context().playback.SetSubtitleStyle(m_subtitleFontScale, m_subtitleMarginV,
                                               m_subtitleOffsetMs);
  }

  // 落盘（官方：字号/距底写 `VideoGlobalEntity`，偏移写 `VideoPlayEntity`，按片）。
  void SaveSubtitleStyle()
  {
    auto& storage = Host().Context().services.Storage();
    storage.SetString("subtitle_font_scale", std::to_string(m_subtitleFontScale));
    storage.SetString("subtitle_margin_v", std::to_string(m_subtitleMarginV));
    storage.SetString("player_sub_offset_" + m_guid, std::to_string(m_subtitleOffsetMs));
  }

  static constexpr int kFontScales[5] = {90, 100, 125, 150, 200};

  static int NextFontScale(int current)
  {
    for (int i = 0; i < static_cast<int>(std::size(kFontScales)); ++i)
      if (kFontScales[i] == current)
        return kFontScales[(i + 1) % static_cast<int>(std::size(kFontScales))];
    return 100;
  }

  static std::wstring FontScaleToast(int scale)
  {
    return L"字幕字号 " + std::to_wstring(scale) + L"%";
  }

  // 官方 `SubtitleAdjustOffsetDialog.j()`：`+1.2` / `-1.2` / `0.0`（值 ≤0 时不带 `+`），
  // 单位「s」是旁边另一个 32sp 文本，不是拼在同一个字符串里。
  static std::wstring OffsetText(int ms)
  {
    wchar_t buf[32];
    const double sec = static_cast<double>(ms) / 1000.0;
    swprintf_s(buf, sec > 0.0 ? L"+%.1f" : L"%.1f", sec);
    return buf;
  }


  // 错误页按钮：官方 `dialog_player_error.xml` 的 `tv_retry`（「重试」）与 `tv_exit`（「退出」），
  // 80 高、minWidth 184、圆角 16、间距 32。渲染器不可用（issue #111）时追加「切换清晰度」，
  // 打开现有清晰度抽屉让用户改选转码档。
  void LayoutErrorPage()
  {
    // 竖直链：图标 300..580、文案 620 起（最多两行 ≈ 90）、按钮 marginTop 80 → 790。
    const float btnY = 790.0f;
    const float gap = 32.0f;  // 官方 `view_space` 宽 32dp
    const bool rendererError = m_lastErrorCode == kPlaybackErrorRendererUnavailable;
    const int count = rendererError ? 3 : 2;
    const float widths[3] = {184.0f, 280.0f, 184.0f};
    float totalW = 0.0f;
    for (int i = 0; i < count; ++i) totalW += widths[i] + (i > 0 ? gap : 0.0f);
    float x = (kDesignWidth - totalW) * 0.5f;
    m_errorRetryRect = Rect{x, btnY, widths[0], 80.0f};
    Host().Focus().Add("player-error-retry", m_errorRetryRect, true,
                       [this]() { RetryPlayback(); }, {}, -1.0f);
    x += widths[0] + gap;
    if (rendererError)
    {
      m_errorQualityRect = Rect{x, btnY, widths[1], 80.0f};
      Host().Focus().Add("player-error-quality", m_errorQualityRect, true,
                         [this]() { OpenRendererErrorQuality(); }, {}, -1.0f);
      x += widths[1] + gap;
    }
    m_errorExitRect = Rect{x, btnY, widths[2], 80.0f};
    Host().Focus().Add("player-error-exit", m_errorExitRect, true,
                       [this]() { CloseAndPop(); }, {}, -1.0f);
  }

  // 错误页「切换清晰度」（issue #111）：保留错误态与文案，把现有清晰度抽屉叠在错误页上；
  // 选中转码档后走现有切档/重开链路，成功后 PrepareReopen 清掉错误页。
  void OpenRendererErrorQuality()
  {
    m_errorChooseQuality = true;
    m_errorQualityFocusPending = true;
    OpenDrawer(TabPage::Resolution);
    FnTv::Log("UI 播放：渲染器不可用错误页 → 打开清晰度/转码档选择");
  }

  // 结束页三个按钮：官方 `dialog_play_end.xml` 的「下个视频 / 重新播放 / 退出播放」，
  // 80 高、圆角 62（`stv_corner=62dp`）、左右 margin 20。没有下一集时不画第一个。
  void LayoutEndPanel()
  {
    const float btnY = playeroverlay::EndButtonsTop();
    float w = 0.0f;
    const float widths[3] = {260.0f, 260.0f, 260.0f};
    const int count = m_endHasNext ? 3 : 2;
    for (int i = 0; i < count; ++i) w += widths[i] + (i > 0 ? kEndButtonGap : 0.0f);
    float x = (kDesignWidth - w) * 0.5f;
    int slot = 0;
    if (m_endHasNext)
    {
      m_endNextRect = Rect{x, btnY, widths[0], kEndButtonH};
      Host().Focus().Add("player-end-next", m_endNextRect, true,
                         [this]() { StartNextEpisode(); }, {}, -1.0f);
      x += widths[0] + kEndButtonGap;
      ++slot;
    }
    m_endReplayRect = Rect{x, btnY, widths[1], kEndButtonH};
    Host().Focus().Add("player-end-replay", m_endReplayRect, true,
                       [this]() { Replay(); }, {}, -1.0f);
    x += widths[1] + kEndButtonGap;
    m_endExitRect = Rect{x, btnY, widths[2], kEndButtonH};
    Host().Focus().Add("player-end-exit", m_endExitRect, true,
                       [this]() { CloseAndPop(); }, {}, -1.0f);
    (void)slot;
    // 默认焦点照官方：有下一集聚焦「下个视频」，否则聚焦「退出播放」—— 由 Layout 外层在
    // 注册完成后置 pending（注册时焦点项还没进 EndFrame，直接 SetFocusById 会被下一项覆盖）。
  }

  // 续播提示条：官方 `view_play_record.xml` 贴屏幕右上（浮层），文案 28sp + 两个 64 高胶囊。
  void LayoutResumeBar()
  {
    const float h = 88.0f;
    const Rect bar{1000.0f, 80.0f, 840.0f, h};
    m_resumeStartRect = Rect{bar.Right() - 80.0f - 190.0f - 30.0f - 170.0f,
                             bar.y + (h - playeroverlay::kResumeBarH) * 0.5f, 170.0f,
                             playeroverlay::kResumeBarH};
    m_resumeCloseRect = Rect{bar.Right() - 80.0f - 190.0f,
                             bar.y + (h - playeroverlay::kResumeBarH) * 0.5f, 190.0f,
                             playeroverlay::kResumeBarH};
    Host().Focus().Add("player-resume-start", m_resumeStartRect, true,
                       [this]() { RestartFromZero(); }, {}, -1.0f);
    Host().Focus().Add("player-resume-close", m_resumeCloseRect, true,
                       [this]() { DismissResumeBar(); }, {}, -1.0f);
    if (m_resumeFocusPending)
    {
      m_resumeFocusPending = false;
      Host().Focus().SetFocusById("player-resume-close");
    }
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    // 每帧从「没画」开始：自检要靠它区分「面板状态还在」与「面板真的画出来了」——
    // HUD 收起后这两者曾经不一致（状态在、画面没了）。
    m_infoDrawn = false;
    IDrawContext& dc = rf.Draw();
    // 不铺满背景：视频层在 UI 之前已画到后缓冲，UI 只画 HUD。
    if (m_endPanel)
    {
      RenderEndPanel(dc);
      return;
    }
    if (!m_error.empty())
    {
      if (m_errorChooseQuality)
      {
        // 错误页上叠清晰度抽屉：整页底 + 顶部提示 + 底部抽屉。
        dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, Color::FromBytes(0x15, 0x17, 0x1A));
        TextStyle title = Text(40.0f, style::textTitle, style::weightBold, HAlign::Center,
                               VAlign::Middle);
        dc.DrawText(L"选择清晰度（转码档）", Rect{0.0f, 120.0f, kDesignWidth, 64.0f}, title);
        if (m_drawerH > 0.5f)
        {
          dc.FillRect(Rect{0.0f, kDrawerBottom - m_drawerH, kDesignWidth, m_drawerH},
                      kDrawerBg);
          dc.PushClip(Rect{0.0f, kDrawerBottom - m_drawerH, kDesignWidth, m_drawerH});
          RenderDrawer(dc, rf);
          dc.PopClip();
        }
        return;
      }
      RenderErrorPage(dc);
      return;
    }
    // 搜索字幕是模态层：盖住一切，先画它。
    if (m_subSearchOpen)
    {
      RenderSubtitleSearch(dc);
      return;
    }
    // 调整字幕对话框同理。
    if (m_subAdjustDialog != 0)
    {
      RenderSubtitleAdjust(dc);
      return;
    }
    // 其余字幕模态层（长按删除 / 添加字幕三按钮 / NAS 文件浏览器）。
    if (m_subDeleteOpen)
    {
      RenderSubDeleteDialog(dc);
      return;
    }
    if (m_subAddActionOpen)
    {
      RenderAddSubtitleAction(dc);
      return;
    }
    if (m_playModeOpen)
    {
      RenderPlayModeDialog(dc);
      return;
    }
    if (m_trailerDialog != 0)
    {
      RenderTrailerDialog(dc);
      return;
    }
    if (m_nasBrowseOpen)
    {
      RenderNasBrowse(dc);
      return;
    }

    if (!m_hudVisible)
    {
      // 播放信息面板不随控制条收起：官方 `float_info_view` 不在 `control_group` 里，
      // 5 秒自动隐藏只收控制条与 tab 内容。漏掉这一行时面板是「状态还在、画面没了」，
      // 而它的关闭按钮仍在 Layout 里注册（在 HUD 判定之外），会变成看不见的可聚焦项。
      //
      // 层级照官方 `view_trim_player.xml` 的声明顺序：`float_info_view`(:5) 在最底，
      // `view_mask`(:6) 渐变、`iv_play_state`(:7) 暂停图标都在它**上面**。所以面板
      // 先画、其余盖上去 —— 面板下半部被渐变压暗是官方观感，不是缺陷。
      if (m_infoPanel) RenderInfoPanel(dc);
      // HUD 收起时：官方左右键仍然可以快进（`dispatchKeyEvent` 在 HUD 隐藏时也走
      // `x(keyCode, false/true)`），只是不显示控制条、只画中央气泡。
      DrawPauseIcon(dc);
      DrawLoadingIcon(dc);
      if (m_resumeBarVisible) RenderResumeBar(dc);
      DrawSeekBubble(dc);
      // 退出提示：官方那条是系统 toast，不随 OSD 显隐。
      DrawExitHint(dc);
      return;
    }

    // 播放信息面板：官方 `view_trim_player.xml` 里 `float_info_view`(:5) 声明在
    // `view_mask`(:6) / `iv_play_state`(:7) / `tab_content`(:17) / `tab_page_view`(:18)
    // **之前**，即 z 序最底。所以它先画，底部渐变、暂停图标、抽屉、标题与 tab 全都盖在
    // 它上面（抽屉展开时压住面板底缘、渐变把面板下半部压暗，都是官方观感）。
    if (m_infoPanel) RenderInfoPanel(dc);

    // 底部渐变：`shadow_play_control.xml`（1920:843，透明 → #99000000）。
    // 抽屉展开时整条控制区上移 `lift`（与 Layout 同一份量）。
    const float lift = m_drawerH;
    const Rect controls{0.0f, 1080.0f - 843.0f - lift, kDesignWidth, 843.0f};
    dc.FillGradientRect(controls, Color::FromBytes(0, 0, 0, 0), Color::FromBytes(0, 0, 0, 0x99),
                        Gradient::Vertical);

    // 暂停图标压在底部渐变之上、被控制条内容盖住 —— 官方 `view_mask` 在前、
    // `iv_play_state` 居中、`player_info_view`/`tab_view` 在后。
    DrawPauseIcon(dc);
    // 加载转圈：官方 `view_trim_player.xml` 里 `iv_loading`(:8) 声明在 `view_mask`(:6) 之后、
    // `tab_content`(:17) 之前 —— 压住底部渐变，居中于全屏。
    DrawLoadingIcon(dc);

    // 抽屉底板：官方 `tab_page_view` 背景 `#80000000`，底贴 1080−44、高度 = 动画值；
    // 内容由裁剪切掉顶部（与官方 ViewGroup 高度动画同效）。
    if (m_drawerH > 0.5f)
    {
      dc.FillRect(Rect{0.0f, kDrawerBottom - m_drawerH, kDesignWidth, m_drawerH}, kDrawerBg);
      dc.PushClip(Rect{0.0f, kDrawerBottom - m_drawerH, kDesignWidth, m_drawerH});
      RenderDrawer(dc, rf);
      dc.PopClip();
    }

    // 标题 60sp bold（`view_media_info.xml:6` 的 `tv_title`，maxWidth 920、marginStart 80）；
    // 其上是 28sp 的 `tv_episode`（当前集标题，marginBottom 8）。纵向按播放信息区
    // 底=938 反推：标题行 770..838、集标题行 734..768。抽屉展开时信息区淡出
    // （官方 `C0048Bn` case 6：`player_info_view` alpha 1→0），这里同步降 alpha。
    const float infoAlpha = 1.0f - std::min(1.0f, m_drawerH / kDrawerH);
    if (infoAlpha > 0.01f)
    {
      dc.PushOpacity(infoAlpha);
      // 上一行 `tv_episode`（28sp，marginBottom 8，maxWidth 920、marginStart 80）：
      // 只有剧集有内容；行位置按 `view_media_info.xml` 的纵向链反推（大标题 770..838 之上）。
      if (!m_episodeLine.empty())
      {
        TextStyle episode = Text(28.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
        dc.DrawText(m_episodeLine, Rect{80.0f, 734.0f - lift, 920.0f, 34.0f}, episode);
      }
      TextStyle title = Text(60.0f, style::textTitle, style::weightBold, HAlign::Left,
                             VAlign::Middle);
      dc.DrawText(m_title, Rect{80.0f, 770.0f - lift, 920.0f, 68.0f}, title);

      // 进度条：底 #59FFFFFF（`bg_progress_0`）；进度色常态 `brand_active`（深蓝）、
      // seekbar 聚焦时 `brand_default`（亮蓝）；常态不画拖柄（`thumb_no_focus` 透明），
      // 聚焦才画 28dp 白点（`player_progress_point` 的实心核心 = 114px/4 = 28.5dp）。
      const Rect track{80.0f, kProgressY - lift, kProgressW, 16.0f};
      const bool seekFocused = Host().Focus().IsFocused("player-seekbar");
      dc.FillRoundedRect(track, 8.0f, kProgressTrack);
      // 按住快进时进度条显示的是目标位置（官方 `updateSeekProgress(newPosition, duration)`）。
      const int64_t shownMs = m_seek.Active() ? m_seek.TargetMs() : m_positionMs;
      const float ratio = m_durationMs > 0
                              ? static_cast<float>(shownMs) / static_cast<float>(m_durationMs)
                              : 0.0f;
      const float clamped = std::clamp(ratio, 0.0f, 1.0f);
      dc.FillRoundedRect(Rect{track.x, track.y, track.w * clamped, 16.0f}, 8.0f,
                         seekFocused ? kProgressFocused : kProgressNormal);
      if (seekFocused)
      {
        const float handleCx = track.x + track.w * clamped;
        dc.FillRoundedRect(Rect{handleCx - 14.0f, track.y + 8.0f - 14.0f, 28.0f, 28.0f}, 14.0f,
                           style::textTitle);
      }

      // 片头/片尾标记：官方 `CustomSeekBar.onDraw` 在进度条上叠两根 3dp 白竖线
      // （`TrimPlayerView` 由 `C0839bi.g()/i()` 写入 `startMarkerPosition` /
      // `endMarkerPosition`，0/1 端点不画）；位置 = 片头时长 / 片尾起点。
      const int64_t barDurationMs =
          m_durationMs > 0 ? m_durationMs : static_cast<int64_t>(m_playDurationSec) * 1000;
      if (barDurationMs > 0)
      {
        constexpr float kMarkerW = 3.0f;
        auto drawMarker = [&](int64_t ms) {
          const float r = static_cast<float>(ms) / static_cast<float>(barDurationMs);
          if (r <= 0.0f || r >= 1.0f) return;
          dc.FillRect(Rect{track.x + track.w * r - kMarkerW * 0.5f, track.y, kMarkerW, track.h},
                      style::textTitle);
        };
        if (m_skipOpeningMs > 0) drawMarker(m_skipOpeningMs);
        if (m_skipEndingMs > 0) drawMarker(barDurationMs - m_skipEndingMs);
      }

      TextStyle time = Text(24.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(FmtTime(shownMs) + L" / " + FmtTime(m_durationMs),
                  Rect{80.0f, 896.0f - lift, 800.0f, 42.0f}, time);
      dc.PopOpacity();
    }

    // tab 条（官方是纯文字，聚焦才有白底胶囊、当前抽屉 tab 有选中底 `bg_tab_selected_2`）：
    // 32sp bold（`PlayControlTextStyle`）、高 64、minWidth 180、左右 padding 44、圆角 32、间距 32。
    const std::vector<TabPage> order = TabOrder();
    for (size_t i = 0; i < m_tabRects.size() && i < order.size(); ++i)
    {
      const std::string id = "player-tab-" + std::to_string(i);
      const bool focused = Host().Focus().IsFocused(id);
      const bool selected = m_drawerOpen && order[i] == m_drawerTab;
      if (focused)
        dc.FillRoundedRect(m_tabRects[i], 32.0f, style::bgTabFocus);
      else if (selected)
        dc.FillRoundedRect(m_tabRects[i], 32.0f, kTabSelectedBg);
      if (order[i] == TabPage::Cloud)
      {
        DrawCloudTab(dc, m_tabRects[i], focused);
        continue;
      }
      TextStyle tab = Text(32.0f, focused ? style::textTitleFix : style::textTitle,
                           style::weightBold, HAlign::Center, VAlign::Middle);
      dc.DrawText(TabLabel(order[i]), m_tabRects[i], tab);
    }
    if (m_resumeBarVisible) RenderResumeBar(dc);
    DrawExitHint(dc);
  }

  // 云盘 tab 图标（官方 `AbstractC0402Pe.b(CloudStorageInfoModel)`）：
  // 1 百度 / 2 阿里 / 3 115 / 4 夸克 / 5 123 / 9001 STRM（`drawable/ic_cloud_strm`）。
  static char const* CloudIconAsset(CloudStorageInfo const& info)
  {
    switch (info.cloudStorageType)
    {
    case 1: return kAssetCloudBaidu;
    case 2: return kAssetCloudAli;
    case 3: return kAssetCloud115;
    case 4: return kAssetCloudQuark;
    case 5: return kAssetCloud123;
    case 9001: return kAssetCloudStrm;
    default: return nullptr;
    }
  }

  // 云盘 tab：官方 `TT.g` 的云盘分支 = 图标（40dp）+ 遮罩名（非 STRM 才有；STRM 是 64×64 纯图标）。
  // 官方 STRM 聚焦时图标 tint 成黑色（`TT.g` 的 `setTint(black)`），常态白色。
  void DrawCloudTab(IDrawContext& dc, Rect const& r, bool focused)
  {
    constexpr float kIcon = 40.0f;
    const bool strm = m_cloudInfo.isStrm();
    char const* asset = strm && focused ? kAssetCloudStrmBlack : CloudIconAsset(m_cloudInfo);
    std::shared_ptr<IBitmap> bmp = asset ? Asset(Host().Context(), asset) : nullptr;
    const std::wstring mask = CloudTabLabel();
    if (mask.empty())
    {
      const Rect iconBox{r.x + (r.w - kIcon) * 0.5f, r.y + (r.h - kIcon) * 0.5f, kIcon, kIcon};
      if (bmp) dc.DrawBitmap(bmp, iconBox, Rect{});
      return;
    }
    const Rect iconBox{r.x + 12.0f, r.y + (r.h - kIcon) * 0.5f, kIcon, kIcon};
    if (bmp) dc.DrawBitmap(bmp, iconBox, Rect{});
    TextStyle tab = Text(32.0f, focused ? style::textTitleFix : style::textTitle, style::weightBold,
                         HAlign::Left, VAlign::Middle);
    dc.DrawText(mask, Rect{iconBox.Right() + 10.0f, r.y, r.w - 12.0f - kIcon - 10.0f, r.h},
                tab);
  }

  // 官方 `dialog_player_error.xml`：`bg_content_1` 整页 + 280 图标 + 32sp 文案 + 「重试/退出」。
  void RenderErrorPage(IDrawContext& dc)
  {
    auto icon = Asset(Host().Context(), kAssetPlayerError);
    playeroverlay::DrawErrorPage(dc, icon, Wide(m_error));
    DrawPill(dc, m_errorRetryRect, L"重试", Host().Focus().IsFocused("player-error-retry"),
             false, 32.0f);
    if (m_lastErrorCode == kPlaybackErrorRendererUnavailable)
      DrawPill(dc, m_errorQualityRect, L"切换清晰度",
               Host().Focus().IsFocused("player-error-quality"), false, 32.0f);
    DrawPill(dc, m_errorExitRect, L"退出", Host().Focus().IsFocused("player-error-exit"),
             false, 32.0f);
  }

  // 官方 `dialog_play_end.xml`：整页 `bg_mask_1` + 标题 + 490×280 封面 + 名称 + 时长 + 三按钮。
  // 名称按官方 `TrimPlayerView.O()`：剧集是 `<集号>.<集名>`（未知集号不拼），
  // 非剧集是 `item.title`（即大标题）。
  void RenderEndPanel(IDrawContext& dc)
  {
    // 剧集：`<集号>.<集名>`；非剧集就是大标题（官方 `TrimPlayerView.O()` 的 str）。
    std::wstring name = m_title;
    if (!m_episodeItemTitle.empty())
    {
      name = m_episodeNumber != -1
                 ? std::to_wstring(m_episodeNumber) + L"." + m_episodeItemTitle
                 : m_episodeItemTitle;
    }
    playeroverlay::DrawEndPage(dc, m_endCover, m_endHasNext, name,
                               static_cast<int>(m_durationMs / 1000));
    if (m_endHasNext)
      DrawPill(dc, m_endNextRect, L"下个视频", Host().Focus().IsFocused("player-end-next"),
               false, 40.0f);
    DrawPill(dc, m_endReplayRect, L"重新播放", Host().Focus().IsFocused("player-end-replay"),
             false, 40.0f);
    DrawPill(dc, m_endExitRect, L"退出播放", Host().Focus().IsFocused("player-end-exit"),
             false, 40.0f);
    if (m_endHasNext && m_endAutoNextRemain > 0.0)
    {
      TextStyle hint = Text(24.0f, style::textTips, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"即将自动播放下个视频（" +
                      std::to_wstring(static_cast<int>(std::ceil(m_endAutoNextRemain))) + L" 秒）",
                  Rect{0, playeroverlay::EndButtonsTop() + 96.0f, kDesignWidth, 40.0f}, hint);
    }
  }

  // 官方 `view_play_record.xml`：提示条浮层 + 「从头开始」「关闭 5s」两个胶囊。
  void RenderResumeBar(IDrawContext& dc)
  {
    const Rect bar{1000.0f, 80.0f, 840.0f, 88.0f};
    dc.FillRoundedRect(bar, 10.0f, style::toastDark);
    TextStyle text = Text(28.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(L"已自动跳转至上次观看位置",
                Rect{bar.x + 32.0f, bar.y, m_resumeStartRect.x - bar.x - 48.0f, bar.h}, text);
    DrawPill(dc, m_resumeStartRect, L"从头开始",
             Host().Focus().IsFocused("player-resume-start"), false, 28.0f);
    const std::wstring close = L"关闭 " +
                               std::to_wstring(static_cast<int>(std::ceil(m_resumeBarRemain))) +
                               L"s";
    DrawPill(dc, m_resumeCloseRect, close, Host().Focus().IsFocused("player-resume-close"),
             false, 28.0f);
  }

  // 抽屉内容：几何在 LayoutDrawer 里算好（`m_drawerItemRects`），这里只画。
  // 列表项样式照官方 `TrimListTile`（`lt_mode=check`，`item_routine_resolution.xml`）：
  //   底 #14FFFFFF 圆角 16、高 80；聚焦时底变白、文字黑（`text_title_fix`）；
  //   已选中：左侧 32dp 勾（`player_icon_selected`），未选中时隐藏；
  //   选中文字色 `brand_default`（未聚焦时）。
  void RenderDrawer(IDrawContext& dc, TextMetrics& tm)
  {
    switch (m_drawerTab)
    {
    case TabPage::Speed: RenderSpeedList(dc); break;
    case TabPage::Resolution: RenderQualityPage(dc, tm); break;
    case TabPage::Episode: RenderEpisodeGrid(dc); break;
    case TabPage::Settings: RenderSettingsList(dc, tm); break;
    case TabPage::Subtitle: RenderSubtitlePage(dc, tm); break;
    case TabPage::Audio: RenderAudioPage(dc, tm); break;
    default: RenderUnavailable(dc); break;
    }
  }

  // 列表行文字（官方 `view_list_tile.xml`）：标题 28sp 尾部省略，trailing 24sp 贴右内边距、
  // 最大 500dp、超出时中间省略。DWrite 没有中间省略（trimming 只有尾部），用 TextMetrics 算好
  // 成品串再按 Clip 画（TextEllipsis.h）。标题宽度按 trailing 实际占用让位：官方两段各自
  // wrap_content、不互斥，长描述会压到标题上（#101）。
  static void DrawListTileTexts(TextMetrics& tm, IDrawContext& dc, Rect const& r,
                                std::wstring_view title, TextStyle const& titleStyle,
                                std::wstring_view trailing, TextStyle const& trailingStyle)
  {
    const float trailingRight = r.Right() - kListTilePadX;
    float trailingW = 0.0f;
    if (!trailing.empty())
    {
      // 成品串已按真实宽度量好：绘制用 Clip，别让 Ellipsis 因浮点取整再多补一个省略号。
      TextStyle clipped = trailingStyle;
      clipped.overflow = Overflow::Clip;
      const float natural = tm.MeasureText(trailing, clipped).w;
      if (natural <= kListTileTrailingMaxW)
      {
        trailingW = natural;
        dc.DrawText(trailing, Rect{trailingRight - trailingW, r.y, trailingW + 2.0f, r.h},
                    clipped);
      }
      else
      {
        trailingW = kListTileTrailingMaxW;
        std::wstring shortened;
        EllipsizeMiddle(tm, trailing, clipped, trailingW, shortened);
        dc.DrawText(shortened, Rect{trailingRight - trailingW, r.y, trailingW + 2.0f, r.h},
                    clipped);
      }
    }
    const float titleX = r.x + kListTileTitleX;
    const float reserved = trailingW > 0.0f ? trailingW + kListTileTitleGap : 0.0f;
    const float titleW =
        std::min(kListTileTitleMaxW, std::max(0.0f, trailingRight - titleX - reserved));
    dc.DrawText(title, Rect{titleX, r.y, titleW, r.h}, titleStyle);
  }

  // 分辨率页（官方 `fragment_resoluion.xml` + `AX.Y()` + `CS`）：
  //   左列两个 `TrimListTile`（`lt_leading` = 常规/高级图标，`lt_mode` 默认 → 左侧图标常显，
  //   不是勾）；选中文字 `brand_default`、聚焦白底黑字。
  //   右栏行模板是 `item_routine_resolution.xml`（`lt_mode=check`）：勾只在当前选中行
  //   显示；标题始终从 leading 之后（+88）起排，不随选中位移。
  //   常规页：每分辨率一行，标题 = 档位名（原画行「原始画质」）；高级页：左列分辨率分组，
  //   右列该组码率（`CS` 的 isAdvanced 分支：标题是码率，原画行 trailing「原始画质」）。
  //   空/加载中 = 官方 EmptyView（`stream_analysis` = 视频信息解析中...）。
  void RenderQualityPage(IDrawContext& dc, TextMetrics& tm)
  {
    const wchar_t* tileLabels[2] = {L"常规", L"高级"};
    const wchar_t* tileIcons[2] = {kIconQualityRoutine, kIconQualityAdvanced};
    for (int i = 0; i < 2 && i < static_cast<int>(m_drawerItemRects.size()); ++i)
    {
      const Rect& r = m_drawerItemRects[i];
      const bool focused = Host().Focus().IsFocused("player-res-tile-" + std::to_string(i));
      const bool selected = (i == 1) == m_qualityAdvanced;
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      const Color tint = focused ? style::textTitleFix
                                 : (selected ? kBrandDefault : color::textProse);
      // 官方 tile 的 leading 是图标本身（40dp），标题从 36+40+20 起。
      dc.DrawIcon(tileIcons[i], Rect{r.x + 36.0f, r.y + (r.h - 40.0f) * 0.5f, 40.0f, 40.0f},
                  IconStyle{32.0f, tint});
      TextStyle tile = Text(28.0f, tint, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(tileLabels[i], Rect{r.x + 96.0f, r.y, r.w - 120.0f, r.h}, tile);
    }
    if (m_qualityRows.empty())
    {
      // 官方 `fragment_resoluion` 的 EmptyView（`stream_analysis` = 视频信息解析中...）；
      // 失败时换成「加载失败」，不装死。
      TextStyle hint = Text(28.0f, style::textTips, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(m_qualityLoading ? L"视频信息解析中..." : (m_qualityFailed ? L"加载失败" : L"无可选分辨率"),
                  Rect{kQualityRoutineX, m_drawerRect.y, kQualityRoutineW, m_drawerRect.h}, hint);
      return;
    }
    if (!m_qualityAdvanced)
    {
      for (size_t r = 0; r < m_qualityRows.size() && 2 + r < m_drawerItemRects.size(); ++r)
      {
        const int qualityIndex = m_qualityRows[r];
        RenderQualityRow(dc, tm, m_drawerItemRects[2 + r], QualityRowId(qualityIndex), qualityIndex,
                         qualityIndex == m_activeQuality, /*advanced=*/false);
      }
      return;
    }
    // 高级：左分组（700 宽）+ 右码率（580 宽）。先画左分组行，再画右侧子列表。
    // 选中/勾的分组 = 当前档位所在的分组（官方 `AX.a0()` 的 setSelectItem 判据）；
    // 右侧列表 = 焦点所在分组（官方 `C0866c2` case 2 焦点驱动换列表），两者可以不同。
    const int activeGroup = QualityGroupOf(m_activeQuality);
    size_t cursor = 2;
    for (size_t g = 0; g < m_qualityGroups.size() && cursor < m_drawerItemRects.size(); ++g, ++cursor)
    {
      const Rect& rect = m_drawerItemRects[cursor];
      const bool focused = Host().Focus().IsFocused(QualityGroupId(static_cast<int>(g)));
      const bool selected = static_cast<int>(g) == activeGroup;
      dc.FillRoundedRect(rect, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      if (selected)
      {
        IconStyle is{28.0f, focused ? style::textTitleFix : kBrandDefault};
        dc.DrawIcon(kIconCheck,
                    Rect{rect.x + 36.0f, rect.y + (rect.h - 32.0f) * 0.5f, 32.0f, 32.0f}, is);
      }
      TextStyle title = Text(28.0f,
                             focused ? style::textTitleFix : (selected ? kBrandDefault
                                                                       : style::textTitle),
                             400.0f, HAlign::Left, VAlign::Middle);
      const std::wstring label =
          QualityLabel(m_qualityGroups[g].resolution, m_qualityGroups[g].progressive);
      dc.DrawText(label, Rect{rect.x + 88.0f, rect.y, rect.w - 124.0f, rect.h}, title);
    }
    if (m_qualityGroupIndex < 0 || m_qualityGroupIndex >= static_cast<int>(m_qualityGroups.size()))
      return;
    auto const& indices = m_qualityGroups[m_qualityGroupIndex].qualityIndices;
    for (size_t r = 0; r < indices.size() && cursor < m_drawerItemRects.size(); ++r, ++cursor)
    {
      const int qualityIndex = indices[r];
      RenderQualityRow(dc, tm, m_drawerItemRects[cursor],
                       QualityChildId(m_qualityGroupIndex, qualityIndex), qualityIndex,
                       qualityIndex == m_activeQuality, /*advanced=*/true);
    }
  }

  // 档位行（`item_routine_resolution.xml` + `CS`）：勾只在选中行；标题固定从 +88 起。
  //   · 常规页（isAdvanced=false）：标题 = 档位名（原画行「原始画质」），无 trailing；
  //   · 高级页（isAdvanced=true）：标题 = 码率（`C2638wb0.a`），原画行 trailing「原始画质」。
  void RenderQualityRow(IDrawContext& dc, TextMetrics& tm, Rect const& r, std::string const& id,
                        int qualityIndex, bool selected, bool advanced)
  {
    const PlayQuality& quality = m_qualities[qualityIndex];
    const bool original = qualityIndex == 0;
    const bool focused = Host().Focus().IsFocused(id);
    dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
    if (selected)
    {
      IconStyle is{28.0f, focused ? style::textTitleFix : kBrandDefault};
      dc.DrawIcon(kIconCheck, Rect{r.x + 36.0f, r.y + (r.h - 32.0f) * 0.5f, 32.0f, 32.0f}, is);
    }
    TextStyle title = Text(28.0f,
                           focused ? style::textTitleFix
                                   : (selected ? kBrandDefault : style::textTitle),
                           400.0f, HAlign::Left, VAlign::Middle);
    std::wstring text;
    std::wstring trailing;
    if (advanced)
    {
      text = BitrateLabel(quality.bitrate);
      if (original) trailing = L"原始画质";
    }
    else
    {
      text = original ? L"原始画质" : QualityLabel(quality.resolution, quality.progressive);
    }
    TextStyle desc = Text(24.0f, focused ? style::textDescFix : style::textDesc, 400.0f,
                          HAlign::Left, VAlign::Middle);
    DrawListTileTexts(tm, dc, r, text, title, trailing, desc);
  }

  // 兜底页：当前全部 TabPage 都有内容（分辨率/字幕/音频/倍速/选集/设置），
  // 这里只防将来新增 tab 忘接 Layout/Render —— 不注册焦点。
  void RenderUnavailable(IDrawContext& dc)
  {
    TextStyle text = Text(28.0f, style::textTips, 400.0f, HAlign::Center, VAlign::Middle);
    const wchar_t* msg = L"当前版本不支持在此切换";
    dc.DrawText(msg, Rect{0.0f, m_drawerRect.y, kDesignWidth, m_drawerRect.h}, text);
  }

  void RenderSpeedList(IDrawContext& dc)
  {
    const int current = CurrentSpeedIndex();
    for (size_t i = 0; i < m_drawerItemRects.size() && i < std::size(kSpeeds); ++i)
    {
      const Rect& r = m_drawerItemRects[i];
      const bool focused = Host().Focus().IsFocused(SpeedItemId(static_cast<int>(i)));
      const bool selected = static_cast<int>(i) == current;
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      if (selected)
      {
        const Rect iconRect{r.x + 36.0f, r.y + (r.h - 32.0f) * 0.5f, 32.0f, 32.0f};
        auto icon = Asset(Host().Context(), kAssetSelectedCheck);
        // 官方 `TrimListTile` 聚焦时把勾 tint 黑（`setStyle` 里 `text_title_fix`）。
        // 位图不能 tint，聚焦态改用图标字体的深色勾；非聚焦用官方白勾位图。
        if (focused || !DrawAssetFit(dc, icon, iconRect))
        {
          IconStyle is{28.0f, focused ? style::textTitleFix : kBrandDefault};
          dc.DrawIcon(kIconCheck, iconRect, is);
        }
      }
      const std::wstring label = SpeedText(kSpeeds[i]);
      TextStyle style =
          Text(28.0f, focused ? style::textTitleFix : (selected ? kBrandDefault : style::textTitle),
               400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(label, Rect{r.x + 36.0f + 32.0f + 20.0f, r.y, r.w - 120.0f, r.h}, style);
    }
  }

  // 选集抽屉：头部 ViewTypeSwitcher + 卡片/编号两套内容（官方 `C0517Tp.c0` 切换容器可见性）。
  void RenderEpisodeGrid(IDrawContext& dc)
  {
    // 头部切换器贴右（屏幕坐标 = 抽屉顶 + 内容坐标 − 滚动偏移，与焦点矩形同一份）。
    {
      const viewtype::Layout layout = EpisodeViewLayoutScreen();
      const Point origin{layout.card.x - viewtype::kContainerPad,
                         layout.card.y - viewtype::kContainerPad};
      viewtype::DrawContainer(dc, origin);
      viewtype::Draw(dc, layout, m_epCardMode,
                     Host().Focus().IsFocused(viewtype::CardId("player-ep-vt-")),
                     Host().Focus().IsFocused(viewtype::ButtonId("player-ep-vt-")));
    }
    if (m_epCardMode)
    {
      // 卡片模式（item_episode_card_small）：304 宽、海报 175 高圆角 16、标题 28sp、时间 24sp。
      for (size_t i = 0; i < m_drawerItemRects.size() && i < m_siblings.size(); ++i)
      {
        const Rect& r = m_drawerItemRects[i];
        const EpisodeItem& ep = m_siblings[i];
        const bool focused = Host().Focus().IsFocused(EpisodeItemId(static_cast<int>(i)));
        const bool current = ep.guid == m_guid;
        const Rect poster{r.x, r.y, 304.0f, 175.0f};
        dc.FillRoundedRect(poster, 16.0f, style::bgPlaceholder);
        if (!ep.posterUrl.empty())
        {
          EnsureEpisodePoster(ep.posterUrl);
          auto it = m_posterCache.find(ep.posterUrl);
          if (it != m_posterCache.end() && it->second)
            DrawCover(dc, it->second, poster, 16.0f, style::bgPlaceholder);
        }
        dc.StrokeRoundedRect(poster, 16.0f, focused ? 4.0f : 1.0f,
                             focused ? style::borderBorder4 : style::borderBorder0);
        const int number = ep.index > 0 ? ep.index : static_cast<int>(i) + 1;
        TextStyle title = Text(28.0f, focused ? style::textTitleFix : (current ? kBrandDefault
                                                                               : style::textTitle),
                               400.0f, HAlign::Left, VAlign::Top, Overflow::Ellipsis);
        dc.DrawText(std::to_wstring(number) + L"." + Wide(ep.title),
                    Rect{r.x, poster.Bottom() + 16.0f, r.w, 40.0f}, title);
        if (ep.durationSec > 0)
        {
          TextStyle dur = Text(24.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Top);
          dc.DrawText(FmtTime(static_cast<int64_t>(ep.durationSec) * 1000),
                      Rect{r.x, poster.Bottom() + 60.0f, r.w, 32.0f}, dur);
        }
      }
      return;
    }
    // 编号模式（item_episode_button）：圆角 10、底 #14FFFFFF、2px 边框；当前集 brand_default；
    // 已看右下角一个 bg_check_watched（#1AFFFFFF、左上/右下圆角 10）的小勾。
    for (size_t i = 0; i < m_drawerItemRects.size() && i < m_siblings.size(); ++i)
    {
      const Rect& r = m_drawerItemRects[i];
      const EpisodeItem& ep = m_siblings[i];
      const bool focused = Host().Focus().IsFocused(EpisodeItemId(static_cast<int>(i)));
      const bool current = ep.guid == m_guid;
      dc.FillRoundedRect(r, 10.0f, focused ? style::fillFill5 : style::fillFill2);
      dc.StrokeRoundedRect(r, 10.0f, focused ? 2.0f : 1.0f,
                           focused ? style::bgTabFocus : kDrawerBorder);
      const int number = ep.index > 0 ? ep.index : static_cast<int>(i) + 1;
      TextStyle style = Text(26.0f, focused ? style::textTitleFix : (current ? kBrandDefault
                                                                           : style::textTitle),
                             400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(std::to_wstring(number), r, style);
      const bool watched = Host().Context().watched.Resolve(ep.guid, ep.watched);
      if (watched)
      {
        const Rect badge{r.Right() - 22.0f, r.Bottom() - 20.0f, 22.0f, 20.0f};
        dc.FillRoundedRect(badge, 6.0f,
                           Color::FromBytes(0xFF, 0xFF, 0xFF, focused ? 0x33 : 0x1A));
        IconStyle is{14.0f, focused ? style::textTitleFix : style::textTitle};
        dc.DrawIcon(kIconCheck, Rect{badge.x + 4.0f, badge.y + 3.0f, 14.0f, 14.0f}, is);
      }
    }
  }

  void RenderSettingsList(IDrawContext& dc, TextMetrics& tm)
  {
    const wchar_t* labels[] = {L"连播", L"画面比例", L"播放信息", L"解码方式", L"高级"};
    const bool showTitleTrailer = ShowTitleTrailer();
    const bool showAuto = ShowAutoNextTile();
    // 按 Layout 时同样的顺序遍历（隐藏「连播」时第 0 个矩形对应逻辑项 1）；
    // 之后的矩形归右栏（画面比例选项），不在这里画。
    int rect = 0;
    for (int i = 0; i < 5; ++i)
    {
      if (i == 0 && !showAuto) continue;
      if (rect >= static_cast<int>(m_drawerItemRects.size())) break;
      const Rect& r = m_drawerItemRects[static_cast<size_t>(rect)];
      ++rect;
      const bool focused = Host().Focus().IsFocused("player-set-" + std::to_string(i));
      if (!SettingsRowEnabled(i))
      {
        // 未接项的标题按官方禁用色（`text_desc`），仍按官方样式排在列表里，
        // 但 Layout 没注册焦点 —— 方向键不会停在死项上。
        dc.FillRoundedRect(r, 16.0f, style::fillFill1);
        TextStyle style = Text(28.0f, style::textTips, 400.0f, HAlign::Left, VAlign::Middle);
        dc.DrawText(labels[i], Rect{r.x + 36.0f, r.y, r.w - 72.0f, r.h}, style);
        continue;
      }
      // 左列 tile 两种「选中」来源：焦点到达（白底黑字），或它是右栏当前显示的 tile
      // （官方 `TrimListTile` 的 selectState：文字/图标蓝 #3374DB）。
      const bool selected = (i == m_settingsTile);
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      TextStyle style = Text(28.0f,
                             focused ? style::textTitleFix
                                     : (selected ? kBrandDefault : style::textTitle),
                             400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(i == 0 && showTitleTrailer ? L"连播/片头片尾" : labels[i],
                  Rect{r.x + 36.0f, r.y, r.w - 72.0f, r.h}, style);
    }
    if (m_settingsTile == 1) RenderAspectList(dc, rect);
    else if (m_settingsTile == 0) RenderAutoNextList(dc, rect, showTitleTrailer);
    else if (m_settingsTile == 2) RenderInfoSwitchList(dc, rect);
    else if (m_settingsTile == 3) RenderDecodeList(dc, tm, rect);
    else if (m_settingsTile == 4) RenderAdvancedList(dc, tm, rect);
  }

  // 高级设置（issue #130 / #142，官方 `fragment_play_setting.xml` 的 `list_view_advance_setting_layout`）：
  // 中列三项「图像显示 / 声道 / 音频直通」，右列是对应选项 + 图像显示提示。
  // 音频直通已按 #142 接上（三档：自动 / 强制开启 / 关闭）；图像显示四档已按 #143 全部接上
  //（含杜比视界）。
  void RenderAdvancedList(IDrawContext& dc, TextMetrics& tm, int start)
  {
    const int tab = (m_advTab >= 0 && m_advTab <= 2) ? m_advTab : 0;
    static const wchar_t* kItems[3] = {L"图像显示", L"声道", L"音频直通"};
    for (int i = 0; i < 3; ++i)
    {
      if (start + i >= static_cast<int>(m_drawerItemRects.size())) break;
      const Rect& r = m_drawerItemRects[static_cast<size_t>(start + i)];
      const bool focused = Host().Focus().IsFocused(AdvItemId(i));
      const bool selected = (i == tab);
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      TextStyle title =
          Text(28.0f,
               focused ? style::textTitleFix : (selected ? kBrandDefault : style::textTitle),
               400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(kItems[i], Rect{r.x + 36.0f, r.y, r.w - 72.0f, r.h}, title);
    }

    auto drawOption = [&](Rect const& r, std::string const& id, wchar_t const* label, bool selected,
                          bool enabled) {
      if (!enabled)
      {
        dc.FillRoundedRect(r, 16.0f, style::fillFill1);
        TextStyle disabled = Text(28.0f, style::textTips, 400.0f, HAlign::Left, VAlign::Middle);
        dc.DrawText(label, Rect{r.x + 88.0f, r.y, r.w - 124.0f, r.h}, disabled);
        return;
      }
      const bool focused = Host().Focus().IsFocused(id);
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      if (selected)
      {
        IconStyle is{28.0f, focused ? style::textTitleFix : kBrandDefault};
        dc.DrawIcon(kIconCheck, Rect{r.x + 36.0f, r.y + (r.h - 32.0f) * 0.5f, 32.0f, 32.0f}, is);
      }
      TextStyle title =
          Text(28.0f,
               focused ? style::textTitleFix : (selected ? kBrandDefault : style::textTitle),
               400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(label, Rect{r.x + 88.0f, r.y, r.w - 124.0f, r.h}, title);
    };

    int cursor = start + 3;
    if (tab == 0)
    {
      // 提示：官方 `video_display_tips` 26sp `text_desc` mg 宽 640，折 3 行（行高 34）。
      TextStyle hint = Text(26.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Top,
                            Overflow::Clip);
      hint.lineHeight = kAdvHintLineH;
      static const std::wstring kHint =
          L"图像模式需解码器和显示设备同时支持。卡顿或色彩异常时，建议切换为较低规格。"
          L"播放不支持的格式时，将自动转码并色调映射（需开启 GPU 加速）。";
      const float hintY = m_drawerRect.y + kAdvHintTop - m_drawerScroll.offset;
      const auto lines = WrapTextLines(tm, kHint, hint, kAdvColW);
      for (size_t li = 0; li < lines.size() && li < 3; ++li)
        dc.DrawText(lines[li],
                    Rect{kAdvDetailX, hintY + static_cast<float>(li) * kAdvHintLineH, kAdvColW,
                         kAdvHintLineH},
                    hint);
      static const wchar_t* kOpts[4] = {L"自动", L"SDR", L"HDR", L"杜比视界"};
      for (int i = 0; i < 4; ++i)
      {
        if (cursor >= static_cast<int>(m_drawerItemRects.size())) break;
        const Rect& r = m_drawerItemRects[static_cast<size_t>(cursor++)];
        drawOption(r, AdvOptionId(0, i), kOpts[i], i == m_videoDisplayMode, true);
      }
    }
    else if (tab == 1)
    {
      static const wchar_t* kOpts[2] = {L"立体声", L"环绕声"};
      for (int i = 0; i < 2; ++i)
      {
        if (cursor >= static_cast<int>(m_drawerItemRects.size())) break;
        const Rect& r = m_drawerItemRects[static_cast<size_t>(cursor++)];
        drawOption(r, AdvOptionId(1, i), kOpts[i], i == m_audioChannelMode, true);
      }
    }
    else
    {
      // 音频直通（#142）：自动 / 强制开启 / 关闭，选中 = 当前档。
      const int selectedIndex = PassthroughOptionIndex(m_audioPassthroughMode);
      for (int i = 0; i < 3; ++i)
      {
        if (cursor >= static_cast<int>(m_drawerItemRects.size())) break;
        const Rect& r = m_drawerItemRects[static_cast<size_t>(cursor++)];
        drawOption(r, AdvOptionId(2, i), PassthroughLabel(kPassthroughValues[i]),
                   i == selectedIndex, true);
      }
    }
  }

  // 播放信息页（官方 `fragment_play_setting.xml` 的 `video_info_group`）：
  // 提示「在屏幕上显示播放信息」28sp `text_title`，下面「开启 / 关闭」两行，
  // 选中 = 当前全局开关，样式与连播页一致。
  void RenderInfoSwitchList(IDrawContext& dc, int start)
  {
    TextStyle hintStyle = Text(28.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(L"在屏幕上显示播放信息", Rect{520.0f, m_drawerRect.y + 40.0f, 1320.0f, 36.0f},
                hintStyle);
    const wchar_t* labels[2] = {L"开启", L"关闭"};
    const bool states[2] = {true, false};
    for (int i = 0; i < 2; ++i)
    {
      if (start + i >= static_cast<int>(m_drawerItemRects.size())) break;
      const Rect& r = m_drawerItemRects[static_cast<size_t>(start + i)];
      const std::string id = i == 0 ? "player-info-switch-open" : "player-info-switch-close";
      const bool focused = Host().Focus().IsFocused(id);
      const bool selected = states[i] == m_infoPanel;
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      if (selected)
      {
        IconStyle is{28.0f, focused ? style::textTitleFix : kBrandDefault};
        dc.DrawIcon(kIconCheck, Rect{r.x + 36.0f, r.y + (r.h - 32.0f) * 0.5f, 32.0f, 32.0f}, is);
      }
      TextStyle title =
          Text(28.0f,
               focused ? style::textTitleFix : (selected ? kBrandDefault : style::textTitle),
               400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(labels[i], Rect{r.x + 88.0f, r.y, r.w - 124.0f, r.h}, title);
    }
  }

  // 右栏「画面比例」：行模板同其它列表（`lt_mode=check`，勾只在当前选中行，标题固定 +88）。
  void RenderAspectList(IDrawContext& dc, int start)
  {
    for (int i = 0; i < 4; ++i)
    {
      if (start + i >= static_cast<int>(m_drawerItemRects.size())) break;
      const Rect& r = m_drawerItemRects[static_cast<size_t>(start + i)];
      const std::string id = AspectItemId(i);
      const bool focused = Host().Focus().IsFocused(id);
      const bool selected = kAspectValues[i] == m_aspectRatio;
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      if (selected)
      {
        IconStyle is{28.0f, focused ? style::textTitleFix : kBrandDefault};
        dc.DrawIcon(kIconCheck, Rect{r.x + 36.0f, r.y + (r.h - 32.0f) * 0.5f, 32.0f, 32.0f}, is);
      }
      TextStyle title =
          Text(28.0f,
               focused ? style::textTitleFix : (selected ? kBrandDefault : style::textTitle),
               400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(AspectLabel(i), Rect{r.x + 88.0f, r.y, r.w - 124.0f, r.h}, title);
    }
  }

  // 右栏「解码方式」：官方 `PlayerDecodingMode` 两档 + `TrimListTile` 的 trailing 说明。
  // 选中态优先取实际解码器，快照未就绪才回落按片偏好。
  void RenderDecodeList(IDrawContext& dc, TextMetrics& tm, int start)
  {
    static const wchar_t* kTitles[2] = {L"硬解", L"软解"};
    static const wchar_t* kTips[2] = {L"效率高，功耗低，推荐选择", L"兼容更多视频格式"};
    const bool selectionSoft = DecodingSelectionSoft();
    for (int i = 0; i < 2; ++i)
    {
      if (start + i >= static_cast<int>(m_drawerItemRects.size())) break;
      const Rect& r = m_drawerItemRects[static_cast<size_t>(start + i)];
      const std::string id = DecodeItemId(i);
      const bool focused = Host().Focus().IsFocused(id);
      const bool selected = (i == 1) == selectionSoft;
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      if (selected)
      {
        IconStyle is{28.0f, focused ? style::textTitleFix : kBrandDefault};
        dc.DrawIcon(kIconCheck, Rect{r.x + 36.0f, r.y + (r.h - 32.0f) * 0.5f, 32.0f, 32.0f}, is);
      }
      TextStyle title =
          Text(28.0f,
               focused ? style::textTitleFix : (selected ? kBrandDefault : style::textTitle),
               400.0f, HAlign::Left, VAlign::Middle);
      TextStyle desc = Text(24.0f, focused ? style::textDescFix : style::textDesc, 400.0f,
                            HAlign::Left, VAlign::Middle);
      DrawListTileTexts(tm, dc, r, kTitles[i], title, kTips[i], desc);
    }
  }

  // 连播页（官方 `scroll_view_auto_and_title` + `CS` 的 `PlayerAutoSwitchModel` 分支）：
  // 提示「自动连播」28sp `text_title`（`play_setting_auto_play_hint`，`），
  // 下面「开启 / 关闭」两行，选中 = 当前 `m_autoNext`，样式同其它勾选列表。
  void RenderAutoNextList(IDrawContext& dc, int start, bool showTitleTrailer = false)
  {
    TextStyle hintStyle = Text(28.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(L"自动连播", Rect{520.0f, m_drawerRect.y + 40.0f, 1320.0f, 36.0f}, hintStyle);
    const wchar_t* labels[2] = {L"开启", L"关闭"};
    const bool states[2] = {true, false};
    for (int i = 0; i < 2; ++i)
    {
      if (start + i >= static_cast<int>(m_drawerItemRects.size())) break;
      const Rect& r = m_drawerItemRects[static_cast<size_t>(start + i)];
      const std::string id = i == 0 ? "player-auto-open" : "player-auto-close";
      const bool focused = Host().Focus().IsFocused(id);
      const bool selected = states[i] == m_autoNext;
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      if (selected)
      {
        IconStyle is{28.0f, focused ? style::textTitleFix : kBrandDefault};
        dc.DrawIcon(kIconCheck, Rect{r.x + 36.0f, r.y + (r.h - 32.0f) * 0.5f, 32.0f, 32.0f}, is);
      }
      TextStyle title =
          Text(28.0f,
               focused ? style::textTitleFix : (selected ? kBrandDefault : style::textTitle),
               400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(labels[i], Rect{r.x + 88.0f, r.y, r.w - 124.0f, r.h}, title);
    }
    // 跳过片头片尾区（官方 `list_view_title_trailer_hint` + `list_view_title_trailer`）：
    // 提示 28sp text_title，下面两行 TrimListTile（行宽同右栏、右侧 trailing 时长/未设置 + 箭头）。
    if (!showTitleTrailer) return;
    const float hintTop = 96.0f + (kDrawerItemH + kDrawerItemGap) * 2.0f + 36.0f;
    dc.DrawText(L"跳过片头片尾",
                Rect{520.0f, m_drawerRect.y + hintTop - m_drawerScroll.offset, 1320.0f, 36.0f},
                hintStyle);
    struct RowSpec
    {
      char const* id;
      wchar_t const* label;
      int seconds;
    };
    const RowSpec specs[2] = {{"player-trailer-opening", L"片头时长", m_skipOpeningSec},
                              {"player-trailer-ending", L"片尾时长", m_skipEndingSec}};
    // 右栏条目在 m_drawerItemRects 里的顺序：自动连播两行在前，片头/片尾两行紧随其后。
    for (size_t i = 0; i < 2; ++i)
    {
      if (start + 2 + static_cast<int>(i) >= static_cast<int>(m_drawerItemRects.size())) break;
      const Rect& r = m_drawerItemRects[static_cast<size_t>(start + 2 + i)];
      const bool focused = Host().Focus().IsFocused(specs[i].id);
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      const Color ink = focused ? style::textTitleFix : style::textTitle;
      dc.DrawText(specs[i].label, Rect{r.x + 36.0f, r.y, r.w - 72.0f - 260.0f, r.h},
                  Text(28.0f, ink, 400.0f, HAlign::Left, VAlign::Middle));
      // 官方 `CS` 的 trailing：>0 显示「H 小时 M 分 S 秒 / M 分 S 秒 / S 秒」，0 显示「未设置」；
      // 右侧 36dp 箭头（`player_icon_arrow_right_focus`）。
      const int sec = specs[i].seconds;
      std::wstring trailing;
      if (sec <= 0)
      {
        trailing = L"未设置";
      }
      else
      {
        const int h = sec / 3600;
        const int m = (sec % 3600) / 60;
        const int ss = sec % 60;
        if (h > 0)
          trailing = std::to_wstring(h) + L" 小时 " + std::to_wstring(m) + L" 分 " +
                     std::to_wstring(ss) + L" 秒";
        else if (m > 0)
          trailing = std::to_wstring(m) + L" 分 " + std::to_wstring(ss) + L" 秒";
        else
          trailing = std::to_wstring(ss) + L" 秒";
      }
      dc.DrawText(trailing, Rect{r.x + 36.0f, r.y, r.w - 72.0f - 64.0f, r.h},
                  Text(24.0f, focused ? style::textDescFix : style::textDesc, 400.0f,
                       HAlign::Right, VAlign::Middle));
      IconStyle arrow;
      arrow.size = 36.0f;
      arrow.color = ink;
      dc.DrawIcon(kIconArrowRight,
                  Rect{r.Right() - 36.0f - 32.0f - 36.0f, r.y + (r.h - 36.0f) * 0.5f, 36.0f,
                       36.0f},
                  arrow);
    }
  }

  // 字幕页（官方 `fragment_subtitle.xml` + `CS.java:408-484` 的行文本拼装）。
  // 左列两个入口按聚焦/选中态画；右列是字幕列表或调整项。
  // 音频页（官方 `fragment_audio.xml` + `C1488j8.Q()` / `CS.java:377-407`）：
  // 1150 宽居中列表；行文本 = 语言名（默认轨加「(默认)」）+ 右侧 `codec 声道布局 title`。
  // 加载中/空列表画官方 EmptyView 文案（`stream_analysis` = 视频信息解析中...），
  // 不注册焦点（LayoutAudioPage 为空时一行都不加，焦点停在 tab 条）。
  void RenderAudioPage(IDrawContext& dc, TextMetrics& tm)
  {
    if (m_audioTracks.empty())
    {
      TextStyle hint = Text(28.0f, style::textTips, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(m_audioLoaded ? L"无音频" : L"视频信息解析中...",
                  Rect{0.0f, m_drawerRect.y, kDesignWidth, m_drawerRect.h}, hint);
      return;
    }
    for (size_t i = 0; i < m_drawerItemRects.size() && i < m_audioTracks.size(); ++i)
    {
      const std::string id = AudioItemId(static_cast<int>(i));
      const Rect& r = m_drawerItemRects[i];
      const bool focused = Host().Focus().IsFocused(id);
      const bool selected = (static_cast<int>(i) == m_audioSelected);
      // 与字幕/倍速同一套 tile 样式（`TrimListTile`，`lt_mode=check`）。
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      const Color ink = focused ? style::textTitleFix : style::textTitle;
      if (selected)
      {
        IconStyle check;
        check.size = 32.0f;
        check.color = ink;
        dc.DrawIcon(kIconCheck, Rect{r.x + 36.0f, r.y + (r.h - 32.0f) * 0.5f, 32.0f, 32.0f}, check);
      }
      const StreamOption& t = m_audioTracks[i];
      TextStyle name = Text(28.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
      TextStyle d = Text(24.0f, focused ? style::textDescFix : style::textDesc, 400.0f,
                         HAlign::Left, VAlign::Middle);
      DrawListTileTexts(tm, dc, r, AudioRowTitle(t), name, AudioRowDesc(t), d);
    }
  }

  // 行标题（官方 `CS.java:377-407`）：语言名（默认轨加「(默认)」）；
  // `languageName` 为空/und 时显示「未知音频」（官方 `und_audio`）。
  std::wstring AudioRowTitle(StreamOption const& t) const
  {
    std::wstring lang = LanguageName(t.languageName);
    if (lang.empty()) lang = L"未知音频";
    if (t.isDefault) lang += L" (默认)";
    return lang;
  }

  // 右侧说明（官方 `CS.java:390-407`）：`codecName + " " + channelLayout + " " + title`，
  // 各段非空才拼。
  static std::wstring AudioRowDesc(StreamOption const& t)
  {
    std::wstring out;
    auto append = [&out](std::wstring const& part) {
      if (part.empty()) return;
      if (!out.empty()) out += L" ";
      out += part;
    };
    append(Wide(t.codecName));
    append(Wide(t.channelLayout));
    append(Wide(t.title));
    return out;
  }

  void RenderSubtitlePage(IDrawContext& dc, TextMetrics& tm)
  {
    const float listX = kSubtitlePadX + kSubtitleTileW + kSubtitleListGapX;
    const float listW = kDesignWidth - listX - kSubtitlePadX;

    // 左列两个入口：坐标取 Layout 算好的屏幕矩形（左列按屏幕坐标注册、不随右栏滚动）。
    DrawSubtitleTile(dc, m_subtitleTileRects[0], L"选择字幕", !m_subtitleAdjustPage);
    DrawSubtitleTile(dc, m_subtitleTileRects[1], L"调整字幕", m_subtitleAdjustPage);

    if (!m_subtitleAdjustPage)
    {
      // 选择字幕列表：第一行「添加字幕」，有轨时才有「关闭字幕」，其余为真实轨。
      // 空态（确实加载过且一条轨都没有）**叠加**官方 `empty_view` 的提示，
      // 不是整块替换：「添加字幕」行仍然可聚焦可用（官方 `C0839bi.l()` 里它永远在）。
      const bool empty = m_subtitlesLoaded && m_subtitleTracks.empty();
      for (size_t i = 0; i < m_drawerItemRects.size(); ++i)
      {
        if (i >= m_drawerItemIds.size()) break;
        const std::string& id = m_drawerItemIds[i];
        const bool isAddRow = (id == "player-sub-add");
        const bool isHintRow = (id == "player-sub-hint-edit");
        if (!isAddRow && !isHintRow && id.rfind("player-subrow-", 0) != 0) continue;
        const Rect& r = m_drawerItemRects[i];
        const bool focused = Host().Focus().IsFocused(id);
        if (isHintRow)
        {
          // 「长按编辑外挂字幕」提示：行本身无底色、不可聚焦，只画右侧提示标签
          // （官方 `item_routine_resolution.xml` 的 `title_tips`，24sp、`text_tips` 色）。
          TextStyle hint = Text(24.0f, style::textTips, 400.0f, HAlign::Right, VAlign::Middle);
          dc.DrawText(L"长按编辑外挂字幕", Rect{r.x, r.y, r.w - 24.0f, r.h}, hint);
          continue;
        }
        const int index = isAddRow ? 0 : std::stoi(id.substr(14));
        dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
        const Color ink = focused ? style::textTitleFix : style::textTitle;
        if (isAddRow)
        {
          // 「添加字幕」行：标题 + 右侧箭头（官方 `CS.java:426-428` 换 trailing 图标）。
          TextStyle add = Text(28.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
          dc.DrawText(L"添加字幕", Rect{r.x + 88.0f, r.y, r.w - 88.0f - 80.0f, r.h}, add);
          IconStyle arrow;
          arrow.size = 36.0f;
          arrow.color = ink;
          dc.DrawIcon(kIconArrowRight, Rect{r.Right() - 72.0f, r.y + (r.h - 36.0f) * 0.5f, 36.0f,
                                            36.0f},
                      arrow);
          continue;
        }
        const bool selected = (index == SubtitleDisplayIndex());
        if (selected)
        {
          IconStyle check;
          check.size = 32.0f;
          check.color = ink;
          dc.DrawIcon(kIconCheck, Rect{r.x + 36.0f, r.y + (r.h - 32.0f) * 0.5f, 32.0f, 32.0f},
                      check);
        }
        std::wstring title;
        std::wstring desc;
        if (index < 0)
        {
          title = L"关闭字幕";
        }
        else if (index < static_cast<int>(m_subtitleTracks.size()))
        {
          const SubtitleTrack& t = m_subtitleTracks[static_cast<size_t>(index)];
          title = SubtitleRowTitle(t);
          desc = SubtitleRowDesc(t);
        }
        TextStyle name = Text(28.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
        TextStyle d = Text(24.0f, focused ? style::textDescFix : style::textDesc, 400.0f,
                           HAlign::Left, VAlign::Middle);
        DrawListTileTexts(tm, dc, r, title, name, desc, d);
      }
      if (empty)
      {
        // 官方 `empty_view`（`fragment_subtitle.xml`）：marginTop 136（正好在「添加字幕」行
        // 下方）、图标 `ic_play_error` 117 + 间隔 16 + 24sp `text_desc` 文案，区域内居中。
        constexpr float kIconH = 117.0f;
        constexpr float kGap = 16.0f;
        constexpr float kTextH = 36.0f;
        const Rect area{listX, kDrawerBottom - m_drawerH + 136.0f, listW,
                        m_drawerH - 136.0f};
        const float top = area.y + (area.h - (kIconH + kGap + kTextH)) * 0.5f;
        auto icon = Asset(Host().Context(), kAssetPlayerError);
        DrawAssetFit(dc, icon, Rect{area.x + (area.w - kIconH) * 0.5f, top, kIconH, kIconH});
        TextStyle hint = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Middle);
        dc.DrawText(L"当前没有字幕可设置", Rect{area.x, top + kIconH + kGap, area.w, kTextH},
                    hint);
      }
      return;
    }

    // 调整字幕：不支持时整块换成官方 `enable_view`（`bg_stream_empty` + 图标 + 文案），
    // 而不是把四行画灰 —— 官方也是整块替换且不注册焦点。
    if (!SubtitleAdjustable())
    {
      const Rect panel{listX, kDrawerBottom - m_drawerH + kDrawerListPadY, listW,
                       kDrawerH - kDrawerListPadY * 2.0f};
      dc.FillRoundedRect(panel, 12.0f, style::fillFill2);
      // 官方图标是 `ic_play_error`（120dp）；该素材未入库，用图标字体的「眼睛关闭」近似。
      constexpr float kIconH = 120.0f;
      constexpr float kGap = 16.0f;
      constexpr float kTextH = 40.0f;
      const float top = panel.y + (panel.h - (kIconH + kGap + kTextH)) * 0.5f;
      IconStyle icon;
      icon.size = kIconH;
      icon.color = style::textTips;
      dc.DrawIcon(kIconEyeClosed, Rect{panel.x + (panel.w - kIconH) * 0.5f, top, kIconH, kIconH},
                  icon);
      TextStyle hint = Text(28.0f, style::textTips, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"当前字幕格式不支持调整",
                  Rect{panel.x, top + kIconH + kGap, panel.w, kTextH}, hint);
      return;
    }
    // 四行右侧是箭头（官方 `player_icon_arrow_right_focus`），不显示当前值 ——
    // 当前字号/偏移只在各自的对话框里体现。
    // 行按 id 认领矩形：`m_drawerItemRects` 的头两项是左列两个入口，不能按序号取。
    const wchar_t* labels[] = {L"调整位置", L"调整大小", L"调整偏移", L"重置"};
    for (size_t i = 0; i < m_drawerItemIds.size(); ++i)
    {
      const std::string& id = m_drawerItemIds[i];
      if (id.rfind("player-sub-adjust-", 0) != 0) continue;
      const int index = std::stoi(id.substr(18));
      if (index < 0 || index >= static_cast<int>(std::size(labels))) continue;
      const Rect& r = m_drawerItemRects[i];
      const bool focused = Host().Focus().IsFocused(id);
      dc.FillRoundedRect(r, 16.0f, focused ? style::bgTabFocus : style::fillFill2);
      const Color ink = focused ? style::textTitleFix : style::textTitle;
      TextStyle style = Text(28.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(labels[index], Rect{r.x + 36.0f, r.y, r.w - 72.0f - 60.0f, r.h}, style);
      IconStyle arrow;
      arrow.size = 36.0f;
      arrow.color = ink;
      dc.DrawIcon(kIconArrowRight, Rect{r.Right() - 72.0f, r.y + (r.h - 36.0f) * 0.5f, 36.0f,
                                        36.0f},
                  arrow);
    }
  }

  void DrawSubtitleTile(IDrawContext& dc, Rect const& r, wchar_t const* label, bool active)
  {
    dc.FillRoundedRect(r, 16.0f, active ? style::bgTabFocus : style::fillFill2);
    TextStyle s = Text(28.0f, active ? style::textTitleFix : style::textTitle, 400.0f,
                       HAlign::Left, VAlign::Middle);
    dc.DrawText(label, Rect{r.x + 36.0f, r.y, r.w - 72.0f, r.h}, s);
  }

  // 行标题（官方 `CS.java:448-484`）：语言名 + 「 - 外挂」+ 「 (默认)」。
  // 语言名走服务端 ISO639 表（`LanguageName`），查不到再退回内置常见语种。
  std::wstring SubtitleRowTitle(SubtitleTrack const& t) const
  {
    std::wstring lang = Wide(t.languageName);
    if (lang.empty()) lang = LanguageName(t.language);
    if (lang.empty()) lang = L"未知";
    if (t.isExternal) lang += L" - 外挂";
    if (t.isDefault) lang += L" (默认)";
    return lang;
  }

  // ISO639 码 → 中文名。优先用服务端语言表（`GetLanguageTableAsync`，官方同源），
  // 表里没有或还没拉到就退回内置常见语种，最后原样返回代码（官方 `C0984dF.d` 同序）。
  // 「未知」的判定照官方 `Wk0.L`：空 / `und` / `N/A` / `zz-unknow` 都算未知。
  std::wstring LanguageName(std::string const& code) const
  {
    if (IsUnknownLanguage(code)) return {};
    if (!m_langNames.empty())
    {
      auto found = m_langNames.find(code);
      if (found != m_langNames.end() && !found->second.empty()) return Wide(found->second);
    }
    return LanguageDisplayName(code);
  }

  // ISO639-2 三字母 → 中文名。只覆盖服务端常见值；查不到的返回原码，
  // 至少不会显示成「未知」。服务端语言表（`/tag/iso6392`）到了之后由上面的
  // `LanguageName` 优先命中，这张表只是「表还没到」时的兜底（官方首次进页同样会闪一下）。
  static bool IsUnknownLanguage(std::string const& code)
  {
    if (code.empty() || code == "und" || code == "zz-unknow") return true;
    std::string upper = code;
    for (auto& ch : upper)
      if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    return upper == "N/A";
  }

  static std::wstring LanguageDisplayName(std::string const& code)
  {
    if (code.empty()) return {};
    if (code == "chi" || code == "zho") return L"中文";
    if (code == "eng") return L"英语";
    if (code == "jpn") return L"日语";
    if (code == "kor") return L"韩语";
    if (code == "fra" || code == "fre") return L"法语";
    if (code == "deu" || code == "ger") return L"德语";
    if (code == "spa") return L"西班牙语";
    if (code == "rus") return L"俄语";
    if (code == "und") return L"未知";
    return Wide(code);
  }

  // 右侧说明：format + title（官方 `CS.java:473-483`）。
  // 官方 `format` 为 null 时会打出字符串 "null"，那是缺陷，我们不还原。
  static std::wstring SubtitleRowDesc(SubtitleTrack const& t)
  {
    std::wstring desc = Wide(t.format);
    if (!t.title.empty())
    {
      if (!desc.empty()) desc += L" ";
      desc += Wide(t.title);
    }
    return desc;
  }

  // ---- 播放信息面板（官方 `view_play_info` + `PlayerInfoView`）----
  // 几何照官方 dp（1080p 上 1dp = 1px）：底 #EB2B2D33、圆角 48、描边 2dp #26FFFFFF、
  // padding 32；顶部「播放类型：」「转码原因：」两行 28sp 粗 + 右上角「关闭」胶囊
  // （64 高、左右 padding 48、圆角 62）；「播放信息」28sp 粗标题；五列 258/258/286/286/286，
  // 行是 key 26sp #CCFFFFFF 在上、value 26sp 白在下、行距 12。
  //
  // 与官方的一处有意偏离：官方外框写死 1400dp，而内容自然宽 1631dp（32+258+24+258+
  // 40+1+40+40+286+24+286+24+286+32），那套约束会把「音频」列压出父边界、裁掉约 230dp。
  // 这里按内容宽画、不裁列（保持 1dp = 1px）。
  static constexpr float kInfoCardW = 1631.0f;
  static constexpr float kInfoPad = 32.0f;
  static constexpr float kInfoPillW = 152.0f;  // 「关闭」2 字 56 + 左右 padding 48
  static constexpr float kInfoPillH = 64.0f;

  struct InfoRow
  {
    std::wstring key;
    std::wstring value;
  };

  // 官方面板里的编解码名 / 封装容器 / 帧率一律转大写显示（`setVideoInfo` 的 toUpperCase）。
  static std::wstring UpperAscii(std::string const& text)
  {
    std::wstring out = Wide(text);
    for (wchar_t& c : out)
      if (c > 0 && c < 128) c = static_cast<wchar_t>(std::toupper(static_cast<int>(c)));
    return out;
  }

  // 文件大小（官方 `setFileInfo`：%.2f + B/KB/MB/GB/TB 阶梯，≤0 → 「-」）。
  static std::wstring FmtSizeAuto(int64_t bytes)
  {
    if (bytes <= 0) return L"-";
    static wchar_t const* kUnits[] = {L"B", L"KB", L"MB", L"GB", L"TB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4)
    {
      value /= 1024.0;
      ++unit;
    }
    wchar_t buffer[64] = {};
    swprintf_s(buffer, L"%.2f %s", value, kUnits[unit]);
    return buffer;
  }

  // 解码方式 / 编码方式枚举 → 官方文案（`PlayerInfoView.setTransVideoData` 的两张 switch 表）。
  static std::wstring DecodeMethodLabel(int value)
  {
    switch (value)
    {
      case 0: return L"软解码";
      case 1: return L"QSV 解码";
      case 2: return L"VAAPI 解码";
      case 3: return L"NVDEC 解码";
      case 4: return L"RKMPP 解码";
      case 5: return L"Vulkan 解码";
      case 6: return L"V4L2 M2M 解码";
      default: return std::wstring();
    }
  }
  static std::wstring EncodeMethodLabel(int value)
  {
    switch (value)
    {
      case 0: return L"软编码";
      case 1: return L"QSV 编码";
      case 2: return L"QSV 低电压编码";
      case 3: return L"VAAPI 编码";
      case 4: return L"NVENC 编码";
      case 5: return L"RKMPP 编码";
      case 6: return L"Vulkan 编码";
      case 7: return L"V4L2 M2M 编码";
      default: return std::wstring();
    }
  }

  // 当前选中音轨（面板的音频列取它，不是默认轨 —— 官方 `setAudioInfo` 传的是选中项）。
  StreamOption const* SelectedAudio() const
  {
    if (m_audioSelected < 0 || m_audioSelected >= static_cast<int>(m_audioTracks.size()))
      return nullptr;
    return &m_audioTracks[static_cast<size_t>(m_audioSelected)];
  }

  Rect InfoCloseRect() const
  {
    const float cardX = (kDesignWidth - kInfoCardW) * 0.5f;
    return Rect{cardX + kInfoCardW - kInfoPad - 30.0f - kInfoPillW, 20.0f + kInfoPad,
                kInfoPillW, kInfoPillH};
  }

  // STRM 的 HLS 判定（官方 `TrimPlayerView` 播放开始后 `getMetaData(true).getString("format")`
  // 首段 == "hls" 时置 `isStrmM3u8`）。容器名可能带逗号别名（"hls,applehttp"），只看首段。
  bool StrmIsHls() const
  {
    if (!m_cloudInfo.isStrm() || !m_mediaInfoValid) return false;
    const std::string& fmt = m_mediaInfo.containerFormat;
    const size_t comma = fmt.find(',');
    const std::string first = comma == std::string::npos ? fmt : fmt.substr(0, comma);
    return first == "hls";
  }

  // 帧率显示（官方 ijk `getFpsInline` 是整数截断 `fps_num / fps_den`——但那要 demux 的 num/den；
  // 这里播放层只给 float，按 2 位小数去尾零显示，如 23.98）。
  static std::wstring FmtFps(float fps)
  {
    wchar_t buf[32] = {};
    swprintf_s(buf, L"%.2f", static_cast<double>(fps));
    std::wstring out = buf;
    // 先去掉尾零再去掉剩下的小数点：24.00 → "24"，23.98 原样（只按 size > 3 去尾零
    // 会把整数帧率渲染成 "24."）。
    while (!out.empty() && out.back() == L'0') out.pop_back();
    if (!out.empty() && out.back() == L'.') out.pop_back();
    return out;
  }

  // 关闭按钮：官方 `tv_close` 可聚焦（`PlayerInfoView.setFocusable(true)`），A = 关面板。
  void LayoutInfoPanel() { Host().Focus().Add("player-info-close", InfoCloseRect(), true,
                                              [this]() { CloseInfoPanel(); }, {}, -1.0f); }

  void RenderInfoPanel(IDrawContext& dc)
  {
    m_infoDrawn = true;  // 自检用：本帧确实画了面板（见 Render 开头的复位）
    constexpr float kW1 = 258.0f, kW2 = 258.0f, kW3 = 286.0f, kW4 = 286.0f, kW5 = 286.0f;
    constexpr float kGap = 24.0f;         // 列间 marginStart / marginEnd
    constexpr float kDividerPad = 40.0f;  // 分隔线左右各留 40
    constexpr float kDividerGap = 40.0f;  // 分隔线右侧到「媒体源信息」列再留 40
    constexpr float kLineH = 34.0f;       // 26sp 行高
    constexpr float kTopLineH = 40.0f;    // 28sp 行高
    constexpr float kRowGap = 12.0f;

    StreamOption const* audio = SelectedAudio();
    auto dash = [](std::wstring const& v) { return v.empty() ? std::wstring(L"-") : v; };

    // 播放类型（官方 `y()`）：基础值 + 客户端解码后缀；服务端回包到了再覆盖基础值。
    // issue #95/#98：云盘直连时 —— STRM →「STRM 直连播放」（官方 `play_type_strm`），
    // 非 STRM 云盘直连 →「网盘直连播放」（官方 `play_cloud_direct`）。转码会话优先仍显示转码。
    std::wstring playType;
    if (!m_transcode.result.empty())
      playType = m_transcode.transcoded ? L"转码播放" : L"直接播放";
    else if (m_transcodeSession)
      playType = L"转码播放";
    else if (m_directLinkMode && m_cloudInfo.isStrm())
      playType = L"STRM 直连播放";
    else if (m_directLinkMode && m_cloudInfo.present)
      playType = L"网盘直连播放";
    else
      playType = L"直接播放";
    // 会话就绪（AVStarted）前解码器尚未创建：此时 ProcessInfo 是 ResetVideoCodecInfo 的默认
    // hwDecode=false，不能把它当成软解显示（解封装失败时会一直停在这个默认值）。
    if (m_mediaInfoValid && m_mediaReady)
      playType += m_mediaInfo.hwDecode ? L"（客户端硬解码）" : L"（客户端软解码）";
    m_infoPlayTypeDrawn = playType;

    // 转码原因（1..6，多原因用「；」连）；空则整行不画（官方默认 gone）。
    std::wstring reason;
    {
      static wchar_t const* kReasonText[7] = {L"",
                                              L"根据视频质量设置降低码率",
                                              L"字幕烧录",
                                              L"字幕转为 vtt 切片",
                                              L"视频格式转换",
                                              L"音频格式转换",
                                              L"色调映射"};
      for (int code : m_transcode.transcodingReason)
      {
        if (code < 1 || code > 6) continue;
        if (!reason.empty()) reason += L"；";
        reason += kReasonText[code];
      }
    }

    // issue #95/#98：STRM 的 `stream/list` 没有媒体信息（宽高/编码/码率全是 0），官方在播放开始后
    // 若元数据 format 首段为 "hls"（`isStrmM3u8`）就用播放器元数据补全视频信息（`PlayerInfoView.v`）。
    // 这里统一：播放层已有实测值（宽高/编码/码率）时优先于空的 stream/list 值。
    const bool strm = m_cloudInfo.isStrm();
    const bool strmM3u8 = strm && StrmIsHls();
    const std::string effectiveVideoCodec =
        strmM3u8 && !m_mediaInfo.videoCodec.empty()
            ? m_mediaInfo.videoCodec
            : (!m_streams.videoCodec.empty() ? m_streams.videoCodec : std::string());
    const int effectiveVideoBps =
        m_streams.videoBps > 0 ? m_streams.videoBps
                               : (strmM3u8 ? m_mediaInfo.bitrateBps : 0);
    const std::wstring effectiveFrameRate =
        !m_streams.videoFrameRate.empty()
            ? UpperAscii(m_streams.videoFrameRate)
            : (strmM3u8 && m_mediaInfoValid && m_mediaInfo.fps > 0.0f
                   ? FmtFps(m_mediaInfo.fps)
                   : std::wstring());

    // 分辨率：服务端回包优先（转码后的实际分辨率），否则用源流/解码器的实际宽高。
    // 官方 `setVideoInfo` 在直连/原画下会把左列改写成不带空格的 `WxH`，这里取同一形态。
    std::wstring resolution;
    if (!m_transcode.resolution.empty())
      resolution = Wide(m_transcode.resolution);
    else
    {
      const int w = m_streams.videoWidth > 0 ? m_streams.videoWidth
                    : ((strmM3u8 || m_streams.videoWidth == 0) ? m_mediaInfo.width : 0);
      const int h = m_streams.videoHeight > 0 ? m_streams.videoHeight
                    : ((strmM3u8 || m_streams.videoHeight == 0) ? m_mediaInfo.height : 0);
      if (w > 0 && h > 0) resolution = std::to_wstring(w) + L"x" + std::to_wstring(h);
    }

    std::vector<InfoRow> colA, colB, colC, colD, colE;

    // 列 A：缓冲时长 / 分辨率 / 码率 / 视频编码 / 视频动态范围 / 音频编码 / 音频声道
    colA.push_back({L"缓冲时长", FmtTime(static_cast<int64_t>(m_mediaInfo.cachedSeconds * 1000.0))});
    colA.push_back({L"分辨率", dash(resolution)});
    colA.push_back({L"码率",
                    dash(BitrateLabel(m_transcode.bitrate > 0 ? m_transcode.bitrate
                                                              : (effectiveVideoBps > 0
                                                                     ? effectiveVideoBps
                                                                     : m_mediaInfo.bitrateBps)))});
    colA.push_back({L"视频编码",
                    dash(!m_transcode.video.encoder.empty()
                             ? UpperAscii(m_transcode.video.encoder)
                             : UpperAscii(effectiveVideoCodec))});
    colA.push_back({L"视频动态范围",
                    dash(!m_transcode.video.dynamicRange.empty()
                             ? UpperAscii(m_transcode.video.dynamicRange)
                             : UpperAscii(m_streams.colorRangeType))});
    colA.push_back({L"音频编码",
                    dash(!m_transcode.audio.encoder.empty()
                             ? UpperAscii(m_transcode.audio.encoder)
                             : (audio ? UpperAscii(audio->codecName) : std::wstring()))});
    {
      int channels = m_transcode.audio.channels > 0
                         ? m_transcode.audio.channels
                         : (audio ? audio->channels : 0);
      colA.push_back({L"音频声道", channels > 0 ? std::to_wstring(channels) : L"-"});
    }

    // 列 B：只在转码会话发过请求时才画（官方在发请求那一刻就 visible，不等回包）。
    if (m_transcodeRequested)
    {
      colB.push_back({L"启用 GPU", dash(Wide(m_transcode.video.selectedGpu))});
      colB.push_back({L"编码方式", dash(EncodeMethodLabel(m_transcode.video.encodeMethod))});
      colB.push_back({L"解码方式", dash(DecodeMethodLabel(m_transcode.video.decodeMethod))});
      colB.push_back({L"转码帧率", Wide(m_transcode.video.transcodingRate)});
      colB.push_back({L"丢帧", m_transcode.video.droppedFrames >= 0
                                   ? std::to_wstring(m_transcode.video.droppedFrames)
                                   : L"0"});
      colB.push_back({L"坏帧", m_transcode.video.corruptedFrames >= 0
                                   ? std::to_wstring(m_transcode.video.corruptedFrames)
                                   : L"0"});
    }

    // 列 C：媒体源信息
    colC.push_back({L"封装容器", dash(UpperAscii(m_streams.videoWrapper))});
    colC.push_back({L"文件大小", FmtSizeAuto(m_streams.fileSize)});

    // 列 D：视频（STRM HLS 时用播放层实测值补全 —— 官方 `PlayerInfoView.v`）
    colD.push_back({L"编解码器", dash(UpperAscii(effectiveVideoCodec))});
    colD.push_back({L"动态范围", dash(UpperAscii(m_streams.colorRangeType))});
    colD.push_back({L"分辨率", dash(resolution)});
    colD.push_back({L"码率", dash(BitrateLabel(effectiveVideoBps))});
    colD.push_back({L"帧率", dash(effectiveFrameRate)});
    m_infoVideoCodecDrawn = UpperAscii(effectiveVideoCodec);
    m_infoFrameRateDrawn = effectiveFrameRate;
    if (m_streams.videoBitDepth > 0)
      colD.push_back({L"位深", std::to_wstring(m_streams.videoBitDepth)});
    if (!m_streams.videoPixFmt.empty()) colD.push_back({L"像素格式", Wide(m_streams.videoPixFmt)});

    // 列 E：音频（取选中轨）
    colE.push_back({L"声道", audio && audio->channels > 0 ? std::to_wstring(audio->channels) : L"-"});
    colE.push_back({L"编解码器", dash(audio ? UpperAscii(audio->codecName) : std::wstring())});
    colE.push_back({L"码帧", dash(audio ? BitrateLabel(audio->bps) : std::wstring())});
    colE.push_back({L"采样率",
                    audio && audio->sampleRate > 0
                        ? std::to_wstring(audio->sampleRate) + L" Hz"
                        : std::wstring(L"-")});

    // ---- 排版 ----
    auto columnHeight = [&](std::vector<InfoRow> const& rows) {
      if (rows.empty()) return 0.0f;
      return static_cast<float>(rows.size()) * (kRowGap + 2.0f * kLineH) - kRowGap;
    };
    // 三列的标题也占高度，卡片高度必须按「最高的一列 + 它的标题」算，否则最后一行会压到
    // 圆角外（列 D/E 有 44 高的图标行，漏算就短 52）。
    constexpr float kTextHeaderH = 40.0f + 12.0f;
    constexpr float kIconHeaderH = 44.0f + 8.0f;
    const float columnsH = std::max({columnHeight(colA), columnHeight(colB),
                                     kTextHeaderH + columnHeight(colC),
                                     kIconHeaderH + columnHeight(colD),
                                     kIconHeaderH + columnHeight(colE)});

    const float topBlock = kTopLineH + (reason.empty() ? 0.0f : 6.0f + kTopLineH) + 20.0f +
                           kTopLineH;  // 播放类型 / 转码原因 / 「播放信息」标题
    const float cardH = kInfoPad + topBlock + 12.0f + columnsH + kInfoPad;
    const Rect card{(kDesignWidth - kInfoCardW) * 0.5f, 0.0f, kInfoCardW, cardH};

    dc.FillRoundedRect(card, 48.0f, Color::FromBytes(0x2B, 0x2D, 0x33, 0xEB));
    dc.StrokeRoundedRect(card, 48.0f, 2.0f, style::fillFill3);

    const float left = card.x + kInfoPad;
    float y = card.y + kInfoPad;

    // 播放类型：key 在左、value 紧随其后（官方横向排列，key 带「：」）。
    {
      TextStyle key = Text(28.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Top);
      TextStyle value = Text(28.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Top);
      const std::wstring keyText = L"播放类型：";
      const float keyW = 6.0f * 28.0f;  // 五个汉字 + 全角冒号，等宽近似
      dc.DrawText(keyText, Rect{left, y, keyW, kTopLineH}, key);
      dc.DrawText(playType, Rect{left + keyW + 6.0f, y, card.w - kInfoPad * 2.0f - keyW, kTopLineH},
                  value);
      y += kTopLineH;
    }
    if (!reason.empty())
    {
      TextStyle key = Text(28.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Top);
      TextStyle value = Text(28.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Top);
      const std::wstring keyText = L"转码原因：";
      const float keyW = 6.0f * 28.0f;
      y += 6.0f;
      dc.DrawText(keyText, Rect{left, y, keyW, kTopLineH}, key);
      dc.DrawText(reason, Rect{left + keyW + 6.0f, y, card.w - kInfoPad * 2.0f - keyW, kTopLineH},
                  value);
      y += kTopLineH;
    }
    y += 20.0f;
    {
      TextStyle title = Text(28.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Top);
      dc.DrawText(L"播放信息", Rect{left, y, 200.0f, kTopLineH}, title);
      y += kTopLineH;
    }

    // 分隔线：从标题顶到卡片内容底（官方 top_toTopOf=tv_video_info_key / bottom_toBottomOf=parent）。
    const float dividerX = left + kW1 + kGap + kW2 + kDividerPad;
    dc.FillRect(Rect{dividerX, y - kTopLineH, 1.0f, cardH - (y - kTopLineH) - kInfoPad},
                style::fillFill3);

    // 四列内容
    const float colTop = y + 12.0f;
    // 行模板：key 26sp #CCFFFFFF 在上、value 26sp 白在下，行距 12（官方 item_player_info.xml）。
    auto drawRows = [&](float x, float w, float top, std::vector<InfoRow> const& rows) {
      float ry = top;
      TextStyle keyStyle = Text(26.0f, Color::FromBytes(0xFF, 0xFF, 0xFF, 0xCC), 400.0f,
                                HAlign::Left, VAlign::Middle);
      TextStyle valueStyle =
          Text(26.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
      for (auto const& row : rows)
      {
        dc.DrawText(row.key, Rect{x, ry, w, kLineH}, keyStyle);
        dc.DrawText(row.value, Rect{x, ry + kLineH, w, kLineH}, valueStyle);
        ry += kRowGap + 2.0f * kLineH;
      }
    };
    drawRows(left, kW1, colTop, colA);
    if (!colB.empty()) drawRows(left + kW1 + kGap, kW2, colTop, colB);
    const float colCX = dividerX + 1.0f + kDividerPad + kDividerGap;
    // 「媒体源信息」「视频」「音频」三列各有 28sp 粗标题（视频/音频带 40sp 图标行），
    // 标题占一行高度，行从标题下方 +12 起。
    TextStyle headStyle = Text(28.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Top);
    dc.DrawText(L"媒体源信息", Rect{colCX, colTop, kW3, kTopLineH}, headStyle);
    drawRows(colCX, kW3, colTop + kTopLineH + kRowGap, colC);

    const float colDX = colCX + kW3 + kGap;
    const float colEX = colDX + kW4 + kGap;
    auto drawHeadedColumn = [&](float x, float w, wchar_t const* icon, wchar_t const* name,
                                std::vector<InfoRow> const& rows) {
      IconStyle iconStyle{40.0f, style::textTitle};
      dc.DrawIcon(icon, Rect{x, colTop, 40.0f, 44.0f}, iconStyle);
      TextStyle nameStyle =
          Text(26.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Middle);
      dc.DrawText(name, Rect{x + 40.0f + 8.0f, colTop, w - 48.0f, 44.0f}, nameStyle);
      drawRows(x, w, colTop + 44.0f + 8.0f, rows);
    };
    drawHeadedColumn(colDX, kW4, L"\uEAB3", L"视频", colD);  // icon_vidicon_fill
    drawHeadedColumn(colEX, kW5, L"\uEAA5", L"音频", colE);  // icon_voice_recognition_fill

    // 关闭胶囊（官方 `btn_default` #B2525459，聚焦白底深字，圆角 62）。
    const Rect pill = InfoCloseRect();
    const bool focused = Host().Focus().IsFocused("player-info-close");
    dc.FillRoundedRect(pill, 62.0f, focused ? style::bgTabFocus : kTabSelectedBg);
    TextStyle pillText = Text(28.0f, focused ? style::textTitleFix : style::textTitle, 400.0f,
                              HAlign::Center, VAlign::Middle);
    dc.DrawText(L"关闭", pill, pillText);
  }

  // 「再按一次退出播放器」提示。样式照官方 toast（hjq Toaster 的 C0156Fr.createView，
  // jadx C0156Fr.java:186-199 + values/colors.xml bg_toast）：
  //   底色 #FF525459、圆角 10dp、最小高 80dp、左右内边距 32dp、
  //   文字 36sp #EEFFFFFF、屏幕居中（IToastStyle.getGravity 默认 17 = CENTER）。
  void DrawExitHint(IDrawContext& dc)
  {
    if (m_exitHintRemain <= 0.0)
      return;

    const std::wstring text = L"再按一次退出播放器";
    const TextStyle style = Text(36.0f, Color::FromBytes(0xFF, 0xFF, 0xFF, 0xEE), 400.0f,
                                HAlign::Center, VAlign::Middle);
    const Size measured = dc.MeasureText(text, style);

    const float w = std::max(measured.w + 32.0f * 2.0f, 120.0f);
    const float h = std::max(measured.h + 14.0f * 2.0f, 80.0f);
    const Rect box{(kDesignWidth - w) * 0.5f, (kDesignHeight - h) * 0.5f, w, h};

    dc.FillRoundedRect(box, 10.0f, Color::FromBytes(0x52, 0x54, 0x59));
    dc.DrawText(text, box, style);
  }

  // 暂停时的中央播放图标。官方 `iv_play_state`（`view_trim_player.xml:7`）：`wrap_content`
  // 的 180dp ImageView、四边约束居中、默认 gone、不可聚焦不可点；`C1511jT.g(false)` 贴
  // `player_icon_play_big` 并起一段 500ms 线性动画（alpha 0→1、缩放 0→1.3→1.0，绕中心），
  // 恢复时 `g(true)` 直接 gone，没有淡出。
  // 图里已经烘好「Ø180 的 50% 黑圆盘 + 白色圆角三角」，整图等比贴；资源缺失就不画 ——
  // 拿图标字体兜底会画成别的字形，比不显示更糟。
  void DrawPauseIcon(IDrawContext& dc)
  {
    if (!m_pauseIcon || m_state != PlaybackState::Paused) return;
    const std::shared_ptr<IBitmap> bmp = Asset(Host().Context(), kAssetPausePlay);
    if (!bmp) return;

    const double t =
        std::max(0.0, std::min(1.0, m_pauseIconAnim / kPauseIconPopSeconds));
    // 官方三个 ObjectAnimator 同一段 500ms：0–250ms 缩放到 130%，250–500ms 回落到 100%。
    const float scale = t < 0.5 ? static_cast<float>(kPauseIconPeak * (t / 0.5))
                                : static_cast<float>(kPauseIconPeak -
                                                     (kPauseIconPeak - 1.0f) * ((t - 0.5) / 0.5));
    const float size = kPauseIconSize * scale;
    const Rect box{(kDesignWidth - size) * 0.5f, (kDesignHeight - size) * 0.5f, size, size};
    dc.DrawBitmap(bmp, box, Rect{}, static_cast<float>(t));
  }

  // 加载转圈是否可见：播放层报告「会话未就绪」或「正在缓冲」时为真。
  //   · `!m_mediaReady`：从 OpenManagedPlayback 起，到 OnPlaybackReady（AVStarted）为止。
  //     这段时间 Kodi 还在打开输入流 / 解封装探测，`PlaybackInfo::caching` 恒 false，
  //     但画面就是一个定格（夸克直连实测 7 s 以上）。
  //   · `m_caching`：Kodi 的 `CACHESTATE_FULL/INIT/PLAY`（等数据、等首包、等流线程不
  //     stalled），经桥每 200 ms 刷新到 `PlaybackInfo::caching`；播放中卡住 / seek /
  //     换档都由它覆盖。
  // 暂停/错误/停播/结束页一律不画（官方 `C1511jT.d()` 也在暂停、出错、播完时收起）。
  bool LoadingVisible() const
  {
    if (m_endPanel || !m_error.empty()) return false;
    switch (m_state)
    {
      case PlaybackState::Opening:
        return true;
      case PlaybackState::Playing:
        return !m_mediaReady || m_caching;
      default:
        return false; // Paused / Stopped / Idle / Error
    }
  }

  // 加载转圈。官方 `iv_loading`（`view_trim_player.xml:8`）：`wrap_content` 的
  // `player_icon_loading`（100dp，四边约束居中）、默认 gone；`C1511jT.e()` 显示并起一段
  // 1000 ms 线性旋转 0→360° 无限循环，`d()` 隐藏并 cancel（rotation 归 0）。显示时机由
  // 官方 `TrimPlayerView` case 4（`mIsBuffering`）与 PREPARING 状态驱动，对应我们上面的
  // `LoadingVisible()`。不画遮罩、不加文字 —— 官方就是纯图标叠在视频上。
  // 资源缺失就不画（与暂停图标同口径，不拿图标字体兜底）。
  void DrawLoadingIcon(IDrawContext& dc)
  {
    if (!LoadingVisible()) return;
    const std::shared_ptr<IBitmap> bmp = Asset(Host().Context(), kAssetPlayerLoading);
    if (!bmp || bmp->Width() <= 0 || bmp->Height() <= 0) return;
    const Rect box{(kDesignWidth - kLoadingIconSize) * 0.5f,
                   (kDesignHeight - kLoadingIconSize) * 0.5f, kLoadingIconSize,
                   kLoadingIconSize};
    dc.PushRotate(m_loadingAngle, box.Center());
    dc.DrawBitmap(bmp, box, Rect{});
    dc.PopRotate();
  }

  // 快进/快退气泡。官方 `tv_progress`（`view_trim_player.xml:20`）+ `C1511jT.f(isForward, anim)`：
  //   36sp `text_title`、高 68、圆角 34、左右内边距 24、图标 60（`player_icon_back/forward`）；
  //   只画一个箭头 —— 快退挂左（drawableLeft）、快进挂右（drawableRight）；
  //   文字是目标时间（`VideoUtilExtKt.generateTime`，<1h 用 MM:SS）。
  //   按下即显示，松键后 500 ms 收起（那是 `f(..., false)` 里的 CountDownTimer）。
  void DrawSeekBubble(IDrawContext& dc)
  {
    if (!m_seek.Active() && m_seekBubbleRemain <= 0.0) return;

    const bool forward = m_seek.Active() ? m_seek.Direction() > 0 : m_seekBubbleForward;
    const int64_t target = m_seek.Active() ? m_seek.TargetMs() : m_seekBubbleTargetMs;
    const std::wstring text = FmtTime(target);
    const TextStyle style = Text(36.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
    const Size measured = dc.MeasureText(text, style);

    const float iconSize = 60.0f;
    const float gap = 12.0f;
    const float padH = 24.0f;
    const float h = 68.0f;
    const float w = padH * 2.0f + iconSize + gap + measured.w;
    const Rect box{(kDesignWidth - w) * 0.5f, (kDesignHeight - h) * 0.5f, w, h};
    dc.FillRoundedRect(box, 34.0f, kBubbleBg);

    const Rect iconBox{box.x + padH, box.y + (h - iconSize) * 0.5f, iconSize, iconSize};
    const Rect textBox{iconBox.Right() + gap, box.y, measured.w + 8.0f, h};
    const std::shared_ptr<IBitmap> icon =
        Asset(Host().Context(), forward ? kAssetSeekForward : kAssetSeekBack);
    // 资源缺失时退回图标字体（DrawIcon）；再缺就只剩时间，不会画错位。
    if (!DrawAssetFit(dc, icon, iconBox))
    {
      IconStyle fallback{iconSize * 0.7f, style::textTitle};
      dc.DrawIcon(forward ? L"\uE76C" : L"\uE76B", iconBox, fallback);
    }
    dc.DrawText(text, textBox, style);
  }

  bool OnInput(ScreenContext& ctx, InputEvent const& ev) override
  {
    (void)ctx;
    // 播完页 / 错误页是整页覆盖：方向键归焦点系统（三个按钮间的几何导航）。
    if (m_endPanel || !m_error.empty())
    {
      m_subPress.Reset();  // 按住期间弹出了结束页/错误页：丢弃手势，恢复后不残留按下态
      return false;
    }
    // 跳过片头片尾设置是模态层：方向键/A/B 归焦点系统与 OnBack（只在选择器里由条目自己消费
    // 上下键）；这里把屏自己的左右 seek / HUD 唤出拦掉，否则方向键会当成 seek 累计。
    if (m_trailerDialog != 0 || m_playModeOpen)
    {
      m_subPress.Reset();
      if (ev.kind == InputKind::KeyUp || ev.kind == InputKind::KeyDown ||
          ev.kind == InputKind::Repeat)
        m_idleSeconds = 0.0;
      return false;
    }
    // ---- 长按列表行删除外挂字幕（官方 `AS.java` 的长按 → `SubtitleDeleteDialog`）----
    // 外挂字幕行（`player-subrow-N`，isExternal && !isPgs）上的 A/Enter 走框架统一长按组件
    // （issue #68，与账号页同一套）：KeyDown 先消费并锁定行，帧 dt 推进到 800ms 立即弹删除框，
    // 抬手不补选中；未到阈值抬手时在这里补发焦点激活（短按照常选中该轨）。
    if (ev.key == Key::A || ev.key == Key::Enter)
    {
      const std::string& focused = Host().Focus().FocusedId();
      const bool canStart = !m_subDeleteOpen && DeletableSubtitleRow(focused) >= 0;
      const LongPressGesture::Action action = m_subPress.OnInput(ev, canStart, focused);
      switch (action)
      {
      case LongPressGesture::Action::None:
        break;
      case LongPressGesture::Action::Swallowed:
        return true;
      case LongPressGesture::Action::Tap:
        // 按下时锁定的行仍是当前焦点才激活；按住期间焦点变了不误触发别的控件。
        if (Host().Focus().FocusedId() == m_subPress.Target()) Host().Focus().Activate();
        return true;
      }
    }
    // ---- 快进/快退（官方 `TrimPlayerView.dispatchKeyEvent` + `x(keyCode, up)`）----
    // 入口只有两个：HUD 隐藏时的左右键（`cond_11` 的 ps0 分支）、HUD 可见且 seekbar
    // 聚焦时的左右键（seekBar 自己的 OnKeyListener）。其它情况左右键归焦点系统。
    if (IsSeekKey(ev.key))
    {
      if (m_seek.Active())
      {
        if (ev.kind == InputKind::KeyUp)
        {
          CommitSeek("松键");
          return true;
        }
        if (ev.kind == InputKind::KeyDown || ev.kind == InputKind::Repeat)
        {
          // 第一次按下已经累加过；重复事件逐次追加（官方逐事件累加）。
          if (ev.kind == InputKind::Repeat) m_seek.Repeat(m_durationMs);
          m_idleSeconds = 0.0;
          return true;
        }
      }
      if (ev.kind == InputKind::KeyDown)
      {
        const bool seekBarFocused = Host().Focus().IsFocused("player-seekbar");
        if (!m_hudVisible || seekBarFocused)
        {
          m_seek.Begin(IsSeekLeft(ev.key) ? -1 : +1, m_positionMs, m_durationMs);
          m_idleSeconds = 0.0;
          FnTv::Log("UI 播放：开始累计 seek dir=%d base=%lld", m_seek.Direction(),
                    static_cast<long long>(m_positionMs));
          return true;
        }
      }
      return false;  // HUD 可见、焦点不在 seekbar：交给焦点系统
    }

    // ---- HUD 隐藏时的按键（官方 `dispatchKeyEvent` 的 `cond_11` 分支）----
    //   · DOWN(20) / MENU(82)：唤出控制条并把焦点给播放信息区（`P(0)` + requestFocus）；
    //   · A/ENTER：直接播放/暂停，不唤出控制条（`cond_b` 的播放暂停分支）；
    //   · B：不进「唤出」流程，直接落到 `OnBack` 的两次确认；
    //   · 其余键（X/Y/肩键/UP…）：不唤出、交给焦点系统（官方 `goto_5` → super）。
    if (!m_hudVisible)
    {
      if (ev.kind == InputKind::KeyDown)
      {
        if (ev.key == Key::A || ev.key == Key::Enter)
        {
          TogglePause();
          return true;
        }
        if (ev.key == Key::DPadDown || ev.key == Key::LeftThumbDown || ev.key == Key::Down ||
            ev.key == Key::Menu)
        {
          m_idleSeconds = 0.0;
          m_hudVisible = true;
          Host().Focus().SetFocusById("player-surface");
          FnTv::Log("UI 播放：HUD 唤出（key=%d）", static_cast<int>(ev.key));
          return true;
        }
      }
      return false;
    }

    if (ev.kind == InputKind::KeyDown &&
        (ev.key == Key::Menu || ev.key == Key::View || ev.key == Key::Y))
    {
      m_hudVisible = !m_hudVisible;
      m_idleSeconds = 0.0;
      FnTv::Log("UI 播放：HUD 切换 -> %d", m_hudVisible ? 1 : 0);
      return true;
    }

    // ---- 抽屉内的方向键（官方几何：抽屉内容在 tab 条之下，UP 先回 tab 条；
    // 在 tab 条上再按 UP 才收起抽屉 —— `Ma0.n` case 0 的 FOCUS_UP 分支）。----
    if (ev.kind == InputKind::KeyDown && m_drawerOpen &&
        (ev.key == Key::DPadUp || ev.key == Key::LeftThumbUp || ev.key == Key::Up))
    {
      const std::string& focused = Host().Focus().FocusedId();
      // tab 条上按 UP：收起抽屉并把焦点送回 seekbar（官方 `Ma0` case 0：
      // `K.a(false)` + `seekBar.requestFocus()`）。
      if (focused.rfind("player-tab-", 0) == 0)
      {
        CloseDrawer();
        Host().Focus().SetFocusById("player-seekbar");
        return true;
      }
      // 抽屉内容上按 UP：交给焦点系统回到 tab 条（几何上就在正上方）。
      return false;
    }
    // seekbar 上按 DOWN：官方 `w()` —— 展开抽屉并把焦点给 tab 条。
    if (ev.kind == InputKind::KeyDown && m_hudVisible && !m_drawerOpen &&
        (ev.key == Key::DPadDown || ev.key == Key::LeftThumbDown || ev.key == Key::Down) &&
        Host().Focus().FocusedId() == "player-seekbar")
    {
      OpenDrawer(m_drawerTab);
      m_drawerH = std::max(m_drawerH, 1.0f);  // 当帧即可注册/布局内容
      const std::vector<TabPage> order = TabOrder();
      for (size_t t = 0; t < order.size(); ++t)
      {
        if (order[t] != m_drawerTab) continue;
        Host().Focus().SetFocusById("player-tab-" + std::to_string(t));
        break;
      }
      m_drawerFocusPending = false;
      return true;
    }
    // tab 条上按 DOWN：进抽屉内容并把焦点送到该页的选中项（官方各 fragment 的 `U()`：
    // 获得焦点时定位到当前项 —— 选集定位当前集、倍速定位当前档、分辨率定位当前档）。
    if (ev.kind == InputKind::KeyDown && m_hudVisible && m_drawerOpen &&
        (ev.key == Key::DPadDown || ev.key == Key::LeftThumbDown || ev.key == Key::Down))
    {
      const std::string& focused = Host().Focus().FocusedId();
      if (focused.rfind("player-tab-", 0) != 0) return false;
      switch (m_drawerTab)
      {
      case TabPage::Episode:
        if (!m_siblings.empty())
        {
          int index = std::max(0, m_currentIndex);
          Host().Focus().SetFocusById(EpisodeItemId(index));
          return true;
        }
        break;
      case TabPage::Speed:
        Host().Focus().SetFocusById(SpeedItemId(CurrentSpeedIndex()));
        return true;
      case TabPage::Settings:
        Host().Focus().SetFocusById("player-set-" + std::to_string(m_settingsTile));
        return true;
      case TabPage::Resolution:
        // 官方 `AX.V()`：焦点回到左列 tile（常规页回到常规 tile，高级页回高级 tile）。
        Host().Focus().SetFocusById(m_qualityAdvanced ? "player-res-tile-1"
                                                      : "player-res-tile-0");
        return true;
      case TabPage::Audio:
        // 官方 `C1488j8.V()`：焦点送进列表的当前选中项；列表为空时留在 tab 条。
        if (!m_audioTracks.empty())
        {
          Host().Focus().SetFocusById(AudioItemId(std::max(0, m_audioSelected)));
          return true;
        }
        break;
      default: break;  // 无内容项：交给几何（不会动）
      }
      return false;
    }
    if (ev.kind == InputKind::KeyDown) m_idleSeconds = 0.0;
    return false;
  }

  bool OnBack(ScreenContext& ctx) override
  {
    (void)ctx;
    // 播完页：B 直接退页（官方结束页三个按钮里，「退出播放」是显式动作；
    // 结束页本身不需要「再按一次」，因为它已经是静止状态，没有误触代价）。
    if (m_endPanel)
    {
      CloseAndPop();
      return true;
    }
    // 错误页：B 退页（官方错误页的「退出」按钮同一动作）。若正在错误页上选清晰度，
    // B 先收起抽屉并回到错误页。
    if (!m_error.empty())
    {
      if (m_errorChooseQuality)
      {
        m_errorChooseQuality = false;
        m_errorQualityFocusPending = false;
        CloseDrawer();
        m_errorFocusDone = false;
        return true;
      }
      CloseAndPop();
      return true;
    }
    // 模态对话框优先于非模态浮层：搜索/调整字幕是 `PushModal` 模态层，Render 与 Layout
    // 在这两种状态下提前 return —— 此时播放信息面板既没画出来、关闭按钮也没注册。
    // 若先判面板，B 会关掉一个看不见的浮层，用户要按两次。官方 `TrimPlayerView`
    // 的 `dispatchKeyEvent` 也是先关 popup、再收控制条。
    // 搜索字幕对话框：B 只关对话框（模态层，不能穿透到 HUD 收起/退页）。
    if (m_subSearchOpen)
    {
      CloseSubtitleSearch();
      return true;
    }
    // 调整字幕对话框同理。
    if (m_subAdjustDialog != 0)
    {
      CloseSubtitleAdjust();
      return true;
    }
    // 其余字幕模态层。
    if (m_subDeleteOpen)
    {
      CloseSubDeleteDialog();
      return true;
    }
    if (m_subAddActionOpen)
    {
      CloseAddSubtitleAction();
      return true;
    }
    // 跳过片头片尾时长设置（官方 `TitleTrailerSettingDialog` / `TitleTrailerPickerDialog`）：
    // 模态层，B 只关本框（选择器里先回设置框）。
    if (m_trailerDialog != 0)
    {
      if (m_trailerDialog == 2)
        CloseTrailerPicker();
      else
        CloseTrailerSetting();
      return true;
    }
    if (m_playModeOpen)
    {
      ClosePlayModeDialog();
      return true;
    }
    if (m_nasBrowseOpen)
    {
      // B 在 NAS 浏览器里：先回上一级，到根目录才关闭（官方 `NasSubtitleFileRootView`
      // 的 OnBackKeyListener 同语义）。
      if (!m_nasPath.empty())
      {
        const size_t pos = m_nasPath.find_last_of("/\\");
        LoadNasDir(pos == std::string::npos ? std::string() : m_nasPath.substr(0, pos));
      }
      else
      {
        CloseNasBrowse();
      }
      return true;
    }
    if (m_infoPanel)
    {
      // 「播放信息」浮层：A/B 都只关浮层（官方 `lt_video_info` 是 popup）。
      // 走 SetInfoPanel 而不是直接置 false：它还要清转码统计、停 30 秒轮询。
      SetInfoPanel(false);
      return true;
    }
    // 官方 `TrimPlayerView.dispatchKeyEvent`：HUD 可见时第一次 B 只收起控制条
    // （`keyCode==4 && E()` → `v(true)`，E() 判的是 VISIBLE），不退页；
    // HUD 已收起才落到 `PlayerActivity.onKeyDown` 的「2 秒内按两次退出」。
    // `v(true)` 同时收起已展开的 tab 内容（抽屉）。
    if (m_hudVisible)
    {
      HideHud();
      return true;
    }
    // 官方 PlayerActivity.onKeyDown(KEYCODE_BACK)：2 秒内按两次才退出，第一次只弹提示
    // （strings.xml `press_again_to_exit_player` = 「再按一次退出播放器」）。一次就退太容易误触。
    if (m_nowSeconds - m_backArmedAt > 2.0)
    {
      ArmExit();
      return true;
    }
    CloseAndPop();
    return true;
  }

  // 官方 `v(boolean)`：收起控制条（control_group → INVISIBLE）+ 收起已展开的 tab 内容。
  void HideHud()
  {
    m_hudVisible = false;
    m_idleSeconds = 0.0;
    CloseDrawer();
    // 播放信息面板**不随**控制条隐藏：官方 `float_info_view` 不在 `control_group` 里，
    // 5 秒自动收起只收控制条与 tab 内容。
    FnTv::Log("UI 播放：B 收起 HUD");
  }

  // 进入「等待确认退出」状态并弹提示（官方是 2000 ms 窗口 + LENGTH_SHORT toast）。
  void ArmExit()
  {
    m_backArmedAt = m_nowSeconds;
    m_exitHintRemain = 2.0;
    m_idleSeconds = 0.0;
    FnTv::Log("UI 播放：退出确认（2 秒内再按一次）");
  }

  // tab 条速写：每项首字母（E/R/S/A/P/G/C = 选集/分辨率/字幕/音频/倍速/设置/云盘）。
  std::string TabsDebugText() const
  {
    std::string out;
    for (TabPage p : TabOrder())
    {
      char c = '?';
      switch (p)
      {
      case TabPage::Episode: c = 'E'; break;
      case TabPage::Resolution: c = 'R'; break;
      case TabPage::Subtitle: c = 'S'; break;
      case TabPage::Audio: c = 'A'; break;
      case TabPage::Speed: c = 'P'; break;
      case TabPage::Settings: c = 'G'; break;
      case TabPage::Cloud: c = 'C'; break;
      }
      out += c;
    }
    return out;
  }

  std::string DebugState() const override
  {
    return "guid=" + m_guid + " state=" + std::to_string(static_cast<int>(m_state)) +
           " pos=" + std::to_string(m_positionMs) + " dur=" + std::to_string(m_durationMs) +
           " start=" + std::to_string(m_startMs) + " hud=" + (m_hudVisible ? "1" : "0") +
           " type=" + m_playType +
           " autonext=" + (ShowAutoNextTile() ? "1" : "0") +
           " closed=" + (m_closed ? "1" : "0") +
           " panel=" + (m_drawerOpen ? "1" : "0") +
           " drawer=" + (m_drawerOpen ? "1" : "0") +
           " tab=" + std::to_string(static_cast<int>(m_drawerTab)) +
           " speed=" + std::to_string(m_speed) +
           " queloaded=" + (m_qualityLoaded ? "1" : "0") +
           " que=" + std::to_string(m_qualities.size()) +
           " quen=" + std::to_string(m_qualityRows.size()) +
           " queact=" + std::to_string(m_activeQuality) +
           " queadv=" + (m_qualityAdvanced ? "1" : "0") +
           " quegrp=" + std::to_string(m_qualityGroupIndex) +
           " quebusy=" + (m_qualityBusy ? "1" : "0") +
           " seeking=" + (m_seek.Active() ? "1" : "0") +
           " seekTarget=" + std::to_string(m_seek.Active() ? m_seek.TargetMs() : 0) +
           " pauseicon=" + (m_pauseIcon ? "1" : "0") +
           " loading=" + (LoadingVisible() ? "1" : "0") +
           " loadingangle=" + std::to_string(m_loadingAngle) +
           " mediaready=" + (m_mediaReady ? "1" : "0") +
           " caching=" + (m_caching ? "1" : "0") +
           " pauseanim=" + std::to_string(m_pauseIconAnim) +
           " end=" + (m_endPanel ? "1" : "0") +
           " next=" + (m_endHasNext ? "1" : "0") +
           " title=" + Narrow(m_title) + " ep=" + Narrow(m_episodeLine) +
           " resume=" + (m_resumeBarVisible ? "1" : "0") +
           " pauseonstart=" + (m_pauseOnStartPending ? "1" : "0") +
           " siblings=" + std::to_string(m_siblings.size()) +
           " epview=" + (m_epCardMode ? "card" : "button") +
           " subtracks=" + std::to_string(m_subtitleTracks.size()) +
           " subsel=" + std::to_string(SubtitleDisplayIndex()) +
           " subvis=" + (SubtitleDisplayVisible() ? "1" : "0") +
           " subtitle={" + m_subtitle.DebugString() + "}" +
           " audiotracks=" + std::to_string(m_audioTracks.size()) +
           " audiosel=" + std::to_string(m_audioSelected) +
           " audiobusy=" + (m_audioBusy ? "1" : "0") +
           " aspect=" + std::to_string(m_aspectRatio) +
           " decode=" + std::to_string(DecodingSelectionSoft() ? 1 : 0) +
           " decodepref=" + std::to_string(m_decodePreferenceSoft ? 1 : 0) +
           " decodebusy=" + (m_decodeSwitchPending ? "1" : "0") +
           " audioch=" + std::to_string(m_audioChannelMode) +
           " pass=" + std::to_string(m_audioPassthroughMode) +
           " display=" + std::to_string(m_videoDisplayMode) +
           " advtab=" + std::to_string(m_advTab) +
           " settile=" + std::to_string(m_settingsTile) +
           " autonextoff=" + (m_autoNext ? "0" : "1") +
           " haspc=" + (m_hasPlayConfig ? "1" : "0") +
           " skipop=" + std::to_string(m_skipOpeningSec) +
           " skipend=" + std::to_string(m_skipEndingSec) +
           " skipopms=" + std::to_string(m_skipOpeningMs) +
           " skipendms=" + std::to_string(m_skipEndingMs) +
           " trailerdlg=" + std::to_string(m_trailerDialog) +
           " traileropen=" + (m_trailerIsOpening ? "1" : "0") +
           " trailerdraft=" + std::to_string(m_trailerDraftOpening) + "/" +
           std::to_string(m_trailerDraftEnding) +
           " trailerpick=" + std::to_string(m_trailerPickerMinute) + ":" +
           std::to_string(m_trailerPickerSecond) +
           " trailerwarn=" + (TrailerWarnText() ? "1" : "0") +
           " traileravailable=" + (TrailerPlayedAvailable() ? "1" : "0") +
           " trailerbusy=" + (m_trailerBusy ? "1" : "0") +
           " subadj=" + (m_subtitleAdjustPage ? "1" : "0") +
           " suboff=" + (SubtitleOffsetAdjustable() ? "1" : "0") +
           " subbase=" + (m_subAdjustDialog == 1 ? "1" : "0") +
           " subfs=" + std::to_string(m_subtitleFontScale) +
           " submv=" + std::to_string(m_subtitleMarginV) +
           " subos=" + std::to_string(m_subtitleOffsetMs) +
           " subsearch=" + (m_subSearchOpen ? "1" : "0") +
           " subdlg=" + std::to_string(m_subAdjustDialog) +
           " subadd=" + (m_subAddActionOpen ? "1" : "0") +
           " subdel=" + (m_subDeleteOpen ? "1" : "0") +
           " subnas=" + (m_nasBrowseOpen ? "1" : "0") +
           " subadmin=" + std::to_string(m_isAdmin) +
           // 播放信息面板：开关、是否有播放层快照、转码统计是否已请求/已回包、
           // 本帧是否真的画了面板（HUD 收起后状态与绘制曾经不一致）
           " info=" + (m_infoPanel ? "1" : "0") +
           " infodrawn=" + (m_infoDrawn ? "1" : "0") +
           " infomedia=" + (m_mediaInfoValid ? "1" : "0") +
           " infotrans=" + (m_transcodeRequested ? "1" : "0") +
           " infores=" + (m_transcode.result.empty() ? "0" : "1") +
           // issue #95/#98：云盘 tab / 直连模式 / 播放方式弹窗状态。
           " cloud=" + (HasCloudTab() ? "1" : "0") +
           " cloudtype=" + std::to_string(m_cloudInfo.cloudStorageType) +
           " direct=" + (m_directLinkMode ? "1" : "0") +
           " infopt=" + Narrow(m_infoPlayTypeDrawn) +
           " infocodec=" + Narrow(m_infoVideoCodecDrawn) +
           " infofps=" + Narrow(m_infoFrameRateDrawn) +
           " playmode=" + (m_playModeOpen ? "1" : "0") +
           " tabs=" + TabsDebugText() +
           " err=" + (m_error.empty() ? "0" : "1") +
           " errstr=" + m_error;
  }

  // ---- IPlaybackObserver（工作线程） ----
  void OnStateChanged(PlaybackState state) override
  {
    PostObserver([this, state]() {
      m_state = state;
      // Playing 只代表 OpenFile 返回；字幕要等带会话代号的 OnPlaybackReady。
    });
  }
  void OnPlaybackReady(uint64_t sessionId) override
  {
    PostObserver([this, sessionId]() {
      if (!m_subtitle.MarkMediaReady(sessionId))
      {
        FnTv::Log("UI 播放：丢弃旧播放会话的就绪回执 sid=%llu（当前 %llu）",
                  static_cast<unsigned long long>(sessionId),
                  static_cast<unsigned long long>(m_subtitle.SessionId()));
        return;
      }
      // 播放层报告首组流已同步：起播加载转圈的条件去掉 `!m_mediaReady` 这一半。
      const bool wasReady = m_mediaReady;
      m_mediaReady = true;
      // issue #119：就绪前 1 Hz 快照可能已记下解码器未创建时的默认 hwDecode=false；就绪
      // 瞬间先作废旧快照，再立即取一次实际解码器快照，避免短暂误显示「客户端软解码」。
      if (!wasReady)
      {
        m_mediaInfoValid = false;
        PlaybackMediaInfo media;
        if (Host().Context().playback.MediaInfo(media))
        {
          m_mediaInfo = std::move(media);
          m_mediaInfoValid = true;
          m_infoTickAt = m_nowSeconds;
        }
      }
      FnTv::Log("UI 播放：播放会话已可安全开字幕 sid=%llu（%s）",
                static_cast<unsigned long long>(sessionId), m_subtitle.DebugString().c_str());
      PumpSubtitleActions();
    });
  }
  // 兼容未实现 OnPlaybackReady 的旧实现：把它当作当前会话的 AVStarted。
  void OnAVStarted() override
  {
    OnPlaybackReady(m_subtitle.SessionId());
  }
  void OnPosition(int64_t positionMs, int64_t durationMs) override
  {
    PostObserver([this, positionMs, durationMs]() {
      if (durationMs > 0) m_durationMs = durationMs;
      // 桥给的是权威位置：无论差值大小都记下（退出补发用它，HUD 仍按本地插值显示）。
      m_bridgePositionMs = positionMs;
      if (std::llabs(m_positionMs - positionMs) > 400) m_positionMs = positionMs;
    });
  }
  void OnError(int code, std::string const& message) override
  {
    PostObserver([this, code, message]() {
      // 官方 `VideoErrorType`：HTTP 410 → `media_error_link_failure`「链接失效」并可点「重试」；
      // 其它 4xx 在 IjkVideoView 里统一上报 404 → `trim_error_invalid_operation`「无效的操作」。
      // 桥把 HTTP 致命码原样放在 code 里（见 contracts/Demuxer.h 的 IInputStream::GetFatalHttpStatus）。
      if (code == kPlaybackErrorRendererUnavailable)
        m_error = "当前片源无法使用可用渲染器播放，请切换清晰度（转码档）后重试";
      else if (code == 410)
        m_error = "链接失效";
      else if (code >= 400 && code <= 499)
        m_error = "无效的操作";
      else
        m_error = "播放错误（" + std::to_string(code) + "）";
      m_lastErrorCode = code;
      m_errorFocusDone = false;
      m_errorChooseQuality = false;
      m_errorQualityFocusPending = false;
      m_subtitle.EndPlayback();
      if (!message.empty()) FnTv::Log("UI 播放：桥错误 %s（code=%d）", message.c_str(), code);
    });
  }
  // 字幕回执先验播放会话，再验当前意图。旧会话的结果绝不能由新屏消费；同一会话里
  // 被新意图取代的“成功”仍要同步实际来源，但“失败”不影响已经变化的实际状态。
  void OnSubtitleErrorWithToken(uint64_t sessionId, uint64_t opId, int index,
                                std::string const& message) override
  {
    PostObserver([this, sessionId, opId, index, message]() {
      if (!m_subtitle.IsActiveSession(sessionId))
      {
        FnTv::Log("UI 播放：丢弃旧会话字幕失败回执 sid=%llu op=%llu（当前 sid=%llu）",
                  static_cast<unsigned long long>(sessionId),
                  static_cast<unsigned long long>(opId),
                  static_cast<unsigned long long>(m_subtitle.SessionId()));
        return;
      }
      FnTv::Log("UI 播放：收到字幕失败回执 op=%llu index=%d：%s",
                static_cast<unsigned long long>(opId), index, message.c_str());
      if (!m_subtitle.IsCurrent(opId))
      {
        FnTv::Log("UI 播放：丢弃过期字幕失败回执 op=%llu（当前 %llu）",
                  static_cast<unsigned long long>(opId),
                  static_cast<unsigned long long>(m_subtitle.CurrentOp()));
        return;
      }
      if (message == "播放会话已结束")
      {
        // 会话已自然到结尾：只结束当前 pending，不再尝试回退/启动新命令。
        if (m_subtitle.AckFailed(opId, message)) SyncSubtitleRecordFromCoordinator();
        return;
      }
      HandleSubtitleFailure(opId, message, L"所选字幕解码失败，请切换其他字幕");
    });
  }
  void OnSubtitleApplied(uint64_t sessionId, uint64_t opId, int index) override
  {
    PostObserver([this, sessionId, opId, index]() {
      if (!m_subtitle.IsActiveSession(sessionId))
      {
        FnTv::Log("UI 播放：丢弃旧会话字幕成功回执 sid=%llu op=%llu（当前 sid=%llu）",
                  static_cast<unsigned long long>(sessionId),
                  static_cast<unsigned long long>(opId),
                  static_cast<unsigned long long>(m_subtitle.SessionId()));
        return;
      }
      const ui::SubtitleSnapshot before = m_subtitle.Snapshot();
      const ui::SubtitleTarget actual = ResolveActualSubtitleTarget(opId, index, before.pendingTarget);
      if (!m_subtitle.IsCurrent(opId))
      {
        if (m_subtitle.ObserveApplied(opId, actual))
        {
          SyncSubtitleRecordFromCoordinator();
          FnTv::Log("UI 播放：旧意图已实际生效 op=%llu index=%d，仅同步 applied（%s）",
                    static_cast<unsigned long long>(opId), index,
                    m_subtitle.DebugString().c_str());
        }
        return;
      }
      if (!m_subtitle.AckApplied(opId, actual)) return;
      if (m_subtitleResetOp == opId) m_subtitleResetOp = 0;
      SyncSubtitleRecordFromCoordinator();
      FnTv::Log("UI 播放：字幕已实际生效 op=%llu index=%d（%s）",
                static_cast<unsigned long long>(opId), index, m_subtitle.DebugString().c_str());
    });
  }
  void OnSubtitleEffectiveChanged(uint64_t sessionId, int index) override
  {
    PostObserver([this, sessionId, index]() {
      if (!m_subtitle.IsActiveSession(sessionId)) return;
      const ui::SubtitleSnapshot before = m_subtitle.Snapshot();
      const ui::SubtitleTarget actual =
          ResolveActualSubtitleTarget(0, index, before.pendingTarget);
      m_subtitle.NoteEffective(actual);
      SyncSubtitleRecordFromCoordinator();
      FnTv::Log("UI 播放：播放层实际来源改变 sid=%llu index=%d（%s）",
                static_cast<unsigned long long>(sessionId), index,
                m_subtitle.DebugString().c_str());
    });
  }
  void OnEnded() override
  {
    PostObserver([this]() {
      // 自然结束不会再给未完成字幕意图发结果；关闭会话，避免 Applying 永远挂着。
      m_subtitle.EndPlayback();
      m_state = PlaybackState::Stopped;
      m_hudVisible = false;
      m_idleSeconds = 0.0;
      ShowEndPanel();
    });
  }

private:
  std::vector<Rect> m_tabRects;

  // tab 条：官方 A 在 tab 上没有动作（`Ma0.f` 的 clicked 分支只处理云盘 tab），
  // 抽屉是由 seekbar 按 DOWN 展开的（`w()`：`K.a(true)` + tabView.requestFocus）。
  // 这里注册 tab 只为可聚焦与焦点跟随（`C0866c2` case 3：焦点换 tab → 换内容页）。
  void AddTabFocus(std::string const& id, int index, Rect const& rect)
  {
    const std::vector<TabPage> order = TabOrder();
    if (index >= 0 && index < static_cast<int>(order.size()) &&
        order[static_cast<size_t>(index)] == TabPage::Cloud)
    {
      // 官方 `Ma0.f`：A 在 tab 上只处理云盘 tab —— STRM 只 toast；否则弹「网盘文件播放方式」。
      Host().Focus().Add(id, rect, true, [this]() { ActivateCloudTab(); }, {}, -1.0f);
      return;
    }
    Host().Focus().Add(id, rect, true, []() {}, {}, -1.0f);
  }

  // 云盘 tab 的 A：STRM → toast「正在直连播放 STRM 文件」（官方 `Ma0.f` 的 `item.f` 分支）；
  // 其他云盘 → 打开 `SelectPlayModeDialog`（官方 `dialog_select_play_mode.xml`）。
  void ActivateCloudTab()
  {
    if (!HasCloudTab()) return;
    if (m_cloudInfo.isStrm())
    {
      Host().ShowToast(L"正在直连播放 STRM 文件");
      FnTv::Log("UI 播放：云盘 tab（STRM）→ 正在直连播放 STRM 文件");
      return;
    }
    OpenPlayModeDialog();
  }

  // 当前云盘是否处于直连播放（偏好 trim_cloud_play_<type>，缺省 true；STRM 恒直连）。
  bool CloudDirectPrefEnabled()
  {
    if (m_cloudInfo.isStrm()) return true;
    if (!m_cloudInfo.present) return false;
    std::string pref;
    const bool stored = Host().Context().services.Storage().GetString(
        CloudDirectPrefKey(m_cloudInfo.cloudStorageType), pref);
    return !stored || pref != "0";
  }

  void SetCloudDirectPref(bool direct)
  {
    Host().Context().services.Storage().SetString(
        CloudDirectPrefKey(m_cloudInfo.cloudStorageType), direct ? "1" : "0");
  }

  // 打开「网盘文件播放方式」弹窗（官方 `SelectPlayModeDialog`：656 宽、圆角 48、bg_pop_3、
  // 1dp border_border_1 描边、padding 40；标题 40sp；两项 27sp 粗 + 24sp 说明 + 右侧勾）。
  void OpenPlayModeDialog()
  {
    if (m_playModeOpen) return;
    m_playModeOpen = true;
    Host().Focus().PushModal("player-playmode");
    Host().Focus().SetFocusById(CloudDirectPrefEnabled() ? "player-playmode-direct"
                                                         : "player-playmode-proxy");
    FnTv::Log("UI 播放：打开网盘播放方式弹窗（cloud=%d direct=%d）",
              m_cloudInfo.cloudStorageType, CloudDirectPrefEnabled() ? 1 : 0);
  }

  void ClosePlayModeDialog()
  {
    if (!m_playModeOpen) return;
    m_playModeOpen = false;
    Host().Focus().PopModal();
  }

  // 选中一种播放方式：存偏好、toast、按当前位置重开（官方 `PlayerActivity` case `C2627wS`）。
  void ChoosePlayMode(bool direct)
  {
    if (!m_cloudInfo.present) return;
    const bool wasDirect = m_directLinkMode;
    ClosePlayModeDialog();
    SetCloudDirectPref(direct);
    Host().ShowToast(direct ? L"播放方式切换至 网盘直连播放" : L"播放方式切换至 NAS 代理播放");
    FnTv::Log("UI 播放：播放方式切换 → %s（cloud=%d）", direct ? "网盘直连" : "NAS 代理",
              m_cloudInfo.cloudStorageType);
    if (direct == wasDirect) return;  // 已经是该模式：只落偏好，不重开
    ReopenForCloudMode(direct);
  }

  // 切播放方式后重开：直连取 directLinkQualities[0] 的 url + 服务端 header；代理回到
  // play/info 给的 media/range 地址 + 会话头（Authorization / Cookie），并重拉转码档位。
  void ReopenForCloudMode(bool direct)
  {
    const int64_t keepMs = std::max<int64_t>(0, m_positionMs);
    m_directLinkMode = direct;
    m_transcodeSession = false;
    if (direct && !m_directLinkQualities.empty())
    {
      m_url = m_directLinkQualities.front().url;
      m_headers = m_serverHeaders;
      FillQualitiesFromDirectLink();
    }
    else
    {
      m_url = m_proxyUrl;
      m_headers = m_proxyHeaders;
      m_qualityLoaded = false;
      m_qualityLoading = false;
      m_qualityFailed = false;
      m_qualities.clear();
      m_qualityRows.clear();
      m_qualityGroups.clear();
      m_activeQuality = 0;
      m_qualityGroupIndex = 0;
      if (!m_record.mediaGuid.empty()) StartLoadQualities();
    }
    PrepareReopen(keepMs);
    Host().Context().playback.CloseAsync();
    ReopenManagedPlayback(keepMs);
  }

  // 官方 `C1511jT.a(true)`：高度 0→444（300ms），信息区淡出；切到别的 tab 只换内容
  // （`C0866c2` case 3 的 `FragmentTabView.a(...)`），不重播开合动画。
  void OpenDrawer(TabPage page)
  {
    m_hudVisible = true;
    m_idleSeconds = 0.0;
    if (!m_drawerOpen)
    {
      m_drawerOpen = true;
      m_drawerRemain = kDrawerSeconds;
      m_drawerFocusPending = true;
      FnTv::Log("UI 播放：抽屉展开（tab=%d）", static_cast<int>(page));
    }
    else if (page != m_drawerTab)
    {
      m_drawerFocusPending = true;
    }
    m_drawerTab = page;
  }

  // 官方 `C1511jT.a(false)`：B/收起 HUD 时抽屉同时收起。
  void CloseDrawer()
  {
    if (!m_drawerOpen) return;
    m_drawerOpen = false;
    m_drawerRemain = kDrawerSeconds;
    m_drawerFocusPending = false;
    m_subPress.Reset();  // 抽屉收起后字幕行不可见：丢弃按住中的手势，避免残余状态
    FnTv::Log("UI 播放：抽屉收起");
  }

  // 倍速记忆（官方 `VideoPlayEntity.speed`，按 (parent_guid, guid) 记忆）：查询语义是
  // `WHERE parentGuid = ? OR guid = ?`（parent_guid 空时只按 guid），命中同季已有一行 ——
  // 所以同季共享一条、跨季各自一条。本地用 LocalState 键 `player_speed_<槽位>` 等价替代
  // （与 `player_decode_<guid>` 同风格的本地偏好）。
  static std::string SpeedItemKey(std::string const& guid) { return "player_speed_" + guid; }
  static std::string SpeedSeasonKey(std::string const& parentGuid)
  {
    return "player_speed_" + parentGuid;
  }

  // 读记忆并确定写回槽位（`m_speedKey`）：先查季键（parent_guid 非空时），再查条目键；都没有
  // 则缺省 1.0x，写回槽位按「季键优先」。只认 7 档，脏值按 1.0x。直播不记忆。
  void LoadSpeedPreference(ScreenContext& ctx)
  {
    m_speed = 1.0f;
    m_speedKey.clear();
    if (m_playType == "LiveChannel" || m_guid.empty()) return;
    auto& storage = ctx.services.Storage();
    std::string stored;
    const std::string itemKey = SpeedItemKey(m_guid);
    if (!m_seasonGuid.empty())
    {
      const std::string seasonKey = SpeedSeasonKey(m_seasonGuid);
      if (storage.GetString(seasonKey, stored))
        m_speedKey = seasonKey;
      else if (storage.GetString(itemKey, stored))
        m_speedKey = itemKey;
    }
    else if (storage.GetString(itemKey, stored))
    {
      m_speedKey = itemKey;
    }
    if (!m_speedKey.empty())
    {
      float parsed = 1.0f;
      try
      {
        parsed = std::stof(stored);
      }
      catch (...)
      {
        parsed = 1.0f;
      }
      for (float candidate : kSpeeds)
        if (std::abs(candidate - parsed) < 0.001f)
        {
          m_speed = candidate;
          break;
        }
    }
    if (m_speedKey.empty())
      m_speedKey = m_seasonGuid.empty() ? itemKey : SpeedSeasonKey(m_seasonGuid);
    if (std::abs(m_speed - 1.0f) > 0.001f)
      FnTv::Log("UI 播放：恢复倍速 %.2fx（%s）", static_cast<double>(m_speed), m_speedKey.c_str());
  }

  // 点档位即落盘：写回读取时确定的槽位（无记忆时按季键/条目键），与官方 `TrimPlayerView`
  // 收 OT 事件后的 `KT.f(entity)`（insert/update）同语义。
  void PersistSpeedPreference()
  {
    if (m_speedKey.empty()) return;
    Host().Context().services.Storage().SetString(
        m_speedKey, std::to_string(static_cast<double>(m_speed)));
  }

  // 官方 `C1594kQ` case 10：点倍速项 → `C0839bi.w(speed)` → 桥 `SetSpeed` +
  // tab 文案改成「1.5x」（`TT.k()`）+ 记忆落盘（`KT.f(entity)`）。
  // 直播频道直接忽略（官方 `TrimPlayerView` 收事件后按 `C0839bi.u()` 的 LiveChannel 早退）：
  // 不热改、不落盘、tab 保持「倍速」。
  void SelectSpeed(int index)
  {
    if (index < 0 || index >= static_cast<int>(std::size(kSpeeds))) return;
    if (m_playType == "LiveChannel") return;
    const float speed = kSpeeds[index];
    m_speed = speed;
    Host().Context().playback.SetSpeed(speed);
    PersistSpeedPreference();
    FnTv::Log("UI 播放：倍速 %.2fx（记忆槽=%s）", static_cast<double>(speed),
              m_speedKey.empty() ? "-" : m_speedKey.c_str());
  }

  // 选集：官方 `ET.a().m(episode)` → 切集。走原地切集（`SwitchToEpisode`），
  // 不重建本屏实例。不传 season：新会话的季 guid 一律由 play/info 回包给。
  void SwitchEpisode(std::string const& guid)
  {
    if (guid == m_guid) return;
    ScreenParams params;
    params.guid = guid;
    // 标题沿用「剧名 · 集名」（同 `StartNextEpisode`）。
    for (auto const& ep : m_siblings)
    {
      if (ep.guid != guid) continue;
      params.title = m_seriesTitle.empty() ? ep.title : (m_seriesTitle + " · " + ep.title);
      params.index = ep.index;
      break;
    }
    if (!m_seriesTitle.empty()) params.extra.push_back({"series", m_seriesTitle});
    FnTv::Log("UI 播放：切集 %s", guid.c_str());
    SwitchToEpisode(Host().Context(), std::move(params));
  }

  // 设置页：已接「画面比例」（设置项 1）与「播放信息」（设置项 2）。
  // 官方 `lt_video_info` 是开/关开关（右栏「开启 / 关闭」两行，焦点驱动），面板本身是
  // 播放页的独立浮层；A 在 tile 上没有动作（官方 `qh0.1` 的点击分派只处理右栏选项）。
  void SetInfoPanel(bool visible, bool persist = false)
  {
    // 只有用户显式操作才落盘：直播强制隐藏不能把用户的全局开关改掉。
    if (persist)
      Host().Context().services.Storage().SetString("player_info_panel", visible ? "1" : "0");
    if (visible == m_infoPanel) return;
    m_infoPanel = visible;
    m_infoTickAt = 0.0;  // 打开后立刻取一次播放层快照
    if (!visible)
    {
      // 关面板 = 停轮询并清服务端回包（官方 `PlayerInfoView.onDetachedFromWindow` 里 AT.cancel()）
      m_transcode = ui::TranscodeStatis{};
      m_transcodeRequested = false;
      m_transcodePending = false;
    }
    else
    {
      m_transcodePending = true;  // 打开后立刻取一次（Frame 里发，那里有 ctx）
    }
    FnTv::Log("UI 播放：播放信息面板 -> %d%s", m_infoPanel ? 1 : 0, persist ? "（已落盘）" : "");
  }

  void CloseInfoPanel() { SetInfoPanel(false, /*persist=*/true); }

  // 转码统计（官方 `PlayerInfoView.z(playLink)`）：只在**转码会话**里发 —— 原画/网盘直连
  // 服务端没有转码器在跑，官方连请求都不发。面板可见期间每 30 秒重发（官方 CountDownTimer
  // 30000/1000：每秒只刷缓冲时长与播放类型后缀，30 秒才重取一次统计）。
  void RequestTranscodeStatis(ScreenContext& ctx)
  {
    if (!m_transcodeSession || m_record.playLink.empty()) return;
    m_transcodeAt = m_nowSeconds;
    m_transcodePending = false;
    m_transcodeRequested = true;  // 列 B 在**发请求时**就显示（官方同行为），不等回包
    auto token = m_token;
    const unsigned epoch = m_epoch;
    const std::string playLink = m_record.playLink;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.TranscodeStatisAsync(
        playLink,
        [this, queue, token, epoch, playLink](ApiResult result, TranscodeStatis stats) {
          queue->Post(0, [this, token, epoch, playLink, result, stats]() {
            if (!token->alive || epoch != m_epoch) return;
            // 切清晰度会换 playLink：旧会话的回包必须丢弃，否则列 B 显示上一档的统计。
            if (playLink != m_record.playLink)
            {
              FnTv::Log("UI 播放：丢弃过期的转码统计（playLink 已变）");
              return;
            }
            if (!result.transportOk || result.code != 0)
            {
              // 官方 onFail：丢帧/坏帧显示 0、转码帧率留空，**不隐藏列 B**、不弹错。
              m_transcode = TranscodeStatis{};
              m_transcode.result.clear();
              FnTv::Log("UI 播放：转码统计未确认（transport=%d code=%d）", result.transportOk ? 1 : 0,
                        result.code);
              return;
            }
            m_transcode = std::move(stats);
            FnTv::Log("UI 播放：转码统计 %s / %lld bps / 原因 %zu 条",
                      m_transcode.resolution.c_str(),
                      static_cast<long long>(m_transcode.bitrate),
                      m_transcode.transcodingReason.size());
          });
        });
  }

  // 设置页「播放信息」右栏的开启/关闭（官方 `PlayerVideoInfoSwitchModel` 两项）。
  void SelectInfoPanel(bool enabled)
  {
    SetInfoPanel(enabled, /*persist=*/true);
    FnTv::Log("UI 播放：播放信息开关 -> %s", enabled ? "开启" : "关闭");
  }

  template <typename F>
  void PostObserver(F&& fn)
  {
    std::shared_ptr<AsyncToken> token;
    MessageQueue* queue = nullptr;
    {
      std::lock_guard<std::mutex> lock(m_observerMutex);
      token = m_observerToken;
      queue = m_observerQueue;
    }
    if (!token || !queue) return;
    queue->Post(0, [token, fn = std::forward<F>(fn)]() mutable {
      if (token->alive) fn();
    });
  }

  // 发一次进度上报（ts<=0 = 本帧不发）。回调只记日志 —— 进度不是关键路径，不能弹错。
  void SendRecord(ScreenContext& ctx, int tsSeconds)
  {
    if (tsSeconds <= 0) return;
    if (!m_guid.empty()) ctx.watched.SetProgress(m_guid, tsSeconds);
    PlayRecordReport report = m_record;
    report.ts = tsSeconds;
    ctx.vod.ReportPlayRecordAsync(report, [tsSeconds](ApiResult result) {
      if (!result.transportOk || result.code != 0)
        FnTv::Log("UI 播放：进度上报未确认（ts=%d transport=%d code=%d）", tsSeconds,
                  result.transportOk ? 1 : 0, result.code);
    });
  }

  // ---- B 档：错误页 / 播完页 / 续播提示条 ----

  // 官方 `TrimPlayerView.O(...)`：整页结束态。有下一集时标题「下个视频」并起 3 s 自动连播，
  // 没有则「播放结束」，只留「重新播放 / 退出播放」。
  void ShowEndPanel()
  {
    m_endPanel = true;
    m_endFocusPending = true;
    m_endHasNext = NextEpisode() != nullptr;
    // 官方 `TrimPlayerView` 的完成分支：`zD = KT.d()`（自动连播开关）为真时
    // `postAtTime(..., 3000L)` 自动切下一集；为假时停在结束页（「下个视频」按钮仍在）。
    m_endAutoNextRemain =
        (m_endHasNext && m_autoNext) ? kEndAutoNextSeconds : 0.0;
    m_endSkipRemain = -1.0;
    m_hudVisible = false;
    m_resumeBarVisible = false;
    RequestEndCover();
    FnTv::Log("UI 播放：播完页（hasNext=%d title=%s）", m_endHasNext ? 1 : 0,
              Narrow(m_title).c_str());
  }

  // 结束页封面：剧集用本集剧照，否则用条目海报（`item.poster` 由 play/info 之外的列表接口给，
  // 没有就画占位）。官方 `Oh0.Y(ivPlayEnd, w, h, 1.75)` 按 16:9 取图。
  void RequestEndCover()
  {
    std::string url;
    if (EpisodeItem const* next = NextEpisode()) url = next->posterUrl;
    // 当前集的剧照不在这里取：`m_record` 没有海报字段，官方结束页用的是当前条目的海报。
    // 有同季数据时优先取「当前集」的 posterUrl，失败再退回下一集/占位。
    for (auto const& ep : m_siblings)
    {
      if (ep.guid == m_guid)
      {
        if (!ep.posterUrl.empty()) url = ep.posterUrl;
        break;
      }
    }
    if (url.empty() || m_endCoverUrl == url) return;
    m_endCoverUrl = url;
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    Host().Context().services.Posters().Request(
        url, 490 * 2, 280 * 2, [this, queue, token, url](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, token, url, bitmap = std::move(bitmap)]() {
            if (!token->alive || url != m_endCoverUrl) return;
            m_endCover = bitmap;
          });
        });
  }

  // 官方 `ET.a().m(episode)`：直接切下一集，走原地切集（`SwitchToEpisode`），不压新播放页
  // （官方 PlayerActivity 也不压新 Activity）。
  // 所有「重开同一条流」的公共复位（评审 P1-4）：切档 / 转码切音轨 / 重播 / 从头开始
  // 四条路径各写一遍容易漏（片头片尾一次性开关就漏过）。统一收敛到这里：
  //   · 位置回到 keepMs（重开后的 seek 起点）；
  //   · 清 seek 气泡、会话态回 Opening；
  //   · 倍速保持当前值（官方 rePlay 不清 speed；重开后由 OpenManagedPlayback 补发）；
  //   · 片头片尾的「已提示 / 已按播完处理」一次性开关复位 —— 否则片尾附近切档后，
  //     重开的新会话里 `m_endSkipToasted` 仍为 true，片尾不再提示、也不再进结束页。
  void PrepareReopen(int64_t keepMs)
  {
    m_positionMs = keepMs;
    m_bridgePositionMs = keepMs;
    m_seekBubbleRemain = 0.0;
    m_state = PlaybackState::Opening;
    m_closed = false;
    // 新会话重新开始：错误页相关状态不能残留（从错误页切清晰度/重开成功的场景）。
    m_error.clear();
    m_errorFocusDone = false;
    m_errorChooseQuality = false;
    m_errorQualityFocusPending = false;
    m_lastErrorCode = 0;
    m_endSkipRemain = -1.0;
    m_endSkipToasted = false;
    m_endSkipCompleted = false;
    // 重开 = 新会话：旧会话的播放层快照 / 转码统计不能带过来（否则信息面板首帧显示上一会话的
    // 编解码/码率/帧率与「转码播放」，切到直连/代理后转码轮询停了永不自愈）。
    m_mediaInfo = ui::PlaybackMediaInfo{};
    m_mediaInfoValid = false;
    m_infoTickAt = 0.0; // 打开后立刻取一次播放层快照
    m_transcode = ui::TranscodeStatis{};
    m_transcodeRequested = false;
    m_transcodePending = m_infoPanel && m_transcodeSession;
    m_transcodeAt = m_nowSeconds;
    // 离开转码会话后进度上报的 play_link 回到 media/range（原画/直连/代理会话的形态）。
    if (!m_transcodeSession && !m_record.mediaGuid.empty())
      m_record.playLink = "/v/api/v1/media/range/" + m_record.mediaGuid;
  }

  // 重开后打开播放器失败：不能留在 Opening（加载转圈会一直转），给错误页。
  void ReopenManagedPlayback(int64_t keepMs)
  {
    if (!OpenManagedPlayback(keepMs, CurrentAudioStreamIndex()))
    {
      m_error = "播放器未能开始打开视频";
      m_state = PlaybackState::Error;
    }
  }

  void StartNextEpisode()
  {
    EpisodeItem const* next = NextEpisode();
    if (!next) return;
    ScreenParams params;
    params.guid = next->guid;
    params.title = m_seriesTitle.empty() ? next->title : (m_seriesTitle + " · " + next->title);
    params.index = next->index;
    // 不传 season：新会话的季 guid 由 play/info 回包给（官方 `C0839bi.d()` 同源）。
    if (!m_seriesTitle.empty()) params.extra.push_back({"series", m_seriesTitle});
    FnTv::Log("UI 播放：自动播下一集 %s", next->guid.c_str());
    SwitchToEpisode(Host().Context(), std::move(params));
  }

  // 切集：官方 `PlayerActivity` 的 `C2456uT` 分支 —— 复位播放器后原地重新 play/info，
  // Activity 与播放视图都不重建（`PlayerActivity.C()` 里没有 startActivity/recreate）。
  //
  // 不能用 `Nav().Replace("player", …)`：那会在 `PlayerScreen::Frame` 执行期间析构本屏实例，
  // `Frame` 后半段继续在已释放内存上跑（实机 0.1.0.150：自动连播时 SEH 0xC0000005，
  // 崩溃点 PlayerScreen.cpp:722 的 `Host()`）。原地切集把这条路径消掉。
  //
  // 调用方必须是本屏自己的动作（Frame 里的倒计时、焦点激活回调），不能在别的屏里调。
  void SwitchToEpisode(ScreenContext& ctx, ScreenParams params)
  {
    // 焦点表先清掉：旧会话注册的项（结束页三个按钮、抽屉里的档位/选集网格）已经失效，
    // 留着会在下一帧 Layout 之前被按键激活到。`Navigation::Replace` 原先也做这一步。
    Host().Focus().Clear();
    // 先按「离开本屏」收尾：补发进度、拆桥、作废旧 token —— 与 Navigation::Replace
    // 原先做的 `leaving.screen->OnLeave(...)` 等价。
    OnLeave(ctx);
    // 再按「进入本屏」重建会话。OnEnter 负责 m_token/m_epoch/全部会话字段的复位。
    OnEnter(ctx, params);
    // 与 Navigation::Push 的收尾一致：把初始焦点交回去（此帧 Layout 还没注册，
    // SetFocusById 只会记 pending，由 EndFrame 在下一帧解析）。
    const std::string_view initial = InitialFocusId();
    if (!initial.empty()) Host().Focus().SetFocusById(initial);
  }

  // 官方「重新播放」：`rePlay()` 重开同一条流、从头开始。
  // 片尾跳过的一次性开关要复位，否则重播后进片尾区间不再提示、也不进结束页。
  void Replay()
  {
    m_endPanel = false;
    m_endAutoNextRemain = 0.0;
    m_seekDirty = true;
    m_reporter.Begin(m_guid);
    // 与「切档 / 切音轨」共用同一套重开复位（评审 P1-4）；Replay 额外关结束页、重计上报。
    PrepareReopen(0);
    // 先把旧流关掉再开：桥的 OpenAsync 不保证会替你关（官方 rePlay 也是先 stop 再 play）。
    Host().Context().playback.CloseAsync();
    if (!m_url.empty())
      ReopenManagedPlayback(0);
    FnTv::Log("UI 播放：重新播放 %s", m_guid.c_str());
  }

  // 官方「从头开始」（续播条）：从 0 重开，等价于 Replay 但不显示结束页。
  void RestartFromZero()
  {
    m_resumeBarVisible = false;
    m_seekDirty = true;
    // 「从头开始」= 从 0 起播，连片头一起重放（官方 aR 的「从头开始」按钮也是 seekTo(0)，
    // 不重新应用 skipOpening）。片尾一次性开关由 PrepareReopen 统一复位。
    PrepareReopen(0);
    Host().Context().playback.CloseAsync();
    if (!m_url.empty())
      ReopenManagedPlayback(0);
    FnTv::Log("UI 播放：从头开始");
  }

  void DismissResumeBar()
  {
    m_resumeBarVisible = false;
    m_resumeBarRemain = 0.0;
    FnTv::Log("UI 播放：关闭续播提示条");
  }

  // 错误页的「重试」：官方 `PlayerErrorView` 的 retry 回调 → 重新 `play/info`。
  // 官方链接失效（410）时 `C0901cT` case 4 → `PlayerActivity.C()` 重走 play/info：服务端按
  // 当前记住的档位重新出流（新的 playLink，不复用旧 preset.m3u8）。
  // 之前是转码会话（用户选了某个转码档）时，`play/info` 只会给直连地址；重试后按原档位
  // 重新 `play/play` 建一条新会话（会话已作废，旧的 playLink 不再可用）。
  void RetryPlayback()
  {
    if (m_error.empty()) return;
    FnTv::Log("UI 播放：重试（%s，code=%d）", m_error.c_str(), m_lastErrorCode);
    m_closed = false;
    // 重试前先把上一条流关掉：第一次 Open 失败时播放线程已自己 OnExit，但线程句柄没人 join；
    // 直接再 OpenFile 会覆盖可 join 的 std::thread 触发 std::terminate（issue #95 评论）。
    // 桥的 CloseFile 走 StopThread/join，把旧线程收干净；CThread::Create 也补了 join 兜底。
    Host().Context().playback.CloseAsync();
    // 重试走 StartPlayback → 新的 play/info → FinishStartWithPlayUrl 重新读倍速记忆
    // （选过档位时已落盘），随后 OpenManagedPlayback 在 OpenAsync 后补发 SetSpeed，
    // 所以这里不复位倍速。
    // 重试从 play/info 重新取地址，原会话无论是直连还是转码都不再成立。
    m_transcodeSession = false;
    m_record.playLink.clear();
    // 同「换档」：会话作废时旧的转码统计也一起清，否则面板会一直挂着上一会话的列 B。
    m_transcode = ui::TranscodeStatis{};
    m_transcodeRequested = false;
    m_transcodePending = false;
    m_transcodeAt = m_nowSeconds;
    m_lastErrorCode = 0;
    // 重试时保留用户当前选的档位（错误页不展示抽屉，但 m_activeQuality 仍是出错时的值）；
    // play/info 回来后若它在转码档上，由重试续体按该档重建转码会话。
    m_retryResumeQuality = m_activeQuality;
    m_retryResumeMs = m_bridgePositionMs > 0 ? m_bridgePositionMs : m_positionMs;
    StartPlayback(Host().Context());
  }

  // 重试续体（`StartPlayback` 的 play/info 成功分支调用）：之前停在转码档时，按原档位
  // 重新 `play/play` 建会话并重开（播放位置沿用出错时的位置）。原画/失败回退直连。
  // 与 `SelectQuality` 共用 `RequestPlayStream`：play/info 重发后 m_record.videoGuid 可能被
  // 覆盖成空串（「继续播放」入口），这里同样用 m_streams.videoGuid 补全；编码被拒同样回退。
  void ResumeRetryQuality(ScreenContext& ctx, int startAudioIndex)
  {
    const int qualityIndex = m_retryResumeQuality;
    const int64_t keepMs = std::max<int64_t>(0, m_retryResumeMs);
    m_retryResumeQuality = -1;
    m_retryResumeMs = 0;
    if (qualityIndex <= 0 || qualityIndex >= static_cast<int>(m_qualities.size()) ||
        m_directLinkMode)
    {
      TryOpenPlannedPlayback(ctx, startAudioIndex);  // 原画档或云盘直连：按直连打开
      return;
    }
    const PlayQuality quality = m_qualities[static_cast<size_t>(qualityIndex)];
    // 与切档共用同一套 play/play（video_guid 补全 + 编码回退）；失败回退直连打开。
    RequestPlayStream(qualityIndex, /*isOriginal=*/false, keepMs, quality,
                      [this, qualityIndex, keepMs, startAudioIndex,
                       quality](ApiResult const& result, PlayStream const& stream, bool fellBack) {
                        m_qualityBusy = false;
                        if (result.transportOk && result.code == 0 && !stream.url.empty())
                        {
                          if (fellBack) Host().ShowToast(L"当前视频编码不可用，已回退为自动");
                          ApplySelectedStream(qualityIndex, /*isOriginal=*/false, keepMs, quality,
                                              stream, fellBack ? std::string() : m_videoEncoder);
                          return;
                        }
                        FnTv::Log("UI 播放：重试后重建转码会话失败（code=%d res=%s），回退直连打开",
                                  result.code, quality.resolution.c_str());
                        if (result.transportOk) Host().ShowToast(L"切换分辨率失败");
                        // 回退直连：档位回到原画、清转码会话标记，否则分辨率页高亮与进度上报
                        // 会继续指向已经作废的转码会话。
                        m_activeQuality = 0;
                        m_qualityGroupIndex = QualityGroupOf(0);
                        m_transcodeSession = false;
                        if (!m_record.mediaGuid.empty())
                          m_record.playLink = "/v/api/v1/media/range/" + m_record.mediaGuid;
                        m_record.resolution = m_originalResolution;
                        m_record.bitrate = m_originalBitrate;
                        PrepareReopen(keepMs);
                        // 直连地址已在 play/info 里拿到（m_url），这里直接按托管方式打开。
                        if (!OpenManagedPlayback(keepMs, startAudioIndex))
                        {
                          m_error = "播放器未能开始打开视频";
                          m_state = PlaybackState::Error;
                        }
                      });
  }

  void TogglePause()
  {
    // 官方 A 键只切播放/暂停、不唤出控制条（`dispatchKeyEvent` 的播放暂停分支里没有 `P(...)`）；
    // 暂停后画面中央出现播放图标、一直留到恢复（`C1511jT.g(false)` / `g(true)`），
    // HUD 仍按它自己的空闲计时走。
    //
    // 判据用本地 `m_pauseIcon` 优先于 `Info().state`：桥的状态由 worker 异步回写，
    // 暂停发出后还会有一帧左右读到 Playing，那时再按 A 会落进「Playing → Pause」，
    // 把刚发出的暂停反向撤掉（契约上 Pause() 已改成幂等，这条路只剩一层保险）。
    m_idleSeconds = 0.0;
    ScreenContext& ctx = Host().Context();
    const PlaybackInfo info = ctx.playback.Info();
    if (m_pauseIcon || info.state == PlaybackState::Paused)
    {
      m_pauseIcon = false;
      m_pauseIconConfirmed = false;
      m_pauseIconGrace = 0.0;
      ctx.playback.Resume();
      FnTv::Log("UI 播放：继续播放");
      return;
    }
    // Opening/Stopped/Error 不动：官方 `F()` 也只在 `STATE_PLAYING` 时出图标并暂停。
    if (info.state != PlaybackState::Playing) return;
    // 图标先亮起，状态等桥回写；窗口内的 stale Playing 不能把它清掉（见 Frame）。
    m_pauseIcon = true;
    m_pauseIconConfirmed = false;
    m_pauseIconGrace = kPauseIconArmSeconds;
    m_pauseIconAnim = 0.0;
    ctx.playback.Pause();
    FnTv::Log("UI 播放：暂停");
  }

  void SeekBy(int64_t deltaMs)
  {
    const int64_t target = std::max<int64_t>(0, m_positionMs + deltaMs);
    m_positionMs = target;
    Host().Context().playback.SeekTo(target);
    // seek 松手即上报（官方 PlayerActivity.java:848）；下一帧由节拍器消费。
    m_seekDirty = true;
    FnTv::Log("UI 播放：seek %lld ms", static_cast<long long>(target));
  }

  // 松键提交：官方 `x(keyCode, true)` → `updateProgress()`，一次性 seek 到累计目标。
  // 不唤出 HUD：气泡 `tv_progress` 不在 control_group 里，HUD 收起时
  // 快进照样只显示气泡（官方 `P(true)` 只在 MENU/唤出路径上调用）。
  // 气泡在松键后再留 0.5 s（官方 `C1511jT.f(..., false)` 的 CountDownTimer）。
  void CommitSeek(char const* reason)
  {
    int64_t target = 0;
    if (!m_seek.Release(target)) return;
    m_seekBubbleTargetMs = target;
    m_seekBubbleForward = m_seek.Direction() > 0;
    m_seekBubbleRemain = kSeekBubbleTailSeconds;
    const int64_t delta = target - m_positionMs;
    FnTv::Log("UI 播放：%s提交 seek target=%lld step=%lld ms", reason,
              static_cast<long long>(target), static_cast<long long>(delta));
    SeekBy(delta);
  }

  void CloseAndPop()
  {
    if (!m_closed)
    {
      Host().Context().playback.CloseAsync();
      m_closed = true;
    }
    Host().Nav().Pop();
  }

  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  std::string m_guid;
  // B 档状态：错误页 / 播完页 / 续播提示条（几何与文案见 PlayerOverlays.h）。
  std::string m_seriesTitle;
  // 详情页带过来的媒体/视频/音轨/字幕 guid（入口参数 `media` / `video` / `audio` / `subtitle`）。
  // 四个一起随 `play/info` 上报（官方 `PlayInfoRequest` 的五个 guid）。空 = 没选过，
  // 服务端用自己的默认值。
  std::string m_prefMediaGuid;
  std::string m_prefVideoGuid;
  std::string m_prefAudioGuid;
  std::string m_prefSubtitleGuid;
  // 会话字幕覆盖里的非哨兵 guid（入口 params 未带字幕时读取）：入口阶段没有轨列表，
  // 先存这里，等 `MaybeResolveInitialSubtitle` 用当前轨列表校验后再决定是否采用。
  std::string m_sessionSubtitleChoice;
  // ---- 字幕----
  // 字幕轨列表 = 服务端 `subtitle_streams` + 我们补的「关闭」项。`m_subtitleTracks` 里
  // 只放真实轨（guid 非空），关闭项用 `kCloseSubtitleGuid` 这个哨兵表示（官方
  // `VideoDataController.CLOSE_SUBTITLE_RECORD_GUID`，进度上报也认这个值）。
  std::vector<SubtitleTrack> m_subtitleTracks;
  bool m_subtitlesLoaded = false;
  // 当前列表实际对应的媒体文件；起播规划只接受与 m_streamsMediaGuid 相同的那份。
  std::string m_subtitlesForMediaGuid;
  unsigned m_subtitleLoadGen = 0;
  bool m_subtitleLoadFailed = false;
  bool m_openIssued = false;
  bool m_subtitleLoading = false;
  // 档位/字幕轨那次 `stream/list` 用的媒体文件过滤键（空 = 按首个视频流的 media_guid）。
  // `StartPlayback` 用它判断 play/info 选的文件是否与预拉一致，不一致才重拉。
  std::string m_streamsMediaGuid;
  // ISO639 码 → 中文名（服务端 `/tag/iso6392` + `/tag/iso6391`，官方同源）。
  // 空 = 还没拉到；此时 `LanguageName` 退回内置常见语种。
  std::map<std::string, std::string> m_langNames;
  // 字幕控制面：desired/applied/pending/错误与播放会话代号都在 Coordinator；
  // 屏只保留列表目录、异步资源适配与界面展示，不再保存上一轨快照或回滚分支。
  ui::SubtitleCoordinator m_subtitle;
  uint64_t m_subtitleResetInFlight = 0; // 正在等待的 resetSubtitle op（串行化服务端重写清单）
  uint64_t m_subtitleResetOp = 0;       // 当前用户改选的内嵌轨 op 需要先 resetSubtitle
  std::map<uint64_t, ui::SubtitleTarget> m_subtitleOps;
  bool m_subtitleFallbackTried = false;
  bool m_subtitleUserPickedThisSession = false;
  // ---- 音频----
  // 与字幕共用同一次 `stream/list` 回包（`audioOptions`）；单选、没有「关闭」项
  // （官方 `fragment_audio` 也没有关闭行）。选中态按 guid/默认轨在回包到达后落定。
  std::vector<StreamOption> m_audioTracks;
  // 重拉音轨前的当前选中项（按 guid 定位用户已手选的轨，见 LoadAudioTracks；评审 P1-2）。
  std::vector<StreamOption> m_prevAudioTracks;
  bool m_audioLoaded = false;
  int m_audioSelected = -1;
  std::string m_audioGuidFromServer;
  bool m_audioUserPicked = false;
  bool m_audioBusy = false;  // 转码会话切换音轨的请求在途（防连按）
  // 画面比例：官方取值（0 默认 / 4 16:9 / 5 4:3 / 6 21:9），按视频 guid 存 LocalState。
  int m_aspectRatio = 0;
  // 解码方式（issue #103）：按视频 guid 存 `player_decode_<guid>`，0 = 硬解 / 1 = 软解，缺省硬解。
  bool m_decodePreferenceSoft = false;
  bool m_decodeSwitchPending = false;
  bool m_decodeSwitchTargetSoft = false;
  // 高级设置（issue #130 / #142）：声道 0 立体声 / 1 环绕声（缺省 1 = 保持现状），
  // 图像显示 0 自动 / 1 SDR / 2 HDR（缺省 0），音频直通 0 关闭 / 1 自动 / 2 强制开启（缺省 0 = 官方默认）；
  // 均为全局偏好，存 LocalState。
  int m_audioChannelMode = 1;
  int m_videoDisplayMode = 0;
  int m_audioPassthroughMode = 0;
  // 高级子页中列当前项：0 图像显示 / 1 声道 / 2 音频直通（焦点驱动，官方 `setOnFocusListener`）。
  int m_advTab = 0;
  // 自动连播开关（官方 `VideoPlayEntity.autoNext`）：按视频 guid 存，缺省开。
  bool m_autoNext = true;
  // 设置页右栏当前显示的 tile（逻辑下标 0..4；焦点驱动，官方 `YQ`）。
  int m_settingsTile = 1;
  // 默认 tile 是否已按 play/info 的 type 定过（官方 `Q()` 在数据到达后才跑）。
  bool m_settingsDefaulted = false;
  // 用户是否手动切过设置页 tile（之后不再按 type 重算默认）。
  bool m_settingsUserPicked = false;
  // 起播输入：回包的 `subtitle_guid` 与「回包已到」。轨列表与回包两条异步线到齐后
  // 由 `MaybeResolveInitialSubtitle` 只决定一次初始期望。
  std::string m_subtitleGuidFromServer;
  bool m_playInfoArrived = false;
  // 「调整字幕」子页是否展开（官方 lt_select / lt_adjust 互斥）。
  bool m_subtitleAdjustPage = false;
  // 左列两个入口的屏幕矩形（Layout 时由 `AddDrawerItem` 返回，绘制与焦点共用同一份）。
  Rect m_subtitleTileRects[2]{};
  // 样式（全局字号/位置 + 按片偏移），起播时从存储读、调整时写回。
  int m_subtitleFontScale = 100;
  int m_subtitleMarginV = 30;
  int m_subtitleOffsetMs = 0;
  // 偏移对话框按键节流（官方把整段调整包在「箭头缩放动画没在跑」的判据里 = 200ms）。
  double m_subAdjustLastOffsetAt = -1.0;
  // 最近按的方向（1 = 上/左，2 = 下/右）：只用于把对应箭头染成品牌色。
  int m_subAdjustDir = 0;
  // 在线搜索字幕（官方 `SearchSubtitleDialog`，dialog_search_subtitle.xml 1260×940）。
  bool m_subSearchOpen = false;
  bool m_subSearchLoading = false;
  std::string m_subSearchLan = "zh-CN";  // 官方只有 zh-CN / en 两项
  std::vector<SubtitleSearchResult> m_subSearchResults;
  std::vector<Rect> m_subSearchRects;
  Rect m_subSearchPanel{};
  // 调整字幕对话框（官方四个独立 Dialog）。
  // 0 = 无；1 = 位置；2 = 大小；3 = 偏移；4 = 重置确认。
  int m_subAdjustDialog = 0;
  Rect m_subAdjustPanel{};
  std::vector<Rect> m_subAdjustRows;  // 大小/重置的行矩形
  Rect m_subSearchLangRect{};
  // 长按删除外挂字幕（官方 `dialog_subtitle_delete.xml`，长按列表行触发）。
  bool m_subDeleteOpen = false;
  int m_subDeleteIndex = -1;
  Rect m_subDeletePanel{};
  Rect m_subDeleteConfirmRect{};
  Rect m_subDeleteCancelRect{};
  // 外挂字幕行上的 A/Enter 短按/长按互斥（框架统一组件，见 OnInput/UpdateSubPress）。
  LongPressGesture m_subPress;
  // 「添加字幕」管理员分支（官方 `AddSubtitleActionDialog`）：非管理员直接进搜索，
  // 管理员先弹三按钮（搜索 / 添加 NAS 文件 / 取消）。
  bool m_subAddActionOpen = false;
  Rect m_subAddActionPanel{};
  // -1 = 还不知道；进入播放页后首次点「添加字幕」时拉一次 /user/info。
  int m_isAdmin = -1;
  // NAS 字幕文件浏览器（官方 `NasSubtitleFileRootView`，走 `server/path`）。
  bool m_nasBrowseOpen = false;
  bool m_nasLoading = false;
  std::string m_nasPath;  // 当前目录（空 = 根）
  std::string m_nasMarkPath;  // 正在标记的文件（防连点）
  std::vector<IVodApi::ServerDirEntry> m_nasEntries;
  std::vector<Rect> m_nasRects;
  Rect m_nasPanel{};
  std::string m_url;                                     // 当前起播地址（重播/重试用）
  std::vector<std::pair<std::string, std::string>> m_headers;
  std::string m_seasonGuid;                              // 季 guid（只来自 play/info 的 parent_guid）
  int m_currentIndex = 0;
  std::vector<EpisodeItem> m_siblings;                   // 同季剧集（下个视频用）
  bool m_endPanel = false;
  bool m_endHasNext = false;
  bool m_endFocusPending = false;
  bool m_errorFocusDone = false;
  double m_endAutoNextRemain = 0.0;
  // 官方 `C0722aR.Q()` 判 `PlayInfoModel.item.type`；`play/info` 的顶层 type 与
  // `item.type` 同值（services 已合并），这里存一份供设置页判可见性。
  std::string m_playType;
  // 片头/片尾跳过（play/info 的 play_config）：毫秒，0 = 没设置或按官方判据无效。
  int64_t m_skipOpeningMs = 0;
  int64_t m_skipEndingMs = 0;
  // issue #86：play_config 原始值与存在标记（设置页可见性、设置框回显/保存后更新）。
  bool m_hasPlayConfig = false;
  int m_skipOpeningSec = 0;
  int m_skipEndingSec = 0;
  int m_playDurationSec = 0;  // play/info 的 item.duration（秒）
  int m_seasonNumber = -1;    // item.season_number（设置框「生效范围」用）
  // 跳过片头片尾设置模态（0 关 / 1 设置框 / 2 分秒选择器）与草稿。
  int m_trailerDialog = 0;
  bool m_trailerIsOpening = true;
  int m_trailerDraftOpening = 0;
  int m_trailerDraftEnding = 0;
  int m_trailerPickerMinute = 0;
  int m_trailerPickerSecond = 0;
  bool m_trailerBusy = false;
  // 片尾提示后的倒计时（>0 走时）；-1 = 未触发。m_endSkipToasted 保证只提示一次，
  // m_endSkipCompleted 保证「按播完处理」只执行一次（离开本屏前保持置位）。
  double m_endSkipRemain = -1.0;
  bool m_endSkipToasted = false;
  bool m_endSkipCompleted = false;
  std::shared_ptr<IBitmap> m_endCover;
  std::string m_endCoverUrl;
  Rect m_endNextRect{};
  Rect m_endReplayRect{};
  Rect m_endExitRect{};
  bool m_resumeBarVisible = false;
  double m_resumeBarRemain = 0.0;
  bool m_resumeFocusPending = false;
  // 恢复会话（冷启动回播放页）：打开到续播点后先暂停。重试节流见 Frame 里的说明。
  bool m_pauseOnStartPending = false;
  double m_pauseOnStartRetryAt = 0.0;
  // 上一次落盘的 `pending_play` 文本：每帧重建一次与它比对，变了才写（见 RefreshPendingPlay）。
  std::string m_pendingPlayRecord;
  Rect m_resumeStartRect{};
  Rect m_resumeCloseRect{};
  Rect m_errorRetryRect{};
  Rect m_errorQualityRect{};
  Rect m_errorExitRect{};
  // issue #111：渲染器不可用错误页上打开清晰度抽屉（保留 m_error 状态）。
  bool m_errorChooseQuality = false;
  bool m_errorQualityFocusPending = false;
  std::wstring m_title;        // 大标题（官方 tv_title）：剧集=剧名，非剧集=影片名
  std::wstring m_episodeLine;  // 上一行（官方 tv_episode）：季 · 集 · 集名；非剧集/直播为空
  std::wstring m_entryTitle;   // 入口参数给的占位标题（回包缺 item.title 时兜底）
  // 结束页名字（官方 `TrimPlayerView.O()`）：剧集用 `<集号>.<item.title>`，非剧集为空。
  std::wstring m_episodeItemTitle;
  int m_episodeNumber = -1;
  PlaybackState m_state = PlaybackState::Opening;
  // 上一帧的状态：用于识别「刚进入 Paused」并补上系统暂停的图标（见 Frame）。
  PlaybackState m_lastState = PlaybackState::Opening;
  int64_t m_positionMs = 0;
  int64_t m_durationMs = 0;
  // 桥最近一次 OnPosition 的位置快照（退出补发用它；HUD 显示仍用本地插值）。
  int64_t m_bridgePositionMs = 0;
  int64_t m_startMs = 0;
  bool m_hudVisible = true;
  // 左右键累计 seek（规则见 SeekAccumulator.h）；气泡在松键后按
  // kSeekBubbleTailSeconds 再收，所以松键时把目标/方向另存一份。
  SeekAccumulator m_seek;
  int64_t m_seekBubbleTargetMs = 0;
  bool m_seekBubbleForward = true;
  double m_seekBubbleRemain = 0.0;
  // 暂停图标：只由「本屏发出的暂停」置位（官方 `TrimPlayerView.F()` 里的 `O=true; g(false)`），
  // 播放层自行进入暂停（窗口失活的系统暂停、错误页暂停）不显示 —— 官方也是按动作驱动，
  // 不是按 `STATE_PAUSED` 回调驱动的。
  bool m_pauseIcon = false;
  // 加载转圈状态（见 LoadingVisible / DrawLoadingIcon）：会话未就绪（OnPlaybackReady 前）
  // 或播放层在缓冲（PlaybackInfo::caching）；旋转角按本地 dt 累加，隐藏时归零。
  bool m_mediaReady = false;
  bool m_caching = false;
  float m_loadingAngle = 0.0f;
  bool m_pauseIconConfirmed = false;  // 播放层已回写过 Paused（确认后才允许「自己恢复」清图标）
  double m_pauseIconGrace = 0.0;      // 发出暂停后等桥回写的剩余窗口（秒），见 Frame
  double m_pauseIconAnim = kPauseIconPopSeconds;  // 0..0.5，越大越接近动画结束
  bool m_closed = false;
  double m_idleSeconds = 0.0;
  // 退出确认（官方语义：2 秒内按两次返回才退出）
  double m_nowSeconds = 0.0;    // Frame 里按 dt 累加的单调时钟
  double m_backArmedAt = -1.0e9;  // 上一次「已提示、等待确认」的时刻
  double m_exitHintRemain = 0.0;  // 提示剩余秒数（>0 时画 toast）
  std::string m_error;
  // 最近一次错误的原因码（0 = 非 HTTP；410 = 链接失效；其它 4xx 归 404）。错误页「重试」据此
  // 决定：链接失效（410）按官方 `C0901cT` case 4 → `PlayerActivity.C()` 重新 `play/info` /
  // `play/play` 建新会话；其它原因也走同一条重建路径。
  int m_lastErrorCode = 0;
  // 错误页「重试」续体：出错时停在的档位（m_qualities 下标，0 = 原画 / -1 = 无）与播放位置。
  int m_retryResumeQuality = -1;
  int64_t m_retryResumeMs = 0;
  // 进度上报（play/record）：基座字段来自 play/info，resolution/bitrate 来自 stream/list；
  // 何时发由 PlaybackSessionReporter 决定（规则与官方出处见该头文件）。
  PlayRecordReport m_record;
  PlaybackSessionReporter m_reporter;
  bool m_seekDirty = false;

  // ---- D 档：tab 抽屉（官方 `C1511jT.a(true/false)`）----
  // 打开时高度 0→444（300ms 减速）、关闭反向；tab 与信息区随之整体上移，
  // 信息区淡出（官方 `C0048Bn` case 6 对 `player_info_view` 做 alpha 0→1/1→0）。
  bool m_drawerOpen = false;
  TabPage m_drawerTab = TabPage::Resolution;
  double m_drawerRemain = 0.0;   // 距离目标状态还剩多久（0 = 已到位）
  float m_drawerH = 0.0f;        // 当前动画高度（0..kDrawerH）
  Rect m_drawerRect{};
  std::vector<Rect> m_drawerItemRects;
  std::vector<std::string> m_drawerItemIds;
  std::vector<std::pair<std::string, float>> m_drawerItemContent;  // id → 内容坐标 top
  ScrollModel m_drawerScroll;
  TabPage m_drawerScrollTab = TabPage::Settings;  // 上次布局的 tab（切页重置滚动）
  // 选集视图（playlist:setting）：true=卡片（默认），false=编号网格；官方 C0517Tp.r0。
  bool m_epCardMode = true;
  bool m_epPrefRequested = false;
  uint64_t m_epPrefSeq = 0;
  std::map<std::string, std::shared_ptr<IBitmap>> m_posterCache;
  struct EpPosterFailure
  {
    int attempts = 0;
    double atClock = 0.0;
  };
  static constexpr int kEpPosterMaxAttempts = 3;
  static constexpr double kEpPosterRetryCooldownSec = 2.0;
  std::set<std::string> m_epPosterInFlight;
  std::map<std::string, EpPosterFailure> m_epPosterFailed;
  std::string m_drawerFocusId;                    // 抽屉内当前焦点的条目 id
  bool m_drawerFocusPending = false;  // 打开/切 tab 后把焦点送给抽屉内容
  // 倍速（官方 7 档）与当前选中档。跨会话记忆：槽位键 `player_speed_<parent_guid|guid>`
  // （见 LoadSpeedPreference）；直播不记忆，始终 1.0x。
  float m_speed = 1.0f;
  std::string m_speedKey;  // 当前记忆槽位（play/info 回包后由 LoadSpeedPreference 确定）
  // 「播放信息」只读浮层（官方 `lt_video_info`；没有转码统计接口，展示本地信息）。
  bool m_infoPanel = false;
  // issue #104：转码视频编码偏好（`pref_video_encoder`：空 = 自动 / "hevc" / "h264"）。
  std::string m_videoEncoder;
  // ---- 播放信息面板的数据（官方 `view_play_info`）----
  // 列 C/D/E 与列 A 的源流字段来自 `stream/list`（此前只用完即弃，面板要留一份）；
  // 缓冲时长与「客户端硬解/软解」后缀来自播放层快照（阶段 1 的 MediaInfo）；
  // 列 B / 转码原因 / 码率与分辨率覆盖来自 `media/p` 的 transcodeStatis。
  ui::MediaStreams m_streams;
  ui::PlaybackMediaInfo m_mediaInfo;
  bool m_mediaInfoValid = false;
  ui::TranscodeStatis m_transcode;
  bool m_transcodeRequested = false;  // 列 B 的可见性：发过请求就显示（官方同行为）
  bool m_transcodePending = false;    // 打开面板后要立刻取一次
  double m_transcodeAt = 0.0;         // 上次请求时刻（30 秒轮询）
  double m_infoTickAt = 0.0;          // 面板 1 Hz 刷新（缓冲时长每秒变）
  bool m_infoDrawn = false;           // 本帧是否画了面板（Render 开头复位、RenderInfoPanel 置位）
  std::wstring m_infoPlayTypeDrawn;   // 面板最近一次画的播放类型（自检用）
  std::wstring m_infoVideoCodecDrawn; // 面板最近一次画的视频编码（自检用）
  std::wstring m_infoFrameRateDrawn;  // 面板最近一次画的帧率（自检用）

  // ---- 分辨率页（t109，官方 `fragment_resoluion.xml` + `AX.java`）----
  // 档位列表按会话缓存：进页拉一次（`play/quality`），切档不重拉（官方 `KL.b()` 同口径）。
  std::vector<PlayQuality> m_qualities;
  std::vector<int> m_qualityRows;             // 常规页行 → m_qualities 下标（按分辨率去重）
  struct QualityGroup
  {
    std::string resolution;
    bool progressive = false;
    std::vector<int> qualityIndices;
  };
  std::vector<QualityGroup> m_qualityGroups;  // 高级页分组
  bool m_qualityLoaded = false;               // play/quality 已回过（成功或失败）
  bool m_qualityLoading = false;
  bool m_qualityFailed = false;               // 上次拉取失败（空态文案换成「加载失败」）
  bool m_qualityAdvanced = false;             // 左列当前 tile：常规(0) / 高级(1)
  int m_activeQuality = 0;                    // 当前档位（m_qualities 下标；0 = 原画）
  int m_qualityGroupIndex = 0;                // 高级页当前分组
  bool m_qualityBusy = false;                 // play/play 在途：防连按重复重开
  std::string m_originalResolution;           // 原画档位（stream/list 的 height 推导）
  int m_originalBitrate = 0;
  // 当前会话是不是「转码会话」（play/play 建出来的）。
  // 用显式状态，不用 `playLink` 的 URL 前缀判断（代码评审 P1-2）：服务端回绝对地址时
  // 前缀判据会失效、每次切档退回冷启动新会话。
  bool m_transcodeSession = false;

  // issue #95/#97：`/v/api/v1/stream` 回包（云盘信息 / 直连档位 / 播放 header）。
  // `m_directLinkMode` = 本会话起播走的是云盘直连外链（输入层不发本服务端凭据）。
  CloudStorageInfo m_cloudInfo;
  std::vector<std::pair<std::string, std::string>> m_serverHeaders;
  std::vector<DirectLinkQuality> m_directLinkQualities;
  bool m_directLinkMode = false;
  // play/info 给的代理地址与会话头：切回「NAS 代理播放」时用它重开（不重新 play/info）。
  std::string m_proxyUrl;
  std::vector<std::pair<std::string, std::string>> m_proxyHeaders;
  // 「网盘文件播放方式」弹窗是否打开（issue #95/#98，模态层）。
  bool m_playModeOpen = false;
  Rect m_playModePanel{};
  Rect m_playModeDirectRect{};
  Rect m_playModeProxyRect{};

  std::mutex m_observerMutex;
  std::shared_ptr<AsyncToken> m_observerToken;
  MessageQueue* m_observerQueue = nullptr;
};

UI_REGISTER_SCREEN("player", PlayerScreen, false);

} // namespace
} // namespace ui::screens
