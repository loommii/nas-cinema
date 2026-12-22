// SPDX-License-Identifier: AGPL-3.0-or-later
// 人物详情（官方 `activity_person_detail.xml`）：整页 `TrBoxScrollView`，顶部
// 「316×474 头像 + 右列（姓名 40sp / 原名 24sp / 简介 28sp 5 行 / 收藏按钮 80 圆）」，
// 下面三段横排「作为演员 / 作为导演 / 作为编剧」：标题 32sp + 一行 `item_movies`（260×390、列间 40）。
// 数据：`GET /v/api/v1/person/<guid>` + 三次 `POST /v/api/v1/person/item/list`（按 `job` 过滤，
// 空段整段不显示 —— 官方 `PersonDetailActivity.D()` 对空列表直接 return，标题一起不显示）。
#include "ui/framework/Focus.h"
#include "ui/framework/FocusZoom.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollAnim.h"
#include "ui/framework/ScrollKeys.h"
#include "ui/framework/ScrollModel.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AccountPrefs.h"
#include "ui/screens/CardPaint.h"
#include "ui/screens/CardRouter.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/Skeleton.h"
#include "ui/screens/detail/DetailParts.h"
#include "ui/screens/detail/DetailStyle.h"

#include "Log.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace ui::screens
{
namespace
{

// 官方 `activity_person_detail.xml` 的竖排尺寸（设计 dp = 像素）。
inline constexpr float kPadTop = 80.0f;      // PersonDetailRootView paddingTop
inline constexpr float kPadX = 80.0f;        // rl_top / tv_actor 的左右内边距
inline constexpr float kPosterW = 316.0f;    // riv_heard
inline constexpr float kPosterH = 474.0f;
inline constexpr float kPosterGap = 60.0f;   // riv_heard marginEnd
inline constexpr float kNameH = 56.0f;       // 姓名 40sp 行盒
inline constexpr float kOriginalH = 34.0f;   // 原名 24sp 行盒（+4）
inline constexpr float kBioGap = 16.0f;      // profile_view layout_marginTop 16dp
inline constexpr int kBioLines = 5;          // 官方 ProfileView maxLines（C0997dS.java:37）
inline constexpr float kBioEndPad = 104.0f;  // profile_view layout_marginEnd 104dp
// 人物页 BgCoverView 的模糊采样：`C0997dS.java:22` `bgCover.a(10, imageUrl)`（radius 25 固定）
inline constexpr int kPersonBgSampling = 10;
inline constexpr float kButtonGap = 28.0f;   // media_btn_view marginTop
inline constexpr float kButtonSize = 80.0f;  // ic_collect
inline constexpr float kSectionFirstGap = 36.0f;  // tv_actor marginTop
inline constexpr float kSectionGap = 56.0f;       // tv_director / tv_screenplay marginTop
inline constexpr float kSectionTitleH = 44.0f;    // 32sp 行盒
inline constexpr float kRowGap = 32.0f;           // rl_actor 等 marginTop
inline constexpr float kCardW = style::cardWidth;   // item_movies 260
inline constexpr float kCardH = style::cardHeight;  // 海报 390
inline constexpr float kCardTextH = 88.8f;          // 12 + 标题 40.6 + 年份 36.2
inline constexpr float kCardGap = 40.0f;            // drawable_main_list_divider 宽 40
// 官方人物页的三段作品：`job` 是服务端职务字段的原样字符串（大小写敏感），顺序与页面一致。
inline constexpr size_t kSectionCount = 3;

class PersonDetailScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "person"; }
  char const* DebugName() const override { return "人物"; }

  void OnEnter(ScreenContext& ctx, ScreenParams const& params) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_guid = params.guid;
    m_fallbackTitle = params.title;
    m_person = PersonInfo{};
    m_loaded = false;
    m_error.clear();
    m_status.clear();
    m_statusSeconds = 0.0;
    m_clock = 0.0;
    m_scroll = ScrollModel{};
    m_showScore = accountpref::ReadScopedBoolPref(ctx, "pref_card_score");
    m_prefsTimer = 0.0;
    m_profile = detail::ProfileDialog{};
    m_profileCover.reset();
    m_backdrop.reset();
    m_bioSource.clear();
    m_bioLines.clear();
    m_portrait.reset();
    m_posters.clear();
    m_requested.clear();
    for (auto& section : m_sections)
    {
      section.cards.clear();
      section.rects.clear();
      section.scroll.Reset();
      section.titleY = 0.0f;
      section.rowY = 0.0f;
    }
    Load(ctx);
  }

  void OnLeave(ScreenContext& ctx) override
  {
    (void)ctx;
    if (m_token) m_token->alive = false;
    ++m_epoch;
    if (m_profile.IsOpen())
    {
      m_profile.Close();
      Host().Focus().PopModal();
    }
  }

  void Frame(ScreenContext& ctx, double dtSeconds) override
  {
    m_clock += dtSeconds;
    m_scroll.Update(dtSeconds);
    m_profile.Update(dtSeconds);
    m_prefsTimer += dtSeconds;
    if (m_prefsTimer >= 1.0)
    {
      m_prefsTimer = 0.0;
      m_showScore = accountpref::ReadScopedBoolPref(ctx, "pref_card_score");
    }
    if (!m_status.empty())
    {
      m_statusSeconds += dtSeconds;
      if (m_statusSeconds > 3.0) m_status.clear();
    }

    const std::string& focused = Host().Focus().FocusedId();
    // 横向照官方 `TrBoxListRecyclerView`（Leanback 语义）：焦点卡中心对到视口 1/2，两端 clamp；
    // 竖向照 `TrBoxScrollView` 的最小滚动：只把整张卡滚进视口，不居中，同样走缓动动画。
    for (size_t si = 0; si < kSectionCount; ++si)
    {
      CreditSection& section = m_sections[si];
      const int index = CardIndexOf(si, focused);
      if (index >= 0)
      {
        const float center = kPadX + static_cast<float>(index) * (kCardW + kCardGap) + kCardW * 0.5f;
        section.scroll.Aim(std::clamp(center - kDesignWidth * 0.5f, 0.0f, RowMaxScroll(section)),
                           m_clock, ScrollCurve::Quad);
        m_scroll.EnsureItemVisible(section.rowY, kCardH + kCardTextH);
      }
      section.scroll.Step(m_clock);
    }
    if (focused == "person-favorite")
      m_scroll.EnsureItemVisible(m_favoriteY, kButtonSize);
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    // 加载态：整页只有骨架（官方这时候连头像和按钮都不在），只留一个 1×1 占位接住焦点，
    // 免得焦点落进还没出现的卡片、由 FocusManager 画出一圈白框。
    if (Loading())
    {
      Host().Focus().Add("person-loading", Rect{0.0f, 0.0f, 1.0f, 1.0f}, true, []() {}, {},
                         -1.0f);
      return;
    }

    const float colX = kPadX + kPosterW + kPosterGap;
    const float colW = kDesignWidth - colX - kPadX;

    m_posterRect = Rect{kPadX, kPadTop, kPosterW, kPosterH};
    float y = kPadTop;
    m_nameRect = Rect{colX, y, colW, kNameH};
    y += kNameH + 4.0f;
    m_originalRect = Rect{colX, y, colW, kOriginalH};
    y += kOriginalH + kBioGap;
    // 简介：官方 `ProfileView`（`C0997dS.java:37`：title=name、subtitle=originalName、body=biography、
    // logo=null、bg=imageUrl，maxLines 5）。`profile_view` layout_marginTop 16、marginEnd 104；
    // wrap_content：高度随实际行数（最多 5 行），不是固定 5 行盒。点 A 弹 `ProfileDialog`。
    m_bioMetrics = detail::ProfileViewMetrics{};
    if (!m_person.biography.empty())
    {
      const std::wstring source = Wide(m_person.biography);
      if (source != m_bioSource)
      {
        m_bioSource = source;
        m_bioLines = detail::SplitLines(tm, source, detail::ProfileTextStyle(),
                                        detail::ProfileTextWidth(colW, kBioEndPad), kBioLines);
      }
      m_bioMetrics = detail::LayoutProfileView(tm, colX, y, colW, kBioEndPad, m_bioLines);
      AddFocus("person-overview", ScreenRect(m_bioMetrics.focusBox),
               [this]() { OpenProfile(); }, -1.0f, {}, false, detail::tokens::profileFocusZoom);
      y = m_bioMetrics.focusBox.Bottom() + kButtonGap;
    }
    m_favoriteRect = Rect{colX, y, kButtonSize, kButtonSize};
    m_favoriteY = y;
    AddFocus("person-favorite", ScreenRect(m_favoriteRect), [this]() { ToggleFavorite(); }, 40.0f);

    // 顶部区高度取头像与右列的较大者（官方 RelativeLayout 的 wrap_content）。
    float cursor = std::max(m_posterRect.Bottom(), m_favoriteRect.Bottom());
    for (size_t si = 0; si < kSectionCount; ++si)
    {
      CreditSection& section = m_sections[si];
      section.rects.assign(section.cards.size(), Rect{});
      if (section.cards.empty())
      {
        section.titleY = 0.0f;
        section.rowY = 0.0f;
        section.scroll.Clamp(0.0f, kDesignWidth);
        continue;
      }
      // 段间距按段自己的 marginTop 算（`tv_actor` 36、`tv_director`/`tv_screenplay` 56），
      // 不是「第一个可见段就 36」：导演只有作品、没有演员作品时，官方照样从 56 起。
      cursor += (si == 0) ? kSectionFirstGap : kSectionGap;
      section.titleY = cursor;
      cursor += kSectionTitleH + kRowGap;
      section.rowY = cursor;
      section.scroll.Clamp(RowContentWidth(section), kDesignWidth);
      for (size_t i = 0; i < section.cards.size(); ++i)
      {
        const Rect rect{kPadX + static_cast<float>(i) * (kCardW + kCardGap) - section.scroll.value,
                        section.rowY, kCardW, kCardH + kCardTextH};
        section.rects[i] = rect;
        const size_t index = i;
        AddFocus(CardId(si, i), ScreenRect(rect),
                 [this, si, index]() { OpenWork(si, index); }, -1.0f,
                 "person-row-" + std::to_string(si), false, style::focusZoomSmall,
                 ZoomTiming::ListCard);
      }
      cursor += kCardH + kCardTextH;
    }

    m_scroll.SetExtents(kDesignHeight, std::max(kDesignHeight, cursor + kPadTop));

    // 简介弹窗（官方 dialog_profile）：全屏 BgCoverView + NestedScrollView；打开时模态挡住底页。
    if (m_profile.IsOpen())
    {
      m_profile.ApplyProfile(tm, BuildProfileSpec());
      Host().Focus().AddModal("detail-profile-body", Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight},
                              true, []() {}, {}, -1.0f);
    }
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent1);

    if (Loading())
    {
      SkeletonStyle skeleton;
      DrawSkeletonPerson(dc, skeleton, SkeletonPhase(m_clock, skeleton.periodSec));
      if (!m_status.empty()) DrawStatus(dc);
      return;
    }

    // 官方 `BgCoverView.a(10, imageUrl)`：同一张人物图 1920 宽取、下采样 10（192×108）、radius 25 模糊；
    // 人物页没有调用 `setCoverView`，不随焦点淡出（始终 1.0）。无图退回 bg_details 渐变。
    detail::DrawBgCover(dc, m_backdrop, 1.0f);

    PushScroll(rf, Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight}, m_scroll);
    DrawCover(dc, m_portrait, m_posterRect, 16.0f, style::bgPlaceholder);
    dc.StrokeRoundedRect(m_posterRect, 16.0f, 1.0f, style::borderBorder0);

    // 姓名 40sp / 原名 24sp，都是 `text_title`（官方 tv_name、tv_subTitle 没有 textStyle）。
    TextStyle name = Text(40.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(Wide(m_person.name.empty() ? m_fallbackTitle : m_person.name), m_nameRect, name);
    if (!m_person.originalName.empty())
    {
      TextStyle original = Text(24.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(Wide(m_person.originalName), m_originalRect, original);
    }
    if (!m_bioLines.empty())
      detail::DrawProfileView(dc, Host().Focus(), "person-overview", m_bioMetrics, m_bioLines);
    DrawFavoriteButton(dc);

    for (size_t si = 0; si < kSectionCount; ++si)
    {
      CreditSection const& section = m_sections[si];
      if (section.cards.empty()) continue;
      // 官方 `tv_actor` 是 `text_title`，`tv_director`/`tv_screenplay` 是 `text_prose`。
      const bool primary = (si == 0);
      TextStyle title = Text(32.0f, primary ? style::textTitle : color::textProse, 400.0f,
                             HAlign::Left, VAlign::Middle);
      dc.DrawText(Wide(section.title), Rect{kPadX, section.titleY, 600.0f, kSectionTitleH},
                  title);
      for (size_t i = 0; i < section.cards.size(); ++i)
        DrawCard(dc, si, i, section.rects[i]);
    }
    PopScroll(rf);

    if (!m_error.empty())
    {
      TextStyle err = Text(28.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(Wide(m_error), Rect{kPadX, kPadTop, 1200.0f, 44.0f}, err);
    }
    if (!m_status.empty()) DrawStatus(dc);

    // 弹窗画在整页之上（官方是独立 Dialog 窗口，盖住底页与底页焦点态）。
    if (m_profile.IsOpen()) m_profile.Draw(dc, rf);
  }

  bool OnBack(ScreenContext&) override
  {
    if (m_profile.IsOpen())
    {
      CloseProfile();
      return true;
    }
    return false;
  }

  // 方向键：简介弹窗打开时全部转给弹窗（上下滚弹窗、不动底页）；否则官方人物页根也是
  // `TrBoxScrollView`，焦点到边缘后页面继续滚。
  bool OnInput(ScreenContext&, InputEvent const& ev) override
  {
    if (m_profile.IsOpen()) return m_profile.OnDirection(ev);
    return ScrollOnDirection(m_scroll, Host().Focus(), ev);
  }

  std::string DebugState() const override
  {
    std::string state = "person=" + m_guid + " loaded=" + (m_loaded ? "1" : "0") +
                        " bio=" + std::to_string(m_person.biography.size()) +
                        " favorite=" + (m_person.isFavorite ? "1" : "0") +
                        " error=" + (m_error.empty() ? "0" : "1");
    for (size_t i = 0; i < kSectionCount; ++i)
      state += " " + std::string(m_sections[i].job) + "=" +
               std::to_string(m_sections[i].cards.size()) +
               "@" + std::to_string(static_cast<int>(m_sections[i].scroll.value));
    state += " scroll=" + std::to_string(static_cast<int>(m_scroll.offset));
    state += " " + m_profile.StateText();
    return state;
  }

private:
  struct CreditSection
  {
    char const* job = "";
    char const* title = "";
    std::vector<MediaCard> cards;
    ScrollAnim scroll;
    float titleY = 0.0f;
    float rowY = 0.0f;
    std::vector<Rect> rects;
  };

  bool Loading() const { return !m_loaded && m_error.empty(); }

  // 内容坐标 → 屏幕坐标（焦点命中矩形用；笔刷绘制走 PushScroll 的变换）。
  Rect ScreenRect(Rect const& content) const
  {
    return Rect{content.x, content.y - m_scroll.offset, content.w, content.h};
  }

  static std::string CardId(size_t section, size_t index)
  {
    return "person-card-" + std::to_string(section) + "-" + std::to_string(index);
  }

  int CardIndexOf(size_t section, std::string const& id) const
  {
    if (m_sections[section].cards.empty()) return -1;
    const std::string prefix = "person-card-" + std::to_string(section) + "-";
    if (id.rfind(prefix, 0) != 0) return -1;
    const int index = std::atoi(id.c_str() + prefix.size());
    return (index >= 0 && index < static_cast<int>(m_sections[section].cards.size())) ? index : -1;
  }

  static float RowContentWidth(CreditSection const& section)
  {
    const auto count = static_cast<float>(section.cards.size());
    if (count <= 0.0f) return 0.0f;
    return kPadX * 2.0f + count * kCardW + (count - 1.0f) * kCardGap;
  }

  static float RowMaxScroll(CreditSection const& section)
  {
    return std::max(0.0f, RowContentWidth(section) - kDesignWidth);
  }

  void AddFocus(std::string id, Rect rect, std::function<void()> activate, float radius,
                std::string row = {}, bool rowWrap = false, float zoom = 1.0f,
                ZoomTiming timing = ZoomTiming::Leanback)
  {
    Host().Focus().Add(std::move(id), rect, true, std::move(activate), {}, radius, std::move(row),
                       rowWrap, zoom, timing);
  }

  void Load(ScreenContext& ctx)
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    ctx.vod.GetPersonAsync(
        guid, [this, queue, token, epoch, guid](ApiResult result, PersonInfo person) {
          queue->Post(0, [this, token, epoch, guid, result, person = std::move(person)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (!result.transportOk)
            {
              m_error = "连不上服务器";
              return;
            }
            if (result.code != 0)
            {
              m_error = "读取人物失败（code=" + std::to_string(result.code) + "）";
              return;
            }
            m_person = person;
            m_loaded = true;
            EnsurePoster(m_person.avatarUrl, true);
            RequestBackdrop(m_person.backdropUrl);
            FnTv::Log("UI 人物：%s（简介 %zu 字，收藏 %d）", m_person.name.c_str(),
                      m_person.biography.size(), m_person.isFavorite ? 1 : 0);
          });
        });
    for (size_t si = 0; si < kSectionCount; ++si)
      LoadSection(si, 1);
  }

  // 一段作品：`job` 由服务端按原样字符串过滤（`Actor`/`Director`/`Writer`）。
  void LoadSection(size_t index, int page)
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    const std::string job = m_sections[index].job;
    Host().Context().vod.GetPersonWorksAsync(
        guid, job, page, 50,
        [this, queue, token, epoch, guid, index, job](ApiResult result,
                                                      std::vector<MediaCard> cards) {
          queue->Post(0, [this, token, epoch, guid, index, job, result,
                          cards = std::move(cards)]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (!result.transportOk || result.code != 0) return;
            m_sections[index].cards = std::move(cards);
            for (auto const& card : m_sections[index].cards) EnsurePoster(card.posterUrl, false);
            FnTv::Log("UI 人物：%s %zu 部", job.c_str(), m_sections[index].cards.size());
          });
        });
  }

  void EnsurePoster(std::string const& url, bool portrait)
  {
    if (url.empty() || m_requested.count(url) != 0) return;
    m_requested.insert(url);
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    Host().Context().services.Posters().Request(
        url, portrait ? 400 : 600, portrait ? 600 : 900,
        [this, queue, token, url, portrait](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, token, url, portrait, bitmap = std::move(bitmap)]() {
            if (!token->alive) return;
            if (portrait) m_portrait = bitmap;
            else m_posters[url] = bitmap;
          });
        });
  }

  // 简介弹窗：官方 `activity_person_detail` 的 ProfileView 参数 `ProfileView.a(name, originalName,
  // biography, null, imageUrl)` → `ProfileDialog(title=name, subtitle=originalName, body=biography,
  // logo=null, bg=imageUrl)`（`C0997dS.java:37` + `Z1.java:165`）。
  detail::ProfileSpec BuildProfileSpec() const
  {
    detail::ProfileSpec spec;
    spec.title = Wide(m_person.name.empty() ? m_fallbackTitle : m_person.name);
    spec.subtitle = Wide(m_person.originalName);
    spec.body = Wide(m_person.biography);
    spec.hasLogo = false;
    return spec;
  }

  void OpenProfile()
  {
    if (m_profile.IsOpen()) return;
    m_profile.Open();
    m_profile.SetBackground(m_profileCover);
    Host().Focus().PushModal(detail::ProfileDialog::kModalId);
    RequestProfileCover();
  }

  void CloseProfile()
  {
    if (!m_profile.IsOpen()) return;
    m_profile.Close();
    Host().Focus().PopModal();
  }

  // 弹窗背景：官方 `ProfileDialog` → `bgCover.a(null, imageUrl)` → 1920×1080 解码、下采样 3、radius 25。
  void RequestProfileCover()
  {
    if (!m_person.backdropUrl.empty() && !m_profileCover)
    {
      auto token = m_token;
      MessageQueue* queue = &Host().Messages();
      const std::string url = m_person.backdropUrl;
      Host().Context().services.Posters().RequestBlurred(
          url, 1920, 1080, detail::tokens::bgBlurRadius,
          detail::tokens::bgBlurSampling,
          [this, queue, token, url](std::shared_ptr<IBitmap> bitmap) {
            if (!bitmap) return;
            queue->Post(0, [this, token, url, bitmap = std::move(bitmap)]() {
              if (!token->alive || url != m_person.backdropUrl) return;
              m_profileCover = bitmap;
              m_profile.SetBackground(m_profileCover);
            });
          });
    }
  }

  // 页面背景：官方 `C0997dS` `bgCover.a(10, imageUrl)` → sampling 10（192×108）、radius 25。
  void RequestBackdrop(std::string const& url)
  {
    if (url.empty() || m_backdrop) return;
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    Host().Context().services.Posters().RequestBlurred(
        url, 1920, 1080, detail::tokens::bgBlurRadius, kPersonBgSampling,
        [this, queue, token, url](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, token, url, bitmap = std::move(bitmap)]() {
            if (!token->alive || url != m_person.backdropUrl) return;
            m_backdrop = bitmap;
          });
        });
  }

  void ToggleFavorite()
  {
    const bool next = !m_person.isFavorite;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    Host().Context().vod.SetFavoriteAsync(
        guid, next, [this, queue, token, epoch, guid, next](ApiResult result) {
          queue->Post(0, [this, token, epoch, guid, next, result]() {
            if (!token->alive || epoch != m_epoch || guid != m_guid) return;
            if (!result.transportOk || result.code != 0)
            {
              SetStatus(L"收藏失败");
              return;
            }
            m_person.isFavorite = next;
            SetStatus(next ? L"已收藏" : L"已取消收藏");
          });
        });
  }

  void SetStatus(std::wstring text)
  {
    m_status = std::move(text);
    m_statusSeconds = 0.0;
  }

  void DrawFavoriteButton(IDrawContext& dc)
  {
    const bool focused = Host().Focus().IsFocused("person-favorite");
    // 官方 `icon_media_bg`：常态 `btn_default`、聚焦 `btn_focus`，圆角 80（= 直径）。
    dc.FillRoundedRect(m_favoriteRect, kButtonSize * 0.5f,
                       focused ? style::bgTabFocus : style::bgTabDefault);
    IconStyle heart;
    heart.size = 38.0f;
    heart.color = m_person.isFavorite ? color::errorRed
                                      : (focused ? style::textTitleFix : color::textProse);
    dc.DrawIcon(m_person.isFavorite ? kIconHeartFill : kIconHeart, m_favoriteRect, heart);
  }

  void DrawCard(IDrawContext& dc, size_t sectionIndex, size_t index, Rect const& rect)
  {
    const CreditSection& section = m_sections[sectionIndex];
    const MediaCard& card = section.cards[index];
    const std::string focusId = CardId(sectionIndex, index);
    FocusZoomScope zoom(dc, Host().Focus(), focusId, rect);
    const bool focused = Host().Focus().IsFocused(focusId);
    const Rect poster{rect.x, rect.y, rect.w, kCardH};
    EnsurePoster(card.posterUrl, false);
    auto found = m_posters.find(card.posterUrl);
    DrawCover(dc, found == m_posters.end() ? nullptr : found->second, poster, style::radiusCard,
              style::bgPlaceholder);
    DrawCardShadow(dc, poster, style::radiusCard, size::shadowH);
    dc.StrokeRoundedRect(poster, style::radiusCard, focused ? 4.0f : 1.0f,
                         focused ? style::borderBorder4 : style::borderBorder0);
    if (m_showScore) DrawScoreBadge(dc, poster, card.rating);
    DrawResolutionBadges(dc, Host().Context(), card, poster, size::resRowH);

    const float textY = poster.Bottom() + 12.0f;
    TextStyle title = Text(28.0f, color::textProse, 400.0f, HAlign::Center, VAlign::Top);
    dc.DrawText(Wide(card.title), Rect{rect.x, textY, rect.w, 40.0f}, title);
    if (card.year > 0)
    {
      TextStyle sub = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top);
      dc.DrawText(std::to_wstring(card.year), Rect{rect.x, textY + 40.0f, rect.w, 32.0f}, sub);
    }
  }

  void DrawStatus(IDrawContext& dc)
  {
    TextStyle text = Text(28.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(m_status, Rect{kPadX, kDesignHeight - 140.0f, 800.0f, 56.0f}, text);
  }

  void OpenWork(size_t section, size_t index)
  {
    if (section >= kSectionCount) return;
    auto const& cards = m_sections[section].cards;
    if (index >= cards.size()) return;
    OpenMediaCard(Host(), cards[index]);
  }

  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  std::string m_guid;
  std::string m_fallbackTitle;
  PersonInfo m_person{};
  bool m_loaded = false;
  bool m_showScore = true;
  double m_prefsTimer = 0.0;
  std::string m_error;
  std::wstring m_status;
  double m_statusSeconds = 0.0;
  double m_clock = 0.0;
  ScrollModel m_scroll;
  detail::ProfileDialog m_profile;          // 简介弹窗（官方 dialog_profile）
  std::shared_ptr<IBitmap> m_profileCover;  // 弹窗背景模糊变体（懒加载）
  std::shared_ptr<IBitmap> m_backdrop;      // 页面背景（人物图模糊变体，sampling 10）
  std::vector<std::wstring> m_bioLines;
  std::wstring m_bioSource;
  detail::ProfileViewMetrics m_bioMetrics{};
  CreditSection m_sections[kSectionCount] = {{"Actor", "作为演员"}, {"Director", "作为导演"},
                                             {"Writer", "作为编剧"}};
  std::map<std::string, std::shared_ptr<IBitmap>> m_posters;
  std::set<std::string> m_requested;
  std::shared_ptr<IBitmap> m_portrait;

  Rect m_posterRect{};
  Rect m_nameRect{};
  Rect m_originalRect{};
  Rect m_favoriteRect{};
  float m_favoriteY = 0.0f;
};

UI_REGISTER_SCREEN("person", PersonDetailScreen, false);

} // namespace
} // namespace ui::screens
