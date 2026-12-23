// SPDX-License-Identifier: AGPL-3.0-or-later
// 详情屏（Movie / Video / Episode）：官方 `FragmentMovie`。公共层（官方 `T9` / `T9.X`：
// 信息块、按钮、背景、简介弹窗、加载 / 错误 / 收藏 / 已看）在 DetailShared.h；本文件只写
// 电影差异段：字幕 / 音轨下拉与选择面板、演职人员、文件信息与播放信息卡。
// TV/Season 由 `CardRouter` 的 DetailScreenForType 分到 `TvDetailScreen` / `SeasonDetailScreen`。
#include "ui/framework/Focus.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/ScrollablePage.h"
#include "ui/framework/ScrollModel.h"
#include "ui/framework/Style.h"
#include "ui/screens/DetailCommon.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/detail/DetailParts.h"
#include "ui/screens/detail/DetailShared.h"
#include "ui/screens/detail/DetailStreamDialog.h"
#include "ui/screens/detail/DetailStyle.h"
#include "ui/screens/detail/DetailText.h"

#include "Log.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ui::screens
{
namespace
{

// 选择面板的行高：官方 `item_select_audio_stream.xml` 92dp；字幕行 `wrap_content`
// （44+36+上下 12）也是 92。
constexpr float kPickerRowH = 92.0f;

// 「关闭字幕」的哨兵 guid（官方 `CLOSE_SUBTITLE_RECORD_GUID`）：详情页手选关闭与播放页
// 退出同步都往会话字幕覆盖写它，详情页再从这里推导勾选态/标签/起播参数。
constexpr char const* kCloseSubtitleGuid = "_no_display_";

class DetailScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "detail"; }
  char const* DebugName() const override { return "电影详情"; }
  std::string_view InitialFocusId() const override { return "detail-play"; }

  void OnEnter(ScreenContext& ctx, ScreenParams const& params) override
  {
    m_shared.OnEnter(Host(), params, [this](ScreenContext& c) { OnDetailLoaded(c); });
    m_streamDialog.Close();
    m_langNames.clear();
    m_selectedAudio = -1;
    m_userPickedAudio = false;
    ResetRememberedTrackGuids();
    // 字幕选择不在这里复位：唯一来源是会话字幕覆盖（`watched.SubtitleChoice(guid)`），
    // 跨屏存活，只有 `WatchedState::Clear()`（退出登录/换服务器）才清。
    m_subtitleChoice = ctx.watched.SubtitleChoice(m_shared.guid);
    // 轨列表的加载序号随会话复位（与 epoch 同步）：重进页面时若沿用上一轮的已接受序号，
    // 新一轮的 1 号请求会被旧的高水位挡住。
    m_streamsSeq = 0;
    m_streamsAcceptedSeq = 0;
    m_resumeSeq = 0;
    m_streams = MediaStreams{};
    m_actors.clear();
    m_avatars.clear();
    m_picker = 0;
    m_watchedRevision = ctx.watched.Revision();
    LoadLanguageNames(ctx);
    FnTv::Log("UI 详情：进入 %s", m_shared.guid.c_str());
  }

  // 语言码 → 中文名（官方 `SK.w` → `/tag/iso6392`）。与播放页共用一份服务端表
  // （VodApiImpl 内缓存并落盘 `lang.json`），这里只把结果落到本屏。
  // 失败不影响功能：`LangName` 退回内置常见语种。
  void LoadLanguageNames(ScreenContext& ctx)
  {
    auto token = m_shared.token;
    const unsigned epoch = m_shared.epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.GetLanguageTableAsync(
        [this, queue, token, epoch](ApiResult result,
                                    std::map<std::string, std::string> names) {
          queue->Post(0, [this, token, epoch, result, names = std::move(names)]() {
            if (!token->alive || epoch != m_shared.epoch) return;
            if (!result.transportOk || result.code != 0 || names.empty()) return;
            m_langNames = std::move(names);
          });
        });
  }

  void OnLeave(ScreenContext&) override
  {
    // 「查看全部」弹窗占着一个模态作用域：离屏必须弹掉，否则下一屏的焦点被它挡住。
    if (m_streamDialog.IsOpen())
    {
      m_streamDialog.Close();
      Host().Focus().PopModal();
    }
    m_shared.OnLeave();
  }

  // 从播放页/选集页返回：把本次会话的已看覆盖层落到当前详情（官方 `refresh_movie_detail`
  // 事件同职责）。不重新请求，避免丢失滚动位置与已选的音轨/字幕。
  void OnResume(ScreenContext& ctx) override
  {
    // 字幕选择跟详情回包无关（键是 m_shared.guid），先同步，避免回包还没到时返回丢了选择。
    SyncSubtitleChoiceFromSession(ctx);
    m_watchedRevision = ctx.watched.Revision();
    const bool watchedBefore = m_shared.detail.watched;
    m_shared.OnResume(ctx);
    if (m_shared.detail.guid.empty()) return;
    if (m_shared.detail.watched != watchedBefore)
    {
      if (m_shared.detail.watched) m_shared.detail.watchedSec = 0;
      FnTv::Log("UI 详情：返回刷新已看 %d", m_shared.detail.watched ? 1 : 0);
    }
    // 先用播放页留下的进度覆盖立刻更新按钮文案（不等网络回包，也不怕回包抢在最后
    // 一次 play/record 落库前返回）；GET 回来后只作校正（评审 #8）。
    ApplyProgressOverlay(ctx);
    RefreshResumeProgress();
  }

  // 字幕选择的唯一权威是会话字幕覆盖：详情页手选与播放页退出同步都写它（
  // `IWatchedState::SetSubtitleChoice`），本屏只读不另存，避免旧内存盖回会话里的新选择
  // （issue #56 评审 Blocker：从人物页/全部剧集返回也会走 OnResume，不能在这里复位手选）。
  // 每次 `OnResume` 与每帧 `Frame` 各对齐一次。键用 `m_shared.guid`（OnEnter 就已知，不依赖
  // 详情回包 `m_shared.detail` 是否已到）。
  void SyncSubtitleChoiceFromSession(ScreenContext& ctx)
  {
    if (m_shared.guid.empty())
    {
      m_subtitleChoice.clear();
      return;
    }
    m_subtitleChoice = ctx.watched.SubtitleChoice(m_shared.guid);
  }

  void CommitSubtitleChoice(ScreenContext& ctx, std::string const& subtitleGuid)
  {
    if (m_shared.guid.empty() || subtitleGuid.empty()) return;
    ctx.watched.SetSubtitleChoice(m_shared.guid, subtitleGuid);
    SyncSubtitleChoiceFromSession(ctx);
    FnTv::Log("UI 详情：手选字幕写入会话覆盖 %s", subtitleGuid.c_str());
  }

  // 生效字幕选择（单一判定：标签、面板勾选、打开焦点、起播参数全部走这里）。
  // 输入是原始会话覆盖（可能为空/未知 guid），输出归一成两种形态：
  //   · `_no_display_`      = 关闭（覆盖是关闭哨兵，或没有任何带 guid 的字幕轨）；
  //   · 轨列表里某条的 guid = 覆盖命中该轨；覆盖为空或未知 guid 时回落第一条带 guid 的真实轨
  //                            （与 `EffectiveOption` 的回落一致，避免面板零勾选）。
  // 空 guid 的畸形轨不参与回落（跳过取第一条有 guid 的轨；全空 guid 按关闭处理），
  // 否则会出现「面板勾选为 -1、标签却取到 front() 语言名」的各视图不一致。
  std::string EffectiveSubtitleChoice(std::string const& raw) const
  {
    const std::string* firstReal = nullptr;
    for (const auto& option : m_streams.subtitleOptions)
    {
      if (!option.guid.empty())
      {
        firstReal = &option.guid;
        break;
      }
    }
    if (!firstReal) return kCloseSubtitleGuid;
    if (raw == kCloseSubtitleGuid) return raw;
    if (SubtitleIndexForGuid(raw) >= 0) return raw;
    return *firstReal;
  }

  // 作为当前显示/勾选/起播依据的选择：覆盖（本屏镜像）或详情条目覆盖（剧集回落的来源）。
  std::string EffectiveSubtitleChoice() const
  {
    return EffectiveSubtitleChoice(m_subtitleChoice);
  }

  bool SubtitleClosed() const { return EffectiveSubtitleChoice() == kCloseSubtitleGuid; }

  int SubtitleIndexForGuid(std::string const& guid) const
  {
    if (guid.empty() || guid == kCloseSubtitleGuid) return -1;
    for (size_t i = 0; i < m_streams.subtitleOptions.size(); ++i)
      if (m_streams.subtitleOptions[i].guid == guid) return static_cast<int>(i);
    return -1;
  }

  int SubtitleSelectedIndex() const
  {
    const std::string choice = EffectiveSubtitleChoice();
    return choice.empty() ? -1 : SubtitleIndexForGuid(choice);
  }

  // 本次会话内的进度覆盖：播放页退出/上报时写入，优先级高于服务端 `item/{guid}`。
  void ApplyProgressOverlay(ScreenContext& ctx)
  {
    MediaDetail& detail = m_shared.detail;
    if (detail.guid.empty()) return;
    if (detail.watched)
    {
      detail.watchedSec = 0;
      return;
    }
    const int overlay = ctx.watched.Progress(detail.guid);
    if (overlay >= 0) detail.watchedSec = overlay;
  }

  // 官方每次离开详情页（`T9.y()` 的 `m0==false` 分支）都会重拉 `item/{guid}`，
  // 观察者再用新回包重算按钮文案 —— 「播一半返回，按钮变继续播放」靠的就是这一步。
  // 这里只取进度两个字段，不重跑 Load：轨列表、演职员、滚动位置都不动。
  // 请求序号 `m_resumeSeq`：快速往返时旧刷新回包不能覆盖新回包；回包到达时若会话里
  // 已有更新的进度覆盖，以覆盖为准（旧 GET 可能先于最后一次 play/record 落库返回）。
  void RefreshResumeProgress()
  {
    auto token = m_shared.token;
    const unsigned epoch = m_shared.epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_shared.guid;
    const unsigned seq = ++m_resumeSeq;
    Host().Context().vod.GetItemDetailAsync(
        guid, [this, queue, token, epoch, guid, seq](ApiResult result, MediaDetail detail) {
          queue->Post(0, [this, token, epoch, guid, seq, result, detail = std::move(detail)]() {
            if (!token->alive || epoch != m_shared.epoch || guid != m_shared.guid) return;
            if (seq != m_resumeSeq) return;  // 更旧的刷新回包
            if (!result.transportOk || result.code != 0) return;
            MediaDetail& current = m_shared.detail;
            const IWatchedState& watched = Host().Context().watched;
            current.watched = watched.Resolve(current.guid, detail.watched);
            if (current.watched)
            {
              current.watchedSec = 0;
            }
            else
            {
              const int overlay = watched.Progress(current.guid);
              current.watchedSec = overlay >= 0 ? overlay : detail.watchedSec;
            }
            // 详情接口的 duration 恒为 0（总时长来自 stream/list 的视频流）：
            // 只有回包真的给了非 0 值才覆盖，否则会把 LoadStreams 补好的时长冲回 0。
            if (detail.durationSec > 0) current.durationSec = detail.durationSec;
          });
        });
  }

  void Frame(ScreenContext& ctx, double dtSeconds) override
  {
    // 播放页的已看回包可能晚于用户退出结束页到达：那时本屏已经过完 OnResume，
    // 必须跟着覆盖层的 revision 再校正一次，否则按钮仍按旧进度显示。
    const std::uint64_t watchedRevision = ctx.watched.Revision();
    if (watchedRevision != m_watchedRevision)
    {
      m_watchedRevision = watchedRevision;
      MediaDetail& detail = m_shared.detail;
      detail.watched = ctx.watched.Resolve(detail.guid, detail.watched);
      if (detail.watched)
      {
        detail.watchedSec = 0;
      }
      else
      {
        const int overlay = ctx.watched.Progress(detail.guid);
        if (overlay >= 0) detail.watchedSec = overlay;
      }
    }
    // 字幕选择是会话覆盖层里的另一条状态（不推进 watched revision）：每帧对齐一次，
    // 别处（播放页退出/另一屏）写入后下一帧立即反映。
    SyncSubtitleChoiceFromSession(ctx);
    m_shared.Frame(dtSeconds, Metrics());
    m_pickerScroll.Update(dtSeconds);
    m_streamDialog.Update(dtSeconds);
    // 选择面板是模态层，焦点项要滚进面板视口，不是详情页视口。
    // 用立即落位而不是动画：焦点框由框架统一画在裁剪区外，动画途中行还在视口外，
    // 焦点框会悬空（`EnsureItemVisible` 走的是 `SetTarget`）。
    const std::string& focused = Host().Focus().FocusedId();
    if (focused.rfind("detail-pick-", 0) == 0 && focused != m_lastPickerFocus)
    {
      m_lastPickerFocus = focused;
      const int index = std::atoi(focused.c_str() + 12);
      if (index >= 0)
      {
        const float itemStart = static_cast<float>(index) * kPickerRowH;
        const float itemEnd = itemStart + kPickerRowH;
        float next = m_pickerScroll.offset;
        if (itemStart < next) next = itemStart;
        else if (itemEnd > next + m_pickerScroll.viewportExtent)
          next = itemEnd - m_pickerScroll.viewportExtent;
        m_pickerScroll.SetOffset(next);
      }
    }
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    m_shared.BeginLayout();
    if (m_shared.LayoutLoading()) return;
    if (m_shared.LayoutError([this]() { Reload(); })) return;

    constexpr float pad = detail::tokens::pagePadMovie;

    float y = m_shared.LayoutHead(tm, pad, BuildPlayLabel(m_shared.detail),
                                  [this]() { Play(); }, true);
    y += detail::tokens::buttonToSelectGap;

    // 角标行（官方 `ll_resolutions` 同款）：清晰度 / 动态范围 / 音频格式，高 44、圆角 8、底 #14FFFFFF。
    m_badgeRects.clear();
    m_badgeLabels.clear();
    {
      float bx = pad;
      TextStyle chipStyle = Text(24.0f, style::textTitle);
      auto pushChip = [&](std::wstring label) {
        if (label.empty()) return;
        const float w = std::max(76.0f, tm.MeasureText(label, chipStyle).w + 32.0f);
        m_badgeRects.push_back(Rect{bx, m_shared.typeRect.y, w, 44.0f});
        m_badgeLabels.push_back(std::move(label));
        bx += w + 12.0f;
      };
      if (!m_streams.resolutionType.empty())
        pushChip(Wide(UpperAscii(m_streams.resolutionType)));
      else if (!m_shared.detail.resolutions.empty())
        pushChip(Wide(UpperAscii(m_shared.detail.resolutions.front())));
      // 官方角标写 `HDR`（不是 `HDR10`），杜比视界单独一枚。
      if (m_streams.colorRangeType == "HDR10") pushChip(L"HDR");
      else if (!m_streams.colorRangeType.empty() && m_streams.colorRangeType != "SDR")
        pushChip(Wide(m_streams.colorRangeType));
      if (m_streams.audioType == "DolbyAtmos") pushChip(L"Dolby Atmos");
      else if (m_streams.audioType == "DolbySurround") pushChip(L"Dolby Surround");
      else if (m_streams.audioType == "DTS") pushChip(L"DTS");
      m_badgeEndX = bx;
    }

    // 字幕 / 音频（官方 `ll_select_media`）：标签 28sp，选择框 300×80、圆角 12、上边距 16，
    // 两组之间 80。目前只做展示与焦点，切换面板留到接播放器设置之后。
    const float selectTop = y;
    m_subtitleLabelRect = Rect{pad, selectTop, 300.0f, 40.0f};
    m_subtitleBoxRect = Rect{pad, selectTop + 44.0f, 300.0f, 80.0f};
    const float audioX = pad + 300.0f + 80.0f;
    m_audioLabelRect = Rect{audioX, selectTop, 300.0f, 40.0f};
    m_audioBoxRect = Rect{audioX, selectTop + 44.0f, 300.0f, 80.0f};
    m_shared.AddFocus("detail-subtitle", m_subtitleBoxRect, [this]() { OpenPicker(1); }, -1.0f);
    m_shared.AddFocus("detail-audio", m_audioBoxRect, [this]() { OpenPicker(2); }, -1.0f);
    y = selectTop + 44.0f + 80.0f + 70.0f;

    // 官方 `dialog_select_subtitle_stream.xml`：居中 520 宽面板，行 = 勾选 32 + 12 +
    // 名称 26sp + 描述 24sp，行内边距 24/12。根布局 paddingTop/Bottom 130dp 把面板高
    // 限制在 820，列表超出后在内部滚动 —— 蜘蛛侠这类 30 条字幕的片子必须靠它，
    // 否则面板撑到 2760 高、顶部行被屏幕裁掉且焦点永远看不见。
    m_pickerRects.clear();
    m_pickerListRect = Rect{};
    if (m_picker != 0)
    {
      const auto& options =
          (m_picker == 1) ? m_streams.subtitleOptions : m_streams.audioOptions;
      const float rowH = kPickerRowH;
      const float headerH = 59.0f + 8.0f;
      // 官方 `C2107qN.h0()` 的列表构造（C2107qN.java:365-370）：先插「关闭项」
      // （CLOSE_SUBTITLE_RECORD_GUID / close_subtitle），再插分组标题项（isTitle），
      // 然后 addAll(subtitleData)。「关闭」无条件在第一位，与有没有真实轨无关；
      // 没有真实轨时也不插分组标题项。音频没有「关闭」概念（官方 `j0()` 直接是 audioData）。
      const bool hasCloseItem = (m_picker == 1);
      const size_t rowCount = options.size() + (hasCloseItem ? 1 : 0);
      const float contentH = static_cast<float>(rowCount) * rowH;
      const float listH = std::min(contentH, kDesignHeight - 260.0f - headerH);
      const float panelH = headerH + listH + 12.0f;
      m_pickerRect = Rect{(kDesignWidth - 520.0f) * 0.5f, (1080.0f - panelH) * 0.5f, 520.0f,
                          panelH};
      m_pickerListRect = Rect{m_pickerRect.x + 40.0f, m_pickerRect.y + headerH,
                              m_pickerRect.w - 80.0f, listH};
      m_pickerScroll.SetExtents(listH, contentH);
      for (size_t i = 0; i < rowCount; ++i)
      {
        const float contentY = static_cast<float>(i) * rowH;
        const Rect rect{m_pickerListRect.x, m_pickerListRect.y + contentY - m_pickerScroll.offset,
                        m_pickerListRect.w, rowH};
        m_pickerRects.push_back(rect);
        const size_t index = i;
        AddFocusModal("detail-pick-" + std::to_string(i), rect,
                      [this, index, hasCloseItem]() {
                        if (hasCloseItem && index == 0)
                        {
                          // 「关闭字幕」= 用哨兵 `_no_display_` 上报（官方
                          // `VideoDataController.CLOSE_SUBTITLE_RECORD_GUID`）。
                          CommitSubtitleChoice(Host().Context(), kCloseSubtitleGuid);
                        }
                        else if (m_picker == 1)
                        {
                          const int optionIndex =
                              static_cast<int>(index) - (hasCloseItem ? 1 : 0);
                          if (optionIndex >= 0 &&
                              optionIndex < static_cast<int>(m_streams.subtitleOptions.size()) &&
                              !m_streams.subtitleOptions[static_cast<size_t>(optionIndex)]
                                   .guid.empty())
                            CommitSubtitleChoice(
                                Host().Context(),
                                m_streams.subtitleOptions[static_cast<size_t>(optionIndex)].guid);
                        }
                        else
                        {
                          m_selectedAudio = static_cast<int>(index);
                          m_userPickedAudio = true;
                        }
                        ClosePicker();
                      },
                      -1.0f);
      }
    }
    y += 44.0f + 80.0f + 70.0f;

    // 演职人员（官方 `tv_members` 32sp + `rl_members` 横向列表，`item_actor.xml` 200 宽、
    // 200×200 圆形头像、名字 28sp、角色 24sp；卡片间距 40）。一屏最多放 7 张。
    m_actorTitleRect = Rect{};
    m_actorRects.clear();
    if (!m_actors.empty())
    {
      m_actorTitleRect = Rect{pad, y, 400.0f, 44.0f};
      y += 44.0f + 24.0f;
      const size_t maxVisible = 7;
      for (size_t i = 0; i < m_actors.size() && i < maxVisible; ++i)
      {
        const Rect card{pad + static_cast<float>(i) * 240.0f, y, 200.0f, 292.0f};
        m_actorRects.push_back(card);
        const std::string id = "detail-actor-" + m_actors[i].guid;
        const size_t index = i;
        m_shared.AddFocus(id, card, [this, index]() { OpenPerson(static_cast<int>(index)); },
                          -1.0f);
      }
      y += 292.0f + 26.0f;
    }

    // 文件信息（官方 `FileInfoView`）与播放信息卡：标题 32sp，正文 26sp。
    m_fileTitleRect = Rect{pad, y, 400.0f, 44.0f};
    y += 44.0f + 24.0f;
    m_fileRows.clear();
    for (int i = 0; i < 4; ++i)
      m_fileRows.push_back(Rect{pad, y + static_cast<float>(i) * 52.0f, 1760.0f, 44.0f});
    y += 4.0f * 52.0f + 44.0f;

    m_playInfoTitleRect = Rect{pad, y, 400.0f, 44.0f};
    y += 44.0f + 24.0f;
    m_playInfoRect = Rect{pad, y, 1760.0f, 124.0f};
    m_playInfoMoreRect = Rect{m_playInfoRect.Right() - 24.0f - 200.0f,
                              m_playInfoRect.y + 42.0f, 200.0f, 40.0f};
    m_shared.AddFocus("detail-play-info-more", m_playInfoMoreRect,
                      [this]() { OpenStreamDialog(); }, -1.0f);
    y += 124.0f + 26.0f;

    m_shared.page.Mark(y);
    m_shared.LayoutProfileModal(tm);
    // 「查看全部」弹窗（官方 MediaStreamDialog）：模态层全屏条目接住方向键/B，内容由
    // 弹窗自己画（没有可聚焦行，方向键直接滚动列表）。
    if (m_streamDialog.IsOpen())
    {
      m_streamDialog.Layout(tm, m_streams, [this](std::string const& code) { return LangName(code); });
      Host().Focus().AddModal(streamDialogFocusId(), Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight},
                              true, []() {}, {}, -1.0f);
    }
    m_shared.page.End();
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    if (m_shared.DrawStates(dc)) return;

    // 页面内容裁剪到滚动视口（官方 `TrBoxScrollView` 的等价物）。
    m_shared.page.PushClip(rf);

    m_shared.DrawHead(dc, [this](IDrawContext& d, Rect const& row) {
      for (size_t i = 0; i < m_badgeRects.size() && i < m_badgeLabels.size(); ++i)
      {
        d.FillRoundedRect(m_badgeRects[i], size::radiusChip, style::fillFill2);
        TextStyle chip = Text(24.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Middle);
        d.DrawText(m_badgeLabels[i], m_badgeRects[i], chip);
      }
      const std::wstring kind = BuildDetailTypeLabel(m_shared.detail);
      if (!kind.empty())
      {
        TextStyle chip = Text(24.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Middle);
        d.DrawText(L"/   " + kind, Rect{m_badgeEndX + 4.0f, row.y, 400.0f, 44.0f}, chip);
      }
    });
    if (!m_actors.empty() && m_actorTitleRect.w > 0.0f)
    {
      TextStyle sectionTitle =
          Text(32.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(L"演职人员", m_actorTitleRect, sectionTitle);
      for (size_t i = 0; i < m_actorRects.size() && i < m_actors.size(); ++i)
      {
        const Rect& card = m_actorRects[i];
        const Rect avatar{card.x, card.y, 200.0f, 200.0f};
        const bool focused = Host().Focus().IsFocused("detail-actor-" + m_actors[i].guid);
        auto found = m_avatars.find(m_actors[i].avatarUrl);
        DrawCover(dc, found == m_avatars.end() ? nullptr : found->second, avatar, 100.0f,
                  style::bgPlaceholder);
        if (focused) dc.StrokeRoundedRect(avatar, 100.0f, 3.0f, style::borderBorder4);
        TextStyle name = Text(28.0f, focused ? style::textTitle : color::textProse, 400.0f,
                              HAlign::Center, VAlign::Top);
        dc.DrawText(Wide(m_actors[i].name),
                    Rect{card.x, avatar.Bottom() + 12.0f, 200.0f, 40.0f}, name);
        if (!m_actors[i].role.empty())
        {
          TextStyle role = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top);
          dc.DrawText(Wide(m_actors[i].role),
                      Rect{card.x, avatar.Bottom() + 52.0f, 200.0f, 34.0f}, role);
        }
      }
    }

    // 字幕 / 音频下拉（官方 `bg_detail_video_selector`：圆角 12、底色 `fill_fill_2`）
    TextStyle label = Text(28.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(L"字幕", m_subtitleLabelRect, label);
    dc.DrawText(L"音频", m_audioLabelRect, label);
    DrawSelector(dc, m_subtitleBoxRect, SubtitleLabel(), "detail-subtitle");
    DrawSelector(dc, m_audioBoxRect, AudioLabel(), "detail-audio");

    // 文件信息 + 播放信息卡（官方 `FileInfoView` / `VideoInfoView`）
    TextStyle infoTitle =
        Text(32.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
    if (!m_streams.filePath.empty())
    {
      dc.DrawText(L"文件信息", m_fileTitleRect, infoTitle);
      TextStyle key = Text(26.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Middle);
      TextStyle value = Text(26.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Middle);
      static wchar_t const* keys[4] = {L"文件位置：", L"文件大小：", L"文件创建日期：",
                                       L"添加日期："};
      std::wstring values[4] = {Wide(m_streams.filePath), FmtSize(m_streams.fileSize),
                                FmtDate(m_streams.fileCreatedMs), FmtDate(m_streams.addedMs)};
      for (size_t i = 0; i < m_fileRows.size() && i < 4; ++i)
      {
        dc.DrawText(keys[i], m_fileRows[i], key);
        dc.DrawText(values[i],
                    Rect{m_fileRows[i].x + 180.0f, m_fileRows[i].y, m_fileRows[i].w - 180.0f,
                         m_fileRows[i].h},
                    value);
      }
    }
    if (!m_streams.videoCodec.empty())
    {
      dc.DrawText(L"播放信息", m_playInfoTitleRect, infoTitle);
      dc.FillRoundedRect(m_playInfoRect, 12.0f, style::fillFill2);
      const float colW = m_playInfoRect.w / 3.0f;
      TextStyle colTitle = Text(24.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Top);
      TextStyle colValue = Text(26.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Top);
      const wchar_t* titles[3] = {L"视频", L"音频", L"字幕"};
      std::wstring texts[3] = {VideoSummary(), AudioSummary(), SubtitleSummary()};
      for (int i = 0; i < 3; ++i)
      {
        const Rect cell{m_playInfoRect.x + 24.0f + static_cast<float>(i) * colW,
                        m_playInfoRect.y + 16.0f, colW - 32.0f, 34.0f};
        dc.DrawText(titles[i], cell, colTitle);
        dc.DrawText(texts[i], Rect{cell.x, cell.y + 38.0f, cell.w, 40.0f}, colValue);
      }
      {
        const bool moreFocused = Host().Focus().IsFocused("detail-play-info-more");
        TextStyle more = Text(26.0f, moreFocused ? style::textTitle : style::textDesc, 400.0f,
                              HAlign::Right, VAlign::Middle);
        dc.DrawText(L"查看全部  →", m_playInfoMoreRect, more);
      }
    }

    m_shared.page.PopClip(rf);

    if (m_picker != 0 && !m_pickerRects.empty())
    {
      dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight},
                  Color::FromBytes(0x00, 0x00, 0x00, 0x99));
      dc.FillRoundedRect(m_pickerRect, 30.0f, style::popBg);
      dc.StrokeRoundedRect(m_pickerRect, 30.0f, 1.0f, Color::FromBytes(0xFF, 0xFF, 0xFF, 0x26));
      TextStyle title = Text(24.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(m_picker == 1 ? L"字幕" : L"音频",
                  Rect{m_pickerRect.x + 107.0f, m_pickerRect.y, 346.0f, 59.0f}, title);
      const auto& options =
          (m_picker == 1) ? m_streams.subtitleOptions : m_streams.audioOptions;
      const int selectedIndex = (m_picker == 1) ? SubtitleSelectedIndex() : m_selectedAudio;
      // 列表超出面板时内部滚动（官方 `TrBoxListRecyclerView`），必须裁剪，
      // 否则行会画到面板外、盖住标题和背景。
      dc.PushClip(m_pickerListRect);
      const bool hasCloseItem = (m_picker == 1);
      const bool subtitleClosed = SubtitleClosed();
      // 「关闭字幕」固定第一行（官方 `h0()` 同）。有真实轨时也照画。
      if (hasCloseItem)
      {
        const Rect& row = m_pickerRects.front();
        const bool focused = Host().Focus().IsFocused("detail-pick-0");
        if (focused) dc.FillRoundedRect(row, 12.0f, style::bgTabFocus);
        const Color ink = focused ? style::textTitleFix : style::textTitle;
        if (subtitleClosed)
        {
          IconStyle check;
          check.size = 32.0f;
          check.color = ink;
          dc.DrawIcon(kIconCheck, Rect{row.x + 24.0f, row.y + 30.0f, 32.0f, 32.0f}, check);
        }
        TextStyle name = Text(26.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
        dc.DrawText(L"关闭字幕",
                    Rect{row.x + 68.0f, row.y + 12.0f, row.w - 92.0f, 44.0f}, name);
      }
      const size_t rowOffset = hasCloseItem ? 1 : 0;
      for (size_t i = 0; i < options.size() && i + rowOffset < m_pickerRects.size(); ++i)
      {
        const Rect& row = m_pickerRects[i + rowOffset];
        const bool focused =
            Host().Focus().IsFocused("detail-pick-" + std::to_string(i + rowOffset));
        if (focused) dc.FillRoundedRect(row, 12.0f, style::bgTabFocus);
        const Color ink = focused ? style::textTitleFix : style::textTitle;
        // 「关闭字幕」标志只属于字幕面板：音频面板共用这段渲染，若也受它门控，
        // 关过字幕再开音频面板就一条勾都没有（看不出当前音轨）。
        const bool active =
            (m_picker != 1 || !subtitleClosed) && (static_cast<int>(i) == selectedIndex);
        if (active)
        {
          IconStyle check;
          check.size = 32.0f;
          check.color = ink;
          dc.DrawIcon(kIconCheck, Rect{row.x + 24.0f, row.y + 30.0f, 32.0f, 32.0f}, check);
        }
        TextStyle name = Text(26.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
        dc.DrawText(PickerRowTitle(options[i], m_picker == 1),
                    Rect{row.x + 68.0f, row.y + 12.0f, row.w - 92.0f, 44.0f}, name);
        TextStyle desc = Text(24.0f, focused ? style::textDescFix : style::textDesc, 400.0f,
                              HAlign::Left, VAlign::Middle);
        dc.DrawText(PickerRowDesc(options[i], m_picker == 1),
                    Rect{row.x + 68.0f, row.y + 56.0f, row.w - 92.0f, 36.0f}, desc);
      }
      dc.PopClip();
    }

    // 弹窗画在整页之上（官方是独立 Dialog 窗口，盖住底页与底页焦点态）。
    m_shared.DrawProfileModal(dc, rf);
    m_streamDialog.Draw(dc);
  }

  std::string DebugState() const override
  {
    // pickerChecks：当前弹出面板里「带勾」的行数。渲染逻辑与这里用同一个条件，
    // 自测靠它断言选中态（评审 P0-2 的回归用例）。
    int pickerChecks = 0;
    if (m_picker != 0)
    {
      const auto& options =
          (m_picker == 1) ? m_streams.subtitleOptions : m_streams.audioOptions;
      const int selectedIndex = (m_picker == 1) ? SubtitleSelectedIndex() : m_selectedAudio;
      const bool closeChecked = (m_picker == 1) && SubtitleClosed();
      if (closeChecked) ++pickerChecks;
      for (size_t i = 0; i < options.size(); ++i)
      {
        const bool active =
            (m_picker != 1 || !SubtitleClosed()) && (static_cast<int>(i) == selectedIndex);
        if (active) ++pickerChecks;
      }
    }
    return m_shared.StateText() + " seasons=0 episodes=0" +
           " error=" + (m_shared.error.empty() ? "0" : "1") +
           " picker=" + std::to_string(m_picker) +
           " pickerChecks=" + std::to_string(pickerChecks) +
           " subclosed=" + (SubtitleClosed() ? "1" : "0") +
           " subsummary=" + Narrow(SubtitleSummary()) +
           // 主按钮文案（「播放 / 继续播放 / 第 N 集」）：自测据此断言续播判据。
           " playLabel=" + Narrow(BuildPlayLabel(m_shared.detail)) +
           " " + m_streamDialog.StateText() +
           " streamtext=" + m_streamDialog.DebugText();
  }

private:
  // 本页的滚动参数：官方 `fragment_movie.xml:5` root padding=80dp，滚动容器无额外 padding。
  static PageScrollMetrics Metrics()
  {
    PageScrollMetrics metrics;
    metrics.padTop = detail::tokens::pagePadMovie;
    metrics.padBottom = detail::tokens::bottomInsetMovie;
    metrics.viewportInset = 0.0f;
    metrics.focusFraction = detail::tokens::focusFraction;
    return metrics;
  }

  void AddFocusModal(std::string const& id, Rect const& rect, std::function<void()> activate,
                     float radius)
  {
    // 选择面板固定在屏幕中央，不参与详情页的滚动可见性计算。
    Host().Focus().AddModal(id, rect, true, std::move(activate), {}, radius);
  }

  void OpenPicker(int kind)
  {
    m_picker = kind;
    // 每次打开都从顶部开始，再把焦点项滚进视口（Focus 的 pending 在下一帧落下）。
    // 必须清 `m_lastPickerFocus`：重开时焦点 id 往往与上次相同，不清就跳过滚动那一步。
    m_pickerScroll = ScrollModel{};
    m_lastPickerFocus.clear();
    Host().Focus().PushModal(kind == 1 ? "detail-subtitle-picker" : "detail-audio-picker");
    // 官方打开选择面板时焦点在当前选中项；字幕列表第 0 项固定是「关闭字幕」，
    // 所以真实轨下标要 +1。选项还没注册时由 pending 在下一帧落下。
    if (kind == 1)
    {
      const int selected = SubtitleSelectedIndex();
      Host().Focus().SetFocusById(SubtitleClosed() ? "detail-pick-0"
                                                   : "detail-pick-" + std::to_string(selected + 1));
    }
    else
    {
      const int selected = m_selectedAudio;
      if (selected >= 0) Host().Focus().SetFocusById("detail-pick-" + std::to_string(selected));
    }
  }

  void ClosePicker()
  {
    if (m_picker == 0) return;
    m_picker = 0;
    Host().Focus().PopModal();
  }

  static std::string streamDialogFocusId() { return detail::StreamDialog::kFocusId; }

  // 「查看全部」：官方 `VideoInfoView.dispatchKeyEvent` 按 A 弹 `MediaStreamDialog`，数据是
  // 已加载的 `MediaStreams` 全量流（不重复请求）。模态层打开后方向键只滚弹窗（官方
  // 上下 = listView.o0(0, ±100)），B 只关弹窗。
  void OpenStreamDialog()
  {
    if (m_streamDialog.IsOpen()) return;
    if (m_streams.videoStreams.empty() && m_streams.audioStreams.empty() &&
        m_streams.subtitleStreams.empty())
      return;
    m_streamDialog.Open();
    Host().Focus().PushModal(detail::StreamDialog::kModalId);
  }

  void CloseStreamDialog()
  {
    if (!m_streamDialog.IsOpen()) return;
    m_streamDialog.Close();
    Host().Focus().PopModal();
  }

  static std::string UpperAscii(std::string value)
  {
    for (auto& ch : value)
      if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    return value;
  }

  bool OnBack(ScreenContext&) override
  {
    // 简介弹窗 / 「查看全部」/ 字幕音频面板打开时，B 只关弹层，不退出详情页。
    if (m_shared.HandleBack()) return true;
    if (m_streamDialog.IsOpen())
    {
      CloseStreamDialog();
      return true;
    }
    if (m_picker != 0)
    {
      ClosePicker();
      return true;
    }
    return false;
  }

  // 方向键：简介弹窗打开时全部转给弹窗（上下滚弹窗、不动底页）；面板打开时留给面板；
  // 否则焦点到边缘后页面继续滚（官方 `TrBoxScrollView`）。
  bool OnInput(ScreenContext&, InputEvent const& ev) override
  {
    if (m_shared.profile.IsOpen()) return m_shared.profile.OnDirection(ev);
    if (m_streamDialog.IsOpen()) return m_streamDialog.OnDirection(ev);
    if (m_picker != 0) return false;
    return m_shared.page.OnDirection(ev, Host().Focus());
  }

  void DrawSelector(IDrawContext& dc, Rect const& rect, std::wstring const& text,
                    std::string const& focusId)
  {
    const bool focused = Host().Focus().IsFocused(focusId);
    dc.FillRoundedRect(rect, 12.0f, focused ? style::fillFill3 : style::fillFill2);
    TextStyle label = Text(28.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(text, Rect{rect.x + 24.0f, rect.y, rect.w - 80.0f, rect.h}, label);
    IconStyle arrow;
    arrow.size = 24.0f;
    arrow.color = color::textProse;
    dc.DrawIcon(kIconArrowDown, Rect{rect.Right() - 24.0f - 24.0f, rect.y + (rect.h - 24.0f) * 0.5f,
                                     24.0f, 24.0f},
                arrow);
  }

  // ISO639-2 → 中文（服务端语言表优先，官方 `iso6392`/`iso6391` 同源；表没到或没命中时
  // 只覆盖常见语种，其余原样显示）。
  // 「未知」的判定照官方 `Wk0.L`：空 / `und` / `N/A` / `zz-unknow` 都算未知。
  static bool IsUnknownLanguage(std::string const& code)
  {
    if (code.empty() || code == "und" || code == "zz-unknow") return true;
    return UpperAscii(code) == "N/A";
  }

  std::wstring LangName(std::string code) const
  {
    if (IsUnknownLanguage(code)) return L"未知";
    if (!m_langNames.empty())
    {
      auto found = m_langNames.find(code);
      if (found != m_langNames.end() && !found->second.empty()) return Wide(found->second);
    }
    if (code == "chi" || code == "zho" || code == "zh") return L"中文";
    if (code == "eng" || code == "en") return L"英语";
    if (code == "jpn" || code == "ja") return L"日语";
    if (code == "kor" || code == "ko") return L"韩语";
    if (code == "fra" || code == "fre" || code == "fr") return L"法语";
    if (code == "deu" || code == "ger" || code == "de") return L"德语";
    if (code == "spa" || code == "es") return L"西班牙语";
    if (code == "rus" || code == "ru") return L"俄语";
    return Wide(UpperAscii(code));
  }

  // 详情页下拉的行文本（官方 `VZ.java` 的 `j()` / 字幕分支，与播放页 `CS.java` 拼法不同）：
  //   · 标题：语言中文名 + 「 - 外挂」（仅字幕外挂）+ 「 - 默认」（is_default）——
  //     详情页是「 - 默认」（`default_text`=「默认」），播放页才是「 (默认)」。
  //   · 副标题：字幕 = `FORMAT大写 + " " + title`；音频 = `CODEC大写 + " " + 声道布局大写 + " " + title`。
  // 语言名一律走服务端语言表（`LangName`），不直接拿 `option.label`（那是原始码 vie/tur/tha）。
  std::wstring PickerRowTitle(StreamOption const& o, bool subtitle) const
  {
    std::wstring name = LangName(o.languageName);
    // 官方 `Wk0.L()`：language 为空/und 时显示「未知」——`LangName` 已处理，这里只防空串。
    if (name.empty()) name = L"未知";
    if (subtitle && o.isExternal) name += L" - 外挂";
    if (o.isDefault) name += L" - 默认";
    return name;
  }

  std::wstring PickerRowDesc(StreamOption const& o, bool subtitle) const
  {
    // 官方 `Q6.y0` 过滤 null 再用空格 join；这里用空串即等价（空串不 join）。
    std::wstring out;
    auto append = [&out](std::wstring const& part) {
      if (part.empty()) return;
      if (!out.empty()) out += L" ";
      out += part;
    };
    if (subtitle)
    {
      append(Wide(UpperAscii(o.detail)));  // 字幕 `format`（或退回 codec）
    }
    else
    {
      append(Wide(UpperAscii(o.codecName)));
      append(Wide(UpperAscii(o.channelLayout)));
    }
    append(Wide(o.title));
    return out;
  }

  // 选择框里的文字（官方 `C2107qN.l0` / `j0`）：只放语言名，未知时是「未知字幕」/「未知音频」，
  // 与下拉行里的「未知」不是同一个串，别合并。「关闭字幕」也是可选状态：官方 `h0()` 的列表
  // 永远把「关闭」插在第一位，选中后 `MoviesViewModel.z` 就是它，服务端 0 条字幕时同样如此。
  // 用当前生效项（`EffectiveOption`，与面板勾选、上报给 play/info 的 guid 同一判定），
  // 用户换轨后框上要立刻反映，不能一直显示服务端默认轨的 `m_streams.*Language`。
  std::wstring SubtitleLabel() const
  {
    if (SubtitleClosed()) return L"关闭字幕";
    StreamOption const* option =
        EffectiveOption(m_streams.subtitleOptions, SubtitleSelectedIndex());
    const std::string code = option ? option->languageName : std::string();
    if (code.empty()) return L"关闭字幕";
    if (IsUnknownLanguage(code)) return L"未知字幕";
    return LangName(code);
  }

  std::wstring AudioLabel() const
  {
    StreamOption const* option = EffectiveOption(m_streams.audioOptions, m_selectedAudio);
    const std::string code = option ? option->languageName : m_streams.audioLanguage;
    if (IsUnknownLanguage(code)) return L"未知音频";
    return LangName(code);
  }

  std::wstring VideoSummary() const
  {
    std::wstring out = Wide(UpperAscii(m_streams.resolutionType));
    if (!m_streams.videoCodec.empty())
    {
      if (!out.empty()) out += L" ";
      out += Wide(UpperAscii(m_streams.videoCodec));
    }
    if (m_streams.videoBps > 0)
    {
      wchar_t buffer[32] = {};
      swprintf_s(buffer, L" %.2f Mbps", static_cast<double>(m_streams.videoBps) / 1000000.0);
      out += buffer;
    }
    if (m_streams.videoBitDepth > 0)
      out += L" · " + std::to_wstring(m_streams.videoBitDepth) + L" bit";
    return out;
  }

  // 播放信息卡（官方 `VideoInfoView`）：语言名 + 编解码 + 类型，未知时语言段是
  // 「未知音频」/「未知字幕」（与选择框同一份文案）。
  std::wstring AudioSummary() const
  {
    // 语言与编码都取生效项，理由同 `SubtitleSummary`。
    StreamOption const* option = EffectiveOption(m_streams.audioOptions, m_selectedAudio);
    const std::string codec = option ? option->codecName : m_streams.audioCodec;
    if (codec.empty()) return L"无";
    std::wstring out = AudioLabel() + L" " + Wide(UpperAscii(codec));
    if (!m_streams.audioType.empty()) out += L" " + Wide(UpperAscii(m_streams.audioType));
    if (m_streams.audioSampleRate > 0)
      out += L" · " + std::to_wstring(m_streams.audioSampleRate) + L" Hz";
    return out;
  }

  std::wstring SubtitleSummary() const
  {
    // 关闭字幕时编码名已无意义（用户看不到字幕），不再拼首轨 codec；完全没有字幕轨
    // 时保持原来的「无」。
    if (SubtitleClosed() && (!m_streams.subtitleOptions.empty() || !m_streams.subtitleCodec.empty()))
      return L"关闭字幕";
    // 编码名也取生效项：否则换轨后会出现「荷兰语 · subrip」这种半新半旧的组合。
    StreamOption const* option =
        EffectiveOption(m_streams.subtitleOptions, SubtitleSelectedIndex());
    const std::string codec = option ? option->codecName : m_streams.subtitleCodec;
    if (codec.empty()) return L"无";
    return SubtitleLabel() + L" " + Wide(UpperAscii(codec));
  }

  static std::wstring FmtSize(int64_t bytes)
  {
    if (bytes <= 0) return L"-";
    const double gb = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
    wchar_t buffer[64] = {};
    swprintf_s(buffer, L"%.2f GB", gb);
    return buffer;
  }

  // 毫秒时间戳 → `2026/11/27 12:20`（本地时区，与官方 `FileInfoView` 一致）。
  static std::wstring FmtDate(int64_t ms)
  {
    if (ms <= 0) return L"-";
    const time_t seconds = static_cast<time_t>(ms / 1000);
    tm local{};
    if (localtime_s(&local, &seconds) != 0) return L"-";
    wchar_t buffer[64] = {};
    swprintf_s(buffer, L"%04d/%02d/%02d %02d:%02d", local.tm_year + 1900, local.tm_mon + 1,
               local.tm_mday, local.tm_hour, local.tm_min);
    return buffer;
  }

  void LoadStreams(std::string const& mediaGuid = std::string())
  {
    auto token = m_shared.token;
    const unsigned epoch = m_shared.epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_shared.guid;
    // 【竞态守卫】本页有两条加载线：进页面的预拉（`mediaGuid` 为空 = 服务端按首个视频流，
    // 可能未过滤）与 play/info 回包后按 `media_guid` 的重拉。两句回包谁先到不定，
    // 未过滤的那份晚到就会把已过滤的列表覆盖回去 —— 即「字幕两两重复」。
    // 用调用序号收口：只接受比已落地更新的那一次，旧请求晚到直接丢。
    const unsigned seq = ++m_streamsSeq;
    Host().Context().vod.GetMediaStreamsForMediaAsync(
        guid, mediaGuid,
        [this, queue, token, epoch, guid, seq](ApiResult result, MediaStreams streams) {
          queue->Post(0, [this, token, epoch, guid, seq, result,
                          streams = std::move(streams)]() {
            if (!token->alive || epoch != m_shared.epoch || guid != m_shared.guid) return;
            if (!result.transportOk || result.code != 0) return;
            if (seq <= m_streamsAcceptedSeq) return;  // 更旧的一次，丢弃
            m_streamsAcceptedSeq = seq;
            m_streams = std::move(streams);
            m_streamDialog.Invalidate();
            // 官方 `C2107qN.java:408`：详情接口 `item/{guid}` 的 `duration` 是 0，
            // 用视频流时长覆盖它，`C2638wb0.e()` 的续播判据才拿得到总时长。
            if (m_streams.videoDurationSec > 0)
              m_shared.detail.durationSec = m_streams.videoDurationSec;
            FnTv::Log("UI 详情：流信息 视频=%s 音频=%d 字幕=%d（seq=%u media=%s）",
                      m_streams.videoCodec.c_str(), m_streams.audioCount,
                      m_streams.subtitleCount, seq, m_streams.mediaGuid.c_str());
            // 轨列表可能晚于 play/info 到达：到了再尝试用记忆值种覆盖（未知 guid 不种）。
            SeedSubtitleChoiceFromMemory(Host().Context(), m_rememberedSubtitleGuid);
            ApplyRememberedSelection();
          });
        });
  }

  // 把 `play/info` 记住的音轨 guid 落成面板下标。两条异步线（play/info 与 stream/list）
  // 到齐才执行一次；用户手动选过（`m_userPickedAudio`）就不再覆盖。
  // 字幕不走这里：字幕选择由会话覆盖层统一承载（见 `SyncSubtitleChoiceFromSession`）。
  void ApplyRememberedSelection()
  {
    if (!m_userPickedAudio && m_selectedAudio < 0 && !m_rememberedAudioGuid.empty())
    {
      for (size_t i = 0; i < m_streams.audioOptions.size(); ++i)
        if (m_streams.audioOptions[i].guid == m_rememberedAudioGuid)
        {
          m_selectedAudio = static_cast<int>(i);
          break;
        }
    }
  }

  // 详情页的当前音轨/字幕来自 `play/info`，不是 `stream/list`。
  //
  // 实测（2026-12-05，直接调 /v/api/v1）：
  //   · `/item/{guid}` 不返回任何 `*_guid` 字段（38 个 key 里没有 subtitle_guid）；
  //   · `stream/list` 的 `is_default=1` 是文件内的默认轨（这部片是 eng），与用户选择无关；
  //   · `play/info {item_guid}` 返回的 `subtitle_guid` 才是服务端记住的用户选择
  //     （先 `play/record` 上报 chi，再查就回 chi；上报 bul 就回 bul）。
  // 官方详情页因此用 5 个空 guid 调 `play/info`（`Yh0.F(guid)` → `C2019pL`，
  // `Yh0.java:113`），拿到 `PlayInfoModel` 后由 `C2107qN.h0()` 解析出 `MoviesViewModel.A/y/z`。
  // 只读 `stream/list` 的 is_default 会让详情页永远显示文件默认轨（eng），进片也按 eng 起播
  // ——「详情页选中文、进片变英文」的根因。
  void LoadRememberedStreams()
  {
    auto token = m_shared.token;
    const unsigned epoch = m_shared.epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_shared.guid;
    ui::PlayInfoRequest request;
    request.itemGuid = guid;  // 其余 4 个留空 = 让服务端用它记住的值（官方同）
    Host().Context().vod.GetPlayUrlAsync(
        request, [this, queue, token, epoch, guid](ApiResult result, PlayUrl play) {
          queue->Post(0, [this, token, epoch, guid, result, play = std::move(play)]() {
            if (!token->alive || epoch != m_shared.epoch || guid != m_shared.guid) return;
            if (!result.transportOk || result.code != 0) return;
            m_rememberedAudioGuid = play.audioGuid;
            // 会话字幕覆盖为空时才用服务端记忆做种子：覆盖（播放页退出写入 / 本页手选）
            // 已经存在时它才是权威，旧记忆不能盖回去（issue #56）。记忆值先存下，
            // 轨列表若还没到，等 `LoadStreams` 回包后再试（见 `SeedSubtitleChoiceFromMemory`）。
            m_rememberedSubtitleGuid = play.subtitleGuid;
            SeedSubtitleChoiceFromMemory(Host().Context(), m_rememberedSubtitleGuid);
            m_rememberedMediaGuid = play.mediaGuid;
            // 记忆的媒体文件可能与预拉时假设的不同：重拉一次按该文件过滤的轨列表。
            if (!play.mediaGuid.empty() && play.mediaGuid != m_streams.mediaGuid)
              LoadStreams(play.mediaGuid);
            ApplyRememberedSelection();
            FnTv::Log("UI 详情：play/info 记住的轨 音频=%s 字幕=%s",
                      m_rememberedAudioGuid.c_str(),
                      Host().Context().watched.SubtitleChoice(guid).c_str());
          });
        });
  }

  void SeedSubtitleChoiceFromMemory(ScreenContext& ctx, std::string const& remembered)
  {
    if (remembered.empty() || m_shared.guid.empty()) return;
    if (!ctx.watched.SubtitleChoice(m_shared.guid).empty()) return;
    // 只种「能落到当前轨上」的值：关闭哨兵，或轨列表里存在的 guid。列表还没到（或
    // 条目不完整）时先不种，等 `LoadStreams` 回包后再试一次 —— 否则未知旧 guid
    // 会占住覆盖，详情页显示关闭（空轨）而起播参数却把它原样发出去。
    if (m_streams.subtitleOptions.empty()) return;
    const bool valid = remembered == kCloseSubtitleGuid || SubtitleIndexForGuid(remembered) >= 0;
    if (!valid) return;
    ctx.watched.SetSubtitleChoice(m_shared.guid, remembered);
    SyncSubtitleChoiceFromSession(ctx);
    FnTv::Log("UI 详情：会话字幕覆盖为空，采用 play/info 记忆 %s", remembered.c_str());
  }

  // 服务端记忆的轨 guid（`play/info` 回包）：进页与重试都清掉，两处共用一份复位。
  void ResetRememberedTrackGuids()
  {
    m_rememberedMediaGuid.clear();
    m_rememberedAudioGuid.clear();
    m_rememberedSubtitleGuid.clear();
  }

  // 官方详情页的错误态「重试」：清空本轮数据后重新拉 item（电影页还会补 person/stream）。
  void Reload()
  {
    m_actors.clear();
    m_avatars.clear();
    m_streams = MediaStreams{};
    // 与 `OnEnter` 同口径复位服务端记忆与音频选择（共用同一个函数，避免以后一边加字段
    // 另一边漏掉）：`Reload` 现在只从首屏加载失败的错误态进入（此时这些字段必为空），
    // 但留旧值会让以后新加的调用点在 `LoadStreams` 回包时把旧记忆当作字幕覆盖的种子
    // （`SeedSubtitleChoiceFromMemory`）。
    m_selectedAudio = -1;
    m_userPickedAudio = false;
    ResetRememberedTrackGuids();
    // epoch 已自增，旧回调会在存活检查处丢弃；序号从 0 重起是安全的。
    m_streamsSeq = 0;
    m_streamsAcceptedSeq = 0;
    m_shared.Reload([this](ScreenContext& c) { OnDetailLoaded(c); });
    FnTv::Log("UI 详情：重试 %s", m_shared.guid.c_str());
  }

  // 详情回调（公共层拿到 `item/{guid}` 后调用）：电影页补 person / stream / play/info。
  void OnDetailLoaded(ScreenContext&)
  {
    LoadActors();
    LoadStreams();
    LoadRememberedStreams();
  }

  void LoadActors()
  {
    auto token = m_shared.token;
    const unsigned epoch = m_shared.epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_shared.guid;
    Host().Context().vod.GetActorListAsync(
        guid, [this, queue, token, epoch, guid](ApiResult result,
                                                std::vector<PersonInfo> persons) {
          queue->Post(0, [this, token, epoch, guid, result, persons = std::move(persons)]() {
            if (!token->alive || epoch != m_shared.epoch || guid != m_shared.guid) return;
            if (!result.transportOk || result.code != 0) return;
            m_actors = std::move(persons);
            for (auto const& person : m_actors) RequestAvatar(person.avatarUrl);
            FnTv::Log("UI 详情：演职人员 %zu 人", m_actors.size());
          });
        });
  }

  void RequestAvatar(std::string const& url)
  {
    if (url.empty() || m_avatars.count(url) != 0) return;
    auto token = m_shared.token;
    MessageQueue* queue = &Host().Messages();
    m_avatars[url] = nullptr;
    Host().Context().services.Posters().Request(
        url, 400, 400, [this, queue, token, url](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, token, url, bitmap = std::move(bitmap)]() {
            if (!token->alive) return;
            m_avatars[url] = bitmap;
          });
        });
  }

  void OpenPerson(int index)
  {
    if (index < 0 || index >= static_cast<int>(m_actors.size())) return;
    ScreenParams params;
    params.guid = m_actors[static_cast<size_t>(index)].guid;
    params.title = m_actors[static_cast<size_t>(index)].name;
    Host().Nav().Push("person", std::move(params));
  }

  void Play()
  {
    std::string guid = m_shared.detail.guid;
    std::wstring title = Wide(m_shared.detail.title);
    if (guid.empty()) return;
    ScreenParams params;
    params.guid = guid;
    params.title = Narrow(title);
    AttachStreamChoice(params);
    Host().Nav().Push("player", std::move(params));
  }

  // 详情页当前生效的流带到播放页（官方 `Yh0.x`：`MoviesViewModel.A/y/z` 就是详情页
  // 解析出的 video/audio/subtitle 三个流，`C2107qN.h0()` 里定的；`PlayerActivity.C()`
  // 原样填进 `PlayInfoRequest`）。
  // 字幕选择只有一个来源：会话字幕覆盖（播放页退出写入 / 本页手选 / 覆盖为空时由
  // `play/info` 记忆做种子）。覆盖为空才回落到轨列表第一条。
  // 不拿 `stream/list` 的 `is_default` 当默认：那是文件内默认轨（实测是 eng），
  // 与用户选择无关（见 `LoadRememberedStreams` 的实测记录）。
  // media/video 恒定带上（官方取解析出的那个视频流）。
  void AttachStreamChoice(ScreenParams& params)
  {
    // media_guid 必须带上：服务端只有在请求里同时有 media_guid 时才采纳
    // audio_guid / subtitle_guid（实测，见 `LoadRememberedStreams` 的注释）。
    // 优先用 play/info 回包的（权威），预拉结果兜底。
    const std::string& mediaGuid =
        !m_rememberedMediaGuid.empty() ? m_rememberedMediaGuid : m_streams.mediaGuid;
    if (!mediaGuid.empty()) params.extra.push_back({"media", mediaGuid});
    if (!m_streams.videoGuid.empty()) params.extra.push_back({"video", m_streams.videoGuid});
    const StreamOption* audio = EffectiveOption(m_streams.audioOptions, m_selectedAudio);
    if (audio && !audio->guid.empty()) params.extra.push_back({"audio", audio->guid});
    // 「关闭字幕」用哨兵 `_no_display_` 上报（官方 `CLOSE_SUBTITLE_RECORD_GUID`）。
    // 实测：带齐 media_guid 时服务端会回 `_no_display_`（本次不出字幕），但不写库。
    // 字幕选择只有一个来源：会话字幕覆盖；剧集条目（params.guid 是集 guid）优先用
    // 本集覆盖，没有再回落到详情条目的覆盖。原始覆盖经 `EffectiveSubtitleChoice`
    // 归一：关闭 → 哨兵；命中 → 该轨；为空/未知 guid → 第一条真实轨（与详情页显示一致）。
    const IWatchedState& watched = Host().Context().watched;
    std::string raw = watched.SubtitleChoice(params.guid);
    if (raw.empty()) raw = m_subtitleChoice;
    const std::string choice = EffectiveSubtitleChoice(raw);
    if (choice == kCloseSubtitleGuid)
    {
      // 归一结果是关闭：显式选了关闭，或轨列表有轨但全是无 guid 的畸形轨（详情页显示
      // 关闭，起播也用哨兵，两边一致）。轨列表为空（还没到或确实没有字幕轨）时只有
      // 明确的关闭才上报哨兵，其余不传，交给 `play/info` 回落到服务端记忆（不能把
      // 未知旧 guid 当有效轨发出去，也不能把「还没加载完」误判成关闭）。
      if (raw == kCloseSubtitleGuid || !m_streams.subtitleOptions.empty())
        params.extra.push_back({"subtitle", kCloseSubtitleGuid});
      return;
    }
    if (!choice.empty()) params.extra.push_back({"subtitle", choice});
  }

  // 生效项：下标已定（用户点过，或 `play/info` 记住的 guid 已对上）就用它，
  // 否则取第一条 —— 与 `ApplyRememberedSelection` 的落地规则一致。
  static StreamOption const* EffectiveOption(std::vector<StreamOption> const& options, int selected)
  {
    if (selected >= 0 && selected < static_cast<int>(options.size()))
      return &options[static_cast<size_t>(selected)];
    return options.empty() ? nullptr : &options.front();
  }

  detail::DetailShared m_shared;
  unsigned m_resumeSeq = 0;  // 进度刷新的请求序号（旧回包丢弃）
  std::uint64_t m_watchedRevision = 0;
  std::vector<Rect> m_badgeRects;
  std::vector<std::wstring> m_badgeLabels;
  float m_badgeEndX = 0.0f;
  Rect m_subtitleLabelRect{};
  Rect m_subtitleBoxRect{};
  Rect m_audioLabelRect{};
  Rect m_audioBoxRect{};
  Rect m_fileTitleRect{};
  std::vector<Rect> m_fileRows;
  Rect m_playInfoTitleRect{};
  Rect m_playInfoRect{};
  Rect m_playInfoMoreRect{};
  Rect m_actorTitleRect{};
  std::vector<Rect> m_actorRects;
  std::vector<PersonInfo> m_actors;
  std::map<std::string, std::shared_ptr<IBitmap>> m_avatars;
  MediaStreams m_streams{};
  // 轨列表加载的竞态守卫（见 LoadStreams）：每次加载取一个递增序号，
  // 只接受序号大于已落地的回包，旧请求晚到不会覆盖新结果。
  unsigned m_streamsSeq = 0;
  unsigned m_streamsAcceptedSeq = 0;
  int m_picker = 0;  // 0 关闭 / 1 字幕面板 / 2 音频面板
  Rect m_pickerRect{};
  Rect m_pickerListRect{};
  std::vector<Rect> m_pickerRects;
  // 面板列表的内部滚动（官方 `TrBoxListRecyclerView`）；行数少时不产生偏移。
  ScrollModel m_pickerScroll;
  std::string m_lastPickerFocus;
  int m_selectedAudio = -1;
  // 字幕选择的本地镜像：唯一权威是 `IWatchedState::SubtitleChoice(guid)`，
  // 这里只是每帧/OnResume 从覆盖层同步过来供渲染与 B 键回调读取，不单独增删改。
  // 空串 = 未定（覆盖为空且 `play/info` 记忆还没到），`_no_display_` = 关闭字幕。
  std::string m_subtitleChoice;
  bool m_userPickedAudio = false;
  // `play/info` 回包里的服务端记忆值（官方 `MoviesViewModel.A/y/z` 的来源）。空 = 还没到。
  std::string m_rememberedMediaGuid;
  std::string m_rememberedAudioGuid;
  // play/info 回来的字幕记忆：只作「覆盖为空时」的种子候选，轨列表到了才校验并写入。
  std::string m_rememberedSubtitleGuid;
  // ISO639 码 → 中文名（服务端语言表，官方同源）；空 = 还没拉到，退回内置兜底。
  std::map<std::string, std::string> m_langNames;
  detail::StreamDialog m_streamDialog;
};

UI_REGISTER_SCREEN("detail", DetailScreen, false);

} // namespace
} // namespace ui::screens
