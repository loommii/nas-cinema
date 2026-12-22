// SPDX-License-Identifier: AGPL-3.0-or-later
// 电影 / 电视节目详情的公共层（官方 `T9` + `T9.X`）。
//
// 官方两种页面共用 `T9` 基类：`T9.X` 画信息块（logo 或标题 → IntroduceFlowView 元信息 →
// ProfileView 简介）、`T9` 管数据加载与收藏 / 已看按钮、`BgCoverView` 画背景并按焦点淡化、
// `ProfileDialog` 弹简介。C++ 立即绘制没有 ViewBinding 的视图句柄可交，所以用组合而不是继承：
// 各屏持有一个 `DetailShared`，只写自己的差异段（电影：字幕 / 音轨、演职员、文件与播放信息；
// 电视节目：季数与季卡网格）。
#pragma once

#include "ui/contracts/IDrawContext.h"
#include "ui/framework/Focus.h"
#include "ui/framework/MessageQueue.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/Screen.h"
#include "ui/framework/ScrollablePage.h"
#include "ui/screens/DetailCommon.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/Skeleton.h"
#include "ui/screens/detail/DetailParts.h"
#include "ui/screens/detail/DetailStyle.h"
#include "ui/screens/detail/DetailText.h"

#include "Log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ui::screens::detail
{

struct DetailFocusTarget
{
  std::string id;
  Rect content;
};

// 官方 `TeleplayRootView.dispatchKeyEvent`：findFocus 是 `IconView`（播放 / 收藏 / 已看按钮）
// 或 `RelativeLayout`（ProfileView 简介）时淡入到 1.0（`setGoneBlurImage(true)`），其余可聚焦
// 控件（季卡、演员卡、字幕 / 音轨下拉、查看全部等）淡出到 0.3。`detail-loading` 是骨架屏期间
// 的占位条目、不是真实控件，焦点尚未落到任何控件时也保持 1.0（官方初始 alpha 就是 1.0）。
inline bool BackdropStaysBright(std::string const& focused)
{
  if (focused.empty() || focused == "detail-loading") return true;
  return focused == "detail-play" || focused == "detail-fav" || focused == "detail-watched" ||
         focused == "detail-overview";
}

struct DetailShared
{
  ScreenHost* host = nullptr;

  // 数据与异步守卫（AGENTS.md 规则 11d：存活令牌 + 请求序号）。
  std::shared_ptr<AsyncToken> token;
  unsigned epoch = 0;
  std::string guid;
  MediaDetail detail;
  bool loading = false;
  std::string error;

  // 视图状态。
  ScrollablePage page;
  ProfileDialog profile;
  std::shared_ptr<IBitmap> profileCover;  // 弹窗背景模糊变体（懒加载）
  std::shared_ptr<IBitmap> backdrop;      // 页面背景（清晰 1920×1080）
  std::shared_ptr<IBitmap> logo;
  BackdropFade backdropFade;
  double clock = 0.0;

  // 滚动可见性：每条可聚焦项的屏幕坐标矩形 + 内容坐标位置（含是否露出）。
  std::vector<DetailFocusTarget> focusRects;
  std::string lastFocus;

  // 顶部信息块排版结果（LayoutHead 写，DrawHead 读）。
  Rect logoRect{};
  Rect titleRect{};
  Rect typeRect{};       // 元信息下的类型 / 角标行（66 高含下距）
  Rect overviewRect{};
  ProfileViewMetrics overviewMetrics{};
  std::vector<std::wstring> overviewLines;
  std::wstring overviewSource;
  float overviewWidth = 0.0f;
  int overviewMaxLines = 0;
  std::vector<MetaRunRect> metaRects;
  ActionButtonLayout buttons;
  std::wstring playLabel;
  Rect retryRect{};
  // 续播进度条（issue #84，仅电影页）：LayoutHead 算结果与矩形，DrawHead 画。
  Rect progressBar{};
  Rect progressText{};
  std::wstring progressLabel;
  int progressPercent = 0;

  bool ShowsSkeleton() const { return loading && detail.guid.empty() && error.empty(); }

  void OnEnter(ScreenHost& hostRef, ScreenParams const& params,
               std::function<void(ScreenContext&)> onDetail)
  {
    host = &hostRef;
    token = std::make_shared<AsyncToken>();
    ++epoch;
    guid = params.guid;
    detail = MediaDetail{};
    error.clear();
    loading = true;
    page = ScrollablePage{};
    profile = ProfileDialog{};
    profileCover.reset();
    backdrop.reset();
    logo.reset();
    backdropFade = BackdropFade{};
    clock = 0.0;
    focusRects.clear();
    lastFocus.clear();
    logoRect = Rect{};
    titleRect = Rect{};
    typeRect = Rect{};
    overviewRect = Rect{};
    overviewMetrics = ProfileViewMetrics{};
    overviewLines.clear();
    overviewSource.clear();
    overviewWidth = 0.0f;
    overviewMaxLines = 0;
    metaRects.clear();
    buttons = ActionButtonLayout{};
    playLabel.clear();
    retryRect = Rect{};
    progressBar = Rect{};
    progressText = Rect{};
    progressLabel.clear();
    progressPercent = 0;
    Load(std::move(onDetail));
  }

  void OnLeave()
  {
    if (token) token->alive = false;
    ++epoch;
    // 简介弹窗占着一个模态作用域，离屏必须弹掉，否则下一个屏的焦点会被它的条目挡住。
    if (profile.IsOpen())
    {
      profile.Close();
      if (host) host->Focus().PopModal();
    }
  }

  // 从播放页 / 季页返回：会话的已看覆盖层落到当前详情（官方 `refresh_movie_detail`）。
  void OnResume(ScreenContext& ctx)
  {
    if (detail.guid.empty()) return;
    detail.watched = ctx.watched.Resolve(detail.guid, detail.watched);
  }

  // 官方 `P9` case 1：错误态重试重新请求详情（页面不重建，滚动位置回到顶部）。
  void Reload(std::function<void(ScreenContext&)> onDetail)
  {
    if (token) token->alive = false;
    token = std::make_shared<AsyncToken>();
    ++epoch;
    detail = MediaDetail{};
    error.clear();
    loading = true;
    page = ScrollablePage{};
    profile = ProfileDialog{};
    profileCover.reset();
    backdrop.reset();
    logo.reset();
    metaRects.clear();
    overviewSource.clear();
    overviewLines.clear();
    overviewWidth = 0.0f;
    overviewMaxLines = 0;
    focusRects.clear();
    lastFocus.clear();
    backdropFade = BackdropFade{};
    progressBar = Rect{};
    progressText = Rect{};
    progressLabel.clear();
    progressPercent = 0;
    Load(std::move(onDetail));
  }

  void Load(std::function<void(ScreenContext&)> onDetail)
  {
    auto tok = token;
    const unsigned ep = epoch;
    MessageQueue* queue = &host->Messages();
    const std::string want = guid;
    host->Context().vod.GetItemDetailAsync(
        want, [this, queue, tok, ep, want,
               onDetail = std::move(onDetail)](ApiResult result, MediaDetail next) {
          queue->Post(0, [this, tok, ep, want, result, next = std::move(next), onDetail]() {
            if (!tok->alive || ep != epoch || want != guid) return;
            loading = false;
            if (!result.transportOk)
            {
              error = Narrow(kErrorOffline);
              return;
            }
            if (result.code != 0)
            {
              error = Narrow(TxtDetailError(result.code));
              return;
            }
            detail = std::move(next);
            RequestImages();
            if (onDetail) onDetail(host->Context());
          });
        });
  }

  // 页面背景 = 官方 `BgCoverView.setAllImage(bgImageUrl)`（`Oh0.g(1920, url)` → 清晰 1920×1080）；
  // Logo 按 900×300 清晰图请求。模糊变体只用于简介弹窗（`a(null, bgImageUrl)`）。
  void RequestImages()
  {
    auto tok = token;
    MessageQueue* queue = &host->Messages();
    IPosterLoader& posters = host->Context().services.Posters();
    if (!detail.backdropUrl.empty())
    {
      const std::string url = detail.backdropUrl;
      posters.Request(url, 1920, 1080, [this, queue, tok, url](std::shared_ptr<IBitmap> bitmap) {
        if (!bitmap) return;
        queue->Post(0, [this, tok, url, bitmap = std::move(bitmap)]() {
          if (!tok->alive || url != detail.backdropUrl) return;
          backdrop = bitmap;
        });
      });
    }
    if (!detail.logoUrl.empty())
    {
      const std::string url = detail.logoUrl;
      posters.Request(url, 900, 300, [this, queue, tok, url](std::shared_ptr<IBitmap> bitmap) {
        if (!bitmap) return;
        queue->Post(0, [this, tok, url, bitmap = std::move(bitmap)]() {
          if (!tok->alive || url != detail.logoUrl) return;
          logo = bitmap;
        });
      });
    }
  }

  // 每帧公共推进：时钟、页面滚动、简介弹窗、背景淡化、焦点露出。
  void Frame(double dtSeconds, PageScrollMetrics metrics)
  {
    clock += dtSeconds;
    page.Begin(dtSeconds, metrics);
    profile.Update(dtSeconds);
    const std::string& focused = host->Focus().FocusedId();
    backdropFade.Update(dtSeconds, !BackdropStaysBright(focused));
    if (focused.empty() || focused == lastFocus) return;
    lastFocus = focused;
    EnsureFocusVisible(focused);
  }

  void EnsureFocusVisible(std::string const& focused)
  {
    for (auto const& item : focusRects)
    {
      if (item.id != focused) continue;
      page.EnsureVisible(item.content.y, item.content.Bottom());
      break;
    }
  }

  void BeginLayout() { focusRects.clear(); }

  // scrollH：焦点项在「滚动可见性」里占的高度（季卡的可聚焦矩形只有海报，但标题与副标题画在
  // 海报下方，不把它们算进可见高度时聚焦季卡不会滚动、两行文字被裁掉）。
  void AddFocus(std::string const& id, Rect const& rect, std::function<void()> activate, float radius,
                float zoom = 1.0f, float scrollH = 0.0f)
  {
    const float height = scrollH > 0.0f ? scrollH : rect.h;
    focusRects.push_back(DetailFocusTarget{id, Rect{rect.x, rect.y + page.scroll.offset, rect.w, height}});
    host->Focus().Add(id, rect, true, std::move(activate), {}, radius, {}, false, zoom);
  }

  // 骨架屏占位：整页只有骨架、没有可聚焦项；放一个 1×1 占位接住焦点，否则会被 FocusManager
  // 画出一圈白框。返回 true = 本帧走加载态（屏 Layout 直接 return）。
  bool LayoutLoading()
  {
    if (!ShowsSkeleton()) return false;
    host->Focus().Add("detail-loading", Rect{0.0f, 0.0f, 1.0f, 1.0f}, true, []() {}, {}, -1.0f);
    return true;
  }

  // 错误态：官方 `T9` 用 MultipleStatusView 给「重试」。返回 true = 本帧走错误态。
  bool LayoutError(std::function<void()> onRetry)
  {
    if (error.empty()) return false;
    retryRect = LayoutRetryButton(kDesignWidth * 0.5f, 640.0f);
    AddFocus("detail-retry", retryRect, std::move(onRetry), -1.0f);
    page.Mark(retryRect.Bottom());
    page.End();
    return true;
  }

  // 顶部信息块（官方 `view_media_detail_info.xml`）：logo 或 56sp 标题 → `IntroduceFlowView`
  // 元信息（最多两行）→ 类型 / 角标行（高 44 + 16，内容由屏自绘）→ 简介 `ProfileView`
  // （TV 3 行、其余 4 行，可聚焦 → 简介弹窗）→ 按钮行。`pad` 是各页根内边距（电影 80、电视 104）。
  // `showProgress` = 电影页（fragment_movie.xml 有 `ll_progress`）：简介后按官方 16 + 续播进度条
  // （可见时行高 + 12）；TV 页没有这一块，保持原间距 28。返回按钮行底边，屏在下方接自己的差异段。
  float LayoutHead(TextMetrics& tm, float pad, std::wstring const& label, std::function<void()> onPlay,
                   bool showProgress = false)
  {
    playLabel = label;
    progressBar = Rect{};
    progressText = Rect{};
    progressLabel.clear();
    progressPercent = 0;
    const float infoW = tokens::infoWidth;
    float y = page.ContentTop();

    // 服务端 `logos` 有值时才画标题 Logo（高 165、下边距 36）；没有就直接用 56sp 标题，
    // 官方 `iv_logo` gone 时显示 `tv_title`（`T9.X`）。
    titleRect = Rect{pad, y, infoW, tokens::titleHeight};
    if (!detail.logoUrl.empty())
    {
      logoRect = Rect{pad, y, infoW, tokens::logoHeight};
      y += tokens::logoHeight + tokens::logoGap;
    }
    else
    {
      logoRect = Rect{};
      y += tokens::titleHeight + 8.0f;
    }

    // 元信息流（官方 `IntroduceFlowView`）：段 + 分隔符、最多两行、超了补「…」；TV 不显示评分。
    {
      const TextStyle metaStyle = Text(28.0f, style::textTitle);
      const float lineH = std::max(LineHeight(tm, metaStyle), 1.0f);
      metaRects = LayoutMetaRuns(tm, BuildDetailMetaRuns(detail, detail.type != "TV"), pad, y, infoW,
                                 tokens::metaMaxLines, lineH);
      float bottom = y;
      for (auto const& run : metaRects) bottom = std::max(bottom, run.rect.Bottom());
      y = bottom + tokens::metaBottom;
    }

    typeRect = Rect{pad, y, infoW, tokens::typeRowH};
    y += tokens::typeRowH + 16.0f;

    // 简介：官方 `ProfileView`（view_profile.xml）28sp、text_title、maxLines 3（TV）/ 4（其余）
    // + ellipsize=end，根 marginStart=-16、聚焦态 fill_fill_3 + 2dp border_border_1 圆角 20；
    // 点击（A）弹 `ProfileDialog`。官方 `view_media_detail_info.xml` 的 marginTop 8。
    {
      y += tokens::profileTopGap;
      const std::wstring source = Wide(detail.overview);
      const int maxLines =
          detail.type == "TV" ? tokens::overviewLinesTv : tokens::overviewLinesOther;
      if (source != overviewSource || infoW != overviewWidth || maxLines != overviewMaxLines)
      {
        overviewSource = source;
        overviewWidth = infoW;
        overviewMaxLines = maxLines;
        overviewLines = SplitLines(tm, source, ProfileTextStyle(),
                                   ProfileTextWidth(infoW, 0.0f), maxLines);
      }
      overviewMetrics = LayoutProfileView(tm, pad, y, infoW, 0.0f, overviewLines);
      overviewRect = overviewMetrics.textBox;
      // 官方 fragment_movie.xml：media_detail_view layout_marginBottom=16，下方紧接
      // ll_progress（marginBottom=12）与 media_btn_view；ll_progress GONE 时 margin 不占位。
      // TV 页（fragment_teleplay.xml）的 MediaButtonView 是 marginTop=28，保持既有版面。
      const float afterOverview = showProgress ? tokens::progressInfoGap : 28.0f;
      if (!overviewLines.empty())
      {
        AddFocus("detail-overview", overviewMetrics.focusBox, [this]() { OpenProfile(); }, -1.0f,
                 tokens::profileFocusZoom);
        y = overviewMetrics.focusBox.Bottom() + afterOverview;
      }
      else
      {
        y += afterOverview;
      }
    }

    // 续播进度条（官方 `fragment_movie.xml` 的 `ll_progress` + `Rg0.p0()`）：只认
    // watchedSec / durationSec，显示条件与「继续播放」共用 ComputeResumeProgress。
    // gravity=center_vertical：400×6 的条在行内垂直居中，右侧 8 间距接 26dp 的「剩余 xx」。
    if (showProgress)
    {
      const ResumeProgress progress =
          ComputeResumeProgress(detail.watchedSec, detail.durationSec);
      if (progress.visible)
      {
        const TextStyle progressStyle = Text(tokens::progressTextSize, color::textProse, 400.0f,
                                             HAlign::Left, VAlign::Middle);
        const float rowH =
            std::max(tokens::progressTrackH, std::max(LineHeight(tm, progressStyle), 1.0f));
        progressBar = Rect{pad, y + (rowH - tokens::progressTrackH) * 0.5f,
                           tokens::progressTrackW, tokens::progressTrackH};
        progressText = Rect{progressBar.Right() + tokens::progressTextGap, y,
                            infoW - tokens::progressTrackW - tokens::progressTextGap, rowH};
        progressPercent = progress.percent;
        progressLabel = TxtPlayRemaining(FmtDuration(progress.remainingSec));
        y += rowH + tokens::progressRowBottom;
      }
    }

    // 按钮行（官方 `MediaButtonView`）：80 高、间距 28、播放按钮 wrap_content。
    buttons = LayoutActionButtons(tm, pad, y, label);
    AddFocus("detail-play", buttons.play, std::move(onPlay), -1.0f, tokens::focusZoom);
    AddFocus("detail-fav", buttons.fav, [this]() { ToggleFavorite(); }, -1.0f, tokens::focusZoom);
    AddFocus("detail-watched", buttons.watched, [this]() { ToggleWatched(); }, -1.0f,
             tokens::focusZoom);
    return buttons.play.Bottom();
  }

  // 整页底色 + 骨架 / 背景 / 错误态；返回 true = 本帧只画状态页，屏不用再画内容。
  bool DrawStates(IDrawContext& dc)
  {
    dc.FillRect(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight}, style::bgContent1);
    if (ShowsSkeleton())
    {
      SkeletonStyle skeleton;
      DrawSkeletonDetail(dc, skeleton, SkeletonPhase(clock, skeleton.periodSec));
      return true;
    }
    DrawBgCover(dc, backdrop, backdropFade.opacity);
    if (!error.empty())
    {
      DrawStateMessage(dc, Rect{104.0f, 420.0f, 1712.0f, 180.0f}, Wide(error), L"", true);
      DrawRetryButton(dc, retryRect, host->Focus().IsFocused("detail-retry"));
      return true;
    }
    return false;
  }

  void DrawHead(IDrawContext& dc,
                std::function<void(IDrawContext&, Rect const&)> drawTypeRow)
  {
    if (logo && logo->Width() > 0 && logo->Height() > 0)
    {
      const float scale = std::min(logoRect.w / static_cast<float>(logo->Width()),
                                   logoRect.h / static_cast<float>(logo->Height()));
      const float w = static_cast<float>(logo->Width()) * scale;
      const float h = static_cast<float>(logo->Height()) * scale;
      dc.DrawBitmap(logo, Rect{logoRect.x, logoRect.y + (logoRect.h - h) * 0.5f, w, h}, Rect{},
                    1.0f);
    }
    else
    {
      TextStyle title = Text(56.0f, style::textTitle, style::weightBold, HAlign::Left, VAlign::Middle);
      dc.DrawText(Wide(detail.title), titleRect, title);
    }

    DrawMetaRuns(dc, metaRects);
    if (drawTypeRow) drawTypeRow(dc, typeRect);

    if (!overviewLines.empty())
      DrawProfileView(dc, host->Focus(), "detail-overview", overviewMetrics, overviewLines);

    // 续播进度条（官方 progress_remain_time：底 bg_progress_0 #59FFFFFF、进度 brand_default
    // #3374DB，圆角 6 在 6px 高的条上被夹成 3 = 两端半圆）；宽度按 (int) 百分比截断。
    if (!progressBar.IsEmpty())
    {
      dc.FillRoundedRect(progressBar, tokens::progressRadius, tokens::progressTrack);
      const float fillW =
          tokens::progressTrackW * static_cast<float>(progressPercent) / 100.0f;
      if (fillW > 0.0f)
        dc.FillRoundedRect(Rect{progressBar.x, progressBar.y, fillW, progressBar.h},
                           tokens::progressRadius, tokens::progressFill);
      TextStyle progressStyle = Text(tokens::progressTextSize, color::textProse, 400.0f,
                                     HAlign::Left, VAlign::Middle, Overflow::Clip);
      dc.DrawText(progressLabel, progressText, progressStyle);
    }

    DrawActionButtons(dc, host->Focus(), {"detail-play", "detail-fav", "detail-watched"}, buttons,
                      playLabel, detail.favorite, detail.watched);
  }

  // 简介弹窗：官方 `ProfileView` 可聚焦 → `ProfileDialog`。用模态作用域而不是自建状态机，
  // 这样弹窗打开时页面条目不会被方向键够到、B 键由 OnBack 关窗而不是退页。
  // 弹窗参数（官方 `T9.X` → `ProfileView.a`）：title = title（只有 Season 用 tvTitle）、
  // subtitle = null、body = overview、logo = logoUrl、bg = bgImageUrl。
  ProfileSpec BuildProfileSpec() const
  {
    ProfileSpec spec;
    spec.title = Wide(detail.title);
    spec.body = Wide(detail.overview);
    spec.hasLogo = !detail.logoUrl.empty();
    spec.logo = logo;
    return spec;
  }

  void OpenProfile()
  {
    if (profile.IsOpen()) return;
    profile.Open();
    profile.SetBackground(profileCover);
    host->Focus().PushModal(ProfileDialog::kModalId);
    RequestProfileCover();
  }

  void CloseProfile()
  {
    if (!profile.IsOpen()) return;
    profile.Close();
    host->Focus().PopModal();
  }

  // 弹窗背景：官方 `BgCoverView.a(null, bgImageUrl)` → `Oh0.g(1920, url)` + BlurTransformation(25, 3)
  // → 解码到 1920×1080 再下采样 3 倍（640×360）做半径 25 的高斯近似模糊。
  // 懒加载（打开弹窗才请求）：详情页底图走的是清晰封面，弹窗用独立的模糊缓存项。
  void RequestProfileCover()
  {
    if (detail.backdropUrl.empty() || profileCover) return;
    auto tok = token;
    MessageQueue* queue = &host->Messages();
    const std::string url = detail.backdropUrl;
    host->Context().services.Posters().RequestBlurred(
        url, 1920, 1080, tokens::bgBlurRadius, tokens::bgBlurSampling,
        [this, queue, tok, url](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, tok, url, bitmap = std::move(bitmap)]() {
            if (!tok->alive || url != detail.backdropUrl) return;
            profileCover = bitmap;
            profile.SetBackground(profileCover);
          });
        });
  }

  void LayoutProfileModal(TextMetrics& tm)
  {
    if (!profile.IsOpen()) return;
    profile.ApplyProfile(tm, BuildProfileSpec());
    host->Focus().AddModal("detail-profile-body", Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight},
                           true, []() {}, {}, -1.0f);
  }

  void DrawProfileModal(IDrawContext& dc, RenderFrame& rf)
  {
    if (profile.IsOpen()) profile.Draw(dc, rf);
  }

  bool HandleBack()
  {
    if (!profile.IsOpen()) return false;
    CloseProfile();
    return true;
  }

  void ToggleFavorite()
  {
    if (detail.guid.empty()) return;
    const bool want = !detail.favorite;
    detail.favorite = want;
    auto tok = token;
    const unsigned ep = epoch;
    MessageQueue* queue = &host->Messages();
    ScreenHost* h = host;
    const std::string guidNow = detail.guid;
    host->Context().vod.SetFavoriteAsync(
        guidNow, want, [this, queue, tok, ep, h, want](ApiResult result) {
          queue->Post(0, [this, tok, ep, h, want, result]() {
            if (!tok->alive || ep != epoch) return;
            // 官方 `C0637Yf`：成功弹 collection_success / cancel_collection_success，
            // 失败弹 collection_fail（窗口级 Toast，与已看按钮一致）。
            if (!result.transportOk || result.code != 0)
            {
              detail.favorite = !want;
              h->ShowToast(kToastCollectFail);
            }
            else
            {
              h->ShowToast(want ? kToastCollectOk : kToastUncollectOk);
            }
          });
        });
  }

  void ToggleWatched()
  {
    if (detail.guid.empty()) return;
    const bool want = !detail.watched;
    detail.watched = want;
    auto tok = token;
    const unsigned ep = epoch;
    MessageQueue* queue = &host->Messages();
    ScreenHost* h = host;
    IWatchedState* watched = &host->Context().watched;
    const std::string guidNow = detail.guid;
    const int progressBefore = watched->Progress(guidNow);
    host->Context().vod.SetWatchedAsync(
        guidNow, want,
        [this, queue, tok, ep, h, watched, guidNow, want, progressBefore](ApiResult result) {
          queue->Post(0, [this, tok, ep, h, watched, guidNow, want, progressBefore, result]() {
            if (!result.transportOk || result.code != 0 || !result.dataTrue)
            {
              if (tok->alive && ep == epoch) detail.watched = !want;
              FnTv::Log("UI 详情：已看写入未确认（transport=%d code=%d data=%d）",
                        result.transportOk ? 1 : 0, result.code, result.dataTrue ? 1 : 0);
              return;
            }
            // 即使详情页已经返回，也要把结果写进会话覆盖层并弹出窗口级提示：
            // 官方 Toast 归 Activity 所有，不随 Fragment 销毁。
            watched->Set(guidNow, want);
            if (want && watched->Progress(guidNow) == progressBefore)
              watched->SetProgress(guidNow, 0);
            if (tok->alive && ep == epoch && want) detail.watchedSec = 0;
            h->ShowToast(want ? kToastMarkWatched : kToastMarkUnwatched);
          });
        });
  }

  std::string StateText() const
  {
    char fade[32] = {};
    std::snprintf(fade, sizeof(fade), "%.2f", static_cast<double>(backdropFade.opacity));
    return "guid=" + guid + " type=" + detail.type + " fav=" + (detail.favorite ? "1" : "0") +
           " watched=" + (detail.watched ? "1" : "0") +
           " loading=" + (loading ? "1" : "0") + " fade=" + fade +
           " head=" + (detail.logoUrl.empty() ? "title" : "logo") +
           " pagelogo=" + ((logo && logo->Width() > 0 && logo->Height() > 0) ? "1" : "0") +
           " progress=" + (progressBar.IsEmpty() ? "0" : "1") +
           " pct=" + std::to_string(progressPercent) +
           " remain=" + Narrow(progressLabel) +
           " " + profile.StateText();
  }
};

} // namespace ui::screens::detail
