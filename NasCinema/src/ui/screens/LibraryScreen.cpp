// SPDX-License-Identifier: AGPL-3.0-or-later
// 媒体库/目录/收藏：页头带（随滚动位移）+ 全屏网格（焦点居中）+ 筛选/排序/分页。
// 几何与滚动照官方 `MoviesListView`：网格从 180 起、行距 526.8、
// 列步距 =(1920−80−32)/6，聚焦项中心对齐视口 1/2，标题栏随滚动移出屏幕。
// 目录条目走 ItemListQuery 的 Parent scope（AGENTS 规则 7c），点目录继续进本屏而不是详情。
#include "ui/framework/Focus.h"
#include "ui/framework/FocusZoom.h"
#include "ui/framework/GridMetrics.h"
#include "ui/framework/HeaderBand.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollAnim.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AccountPrefs.h"
#include "ui/screens/CardPaint.h"
#include "ui/screens/CardRouter.h"
#include "ui/screens/Skeleton.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/detail/DetailText.h"

#include "Log.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace ui::screens
{
namespace
{

// 页头高 = 官方 `cl_title`（134）。网格从页头下 46 开始（180）。
inline constexpr float kHeaderH = 134.0f;
inline constexpr float kGridTopGap = 46.0f;

// 收藏页（官方 `activity_favorite.xml` + `fragment_favorite_type.xml` 的 `movies_top=220`）：
//   · 悬浮 tab 条：高 76、y=60、水平居中、底色 `fill_fill_2` 圆角 76、内 padding 8；
//     tab 项 `item_favorite_tab_layout.xml` 32sp、左右 padding 52、高 60（条内上下各留 8）；
//     条随滚动上移，官方 `FavoriteActivity.k()` 的 translationY = −min(offset, 200 + 条高)；
//   · 标题带 `title_top=80` 整体下移（内容从 214 起），筛选/排序胶囊跟着标题走；
//   · 网格内容顶 268 = `MoviesListView.b()` 的 24 + (24 + 220)。
inline constexpr float kFavTabTop = 60.0f;
inline constexpr float kFavTabH = 76.0f;
inline constexpr float kFavTabPad = 8.0f;
inline constexpr float kFavTabItemH = 60.0f;
inline constexpr float kFavTabItemPadX = 52.0f;
inline constexpr float kFavTabTravel = 200.0f;
inline constexpr float kFavTitleTop = 80.0f;
inline constexpr float kFavGridTop = 268.0f;

// 目录页顶部 `ll_folder_info`（官方 `view_movies_list2.xml:4-10` + `MoviesListView.b()`）：
// topMargin = 24 + movies_top(132) = 156，左右 padding 80、上下 24；路径 26sp 行盒 40；
// 可选 logo 高 80（marginTop 40）；按钮行 80×80（marginTop 40，间距 28，播放按钮左右 padding 44 +
// 图标 40 + 间距 + 40sp 文案，minWidth 80）；续播文案 26dp（marginTop 30）；进度条 680×6
// （marginTop 4 / marginBottom 8）。`b()` 里网格 paddingTop = u(24) + iU(156) + 信息块高。
inline constexpr float kFolderInfoMarginTop = 156.0f;
inline constexpr float kFolderInfoPadX = 80.0f;
inline constexpr float kFolderInfoPadY = 24.0f;
inline constexpr float kFolderPathLineH = 40.0f;
inline constexpr float kFolderLogoTop = 40.0f;
inline constexpr float kFolderLogoH = 80.0f;
inline constexpr float kFolderButtonsTop = 40.0f;
inline constexpr float kFolderButtonSize = 80.0f;
inline constexpr float kFolderButtonGap = 28.0f;
inline constexpr float kFolderPlayPadX = 44.0f;
inline constexpr float kFolderResumeTop = 30.0f;
inline constexpr float kFolderProgressTop = 4.0f;
inline constexpr float kFolderProgressH = 6.0f;
inline constexpr float kFolderProgressBottom = 8.0f;
inline constexpr float kFolderProgressW = 680.0f;
inline constexpr float kFolderGridLead = 24.0f;
// 官方 `progress_remain_time.xml`：背景 `bg_progress_0` #59FFFFFF，进度 `brand_default` #FF3374DB，
// 圆角 6dp（6 高条 → 半径 3）。
inline constexpr Color kFolderProgressBg = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x59);
inline constexpr float kFolderProgressRadius = kFolderProgressH * 0.5f;

// 官方 `FavoriteViewModel` 的 6 个 tab（标签 / `moviesType`）：布局与绘制共用一份，
// 避免两处各写一遍后顺序漂移（`C0286Kr` 的顺序就是页面顺序）。
inline constexpr char const* kFavoriteTabLabels[] = {"全部", "电视节目", "电影",
                                                     "电视直播", "单集", "人物"};
inline constexpr char const* kFavoriteTabValues[] = {"", "TV", "Movie", "LiveChannel", "Episode",
                                                     "Person"};
inline constexpr int kFavoriteTabCount = 6;

// 筛选内联条的令牌只保留官方 XML 里的设计值；面板顶、行高、标签区宽度由令牌和
// TextMetrics 现算，不在 Layout/Draw 各写一份 244/320/1470/76 之类的魔数。
inline constexpr float kFilterRevealSeconds = 0.30f;
inline constexpr float kFilterTopGap = 24.0f;       // 基准网格顶 - 筛选条顶
inline constexpr float kFilterBottomGap = 48.0f;    // 筛选条底 - 展开后的网格顶
inline constexpr float kFilterGroupTitleW = 220.0f; // item_filter_tag 左侧分类名宽
inline constexpr float kFilterGroupTitleGap = 20.0f; // 220 -> 320（marginStart 240）
inline constexpr float kFilterTagPaddingX = 24.0f;  // item_filter_item_tag paddingLeft/Right
inline constexpr float kFilterTagMinW = 100.0f;     // android:minWidth
inline constexpr float kFilterTagGap = 16.0f;
inline constexpr float kFilterTagEndPad = 50.0f;    // rl_item_filter paddingEnd
inline constexpr float kFilterRowPaddingY = 10.0f;  // rl_item_filter paddingTop/Bottom
inline constexpr float kFilterTagLineSpacing = 12.0f; // lineSpacingExtra=12sp
inline constexpr float kFilterTagTextSize = 26.0f;
inline constexpr float kFilterGroupTextSize = 28.0f;

struct FilterBandMetrics
{
  float top = 0.0f;
  float rowH = 0.0f;
  float tagH = 0.0f;
  float tagX = 0.0f;
  float tagViewportW = 0.0f;
};

struct FolderPathPiece
{
  bool icon = false;
  std::wstring glyph;  // icon 时为图标码位；否则为空
  std::wstring text;   // 文本段
  Rect rect{};
};

class LibraryScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "library"; }
  char const* DebugName() const override { return "媒体库"; }
  std::string_view InitialFocusId() const override { return {}; }
  void OnEnter(ScreenContext& ctx, ScreenParams const& params) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    ++m_folderEpoch;
    m_guid = params.guid;
    m_title = params.title;
    if (m_title.empty()) m_title = "媒体库";
    m_libraryName = params.library;
    m_libraryKind = ParseLibraryKind(params.Get("libraryKind"));
    m_libraryTiled = params.Get("libraryTiled") == "1";
    m_parentTitle = params.Get("parentTitle");
    m_folder = params.Get("folder") == "1";
    m_folderRoot = params.Get("folderRoot");
    m_folderTrail.clear();
    {
      const std::string trail = params.Get("folderTrail");
      size_t start = 0;
      while (start < trail.size())
      {
        size_t sep = trail.find('\x1f', start);
        if (sep == std::string::npos) sep = trail.size();
        if (sep > start) m_folderTrail.push_back(trail.substr(start, sep - start));
        start = sep + 1;
      }
    }
    m_favorite = params.Get("favorite") == "1";
    m_favoriteType = params.Get("favoriteType");
    // 首页「分类」行的整类列表（官方 `CategoryListActivity(type)`）：不限定媒体库，
    // 只按类型过滤（`tags.type`）。
    m_classify = params.Get("classify") == "1";
    m_classifyType = params.Get("classifyType");
    // 官方三类列表页的页头都是「标题 ｜ 副标题 共 N 项」：
    //   分类页 `CategoryListActivity` → tv_title=分类、tv_subtitle=电影/电视剧/…（G()/F()）；
    //   媒体库页 `MediaLibraryListActivity` → tv_title=媒体库、tv_subtitle=库名；
    //   目录页保留文件夹名 + 路径（`tv_path`），所以不做替换。
    if (m_classify)
    {
      m_libraryName = m_title;  // 传进来的是「电影 / 电视节目 / 全部」
      m_title = "分类";
    }
    else if (!m_folder && !m_favorite)
    {
      if (m_libraryName.empty()) m_libraryName = m_title;
      m_title = "媒体库";
    }
    m_cards.clear();
    m_posters.clear();
    m_requested.clear();
    m_error.clear();
    m_status.clear();
    m_page = 0;
    m_loading = false;
    m_filterOpen = false;
    m_filterReveal = 0.0f;
    m_filterExitToGrid = false;
    m_filterExitCardId.clear();
    m_tagScroll.clear();
    m_panel = PanelKind::None;
    m_panelRows.clear();
    m_filterGroups.clear();
    m_selectedTags.clear();
    m_filterGroupsLoaded = false;
    m_filterGroupsLoading = false;
    m_favFilters.clear();
    m_scroll.Reset();
    m_grid = GridMetrics{};
    m_header = HeaderBand{};
    m_header.top = m_favorite ? kFavTitleTop : 0.0f;
    m_folderAncestorName.clear();
    m_folderDetail = MediaDetail{};
    m_folderDetailOk = false;
    m_folderDetailCode = 0;
    m_folderDetailDone = false;
    m_folderPlayInfoDone = false;
    m_folderFavorite = false;
    m_folderWatched = false;
    m_folderFavoriteTouched = false;
    m_folderWatchedTouched = false;
    m_folderFavBusy = false;
    m_folderWatchedBusy = false;
    m_folderLogoUrl.clear();
    m_folderLogo.reset();
    m_folderLogoRequested.clear();
    m_folderPlayable = false;
    m_folderResumeVisible = false;
    m_folderResumeText.clear();
    m_folderResumeProgress = 0;
    m_folderInfoH = 0.0f;
    m_pendingFolderFocus = false;
    m_folderPathPieces.clear();
    m_pathRect = Rect{};
    m_logoRect = Rect{};
    m_folderPlayRect = Rect{};
    m_folderFavRect = Rect{};
    m_folderWatchRect = Rect{};
    m_resumeTextRect = Rect{};
    m_resumeBarRect = Rect{};
    m_favoriteTabs.clear();
    m_favBarRect = Rect{};
    m_favCache.clear();
    m_favoriteSort.clear();
    m_pendingFavoriteType.clear();
    m_pendingFavoriteSwitch = false;
    m_total = 0;
    m_clock = 0.0;
    m_lastFocus.clear();
    m_pendingInitialCard = true;
    m_badges = ReadCardBadgeStyle(ctx);
    m_prefsTimer = 0.0;
    m_watchedRevision = ctx.watched.Revision();
    m_pendingWatchedRefresh = false;
    m_prefSeq = 0;
    m_prefKey = {};
    m_prefDirectory = false;
    // issue #62：列表排序/布局存账号（getData/setData），账号没有时退回本地兜底。
    // 库根 / 目录 / 收藏 tab 各有自己的 key；分类整类列表官方也有 key（`<x>:list:setting`），
    // 但 issue #62 的键表只列了前三类，这里分类页保持会话内默认、不读写账号。
    if (m_favorite)
    {
      m_prefKey = accountpref::FavoriteListKey(m_favoriteType);
    }
    else if (m_folder)
    {
      // 目录页写 `mdb:list:setting:folder` + 当前目录 guid（`DirectoryListViewModel.s`）。
      // 「其他视频」库里的目录官方用 `other:folder` + 库根 guid 存除 view_type 外的字段，
      // view_type 仍走 `folder` 这一套；issue #62 键表按目录 guid 统一用 folder，与官方写口径一致。
      m_prefKey = accountpref::DirectoryListKey(m_guid, false);
      m_prefDirectory = true;
    }
    else if (!m_classify)
    {
      m_prefKey = accountpref::LibraryListKey(m_guid);
    }
    // IPTV 库（官方 `MediaLibraryListViewModel.j`）：无论账号里存的是什么，排序字段强制
    // `sort_title`、方向强制 `ASC`（电视直播没法按添加时间/评分排）。
    m_forceIptvSort = !m_favorite && !m_folder && !m_classify &&
                      m_libraryKind == LibraryKind::Iptv;
    // 进页默认（官方 `C2726xc0.f` / 目录的 `e`）：库根/收藏 DESC + create_time，目录 ASC + sort_title。
    // 库根再按官方 `C0963d2` case 18 的强制规则改写：IPTV 库强制 sort_title ASC；
    // 非 IPTV 且非平铺（`isTiled()==false`）强制 sort_field = sort_title（方向保持）。
    m_sort = m_prefDirectory ? LibrarySort::Name : LibrarySort::DateAdded;
    m_ascending = m_prefDirectory;
    m_viewMode = ViewMode::Vertical;
    if (m_favorite)
    {
      m_sort = LibrarySort::DateAdded;
      m_ascending = false;
    }
    if (m_forceIptvSort)
    {
      m_sort = LibrarySort::Name;
      m_ascending = true;
    }
    else if (!m_favorite && !m_folder && !m_classify && !m_libraryTiled)
    {
      m_sort = LibrarySort::Name;
    }
    // 先按进页默认值立刻发首屏请求（不闪骨架、不拖一帧），同时异步读账号偏好；回包到了
    // 若与当前内存值不同再应用并重载。官方也是先 `C1198fl.j()` 设默认、返回后再 emit 刷新。
    LoadPage(ctx, 1);
    if (!m_prefKey.key.empty()) LoadPreference(ctx);
    if (m_folder)
    {
      m_pendingFolderFocus = true;
      LoadFolderDetail(ctx);
      LoadFolderPlayInfo(ctx);
    }
    FnTv::Log("UI 媒体库：进入 %s（folder=%d favorite=%d）", m_title.c_str(), m_folder ? 1 : 0,
              m_favorite ? 1 : 0);
  }

  // 读当前页的账号偏好（排序 + 版式），回来若与当前值不同就应用并重载列表。
  void LoadPreference(ScreenContext& ctx)
  {
    const uint64_t seq = ++m_prefSeq;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const accountpref::ListKey key = m_prefKey;
    const bool directory = m_prefDirectory;
    accountpref::LoadListPreference(
        ctx, queue, key, directory,
        [this, queue, token, epoch, seq, directory](
            services::accountsettings::ListPreference pref, bool hasValue) {
          queue->Post(0, [this, token, epoch, seq, directory, pref, hasValue]() {
            if (!token->alive || epoch != m_epoch || seq != m_prefSeq) return;
            if (ApplyPreference(pref, hasValue, directory))
              Reload();
          });
        });
  }

  // 返回 true = 排序或版式有变化（调用方需要重载列表）。
  bool ApplyPreference(services::accountsettings::ListPreference const& pref, bool hasValue,
                       bool directory)
  {
    // 账号与本地都没有：进页默认已按库类别与强制规则落定（OnEnter），无需再改。
    if (!hasValue) return false;
    const LibrarySort oldSort = m_sort;
    const bool oldAscending = m_ascending;
    const ViewMode oldView = m_viewMode;
    m_sort = accountpref::SortFromPreference(pref.sortField);
    m_ascending = accountpref::AscendingFromPreference(pref.sortType);
    // 目录页的排序弹窗只给「加入日期 / 标题」两行（官方 `Yh0.t("Directory")`），
    // 账号里读到别的字段（比如从别的页面写进来的评分）时退回目录默认；收藏页按 tab 裁剪字段。
    if (directory && m_sort != LibrarySort::DateAdded && m_sort != LibrarySort::Name)
      m_sort = LibrarySort::Name;
    if (m_favorite && !SortSupported(m_favoriteType, m_sort)) m_sort = LibrarySort::DateAdded;
    // 库根强制（官方 `C0963d2` case 18）：IPTV 库强制 sort_title ASC；
    // 非 IPTV 且非平铺（`isTiled()==false`）强制 sort_field = sort_title（方向保持）。
    // 官方只改字段不改方向：IPTV 在账号里存的不是 title 才连方向一起强制成 ASC；
    // 非 IPTV 非平铺库无条件把字段改成 title（方向保留）。
    if (m_forceIptvSort)
    {
      if (m_sort != LibrarySort::Name)
      {
        m_sort = LibrarySort::Name;
        m_ascending = true;
      }
    }
    else if (!m_favorite && !m_folder && !m_classify && !m_libraryTiled)
    {
      m_sort = LibrarySort::Name;
    }
    m_viewMode = static_cast<ViewMode>(accountpref::ViewKindFromPreference(pref.viewType));
    FnTv::Log("UI 媒体库：偏好 %s|%s sort=%d asc=%d view=%d", m_prefKey.key.c_str(),
              m_prefKey.mdbGuid.c_str(), static_cast<int>(m_sort), m_ascending ? 1 : 0,
              static_cast<int>(m_viewMode));
    return oldSort != m_sort || oldAscending != m_ascending || oldView != m_viewMode;
  }

  void OnLeave(ScreenContext& ctx) override
  {
    (void)ctx;
    if (m_token) m_token->alive = false;
    ++m_epoch;
  }

  void Frame(ScreenContext& ctx, double dtSeconds) override
  {
    m_clock += dtSeconds;
    m_blink += dtSeconds;
    // 设置页改了「评分」开关后，返回本页 1 秒内生效（与首页同一节奏）。
    m_prefsTimer += dtSeconds;
    if (m_prefsTimer >= 1.0)
    {
      m_prefsTimer = 0.0;
      m_badges = ReadCardBadgeStyle(ctx);
    }
    // 详情页刚改过已看状态：覆盖层会立刻影响卡片眼睛；当前列表按 watched 过滤时，
    // 条目集合也要跟着变，否则「已观看」页会留下已取消的条目。
    if (ctx.watched.Revision() != m_watchedRevision)
    {
      m_watchedRevision = ctx.watched.Revision();
      if (HasWatchedFilter())
      {
        if (m_loading) m_pendingWatchedRefresh = true;
        else Reload();
      }
    }
    if (m_pendingWatchedRefresh && !m_loading)
    {
      m_pendingWatchedRefresh = false;
      if (HasWatchedFilter()) Reload();
    }
    if (!m_status.empty())
    {
      m_statusSeconds += dtSeconds;
      if (m_statusSeconds > 3.0) m_status.clear();
    }

    // 官方 `C2838ys` 的 300 ms 展开/收起：这里只推一个 0..1 的线性量，
    // Layout 用 EaseOut 换算成面板高度和网格下移量。
    const float step = static_cast<float>(dtSeconds) / kFilterRevealSeconds;
    if (m_filterOpen)
      m_filterReveal = std::min(1.0f, m_filterReveal + step);
    else
      m_filterReveal = std::max(0.0f, m_filterReveal - step);

    // 官方 `C0394Ow.a(false)`：筛选最后一排 DOWN 到网格时先收起筛选条，
    // 收起动画结束（`C1272gf` case 18）再把焦点交给网格第一张卡。
    if (m_filterExitToGrid && m_filterReveal <= 0.001f)
    {
      m_filterExitToGrid = false;
      if (!m_filterExitCardId.empty())
        Host().Focus().SetFocusById(m_filterExitCardId);
      else
        Host().Focus().SetFocusById("lib-filter");
      m_filterExitCardId.clear();
    }

    // 官方 tab 条「焦点即选中」：焦点回调只记目标，真正切页放在帧里（清列表、发请求）。
    if (m_pendingFavoriteSwitch)
    {
      m_pendingFavoriteSwitch = false;
      if (m_pendingFavoriteType != m_favoriteType) SwitchFavoriteType(m_pendingFavoriteType);
    }

    const std::string& focused = Host().Focus().FocusedId();
    // 首屏数据是异步来的：卡片到达后焦点落到第一张（官方进列表页就在第一张海报上），
    // 滚动直接落位，不走 0 → 180 的动画：那是数据加载的副作用。
    if (m_pendingInitialCard && !m_cards.empty())
    {
      m_pendingInitialCard = false;
      m_scroll.JumpTo(m_grid.TargetOffset(0, m_cards.size()));
      // 目录页官方 `DirectoryListActivity.L()` 把焦点放到操作区首个可见按钮，
      // 由 Layout 在信息块注册完成后调用 `lib-info-fav`，这里不再抢到第一张卡。
      if (!m_folder && focused.rfind("lib-card-", 0) != 0)
        Host().Focus().SetFocusById("lib-card-" + m_cards.front().guid);
    }
    if (!focused.empty() && focused != m_lastFocus) m_lastFocus = focused;
    // 官方 `VerticalGridViewLM.requestChildRectangleOnScreen`：焦点项中心对到视口 1/2，
    // 两端由 clamp 退化成贴边；曲线 DecelerateInterpolator(2.0)（见 ScrollCurve::Quad）。
    // 每帧按当前焦点重算：Layout 在 Frame 之后，翻页/切版式那一帧的 m_grid 还是旧几何；
    // Aim 对「目标未变」是空操作，不会重启动画。
    const int index = CardIndexOf(focused);
    if (index >= 0 && m_panel == PanelKind::None)
      m_scroll.Aim(m_grid.TargetOffset(static_cast<size_t>(index), m_cards.size()), m_clock,
                   ScrollCurve::Quad);
    m_scroll.Step(m_clock);
    m_scroll.Clamp(m_grid.ContentHeight(m_cards.size()), kDesignHeight);

    // 翻页：官方 `CW` mode 2 —— 最后一行可见、且「已加载 < total」时请求下一页。
    if (m_panel == PanelKind::None && !m_loading && m_hasMore && !m_cards.empty() &&
        m_grid.LastRowVisible(m_cards.size(), m_scroll.value))
      LoadPage(Host().Context(), m_page + 1);
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    m_cardsRect.clear();

    // 加载态（官方 `skeleton_vertical_poster` 期间）：内容区只有骨架，标题栏和筛选/排序/布局
    // 胶囊都不在画面里。收藏页例外：悬浮 tab 条属于 Activity 层，加载时仍在且可聚焦（见下），
    // 不再给它塞占位；其余列表页注册一个 1×1 占位接住焦点。
    const bool loadingOnly = m_loading && m_cards.empty() && m_error.empty();
    if (loadingOnly && !m_favorite)
      Host().Focus().Add("lib-loading", Rect{0.0f, 0.0f, 1.0f, 1.0f}, true, []() {}, {}, -1.0f);

    // 目录页操作区（官方 `ll_folder_info`）的纵向高度：信息块参与页头 Scroll 位移，
    // 网格顶 = u(24) + topMargin(156) + 信息块高（`MoviesListView.b()`）。
    const bool folderVisible = m_folder && !loadingOnly;
    float folderInfoH = 0.0f;
    if (folderVisible)
    {
      folderInfoH = kFolderInfoPadY * 2.0f + kFolderPathLineH;
      if (!m_folderLogoUrl.empty()) folderInfoH += kFolderLogoTop + kFolderLogoH;
      folderInfoH += kFolderButtonsTop + kFolderButtonSize;
      if (m_folderResumeVisible)
        folderInfoH += kFolderResumeTop + kFolderPathLineH + kFolderProgressTop +
                       kFolderProgressH + kFolderProgressBottom;
    }
    m_folderInfoH = folderInfoH;
    if (m_folder) m_header.height = kHeaderH + folderInfoH;

    // 【注册顺序 = 默认焦点顺序】FocusManager 取第一个可聚焦项按 Add 顺序，
    // 所以海报网格要先于筛选/排序按钮注册 —— 官方 view_movies_list2.xml 里
    // rl_movies_list 也排在 cl_title（含 filter_view）之前，进媒体库焦点落在第一张海报。
    // 注册顺序按「网格 → 收藏 tab → 筛选/排序」，别按代码阅读顺序随手 Add。

    // 标题栏：官方 `view_movies_list2.xml` 的 `cl_title` 高 134、左右内边距 80，
    // `tv_title` 32sp、paddingTop/Bottom 20、底对齐 → 文字盒子占 54..134；
    // 三颗胶囊（`filter_view`）上下约束到 `tv_title` → 垂直居中在 94，即 48 高的胶囊 y=70..118。
    // 页头属于内容层，滚动时整体上移（HeaderBand），命中矩形与绘制共用同一份坐标。
    // 收藏页整块下移 80（官方 `title_top`），顶部让给悬浮 tab 条。
    const float bandOffset = m_header.Offset(m_scroll.value);
    const float headY = bandOffset + m_header.top;
    m_headerRect = Rect{80.0f, headY, 1760.0f, kHeaderH};
    m_titleRect = Rect{80.0f, headY + 54.0f,
                       std::min(tm.MeasureText(Wide(m_title), Text(32.0f, style::textTitle)).w,
                                900.0f),
                       80.0f};
    // 官方标题栏四段：`tv_title`(库名/媒体库) + 1×28 竖线 + `tv_subtitle`(库名，32sp) + `tv_count`(共 N 项，28sp)，
    // 相邻间距 20/20/24。收藏页的副标题是当前 tab 的类型（`setSubtitle(person/telecast/…)`）。
    m_subtitleText = m_favorite ? FavoriteTypeLabel() : m_libraryName;
    if (!m_favorite && m_subtitleText == m_title) m_subtitleText.clear();
    float headX = m_titleRect.Right();
    m_subtitleRect = Rect{};
    if (!m_subtitleText.empty())
    {
      m_titleDividerRect = Rect{headX + 20.0f, headY + 80.0f, 1.0f, 28.0f};
      TextStyle sub = Text(32.0f, style::textTitle);
      const float subW = tm.MeasureText(Wide(m_subtitleText), sub).w;
      m_subtitleRect = Rect{m_titleDividerRect.Right() + 20.0f, headY + 54.0f, subW, 80.0f};
      headX = m_subtitleRect.Right();
    }
    else
    {
      m_titleDividerRect = Rect{};
    }
    m_countRect = Rect{headX + 24.0f, headY + 54.0f, 400.0f, 80.0f};
    const float pillY = headY + 70.0f;
    TextStyle pillText = Text(26.0f, color::textProse, style::weightBold);
    // 官方收藏页三颗胶囊都在：`view_filter_tab.xml` 从不按页面隐藏，只有「人物」tab 由
    // `C0234Ir.T()` 隐藏 `llFilterView`（人物没有类型/地区筛选）。收藏页的标签请求带
    // `is_favorite=1`（`LoadFilterTags`），没有收藏时服务端给空组，面板就是空的。
    const bool showFilter = !m_favorite || m_favoriteType != "Person";
    const float filterW = 28.0f + 8.0f + tm.MeasureText(FilterLabel(), pillText).w + 28.0f;
    const float sortW = 28.0f + 8.0f + tm.MeasureText(Wide(SortLabel()), pillText).w + 28.0f;
    const float layoutW = 28.0f + 8.0f + tm.MeasureText(L"布局", pillText).w + 28.0f;
    float pillRight = 1920.0f - 80.0f;
    m_layoutRect = Rect{pillRight - layoutW, pillY, layoutW, 48.0f};
    pillRight = m_layoutRect.x - 40.0f;
    m_sortRect = Rect{pillRight - sortW, pillY, sortW, 48.0f};
    m_filterRect = showFilter
                       ? Rect{m_sortRect.x - 40.0f - filterW, pillY, filterW, 48.0f}
                       : Rect{};

    float listTop = kHeaderH;

    // 收藏页 6 个 tab（官方 `activity_favorite.xml` 的悬浮条，不是内容层的一部分）：
    // 条宽 = 各项宽度合计 + 两侧 8，水平居中；条本身随滚动上移（`FavoriteActivity.k()`）。
    if (m_favorite)
    {
      TextStyle tabStyle = Text(32.0f, style::textDesc, style::weightBold, HAlign::Center,
                                VAlign::Middle);
      float widths[kFavoriteTabCount] = {};
      float barW = kFavTabPad * 2.0f;
      for (int i = 0; i < kFavoriteTabCount; ++i)
      {
        widths[i] = tm.MeasureText(Wide(kFavoriteTabLabels[i]), tabStyle).w + kFavTabItemPadX * 2.0f;
        barW += widths[i];
      }
      const float tabOffset =
          std::min(std::max(m_scroll.value, 0.0f), kFavTabTravel + kFavTabH);
      const float barX = (kDesignWidth - barW) * 0.5f;
      const float barY = kFavTabTop - tabOffset;
      m_favBarRect = Rect{barX, barY, barW, kFavTabH};
      m_favoriteTabs.assign(kFavoriteTabCount, Rect{});
      float x = barX + kFavTabPad;
      for (int i = 0; i < kFavoriteTabCount; ++i)
      {
        const Rect rect{x, barY + kFavTabPad, widths[i], kFavTabItemH};
        m_favoriteTabs[static_cast<size_t>(i)] = rect;
        const std::string value = kFavoriteTabValues[i];
        // tab 条是 Activity 层：加载/切页期间仍然可聚焦（官方骨架只盖内容区），
        // 否则切页一开始焦点就会被 `lib-loading` 顶掉，左右键再也到不了 tab。
        // 官方 `TrBoxHorizontalTabLayout` 在焦点变化时就切 Fragment（不是按 A），
        // 回调只记目标、下一帧再切，避免在焦点回调里清列表/发请求。
        // 筛选内联条展开时 tab 条仍绘制，但不参与焦点：UP 从第一行标签回筛选胶囊，
        // 不会误触「焦点即切页」把筛选条件带到另一个 tab。
        if (!m_filterOpen)
          AddFocus("lib-favtab-" + std::to_string(i), rect,
                   [this, value]() { SwitchFavoriteType(value); }, -1.0f, "lib-favtabs", false,
                   1.0f, ZoomTiming::Leanback, [this, value](bool focused) {
                     if (!focused) return;
                     m_pendingFavoriteType = value;
                     m_pendingFavoriteSwitch = true;
                   });
        x += widths[i];
      }
    }
    else
    {
      m_favBarRect = Rect{};
      m_favoriteTabs.clear();
    }

    m_folderPathPieces.clear();
    m_pathRect = Rect{};
    m_logoRect = Rect{};
    m_folderPlayRect = Rect{};
    m_folderFavRect = Rect{};
    m_folderWatchRect = Rect{};
    m_resumeTextRect = Rect{};
    m_resumeBarRect = Rect{};
    if (folderVisible)
    {
      const float infoTop = bandOffset + kFolderInfoMarginTop;
      float infoY = infoTop + kFolderInfoPadY;
      m_pathRect = Rect{kFolderInfoPadX, infoY, kDesignWidth - kFolderInfoPadX * 2.0f,
                        kFolderPathLineH};
      BuildFolderPathPieces(tm, bandOffset);
      infoY += kFolderPathLineH;
      if (!m_folderLogoUrl.empty())
      {
        m_logoRect = Rect{kFolderInfoPadX, infoY + kFolderLogoTop, 0.0f, kFolderLogoH};
        infoY += kFolderLogoTop + kFolderLogoH;
      }
      const float buttonsY = infoY + kFolderButtonsTop;
      float bx = kFolderInfoPadX;
      if (m_folderPlayable)
      {
        const float playW = FolderPlayButtonWidth(tm);
        m_folderPlayRect = Rect{bx, buttonsY, playW, kFolderButtonSize};
        AddFocus("lib-info-play", m_folderPlayRect, [this]() { OnFolderPlay(); }, -1.0f,
                 "lib-info-buttons", false, 1.1f, ZoomTiming::Leanback);
        bx += playW + kFolderButtonGap;
      }
      m_folderFavRect = Rect{bx, buttonsY, kFolderButtonSize, kFolderButtonSize};
      AddFocus("lib-info-fav", m_folderFavRect, [this]() { ToggleFolderFavorite(); }, -1.0f,
               "lib-info-buttons", false, 1.1f, ZoomTiming::Leanback);
      bx += kFolderButtonSize + kFolderButtonGap;
      m_folderWatchRect = Rect{bx, buttonsY, kFolderButtonSize, kFolderButtonSize};
      AddFocus("lib-info-watch", m_folderWatchRect, [this]() { ToggleFolderWatched(); }, -1.0f,
               "lib-info-buttons", false, 1.1f, ZoomTiming::Leanback);
      infoY = buttonsY + kFolderButtonSize;
      if (m_folderResumeVisible)
      {
        m_resumeTextRect = Rect{kFolderInfoPadX, infoY + kFolderResumeTop,
                                kDesignWidth - kFolderInfoPadX * 2.0f, kFolderPathLineH};
        infoY += kFolderResumeTop + kFolderPathLineH;
        m_resumeBarRect = Rect{kFolderInfoPadX, infoY + kFolderProgressTop, kFolderProgressW,
                               kFolderProgressH};
      }
    }

    // 官方 `MoviesListView.b()`：网格 paddingTop = 24 + (24 + movies_top)。
    // 内联 Expander：面板是标题栏与网格之间的布局带，`reveal` 0..1（EaseOut）同时决定
    // 面板高度和网格下移量，网格在布局上不会与面板重叠。
    const float baseGridTop =
        m_favorite ? kFavGridTop
                   : (m_folder ? kFolderInfoMarginTop + kFolderGridLead + folderInfoH
                               : listTop + kGridTopGap);
    m_filterMetrics = ComputeFilterBand(tm, baseGridTop);
    const float filterPanelH =
        static_cast<float>(m_filterGroups.size()) * m_filterMetrics.rowH;
    const float reveal = 1.0f - (1.0f - m_filterReveal) * (1.0f - m_filterReveal);
    m_filterBarRect = Rect{};
    if (reveal > 0.001f && !m_filterGroups.empty())
    {
      m_filterBarRect = Rect{0.0f, m_filterMetrics.top, kDesignWidth, filterPanelH * reveal};
      m_tagScroll.resize(m_filterGroups.size(), 0.0f);
      const std::string& focused = Host().Focus().FocusedId();
      for (size_t g = 0; g < m_filterGroups.size(); ++g)
      {
        auto const& group = m_filterGroups[g];
        std::vector<float> widths;
        widths.reserve(group.options.size());
        float totalW = 0.0f;
        for (auto const& option : group.options)
        {
          const float width = TagWidth(tm, Wide(option.label));
          widths.push_back(width);
          totalW += width + kFilterTagGap;
        }
        if (!widths.empty()) totalW -= kFilterTagGap;

        // 焦点进入本行时把标签滚到可视区；其余情况保持原偏移。
        const std::string prefix = "lib-tag-" + std::to_string(g) + "-";
        int focusedIndex = -1;
        if (focused.rfind(prefix, 0) == 0)
        {
          try
          {
            focusedIndex = std::stoi(focused.substr(prefix.size()));
          }
          catch (...)
          {
            focusedIndex = -1;
          }
        }
        float& offset = m_tagScroll[g];
        const float maxOffset = std::max(0.0f, totalW - m_filterMetrics.tagViewportW);
        if (focusedIndex >= 0 && focusedIndex < static_cast<int>(widths.size()))
        {
          float left = m_filterMetrics.tagX;
          for (int i = 0; i < focusedIndex; ++i)
            left += widths[static_cast<size_t>(i)] + kFilterTagGap;
          const float right = left + widths[static_cast<size_t>(focusedIndex)];
          const float viewLeft = m_filterMetrics.tagX + offset;
          if (left < viewLeft) offset -= viewLeft - left;
          else if (right > m_filterMetrics.tagX + m_filterMetrics.tagViewportW + offset)
            offset += right - (m_filterMetrics.tagX + m_filterMetrics.tagViewportW + offset);
        }
        offset = std::max(0.0f, std::min(offset, maxOffset));

        std::function<bool(Key)> onDirection;
        if (g + 1 == m_filterGroups.size())
        {
          onDirection = [this](Key key) {
            if (key != Key::DPadDown && key != Key::Down && key != Key::LeftThumbDown)
              return false;
            ExitFilterToGrid();
            return true;
          };
        }
        float tagX = m_filterMetrics.tagX - offset;
        for (size_t i = 0; i < group.options.size(); ++i)
        {
          const std::wstring label = Wide(group.options[i].label);
          const Rect rect{tagX,
                          m_filterMetrics.top + static_cast<float>(g) * m_filterMetrics.rowH +
                              (m_filterMetrics.rowH - m_filterMetrics.tagH) * 0.5f,
                          widths[i], m_filterMetrics.tagH};
          const std::string key = group.key;
          const std::string value = group.options[i].key;
          AddFocus("lib-tag-" + std::to_string(g) + "-" + std::to_string(i), rect,
                   [this, key, value]() { ToggleTag(key, value); }, -1.0f,
                   "lib-tags-" + std::to_string(g), false, 1.0f, ZoomTiming::Leanback, {},
                   onDirection);
          tagX += widths[i] + kFilterTagGap;
        }
      }
    }
    else
    {
      m_tagScroll.clear();
    }

    // 官方 `MoviesListView.b()`：媒体库/目录 `movies_top=132` → 180；收藏页 220 → 268
    // （tab 条是悬浮层，不进内容坐标）。
    // 版式（官方 `dialog_select_layout.xml`）：竖幅海报 6 列 260×390、横幅海报 4 列 410×230、列表 1 列整行。
    int columns = 6;
    float cardW = style::cardWidth;
    float posterH = style::cardHeight;
    float textH = 88.8f;  // 12 + 标题行 40.6 + 年份行 36.2（官方 item_movies 实测）
    float gapY = 48.0f;   // 官方海报装饰底 48、列表装饰底 12
    if (m_viewMode == ViewMode::Horizontal)
    {
      columns = 4;
      cardW = 410.0f;
      posterH = 230.0f;
    }
    else if (m_viewMode == ViewMode::List)
    {
      // 官方 `item_list_movies`：整行 1808 宽、自身 padding 12（marginStart −12 抵掉左内距）→
      // 行高 = 120 海报 + 上下各 12 = 144；ItemDecoration 底部 12（`C0968d40(0, u(12), 0)`）。
      columns = 1;
      cardW = kDesignWidth - 80.0f - 32.0f;
      posterH = 120.0f;
      textH = 24.0f;
      gapY = 12.0f;
    }
    m_grid = GridMetrics{};
    m_grid.spans = columns;
    m_grid.itemW = cardW;
    m_grid.posterH = posterH;
    m_grid.itemH = posterH + textH;
    m_grid.gapY = gapY;
    m_grid.padTop =
        baseGridTop + reveal * (filterPanelH + kFilterBottomGap - kFilterTopGap);
    m_grid.padLeft = 80.0f;
    m_grid.padRight = 32.0f;
    m_grid.padBottom = 96.0f;
    m_grid.viewportW = kDesignWidth;
    m_grid.viewportH = kDesignHeight;
    // 内容高度变了（翻页 / 切筛选）就重新夹取滚动量；焦点项的对齐在 Frame 里做。
    m_scroll.Clamp(m_grid.ContentHeight(m_cards.size()), kDesignHeight);

    for (size_t i = 0; i < m_cards.size(); ++i)
    {
      const Rect view = m_grid.ItemRect(i, m_scroll.value);
      m_cardsRect.push_back(view);
      const MediaCard& card = m_cards[i];
      // 官方海报卡：1.1 放大、120 ms、DecelerateInterpolator(1.0)（`O4.a`），不是 Leanback 的 150 ms。
      // 方向导航照 `VerticalGridViewLM.q0`：行内左右不环绕，上下按列跨行（等宽列 + 行分组即可）。
      const float zoom =
          m_viewMode == ViewMode::List ? style::focusZoomListRow : style::focusZoomSmall;
      AddFocus("lib-card-" + card.guid, view,
               [this, i]() { ActivateCard(static_cast<int>(i)); }, -1.0f,
               "lib-row-" + std::to_string(i / static_cast<size_t>(columns)), false, zoom,
               ZoomTiming::ListCard);
    }
    m_emptyArea = Rect{80.0f, m_grid.padTop, 1760.0f, 300.0f};
    if (!m_error.empty())
      AddFocus("lib-retry", Rect{860.0f, m_grid.padTop + 160.0f, 200.0f, 64.0f},
               [this]() { Reload(); }, 32.0f);

    // 筛选/排序/布局最后注册：网格为空（空库、加载失败）时才轮到它们当默认焦点。
    // 加载态（loadingOnly）不注册：官方这时候连标题栏都没有。
    if (!loadingOnly)
    {
      if (!m_filterRect.IsEmpty())
        AddFocus("lib-filter", m_filterRect, [this]() { OpenFilterBar(); }, 8.0f, "lib-actions");
      AddFocus("lib-sort", m_sortRect, [this]() { OpenSortPanel(); }, 8.0f, "lib-actions");
      AddFocus("lib-layout", m_layoutRect, [this]() { OpenLayoutPanel(); }, 8.0f, "lib-actions");
    }

    if (folderVisible && m_pendingFolderFocus && m_folderDetailDone && m_folderPlayInfoDone &&
        !m_folderFavRect.IsEmpty())
    {
      m_pendingFolderFocus = false;
      const std::string& focused = Host().Focus().FocusedId();
      // 列表先于 play/info 回来时焦点已兜底在收藏按钮；用户主动移到别处后不再抢回播放按钮。
      if (focused.empty() || focused == "lib-info-fav")
        Host().Focus().SetFocusById(!m_folderPlayRect.IsEmpty() ? "lib-info-play" : "lib-info-fav");
    }

    if (m_panel != PanelKind::None) LayoutPanel();
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    // 官方列表/收藏页根布局是 `bg_content_0`（`view_movies_list2.xml:2`、`activity_favorite.xml:2`）；
    // 顶栏/侧栏/登录页才用 `bg_content_1`，两者只差 5/255，但会影响半透明胶囊的叠色。
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent0);

    // 加载态：标题栏、筛选/排序/布局胶囊都不在画面里，内容区换成官方骨架。
    // 列表/目录是 `skeleton_vertical_poster`（上边距 132）；收藏页是 `skeleton_favorite`（260），
    // 且 tab 条在官方属于 Activity 层，加载时仍然显示。
    if (m_loading && m_cards.empty() && m_error.empty())
    {
      if (m_favorite) DrawFavoriteTabs(dc);
      SkeletonStyle skeleton;
      const float phase = SkeletonPhase(m_clock, skeleton.periodSec);
      if (m_favorite) DrawSkeletonFavorite(dc, skeleton, phase);
      else DrawSkeletonListPage(dc, skeleton, phase);
      if (!m_status.empty()) DrawStatus(dc);
      return;
    }

    // 官方全程 `clipChildren=false`、`clipToPadding=false`：内容只按屏幕裁剪，
    // 网格从 0 铺到 1080；页头跟着滚出去（HeaderBand），放大溢出的卡片不会压住标题。
    dc.PushClip(Rect{0.0f, 0.0f, kDesignWidth, kDesignHeight});
    for (size_t i = 0; i < m_cards.size() && i < m_cardsRect.size(); ++i)
    {
      if (Host().Focus().IsFocused("lib-card-" + m_cards[i].guid)) continue;
      // 长列表只画视口内的项（官方由 RecyclerView 回收，这里只做必要的裁剪）。
      if (!m_grid.Visible(i, m_scroll.value)) continue;
      DrawCard(dc, m_cards[i], m_cardsRect[i]);
    }
    // 聚焦卡最后画：官方 `TrBoxRecyclerView` 把选中子项排到最后，放大后压住相邻卡。
    for (size_t i = 0; i < m_cards.size() && i < m_cardsRect.size(); ++i)
    {
      if (!Host().Focus().IsFocused("lib-card-" + m_cards[i].guid)) continue;
      DrawCard(dc, m_cards[i], m_cardsRect[i]);
    }
    dc.PopClip();

    DrawHeader(dc);
    if (m_favorite) DrawFavoriteTabs(dc);
    if (m_folder && !m_pathRect.IsEmpty()) DrawFolderInfo(dc);

    if (!m_error.empty())
    {
      DrawStateMessage(dc, m_emptyArea, Wide(m_error), L"按 A 重试", true);
      DrawPill(dc, Rect{860.0f, m_emptyArea.y + 160.0f, 200.0f, 64.0f}, L"重试",
               Host().Focus().IsFocused("lib-retry"), false, 28.0f);
    }
    else if (m_cards.empty() && !m_loading)
    {
      DrawStateMessage(dc, m_emptyArea,
                       m_favorite ? L"这个分类还没有收藏" : L"这个媒体库还没有内容", L"", false);
    }

    if (m_filterReveal > 0.001f) DrawFilterBar(dc);
    if (m_panel != PanelKind::None) RenderPanel(dc);
    if (!m_status.empty()) DrawStatus(dc);
  }

  bool OnBack(ScreenContext&) override
  {
    if (m_panel != PanelKind::None)
    {
      // PopModal 已记住打开者（排序/布局胶囊），关闭后由作用域栈恢复焦点。
      ClosePanel();
      return true;
    }
    if (m_filterOpen)
    {
      m_filterOpen = false;
      m_filterExitToGrid = false;
      m_filterExitCardId.clear();
      Host().Focus().SetFocusById("lib-filter");
      return true;
    }
    return false;
  }

  std::string DebugState() const override
  {
    return "title=" + m_title + " cards=" + std::to_string(m_cards.size()) +
           " page=" + std::to_string(m_page) + " folder=" + (m_folder ? "1" : "0") +
           " favorite=" + (m_favorite ? "1" : "0") +
           " panel=" + std::to_string(static_cast<int>(m_panel)) +
           " filter=" + (m_filterOpen ? "1" : "0") +
           " groups=" + std::to_string(m_filterGroups.size()) + " groupSig=" + FilterSignature() +
           " filterTop=" + std::to_string(static_cast<int>(m_filterBarRect.y)) +
           " filterH=" + std::to_string(static_cast<int>(m_filterBarRect.h)) +
           " gridTop=" + std::to_string(static_cast<int>(m_grid.padTop)) +
           " badges=" + std::string(m_badges.score ? "1" : "0") +
           (m_badges.watched ? "1" : "0") + (m_badges.resolution ? "1" : "0") +
           " watchedRev=" + std::to_string(m_watchedRevision) +
           " tags=" + std::to_string(m_selectedTags.size()) +
           " view=" + std::to_string(static_cast<int>(m_viewMode)) +
           " error=" + (m_error.empty() ? "0" : "1") +
           " loading=" + (m_loading ? "1" : "0") + " sort=" + std::to_string((int)m_sort) +
           " asc=" + (m_ascending ? "1" : "0") + " cat=" + std::to_string((int)m_category) +
           " favType=" + m_favoriteType + " folderInfo=" + (m_pathRect.IsEmpty() ? "0" : "1") +
           " fav=" + (m_folderFavorite ? "1" : "0") +
           " watched=" + (m_folderWatched ? "1" : "0") +
           " playable=" + (m_folderPlayable ? "1" : "0") +
           " resume=" + (m_folderResumeVisible ? "1" : "0") +
           " infoH=" + std::to_string(static_cast<int>(m_folderInfoH)) +
           " folderPath=" + Narrow(FolderPathDebugText());
  }

private:
  struct PanelRow
  {
    std::wstring label;
    std::string kind;  // category / sort / asc / desc / layout
    int value = 0;
    bool header = false;
    bool selected = false;
    bool dividerAfter = false;  // 排序弹窗里「升序/降序」前的那条分隔线（dialog_sort_list.xml）
    Rect rect;
    std::string focusId;
  };

  // 官方 `dialog_select_layout.xml` 的三种版式：竖幅海报 6 列、横幅海报 4 列、列表 1 列。
  // （海报墙那种二级组合只对「其他视频」开放，`MoviesListView.w` 才为 true，这里先不做。）
  enum class ViewMode
  {
    Vertical = 0,
    Horizontal,
    List,
    Grid,
  };

  void AddFocus(std::string id, Rect rect, std::function<void()> activate, float radius,
                std::string row = {}, bool rowWrap = false, float zoom = 1.0f,
                ZoomTiming timing = ZoomTiming::Leanback,
                std::function<void(bool)> onFocusChanged = {},
                std::function<bool(Key)> onDirection = {})
  {
    Host().Focus().Add(id, rect, true, std::move(activate), std::move(onFocusChanged), radius,
                       std::move(row), rowWrap, zoom, timing, std::move(onDirection));
  }

  void AddFocusModal(std::string id, Rect rect, std::function<void()> activate, float radius)
  {
    Host().Focus().AddModal(id, rect, true, std::move(activate), {}, radius);
  }

  // 焦点 id → 卡片下标（-1 = 不在网格里）。卡片上限是一页 50 条，线性扫足够。
  int CardIndexOf(std::string const& id) const
  {
    if (id.rfind("lib-card-", 0) != 0) return -1;
    for (size_t i = 0; i < m_cards.size(); ++i)
      if (id == "lib-card-" + m_cards[i].guid) return static_cast<int>(i);
    return -1;
  }

  bool HasWatchedFilter() const
  {
    return m_selectedTags.find("watched") != m_selectedTags.end();
  }

  // supersede：「重载」（切 tab / 改筛选 / 改排序）允许顶掉在飞的请求；
  // 翻页仍串行，否则滚动触发会叠请求。
  void LoadPage(ScreenContext& ctx, int page, bool supersede = false)
  {
    if (m_loading && !supersede) return;
    // 官方进库就 `setFilterData()`：筛选标签（含 genres/locate 两张显示名表）在列表数据之前就到，
    // 之后再进详情页时 genres 才能显示成中文名而不是 id。
    if (!m_filterGroupsLoaded && !m_filterGroupsLoading) LoadFilterTags();
    m_loading = true;
    m_error.clear();
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    const int requestPage = page;
    auto onCards = [this, queue, token, epoch, requestPage](
                       ApiResult result, std::vector<MediaCard> cards, int total) {
      queue->Post(0, [this, token, epoch, requestPage, result, total,
                      cards = std::move(cards)]() {
        if (!token->alive) return;
        // 过期响应整体丢弃：`m_loading` 归最新一次请求（supersede 之后旧请求不再代表加载态）。
        if (epoch != m_epoch) return;
        m_loading = false;
        if (!result.transportOk)
        {
          m_error = "连不上服务器";
          return;
        }
        if (result.code != 0)
        {
          m_error = "读取失败（code=" + std::to_string(result.code) + "）";
          return;
        }
        if (requestPage == 1) m_cards.clear();
        m_page = requestPage;
        // 「共 N 项」用服务端 total（官方 tv_count = plurals.movies_count_s）；
        // total 缺失时退化成「已加载条数」，至少不会显示 0。
        m_total = total > 0 ? total : static_cast<int>(m_cards.size() + cards.size());
        for (auto& card : cards) m_cards.push_back(std::move(card));
        // 空页即到底：total 比实际条数大的服务端、或过滤条件变化时，翻页不能空转成请求风暴。
        m_hasMore = !cards.empty() && static_cast<int>(m_cards.size()) < m_total;
        FnTv::Log("UI 媒体库：第 %d 页 +%zu 条（累计 %zu）", requestPage, cards.size(),
                  m_cards.size());
      });
    };

    if (m_favorite)
    {
      std::vector<std::pair<std::string, std::string>> tags;
      for (auto const& tag : m_selectedTags) tags.push_back(tag);
      ctx.vod.GetFavoriteListAsync(m_favoriteType, requestPage, 50, m_sort, m_ascending, tags,
                                   onCards);
      return;
    }
    ItemListQuery query;
    if (m_classify)
      query = MakeCategoryQuery(m_classifyType);
    else if (m_folder)
      query = MakeFolderQuery(m_guid);
    else
      query = MakeLibraryRootQuery(m_guid, m_libraryKind);
    query.page = requestPage;
    query.sort = m_sort;
    query.ascending = m_ascending;
    // 筛选面板里的「影视类型」是用户覆盖：库根默认的四类/两类策略只在没有 type 选择时生效。
    for (auto const& [key, value] : m_selectedTags)
    {
      if (key == "type")
      {
        const auto parsed = ParseMediaType(value);
        if (parsed != MediaType::Unknown) query.types = {parsed};
        continue;
      }
      query.tags.push_back({key, value});
    }
    if (!m_folder && !m_classify && m_libraryKind == LibraryKind::Unknown)
      FnTv::Log("UI 媒体库：库类型未知，按普通库四类处理 guid=%s", m_guid.c_str());
    ctx.vod.GetItemsAsync(query, onCards);
  }

  void Reload()
  {
    // 筛选/排序/重试会改变列表口径，按类型缓存整体作废。
    m_favCache.clear();
    m_cards.clear();
    m_scroll.Reset();
    m_pendingInitialCard = true;
    m_page = 0;
    m_error.clear();
    ++m_epoch;
    LoadPage(Host().Context(), 1, true);
  }

  void ActivateCard(int index)
  {
    if (index < 0 || index >= static_cast<int>(m_cards.size())) return;
    const MediaCard& card = m_cards[static_cast<size_t>(index)];
    if (card.isFolder)
    {
      ScreenParams params;
      params.guid = card.guid;
      params.title = card.title;
      params.extra.push_back({"parentTitle", m_title});
      params.extra.push_back({"folder", "1"});
      // 目录页 `tv_path` 用的面包屑：根（库名）+ 目录段，逐层累加后传递（官方 jump_list 同形）。
      std::string root = m_folder ? FolderRootUtf8() : m_libraryName;
      if (root.empty()) root = m_title;
      std::vector<std::string> trail = m_folder ? m_folderTrail : std::vector<std::string>{};
      trail.push_back(card.title);
      std::string trailJoined;
      for (size_t i = 0; i < trail.size(); ++i)
      {
        if (i > 0) trailJoined.push_back('\x1f');
        trailJoined += trail[i];
      }
      params.extra.push_back({"folderRoot", root});
      params.extra.push_back({"folderTrail", trailJoined});
      Host().Nav().Push("library", std::move(params));
      return;
    }
    if (card.guid.empty()) return;
    // 收藏「全部」是混合类型（人物/影视都在一屏），按官方 `AbstractC0860bz.T` 路由。
    OpenMediaCard(Host(), card);
  }

  // 只在「已有一页数据、且没在加载/出错」时保存；空结果（page>0）也存，
  // 否则空 tab 每次聚焦都会重拉一次。
  void SaveFavoriteCache()
  {
    if (!m_favorite || m_page <= 0 || m_loading || !m_error.empty()) return;
    FavoriteTabCache& cache = m_favCache[m_favoriteType];
    cache.cards = m_cards;
    cache.total = m_total;
    cache.page = m_page;
    cache.hasMore = m_hasMore;
    cache.scroll = m_scroll.value;
    cache.viewMode = m_viewMode;
    cache.loaded = true;
  }

  void SaveFavoriteFilterState()
  {
    if (!m_favorite) return;
    auto& state = m_favFilters[m_favoriteType];
    state.groups = m_filterGroups;
    state.selected = m_selectedTags;
    state.loaded = m_filterGroupsLoaded;
  }

  void RestoreFavoriteFilterState(std::string const& type)
  {
    auto found = m_favFilters.find(type);
    if (found == m_favFilters.end())
    {
      m_filterGroups.clear();
      m_selectedTags.clear();
      m_filterGroupsLoaded = false;
      return;
    }
    m_filterGroups = found->second.groups;
    m_selectedTags = found->second.selected;
    m_filterGroupsLoaded = found->second.loaded;
  }

  void SwitchFavoriteType(std::string const& value)
  {
    if (m_favoriteType == value) return;
    if (m_favorite)
    {
      // 官方每个 tab 有自己的排序设置（`favorite:list:setting:<type>`）和筛选分组
      // （每个 Fragment 一个 `MoviesViewModel`）；切走前先存，切回来后恢复。
      SaveFavoriteFilterState();
      m_favoriteSort[m_favoriteType] = {m_sort, m_ascending};
      auto saved = m_favoriteSort.find(value);
      if (saved != m_favoriteSort.end() && SortSupported(value, saved->second.first))
      {
        m_sort = saved->second.first;
        m_ascending = saved->second.second;
      }
      else
      {
        m_sort = LibrarySort::DateAdded;
        m_ascending = false;
      }
      SaveFavoriteCache();
      m_favoriteType = value;
      m_prefKey = accountpref::FavoriteListKey(value);
      m_prefDirectory = false;
      RestoreFavoriteFilterState(value);
      m_filterGroupsLoading = false;
      m_filterOpen = false;
      m_filterReveal = 0.0f;
      m_filterExitToGrid = false;
      m_filterExitCardId.clear();
      auto found = m_favCache.find(value);
      if (found != m_favCache.end() && found->second.loaded)
      {
        m_cards = found->second.cards;
        m_total = found->second.total;
        m_page = found->second.page;
        m_hasMore = found->second.hasMore;
        m_scroll.JumpTo(found->second.scroll);
        m_viewMode = found->second.viewMode;
        m_error.clear();
        m_loading = false;
        m_pendingInitialCard = false;
        ++m_epoch;  // 作废上一个 tab 在飞的请求
        if (!m_filterGroupsLoaded) LoadFilterTags();
        return;
      }
    }
    else
    {
      m_favoriteType = value;
      RestoreFavoriteFilterState(value);
      m_filterGroupsLoading = false;
    }
    m_viewMode = ViewMode::Vertical;
    m_cards.clear();
    m_scroll.Reset();
    // 官方切 tab 只换 Fragment，焦点留在 tab 条上；这里不能再用「数据到了抢首卡」。
    m_pendingInitialCard = false;
    m_page = 0;
    m_total = 0;
    m_hasMore = false;
    m_error.clear();
    ++m_epoch;
    // 每个收藏 tab 有自己的账号偏好 key（`favorite:list:setting:<type>`），切过去先读它。
    m_prefSeq = 0;
    LoadPage(Host().Context(), 1, true);
    if (!m_prefKey.key.empty()) LoadPreference(Host().Context());
  }

  // 收藏页 header 的副标题 = 当前 tab 的类型（官方 `C0234Ir.T()` 的 `setSubtitle`：
  // Person→人物、TV→电视节目、Movie→电影、Episode→单集、LiveChannel→电视直播、其余→全部）。
  std::string FavoriteTypeLabel() const
  {
    if (m_favoriteType == "TV") return "电视节目";
    if (m_favoriteType == "Movie") return "电影";
    if (m_favoriteType == "LiveChannel") return "电视直播";
    if (m_favoriteType == "Episode") return "单集";
    if (m_favoriteType == "Person") return "人物";
    return "全部";
  }

  // 官方筛选胶囊的文案固定是「筛选」（`view_filter_tab.xml` 的 `tv_filter_view`，
  // strings.filtrate），选中条件只体现为 `ll_filter_view.setSelected(true)` 的底色，不改文案。
  std::wstring FilterLabel() const { return L"筛选"; }

  // 排序行集合照官方：
  //   · 收藏 `C0234Ir.T()`：Movie/TV 四种；LiveChannel/Episode/全部只有 create_time + title；
  //     Person 只有 create_time；
  //   · 目录 `Yh0.t("Directory")`：添加日期 + 标题；
  //   · IPTV 库根 `MediaLibraryListActivity.I()`：只有标题；
  //   · 「其他视频」库根：平铺库 添加日期 + 标题，非平铺只有标题（同 `I()` 的 OTHERS 分支）；
  //   · 其余库根 `Yh0.H(false)`：添加日期 / 评分 / 标题 / 发行日期。
  std::vector<LibrarySort> SortOptions(std::string const& type) const
  {
    if (!m_favorite)
    {
      if (m_folder) return {LibrarySort::DateAdded, LibrarySort::Name};
      if (m_libraryKind == LibraryKind::Iptv) return {LibrarySort::Name};
      if (m_libraryKind == LibraryKind::Others)
      {
        if (m_libraryTiled) return {LibrarySort::DateAdded, LibrarySort::Name};
        return {LibrarySort::Name};
      }
      return {LibrarySort::DateAdded, LibrarySort::Rating, LibrarySort::Name, LibrarySort::Year};
    }
    if (type == "Person") return {LibrarySort::DateAdded};
    if (type == "LiveChannel" || type == "Episode" || type.empty())
      return {LibrarySort::DateAdded, LibrarySort::Name};
    return {LibrarySort::DateAdded, LibrarySort::Rating, LibrarySort::Name, LibrarySort::Year};
  }

  bool SortSupported(std::string const& type, LibrarySort sort) const
  {
    for (LibrarySort option : SortOptions(type))
      if (option == sort) return true;
    return false;
  }

  // 官方 `C0235Is.c(field, isFavorite)`：排序胶囊与排序弹窗的行文字都由字段名换出来
  // （按标题/按添加日期/按发行日期/按评分）。`create_time` 在收藏页叫「按收藏日期」，
  // Person 的排序行叫「按添加日期」；升/降序箭头走 `setOtherFilterData(boolean)`。
  std::string SortFieldLabel(int value) const
  {
    switch (static_cast<LibrarySort>(value))
    {
    case LibrarySort::Name: return "按标题";
    case LibrarySort::Rating: return "按评分";
    case LibrarySort::Year: return "按发行日期";
    default:
      return (m_favorite && m_favoriteType != "Person") ? "按收藏日期" : "按添加日期";
    }
  }

  std::string SortLabel() const { return SortFieldLabel(static_cast<int>(m_sort)); }

  // 自测用：分组 key 与选项数。只读，不影响界面。
  std::string FilterSignature() const
  {
    std::string signature;
    for (auto const& group : m_filterGroups)
    {
      signature += group.key;
      signature += ":";
      signature += std::to_string(group.options.size());
      signature += ";";
    }
    return signature;
  }

  static std::wstring CategoryLabel(LibraryCategory category)
  {
    switch (category)
    {
    case LibraryCategory::Movie: return L"电影";
    case LibraryCategory::TvShow: return L"剧集";
    case LibraryCategory::Other: return L"其他视频";
    default: return L"全部";
    }
  }

  // ---------------- 三个弹窗（官方 SortDialog / UpdateLayoutDialog）+ 内联筛选条 ----------------
  // 官方筛选不是弹窗：`view_movies_list2.xml` 的 `rl_filter` 是标题下方的内联标签条
  // （`item_filter_tag.xml`：左侧 220 宽分类名 + 右侧横向标签），展开时把海报网格往下推。
  // 日期与布局才是弹窗（`dialog_sort_list.xml` 534 宽、`dialog_select_layout.xml` 440 宽）。

  void OpenFilterBar()
  {
    m_filterOpen = !m_filterOpen;
    m_filterExitToGrid = false;
    m_filterExitCardId.clear();
    m_panel = PanelKind::None;
    if (m_filterOpen && !m_filterGroupsLoaded && !m_filterGroupsLoading) LoadFilterTags();
    // 官方展开后焦点直接落到第一条标签（`FilterTabView` 的 onClick 里 requestFocus 首个标签），
    // 胶囊只留 `selected` 底色。
    if (m_filterOpen && !m_filterGroups.empty()) Host().Focus().SetFocusById("lib-tag-0-0");
    FnTv::Log("UI 媒体库：筛选条 %s（%zu 组）", m_filterOpen ? "展开" : "收起",
              m_filterGroups.size());
  }

  // 官方 `C0394Ow.a(false)`：在筛选最后一行按 DOWN 时，先把网格滚回顶部、收起筛选条，
  // 收起动画结束后再把焦点交给网格。不能让 FocusManager 直接沿几何寻路到卡片：
  // 面板仍在展开时会随目标卡滚下去，出现「筛选条压住卡片」的假重叠。
  void ExitFilterToGrid()
  {
    if (!m_filterOpen && m_filterReveal <= 0.001f) return;
    m_filterExitToGrid = true;
    m_filterExitCardId = !m_cards.empty() ? "lib-card-" + m_cards.front().guid : "lib-filter";
    m_filterOpen = false;
    m_scroll.JumpTo(0);  // 官方 `MoviesListView.c()`
    FnTv::Log("UI 媒体库：筛选最后一行 DOWN → 收起筛选条，焦点回网格");
  }

  void OpenSortPanel()
  {
    m_panel = PanelKind::Sort;
    m_filterOpen = false;
    m_filterReveal = 0.0f;
    m_filterExitToGrid = false;
    m_filterExitCardId.clear();
    m_panelFocusPending = true;
    BuildSortRows();
    // Kodi 的 `CGUIDialog::Open`：弹窗是独立焦点作用域，页面控件在关闭前不可达。
    Host().Focus().PushModal("lib-sort-panel");
    FnTv::Log("UI 媒体库：打开排序弹窗");
  }

  void OpenLayoutPanel()
  {
    m_panel = PanelKind::Layout;
    m_filterOpen = false;
    m_filterReveal = 0.0f;
    m_filterExitToGrid = false;
    m_filterExitCardId.clear();
    m_panelFocusPending = true;
    BuildLayoutRows();
    Host().Focus().PushModal("lib-layout-panel");
    FnTv::Log("UI 媒体库：打开布局弹窗（当前=%d）", static_cast<int>(m_viewMode));
  }

  void ClosePanel()
  {
    if (m_panel != PanelKind::None) Host().Focus().PopModal();
    m_panel = PanelKind::None;
    m_panelRows.clear();
  }

  // 官方 `Yh0.H(false)`：四条排序行固定为 添加日期 / 评分 / 标题 / 发行日期，
  // 每行左侧勾选、右侧升降序箭头（`item_filter_sort_list_.xml`），没有单独的升/降序行 ——
  // 再次点选当前字段就翻转方向（`C0592Wm` case 6）。收藏页按类型裁剪，见 SortOptions。
  void BuildSortRows()
  {
    m_panelRows.clear();
    auto add = [this](int value) {
      PanelRow row;
      row.label = Wide(SortFieldLabel(value));
      row.kind = "sort";
      row.value = value;
      row.selected = (static_cast<int>(m_sort) == value);
      m_panelRows.push_back(std::move(row));
    };
    for (LibrarySort sort : SortOptions(m_favoriteType)) add(static_cast<int>(sort));
  }

  // 官方 `UpdateLayoutDialog` + `dialog_select_layout.xml`：宫格/列表两种版式只在
  // 支持「版式切换」的库（其他视频、电视直播）显示；普通库只有竖幅/横幅海报两行。
  bool SupportsGridOptions() const { return m_folder || m_category == LibraryCategory::Other; }

  void BuildLayoutRows()
  {
    m_panelRows.clear();
    auto add = [this](std::wstring label, int value, bool dividerAfter) {
      PanelRow row;
      row.label = std::move(label);
      row.kind = "layout";
      row.value = value;
      row.selected = (static_cast<int>(m_viewMode) == value);
      row.dividerAfter = dividerAfter;
      m_panelRows.push_back(std::move(row));
    };
    if (SupportsGridOptions())
    {
      add(L"列表", static_cast<int>(ViewMode::List), true);
    }
    add(L"竖幅海报", static_cast<int>(ViewMode::Vertical), false);
    add(L"横幅海报", static_cast<int>(ViewMode::Horizontal), false);
  }

  void LoadFilterTags()
  {
    if (m_filterGroupsLoaded || m_filterGroupsLoading) return;
    m_filterGroupsLoading = true;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    FilterTagQuery query;
    query.favorite = m_favorite;
    query.favoriteType = m_favoriteType;
    query.folder = m_folder;
    query.classify = m_classify;
    query.classifyType = m_classifyType;
    query.ancestorGuid = m_folder ? std::string() : m_guid;
    query.parentGuid = m_folder ? m_guid : std::string();
    Host().Context().vod.GetFilterTagsAsync(
        query, [this, queue, token, epoch](ApiResult result, std::vector<FilterGroup> groups) {
          queue->Post(0, [this, token, epoch, result, groups = std::move(groups)]() {
            m_filterGroupsLoading = false;
            if (!token->alive || epoch != m_epoch) return;
            if (!result.transportOk || result.code != 0) return;
            m_filterGroups = std::move(groups);
            m_filterGroupsLoaded = true;
            if (m_favorite)
            {
              auto& state = m_favFilters[m_favoriteType];
              state.groups = m_filterGroups;
              state.loaded = true;
            }
            if (m_filterOpen && !m_filterGroups.empty())
              Host().Focus().SetFocusById("lib-tag-0-0");
            FnTv::Log("UI 媒体库：筛选标签 %zu 组（%s）", m_filterGroups.size(),
                      m_favorite ? m_favoriteType.c_str() : "library");
          });
        });
  }

  // 账号偏好写回（官方 `MoviesViewModel.s` → `C1198fl.l`）：先 getData 旧串 → 合并字段 → setData。
  // 失败静默（官方 `Yf` case 24 的 onFail 是空操作），只记日志、按当前内存状态继续显示。
  // 分类整类列表没有账号 key（issue #62 键表未列），只改内存。
  void WritePref(std::string const& field, std::string const& value)
  {
    if (m_prefKey.key.empty()) return;
    FnTv::Log("UI 媒体库：写偏好 %s|%s %s=%s", m_prefKey.key.c_str(), m_prefKey.mdbGuid.c_str(),
              field.c_str(), value.c_str());
    const std::string key = m_prefKey.key;
    const std::string guid = m_prefKey.mdbGuid;
    accountpref::UpdateListPreference(
        Host().Context(), &Host().Messages(), m_prefKey, field, value,
        [key, guid, field, value](bool ok) {
          if (!ok)
            FnTv::Log("UI 媒体库：偏好保存失败 %s|%s %s=%s", key.c_str(), guid.c_str(), field.c_str(),
                      value.c_str());
        },
        m_prefDirectory);
  }

  void ApplyPanel(std::string const& kind, int value)
  {
    // 官方 `C0592Wm` case 6：点当前字段翻升降序（只写 sort_type），换字段保持原方向
    // （只写 sort_field）；两条路径每次只写一个字段。
    if (kind == "sort")
    {
      const bool sameField = static_cast<int>(m_sort) == value;
      if (sameField) m_ascending = !m_ascending;
      m_sort = static_cast<LibrarySort>(value);
      if (m_favorite) m_favoriteSort[m_favoriteType] = {m_sort, m_ascending};
      WritePref(sameField ? "sort_type" : "sort_field",
                sameField ? std::string(accountpref::SortTypeName(m_ascending))
                          : std::string(accountpref::SortFieldName(m_sort)));
    }
    else if (kind == "layout")
    {
      m_viewMode = static_cast<ViewMode>(value);
      const char* viewType = value == static_cast<int>(ViewMode::Horizontal) ? "horizontal_poster"
                                                                             : "vertical_poster";
      if (value == static_cast<int>(ViewMode::List)) viewType = "list";
      WritePref("view_type", viewType);
    }
    const bool layoutOnly = (kind == "layout");
    // ClosePanel/PopModal 已把打开者（lib-sort / lib-layout）记为 pending；布局不改列表，
    // 下一帧就能恢复。排序要重新请求：加载骨架期间胶囊暂时不在焦点环里，pending 保留，
    // 数据回来后自动回到排序胶囊。这里不能再用 pendingInitialCard 抢首卡。
    ClosePanel();
    if (layoutOnly) return;
    m_cards.clear();
    m_scroll.Reset();
    m_pendingInitialCard = false;
    m_page = 0;
    ++m_epoch;
    m_favCache.clear();
    LoadPage(Host().Context(), 1, true);
  }

  void ToggleTag(std::string const& key, std::string const& value)
  {
    // 官方筛选是单选项（`FilterTagModel` 的 selectTag）：点已选中的项不会取消，
    // 只有「全部」（key 为空）才清除该组。
    if (value.empty())
      m_selectedTags.erase(key);
    else
      m_selectedTags[key] = value;
    if (m_favorite)
    {
      auto& state = m_favFilters[m_favoriteType];
      state.selected = m_selectedTags;
    }
    // 官方 `C2794yN.a()` 选标签后只重发列表：不先清空适配器、不抢焦点。
    // 保留旧卡片还能避免 `Render` 切到骨架屏、把展开中的筛选条一起盖掉。
    m_pendingInitialCard = false;
    m_page = 0;
    ++m_epoch;
    m_favCache.clear();
    LoadPage(Host().Context(), 1, true);
    FnTv::Log("UI 媒体库：筛选 %s=%s（共 %zu 项）", key.c_str(), value.c_str(),
              m_selectedTags.size());
  }

  void LayoutPanel()
  {
    // 两个弹窗共用一套几何（`dialog_filter_sort.xml` 就是 `dialog_select_layout.xml` 的排序版）：
    // 440 宽、右对齐到 80 内边距、圆角 30、上下内边距 8/20、标题 78 高、行高 70 且行间无空隙。
    // 差别只有纵向锚点：排序弹窗贴胶囊下沿（118），布局弹窗多 20 的 marginTop（官方 XML 里就有）。
    const bool layoutMode = (m_panel == PanelKind::Layout);
    constexpr float kPanelW = 440.0f;
    constexpr float kRowH = 70.0f;
    constexpr float kTitleH = 78.0f;
    constexpr float kPadTop = 8.0f;
    constexpr float kPadBottom = 20.0f;
    const float top = layoutMode ? 138.0f : 118.0f;
    const float x = kDesignWidth - 80.0f - kPanelW;
    float y = top + kPadTop + kTitleH;
    int focusIndex = 0;
    float gapBefore = 0.0f;
    std::string pendingFocus;
    for (auto& row : m_panelRows)
    {
      y += gapBefore;
      gapBefore = 0.0f;
      row.rect = Rect{x, y, kPanelW, kRowH};
      row.focusId = "lib-panel-" + std::to_string(focusIndex++);
      const int value = row.value;
      const std::string kind = row.kind;
      // 白底圆角 14 由 RenderPanel 自己画，不要统一焦点框（官方行没有额外描边）。
      AddFocusModal(row.focusId, row.rect, [this, kind, value]() { ApplyPanel(kind, value); }, -1.0f);
      if (row.selected) pendingFocus = row.focusId;
      y += kRowH;
      // 布局弹窗在「宫格/列表」与「竖幅/横幅」两段之间有一条 10 高的分隔块（#26000000）。
      if (row.dividerAfter) gapBefore = 10.0f;
    }
    m_panelRect = Rect{x, top, kPanelW, y - top + kPadBottom};
    // 官方打开弹窗时把焦点放在「当前值」那一行（`SortDialog.j()` / `UpdateLayoutDialog.j()`）。
    if (m_panelFocusPending && !pendingFocus.empty())
    {
      m_panelFocusPending = false;
      Host().Focus().SetFocusById(pendingFocus);
    }
  }

  void RenderPanel(IDrawContext& dc)
  {
    // 官方弹窗没有遮罩，只有右侧一张 #FF2F3035 圆角 30 的卡片 + 1dp #26FFFFFF 描边。
    dc.FillRoundedRect(m_panelRect, 30.0f, style::popBg);
    dc.StrokeRoundedRect(m_panelRect, 30.0f, 1.0f, Color::FromBytes(0xFF, 0xFF, 0xFF, 0x26));
    TextStyle header = Text(24.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(m_panel == PanelKind::Layout ? L"布局" : L"排序",
                Rect{m_panelRect.x + 70.0f, m_panelRect.y + 8.0f, 300.0f, 78.0f}, header);
    for (auto const& row : m_panelRows)
    {
      const bool focused = Host().Focus().IsFocused(row.focusId);
      // `selector_item_filter_sort.xml`：聚焦白底圆角 14，否则透明。
      if (focused) dc.FillRoundedRect(row.rect, 14.0f, style::bgTabFocus);
      const Color ink = focused ? style::textDescFix : style::textTitle;
      // `item_filter_sort_list_.xml`：左侧勾选 34dp + 12 间距（未选中不画但留位），
      // 中间 26sp 文字，右侧升降序箭头 34dp + 12 间距（只有当前排序字段显示）。
      const float iconY = row.rect.y + (row.rect.h - 34.0f) * 0.5f;
      IconStyle icon;
      icon.size = 34.0f;
      icon.color = ink;
      if (row.selected)
        dc.DrawIcon(kIconCheck, Rect{row.rect.x + 24.0f, iconY, 34.0f, 34.0f}, icon);
      if (row.kind == "sort" && row.selected)
        dc.DrawIcon(m_ascending ? kIconSortAsc : kIconSortDesc,
                    Rect{row.rect.Right() - 24.0f - 12.0f - 34.0f, iconY, 34.0f, 34.0f}, icon);
      TextStyle text = Text(26.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(row.label,
                  Rect{row.rect.x + 24.0f + 34.0f + 12.0f, row.rect.y,
                       row.rect.w - 24.0f * 2.0f - 34.0f - 12.0f - 34.0f - 12.0f, row.rect.h},
                  text);
      if (row.dividerAfter)
        dc.FillRect(Rect{row.rect.x, row.rect.Bottom(), row.rect.w, 10.0f},
                    Color::FromBytes(0x00, 0x00, 0x00, 0x26));
    }
  }

  // 面板几何全部从官方 XML 令牌 + 当前 TextMetrics 现算：
  // 顶 = 基准网格顶 - 24；行高 = max(标签行高, 分类名行高) + 上下各 10；
  // 标签区 x = 80 + 220 + 20；可视宽 = 1920 - 80 - 50 - x。
  FilterBandMetrics ComputeFilterBand(TextMetrics& tm, float baseGridTop) const
  {
    FilterBandMetrics metrics;
    metrics.top = baseGridTop - kFilterTopGap;
    const Size tagText =
        tm.MeasureText(L"全部", Text(kFilterTagTextSize, color::textProse));
    const Size groupText =
        tm.MeasureText(L"类型", Text(kFilterGroupTextSize, style::textDesc));
    metrics.tagH = tagText.h + kFilterTagLineSpacing;
    metrics.rowH = std::max(metrics.tagH, groupText.h) + 2.0f * kFilterRowPaddingY;
    metrics.tagX = style::pageMargin + kFilterGroupTitleW + kFilterGroupTitleGap;
    metrics.tagViewportW =
        kDesignWidth - style::pageMargin - kFilterTagEndPad - metrics.tagX;
    return metrics;
  }

  // 标签宽度：官方 `item_filter_item_tag.xml` 是 wrap_content + 左右 24dp 内边距、最小 100dp，
  // 宽度按文字测量算，每帧结果缓存给绘制用（绘制期拿不到 TextMetrics）。
  float TagWidth(TextMetrics& tm, std::wstring const& label)
  {
    TextStyle probe = Text(kFilterTagTextSize, color::textProse);
    const float measured = tm.MeasureText(label, probe).w;
    const float width = std::max(kFilterTagMinW, measured + 2.0f * kFilterTagPaddingX);
    m_tagWidths[label] = width;
    return width;
  }

  float TagWidth(std::wstring const& label) const
  {
    auto found = m_tagWidths.find(label);
    return found != m_tagWidths.end()
               ? found->second
               : std::max(kFilterTagMinW, label.size() * kFilterTagTextSize +
                                              2.0f * kFilterTagPaddingX);
  }
  // 内联筛选条（官方 `item_filter_tag.xml`）：每行左侧分类名、右侧横向标签；
  // 行高/标签高/标签区宽度来自 `m_filterMetrics`（Layout 用 TextMetrics 现算），
  // 面板只画 `m_filterBarRect.h` 这段，即展开动画的裁剪。
  void DrawFilterBar(IDrawContext& dc)
  {
    if (m_filterBarRect.IsEmpty()) return;
    const auto& metrics = m_filterMetrics;
    dc.FillRect(Rect{0.0f, m_filterBarRect.y, kDesignWidth, m_filterBarRect.h},
                style::bgContent0);
    dc.PushClip(m_filterBarRect);
    for (size_t g = 0; g < m_filterGroups.size(); ++g)
    {
      auto const& group = m_filterGroups[g];
      const float y = m_filterBarRect.y + static_cast<float>(g) * metrics.rowH;
      TextStyle title =
          Text(kFilterGroupTextSize, style::textDesc, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(Wide(group.title),
                  Rect{style::pageMargin, y, kFilterGroupTitleW, metrics.rowH}, title);

      dc.PushClip(Rect{metrics.tagX, y, metrics.tagViewportW, metrics.rowH});
      const auto found = m_selectedTags.find(group.key);
      const float offset = g < m_tagScroll.size() ? m_tagScroll[g] : 0.0f;
      float x = metrics.tagX - offset;
      for (size_t i = 0; i < group.options.size(); ++i)
      {
        auto const& option = group.options[i];
        const std::string id = "lib-tag-" + std::to_string(g) + "-" + std::to_string(i);
        const bool focused = Host().Focus().IsFocused(id);
        // 「全部」（key 为空）在没有选中项时算选中。
        const bool active = option.key.empty()
                                ? (found == m_selectedTags.end())
                                : (found != m_selectedTags.end() && found->second == option.key);
        const std::wstring label = Wide(option.label);
        // 官方 `item_filter_item_tag.xml` 常态无底色、`text_prose` 常规字重；
        // 选中是品牌蓝 `brand_default`（#FF3374DB）；聚焦是白底胶囊 + `text_title_fix` 暗字。
        TextStyle text = Text(kFilterTagTextSize,
                              focused ? style::textTitleFix
                                      : (active ? style::textBrand : color::textProse),
                              400.0f, HAlign::Center, VAlign::Middle);
        const float width = TagWidth(label);
        const Rect rect{x, y + (metrics.rowH - metrics.tagH) * 0.5f, width, metrics.tagH};
        if (focused) dc.FillRoundedRect(rect, metrics.tagH * 0.5f, style::bgTabFocus);
        dc.DrawText(label, rect, text);
        x += width + kFilterTagGap;
      }
      dc.PopClip();
    }
    dc.PopClip();
  }
  // 目录页操作区（官方 `ll_folder_info`）：数据来源与动作照 `DirectoryListActivity` +
  // `YL.smali`：详情给 path / logo / 收藏 / 已看，`play/info` 成功才显示播放按钮与续播进度。
  std::string FolderRootUtf8() const
  {
    return !m_folderAncestorName.empty() ? m_folderAncestorName : m_folderRoot;
  }

  void LoadFolderDetail(ScreenContext& ctx)
  {
    if (m_guid.empty()) return;
    auto token = m_token;
    // 目录信息只跟「进屏这一轮」走（`m_folderEpoch`），不能用列表的 `m_epoch`：
    // 账号偏好回包触发 Reload 时列表 epoch 递增，详情与 play/info 会被误丢。
    const unsigned epoch = m_folderEpoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    ctx.vod.GetItemDetailAsync(guid, [this, queue, token, epoch,
                                      guid](ApiResult result, MediaDetail detail) {
      queue->Post(0, [this, token, epoch, guid, result, detail = std::move(detail)]() {
        if (!token->alive || epoch != m_folderEpoch || guid != m_guid) return;
        m_folderDetailDone = true;
        m_folderDetailCode = result.code;
        m_folderDetailOk = result.transportOk && result.code == 0;
        if (!m_folderDetailOk)
        {
          FnTv::Log("UI 媒体库：目录详情失败 code=%d transport=%d", result.code,
                    result.transportOk ? 1 : 0);
          return;
        }
        m_folderDetail = detail;
        // 用户已经点过收藏/已看：迟到的详情快照不能把本地状态盖回旧值。
        if (!m_folderFavoriteTouched) m_folderFavorite = detail.favorite;
        if (!m_folderWatchedTouched)
          m_folderWatched = Host().Context().watched.Resolve(guid, detail.watched);
        m_folderAncestorName = detail.ancestorName;
        m_folderLogoUrl = detail.logoUrl;
        EnsureFolderLogo();
        FnTv::Log("UI 媒体库：目录详情 收藏=%d 已看=%d logo=%d", detail.favorite ? 1 : 0,
                  m_folderWatched ? 1 : 0, detail.logoUrl.empty() ? 0 : 1);
      });
    });
  }

  void EnsureFolderLogo()
  {
    if (m_folderLogoUrl.empty() || m_folderLogoRequested == m_folderLogoUrl) return;
    m_folderLogoRequested = m_folderLogoUrl;
    auto token = m_token;
    const unsigned epoch = m_folderEpoch;
    MessageQueue* queue = &Host().Messages();
    const std::string url = m_folderLogoUrl;
    Host().Context().services.Posters().Request(
        url, 800, 80, [this, queue, token, epoch, url](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, token, epoch, url, bitmap = std::move(bitmap)]() {
            if (!token->alive || epoch != m_folderEpoch || url != m_folderLogoUrl) return;
            m_folderLogo = bitmap;
          });
        });
  }

  void LoadFolderPlayInfo(ScreenContext& ctx)
  {
    if (m_guid.empty()) return;
    PlayInfoRequest request;
    request.itemGuid = m_guid;
    auto token = m_token;
    const unsigned epoch = m_folderEpoch;
    MessageQueue* queue = &Host().Messages();
    const std::string guid = m_guid;
    ctx.vod.GetPlayUrlAsync(request, [this, queue, token, epoch,
                                      guid](ApiResult result, PlayUrl play) {
      queue->Post(0, [this, token, epoch, guid, result, play = std::move(play)]() {
        if (!token->alive || epoch != m_folderEpoch || guid != m_guid) return;
        m_folderPlayInfoDone = true;
        m_folderPlayable = result.transportOk && result.code == 0 && !play.url.empty();
        m_folderResumeVisible = false;
        m_folderResumeText.clear();
        m_folderResumeProgress = 0;
        if (!m_folderPlayable)
        {
          FnTv::Log("UI 媒体库：目录无可播条目（code=%d）", result.code);
          return;
        }
        const int watched = static_cast<int>(play.startMs / 1000);
        const int duration = play.durationSec;
        if (duration > 0 && watched > 0)
        {
          const double pct = 100.0 * static_cast<double>(watched) / static_cast<double>(duration);
          // 官方 `YL.smali`：100*ratio 必须严格落在 (1, 99) 才显示，否则隐藏文案与进度条。
          if (pct > 1.0 && pct < 99.0)
          {
            m_folderResumeVisible = true;
            m_folderResumeProgress = std::max(0, std::min(100, static_cast<int>(pct)));
            m_folderResumeText = L"已观看 " + FormatFolderResumeTime(watched) + L" 《" +
                                 Wide(play.itemTitle) + L"》";
          }
        }
      });
    });
  }

  static std::wstring FormatFolderResumeTime(int seconds)
  {
    if (seconds < 0) seconds = 0;
    const int h = seconds / 3600;
    const int m = (seconds % 3600) / 60;
    const int s = seconds % 60;
    wchar_t buf[32];
    if (h > 0)
      swprintf(buf, 32, L"%02d:%02d:%02d", h, m, s);
    else
      swprintf(buf, 32, L"%02d:%02d", m, s);
    return buf;
  }

  void BuildFolderPathPieces(TextMetrics& tm, float)
  {
    std::wstring root = Wide(FolderRootUtf8());
    std::vector<std::wstring> segments;
    for (auto const& seg : m_folderTrail) segments.push_back(Wide(seg));
    if (segments.empty()) segments.push_back(Wide(m_title));
    if (root.empty() && !segments.empty())
    {
      root = segments.front();
      segments.erase(segments.begin());
    }
    if (root.empty()) root = Wide(m_title);

    // 官方 `AbstractC0402Pe`：jump_list 的 base_name 去重后，首项若等于 ancestorName 就丢掉，
    // 余下目录段用 `icon_arrow_right_s` 连接。库里目录与库同名时（如「测试 / 测试」）只剩根。
    std::vector<std::wstring> ordered;
    ordered.push_back(root);
    for (auto const& seg : segments)
    {
      if (seg.empty()) continue;
      if (std::find(ordered.begin(), ordered.end(), seg) != ordered.end()) continue;
      ordered.push_back(seg);
    }

    const TextStyle pathStyle =
        Text(26.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Middle, Overflow::Clip);
    const float lineY = m_pathRect.y;
    float x = kFolderInfoPadX;
    FolderPathPiece folderIcon;
    folderIcon.icon = true;
    folderIcon.glyph = kIconFolder;
    folderIcon.rect = Rect{x, lineY + (kFolderPathLineH - 26.0f) * 0.5f, 26.0f, 26.0f};
    m_folderPathPieces.push_back(std::move(folderIcon));
    x += 26.0f + 10.0f;
    auto pushText = [&](std::wstring const& text) {
      const float w = tm.MeasureText(text, pathStyle).w;
      if (w <= 0.0f) return;
      FolderPathPiece piece;
      piece.text = text;
      piece.rect = Rect{x, lineY, w, kFolderPathLineH};
      m_folderPathPieces.push_back(std::move(piece));
      x += w;
    };
    pushText(ordered.front());
    for (size_t i = 1; i < ordered.size(); ++i)
    {
      x += 10.0f;
      FolderPathPiece arrow;
      arrow.icon = true;
      arrow.glyph = kIconArrowRight;
      arrow.rect = Rect{x, lineY + (kFolderPathLineH - 20.0f) * 0.5f, 20.0f, 20.0f};
      m_folderPathPieces.push_back(std::move(arrow));
      x += 20.0f + 10.0f;
      pushText(ordered[i]);
    }
  }

  std::wstring FolderPathDebugText() const
  {
    std::wstring out;
    for (auto const& piece : m_folderPathPieces)
    {
      if (piece.icon) continue;
      if (!out.empty()) out += L" > ";
      out += piece.text;
    }
    return out;
  }

  float FolderPlayButtonWidth(TextMetrics& tm) const
  {
    const TextStyle labelStyle =
        Text(40.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Middle, Overflow::Clip);
    const float labelW = tm.MeasureText(detail::kPlay, labelStyle).w;
    return std::max(kFolderButtonSize, kFolderPlayPadX * 2.0f + 40.0f + 8.0f + labelW);
  }

  void OnFolderPlay()
  {
    if (!m_folderDetailOk)
    {
      if (m_folderDetailCode == -6)
        Host().ShowToast(L"视频文件不存在，可能是被删除或移动");
      else if (m_folderDetailCode == -16)
        Host().ShowToast(L"文件权限不足");
      else
        Host().ShowToast(L"无法播放");
      return;
    }
    if (m_folderDetail.playItemGuid.empty())
    {
      Host().ShowToast(L"视频文件不存在，可能是被删除或移动");
      return;
    }
    ScreenParams params;
    params.guid = m_folderDetail.playItemGuid;
    params.title = m_folderDetail.title.empty() ? m_title : m_folderDetail.title;
    Host().Nav().Push("player", std::move(params));
  }

  void ToggleFolderFavorite()
  {
    if (m_guid.empty() || m_folderFavBusy) return;
    const bool want = !m_folderFavorite;
    m_folderFavorite = want;
    m_folderFavoriteTouched = true;
    m_folderFavBusy = true;
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    ScreenHost* host = &Host();
    Host().Context().vod.SetFavoriteAsync(
        m_guid, want, [this, queue, token, host, want](ApiResult result) {
          queue->Post(0, [this, token, host, want, result]() {
            const bool ok = result.transportOk && result.code == 0;
            // 屏内按钮态按 `token->alive` 落地，不跟列表代次走：重载期间回包若被 epoch 丢弃，
            // busy 会卡死、失败也无法回滚。Toast 归窗口（离开屏后照发，同详情页口径）。
            if (token->alive)
            {
              m_folderFavBusy = false;
              if (!ok) m_folderFavorite = !want;
            }
            if (!ok) host->ShowToast(detail::kToastCollectFail);
            else host->ShowToast(want ? detail::kToastCollectOk : detail::kToastUncollectOk);
          });
        });
  }

  void ToggleFolderWatched()
  {
    if (m_guid.empty() || m_folderWatchedBusy) return;
    const bool want = !m_folderWatched;
    m_folderWatched = want;
    m_folderWatchedTouched = true;
    m_folderWatchedBusy = true;
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    ScreenHost* host = &Host();
    IWatchedState* watched = &Host().Context().watched;
    const std::string guid = m_guid;
    const int progressBefore = watched->Progress(guid);
    Host().Context().vod.SetWatchedAsync(
        guid, want,
        [this, queue, token, host, watched, guid, want, progressBefore](ApiResult result) {
          queue->Post(0, [this, token, host, watched, guid, want, progressBefore, result]() {
            const bool ok = result.transportOk && result.code == 0 && result.dataTrue;
            // 同收藏按钮：按钮态只跟屏存活走；会话覆盖与提示归窗口，重载/离开后都要落地。
            if (token->alive)
            {
              m_folderWatchedBusy = false;
              if (!ok) m_folderWatched = !want;
            }
            if (!ok)
            {
              host->ShowToast(detail::kToastWatchedFail);
              return;
            }
            watched->Set(guid, want);
            if (want && watched->Progress(guid) == progressBefore)
              watched->SetProgress(guid, 0);
            host->ShowToast(want ? detail::kToastMarkWatched : detail::kToastMarkUnwatched);
          });
        });
  }

  void DrawFolderInfo(IDrawContext& dc)
  {
    // 路径行：文件夹图标 + 名称（官方 IconView 26sp text_desc）。
    for (auto const& piece : m_folderPathPieces)
    {
      if (piece.icon)
      {
        IconStyle icon;
        icon.size = piece.rect.h;
        icon.color = style::textDesc;
        dc.DrawIcon(piece.glyph.c_str(), piece.rect, icon);
      }
      else
      {
        const TextStyle pathStyle = Text(26.0f, style::textDesc, 400.0f, HAlign::Left,
                                         VAlign::Middle, Overflow::Clip);
        dc.DrawText(piece.text, piece.rect, pathStyle);
      }
    }
    if (m_folderLogo && !m_logoRect.IsEmpty() && m_folderLogo->Height() > 0)
    {
      const float ratio =
          static_cast<float>(m_folderLogo->Width()) / static_cast<float>(m_folderLogo->Height());
      const float w = std::max(
          0.0f, std::min(kDesignWidth - kFolderInfoPadX * 2.0f, kFolderLogoH * ratio));
      if (w > 0.0f)
        dc.DrawBitmap(m_folderLogo, Rect{kFolderInfoPadX, m_logoRect.y, w, kFolderLogoH}, Rect{},
                      1.0f);
    }
    if (!m_folderPlayRect.IsEmpty())
    {
      const bool focused = Host().Focus().IsFocused("lib-info-play");
      FocusZoomScope zoom(dc, Host().Focus(), "lib-info-play", m_folderPlayRect);
      dc.FillRoundedRect(m_folderPlayRect, m_folderPlayRect.h * 0.5f,
                         focused ? style::bgTabFocus : style::btnDefault);
      const Color fg = focused ? style::textProseFix : color::textProse;
      IconStyle icon;
      icon.size = 40.0f;
      icon.color = fg;
      dc.DrawIcon(kIconPlayFill,
                  Rect{m_folderPlayRect.x + kFolderPlayPadX,
                       m_folderPlayRect.y + (m_folderPlayRect.h - 40.0f) * 0.5f, 40.0f, 40.0f},
                  icon);
      const TextStyle label =
          Text(40.0f, fg, 400.0f, HAlign::Left, VAlign::Middle, Overflow::Clip);
      dc.DrawText(detail::kPlay,
                  Rect{m_folderPlayRect.x + kFolderPlayPadX + 48.0f, m_folderPlayRect.y,
                       std::max(0.0f, m_folderPlayRect.w - kFolderPlayPadX * 2.0f - 48.0f),
                       m_folderPlayRect.h},
                  label);
    }
    auto drawCircle = [&](Rect const& rect, std::string const& id, wchar_t const* glyph,
                          Color iconColor) {
      const bool focused = Host().Focus().IsFocused(id);
      FocusZoomScope zoom(dc, Host().Focus(), id, rect);
      dc.FillRoundedRect(rect, rect.h * 0.5f, focused ? style::bgTabFocus : style::btnDefault);
      IconStyle icon;
      icon.size = 40.0f;
      icon.color = iconColor;
      dc.DrawIcon(glyph, Rect{rect.x + (rect.w - 40.0f) * 0.5f,
                              rect.y + (rect.h - 40.0f) * 0.5f, 40.0f, 40.0f},
                  icon);
    };
    if (!m_folderFavRect.IsEmpty())
    {
      const bool focused = Host().Focus().IsFocused("lib-info-fav");
      const Color fg = m_folderFavorite
                           ? color::errorRed
                           : (focused ? style::textProseFix : color::textProse);
      drawCircle(m_folderFavRect, "lib-info-fav",
                 m_folderFavorite ? kIconHeartFill : kIconHeart, fg);
    }
    if (!m_folderWatchRect.IsEmpty())
    {
      const bool focused = Host().Focus().IsFocused("lib-info-watch");
      drawCircle(m_folderWatchRect, "lib-info-watch",
                 m_folderWatched ? kIconEyeCheckFill : kIconEyeCheck,
                 focused ? style::textProseFix : color::textProse);
    }
    if (m_folderResumeVisible && !m_resumeTextRect.IsEmpty())
    {
      const TextStyle resumeStyle =
          Text(26.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Middle, Overflow::Clip);
      dc.DrawText(m_folderResumeText, m_resumeTextRect, resumeStyle);
      if (!m_resumeBarRect.IsEmpty())
      {
        dc.FillRoundedRect(m_resumeBarRect, kFolderProgressRadius, kFolderProgressBg);
        const int progress = std::max(0, std::min(100, m_folderResumeProgress));
        if (progress > 0)
        {
          const float w = m_resumeBarRect.w * static_cast<float>(progress) / 100.0f;
          dc.FillRoundedRect(
              Rect{m_resumeBarRect.x, m_resumeBarRect.y, std::max(w, 6.0f), m_resumeBarRect.h},
              kFolderProgressRadius, style::textBrand);
        }
      }
    }
  }

  void DrawHeader(IDrawContext& dc)
  {
    TextStyle title = Text(32.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(Wide(m_title), m_titleRect, title);
    if (!m_subtitleRect.IsEmpty())
    {
      dc.FillRect(m_titleDividerRect, Color::FromBytes(0xFF, 0xFF, 0xFF, 0x4D));
      TextStyle sub = Text(32.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(Wide(m_subtitleText), m_subtitleRect, sub);
    }
    TextStyle count = Text(28.0f, color::textProse, 400.0f, HAlign::Left, VAlign::Middle);
    const int total = m_total > 0 ? m_total : static_cast<int>(m_cards.size());
    dc.DrawText(L"共 " + std::to_wstring(total) + L" 项", m_countRect, count);
    dc.FillRect(Rect{80.0f, m_headerRect.y + kHeaderH - 1.0f, 1760.0f, 1.0f},
                Color::FromBytes(0xFF, 0xFF, 0xFF, 0x26));

    if (!m_filterRect.IsEmpty())
      DrawPillIcon(dc, m_filterRect, kIconFilter, FilterLabel(), "lib-filter", m_filterOpen);
    DrawPillIcon(dc, m_sortRect, m_ascending ? kIconSortAsc : kIconSortDesc, Wide(SortLabel()),
                 "lib-sort", m_panel == PanelKind::Sort);
    if (!m_layoutRect.IsEmpty())
      DrawPillIcon(dc, m_layoutRect, kIconLayout, L"布局", "lib-layout",
                   m_panel == PanelKind::Layout);
  }

  void DrawPillIcon(IDrawContext& dc, Rect const& rect, wchar_t const* icon, std::wstring const& text,
                    std::string const& focusId, bool selected)
  {
    const bool focused = Host().Focus().IsFocused(focusId);
    // 官方 `bg_tab_filter.xml`：聚焦白底 `btn_focus`（圆角 8），已展开/已选 `fill_fill_3`，否则透明。
    if (focused)
      dc.FillRoundedRect(rect, 8.0f, style::bgTabFocus);
    else if (selected)
      dc.FillRoundedRect(rect, 8.0f, style::fillFill3);
    IconStyle iconStyle;
    iconStyle.size = 28.0f;
    iconStyle.color = focused ? style::textTitleFix : color::textProse;
    dc.DrawIcon(icon, Rect{rect.x + 14.0f, rect.y + 10.0f, 28.0f, 28.0f}, iconStyle);
    TextStyle textStyle = Text(26.0f, focused ? style::textTitleFix : color::textProse,
                               style::weightBold, HAlign::Left, VAlign::Middle);
    dc.DrawText(text, Rect{rect.x + 14.0f + 28.0f + 8.0f, rect.y, rect.w - 50.0f, rect.h},
                textStyle);
  }

  bool FavoriteStripFocused()
  {
    for (int i = 0; i < kFavoriteTabCount; ++i)
      if (Host().Focus().IsFocused("lib-favtab-" + std::to_string(i))) return true;
    return false;
  }

  void DrawFavoriteTabs(IDrawContext& dc)
  {
    // 官方 `bg_favorite_tab`：`fill_fill_2` 圆角 76 的悬浮条（条高 76 → 半径 38）。
    if (!m_favBarRect.IsEmpty())
      dc.FillRoundedRect(m_favBarRect, kFavTabH * 0.5f, style::fillFill2);
    // 官方 tab 条是三态（`C0286Kr.a` 重置 / `ViewTreeObserverOnGlobalFocusChangeListenerC1835n90`
    // 的 :56-60 聚焦、:84-87 失焦到内容区）：
    //   聚焦          = 白胶囊 + #101114 + 粗体；
    //   当前项且焦点不在条上 = `btn_selected`（#1AFFFFFF）+ #A6FFFFFF + 粗体；
    //   其余          = 透明 + #A6FFFFFF + 常规。
    // 条内移动焦点时官方会用 adapter 把旧项重置成「其余」，任何时刻只有一个胶囊；
    // 这里用 `stripFocused` 抑制当前项的常态胶囊，别给每个 tab 都填底。
    const bool stripFocused = FavoriteStripFocused();
    for (size_t i = 0; i < m_favoriteTabs.size() && i < kFavoriteTabCount; ++i)
    {
      const bool focused = Host().Focus().IsFocused("lib-favtab-" + std::to_string(i));
      const bool selected = !stripFocused && m_favoriteType == kFavoriteTabValues[i];
      if (focused)
        dc.FillRoundedRect(m_favoriteTabs[i], kFavTabItemH * 0.5f, style::bgTabFocus);
      else if (selected)
        dc.FillRoundedRect(m_favoriteTabs[i], kFavTabItemH * 0.5f, style::btnSelected);
      TextStyle text =
          Text(32.0f, focused ? style::textTitleFix : style::textDesc,
               (focused || selected) ? style::weightBold : style::weightRegular, HAlign::Center,
               VAlign::Middle);
      dc.DrawText(Wide(kFavoriteTabLabels[i]), m_favoriteTabs[i], text);
    }
  }

  void DrawCard(IDrawContext& dc, MediaCard const& card, Rect const& rect)
  {
    // 列表版式是另一套 item（官方 `item_list_movies`）：整行 + 120 缩略图 + 右侧标题/时长。
    if (m_viewMode == ViewMode::List)
    {
      DrawListRow(dc, card, rect);
      return;
    }
    FocusZoomScope zoom(dc, Host().Focus(), "lib-card-" + card.guid, rect);
    const bool focused = Host().Focus().IsFocused("lib-card-" + card.guid);
    // 版式决定图片区：竖幅 390（`item_movies`）、横幅 230（`item_grid_movies`）、
    // 列表 120×120 缩略图（`item_list_movies`）。
    float imgH = m_grid.posterH;
    if (m_viewMode == ViewMode::Horizontal) imgH = 230.0f;
    const Rect img{rect.x, rect.y, rect.w, imgH};
    if (card.isFolder)
    {
      dc.FillRoundedRect(img, style::radiusCard, style::bgPlaceholder);
      // posterList 拼贴：最多 4 张 2×2；无海报时居中目录图标。
      const size_t count = std::min<size_t>(4, card.posterList.size());
      if (count == 0)
      {
        IconStyle folder;
        folder.size = 88.0f;
        folder.color = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x66);
        dc.DrawIcon(kIconFolder, img, folder);
      }
      else
      {
        for (size_t i = 0; i < count; ++i)
        {
          const int col = static_cast<int>(i % 2);
          const int row = static_cast<int>(i / 2);
          const Rect cell{img.x + 8.0f + col * ((img.w - 16.0f) * 0.5f + 2.0f),
                          img.y + 8.0f + row * ((img.h - 16.0f) * 0.5f + 2.0f),
                          (img.w - 20.0f) * 0.5f, (img.h - 20.0f) * 0.5f};
          const std::string& url = card.posterList[i];
          EnsurePoster(url);
          auto it = m_posters.find(url);
          DrawCover(dc, it == m_posters.end() ? nullptr : it->second, cell, 8.0f,
                    style::bgContent2);
        }
        // 左上角目录角标（图标 U+E9BE，24sp，底 #80000000、padding 8、圆角 8）。
        const Rect tag{img.x + 14.0f, img.y + 14.0f, 44.0f, 40.0f};
        dc.FillRoundedRect(tag, 8.0f, Color::FromBytes(0, 0, 0, 0x80));
        IconStyle folderIcon;
        folderIcon.size = 24.0f;
        folderIcon.color = color::textProse;
        dc.DrawIcon(kIconFolder, tag, folderIcon);
      }
    }
    else
    {
      EnsurePoster(card.posterUrl);
      auto it = m_posters.find(card.posterUrl);
      DrawCover(dc, it == m_posters.end() ? nullptr : it->second, img, style::radiusCard,
                style::bgPlaceholder);
    }
    // 官方 `view_bottom_shadow`：海报内底部 96 高渐变；描边聚焦 4dp 白、否则 1dp。
    if (!card.isFolder) DrawCardShadow(dc, img, style::radiusCard, size::shadowH);
    dc.StrokeRoundedRect(img, style::radiusCard, focused ? 4.0f : 1.0f,
                         focused ? style::borderBorder4 : style::borderBorder0);
    if (m_badges.score && !card.isFolder) DrawScoreBadge(dc, img, card.rating);
    // 清晰度角标：官方是 44 高的图片（不是自绘文字胶囊），与首页同一份实现。
    if (m_badges.resolution && !card.isFolder)
      DrawResolutionBadges(dc, Host().Context(), card, img, size::resRowH);
    // 已观看眼睛：官方 item_movies / item_grid_movies 左下角；LiveChannel 例外。
    if (m_badges.watched && !card.isFolder && card.type != "LiveChannel" &&
        Host().Context().watched.Resolve(card.guid, card.watched))
      DrawWatchedBadge(dc, img, true, size::resRowH);
    // 竖幅/横幅版式的标题行在海报下方（`item_movies` / `item_grid_movies`）。
    const float textX = rect.x;
    const float textW = rect.w;
    const float textY = img.Bottom() + 12.0f;
    TextStyle title = Text(28.0f, color::textProse, 400.0f, HAlign::Center, VAlign::Top);
    dc.DrawText(Wide(card.title), Rect{textX, textY, textW, 40.0f}, title);
    // 官方副标题只有年份（分辨率角标贴在海报右下角，不重复写进文字行）。
    std::wstring subtitle;
    if (card.year > 0) subtitle = std::to_wstring(card.year);
    if (!subtitle.empty())
    {
      TextStyle sub = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top);
      dc.DrawText(subtitle, Rect{textX, textY + 40.0f, textW, 32.0f}, sub);
    }
  }

  // 官方 `item_list_movies`（列表版式的一行）：
  //   整行 padding 12、聚焦白底 r20（`selector_item_list_movies` / `fill_fill_5`）；
  //   左 120×120 缩略图（r16、1dp `border_border_0`）；
  //   右侧标题 28sp（聚焦 `text_title_fix`，否则 `text_title`）；
  //   缩略图底部对齐一条 44 高的行：清晰度图片角标 + 时长（24sp，聚焦 `text_prose_fix`）。
  void DrawListRow(IDrawContext& dc, MediaCard const& card, Rect const& rect)
  {
    FocusZoomScope zoom(dc, Host().Focus(), "lib-card-" + card.guid, rect);
    const bool focused = Host().Focus().IsFocused("lib-card-" + card.guid);
    if (focused) dc.FillRoundedRect(rect, 20.0f, style::fillFill5);

    const Rect poster{rect.x + 12.0f, rect.y + 12.0f, 120.0f, 120.0f};
    if (card.isFolder)
    {
      dc.FillRoundedRect(poster, style::radiusCard, style::bgPlaceholder);
      IconStyle folder;
      folder.size = 56.0f;
      folder.color = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x66);
      dc.DrawIcon(kIconFolder, poster, folder);
    }
    else
    {
      EnsurePoster(card.posterUrl);
      auto it = m_posters.find(card.posterUrl);
      DrawCover(dc, it == m_posters.end() ? nullptr : it->second, poster, style::radiusCard,
                style::bgPlaceholder);
    }
    dc.StrokeRoundedRect(poster, style::radiusCard, 1.0f, style::borderBorder0);

    const float textX = poster.Right() + 20.0f;
    const float textW = rect.Right() - 12.0f - textX;
    TextStyle title = Text(28.0f, focused ? style::textTitleFix : color::textProse, 400.0f,
                           HAlign::Left, VAlign::Top);
    dc.DrawText(Wide(card.title), Rect{textX, rect.y + 14.0f, textW, 40.0f}, title);

    // 底部 44 行：官方 `ll_bottom`（minHeight 44）里是 `ll_resolutions`（44 高图片）+
    // `tv_time`（24sp，紧跟角标）。角标左对齐，时长取角标右沿 + 20。
    const float bottomY = poster.Bottom() - size::resRowH;
    float endX = textX;
    if (m_badges.resolution && !card.isFolder && !card.resolutions.empty())
      endX = DrawResolutionBadges(dc, Host().Context(), card,
                                  Rect{textX, bottomY, textW, size::resRowH}, size::resRowH, false);
    if (card.durationSec > 0)
    {
      TextStyle time = Text(24.0f, focused ? style::textProseFix : style::textDesc, 400.0f,
                            HAlign::Left, VAlign::Bottom);
      dc.DrawText(FmtTime(static_cast<int64_t>(card.durationSec) * 1000),
                  Rect{endX + 20.0f, bottomY, std::max(0.0f, rect.Right() - 12.0f - endX - 20.0f),
                       size::resRowH},
                  time);
    }
  }

  void EnsurePoster(std::string const& url)
  {
    if (url.empty() || m_posters.count(url) != 0 || m_requested.count(url) != 0) return;
    m_requested.insert(url);
    auto token = m_token;
    MessageQueue* queue = &Host().Messages();
    Host().Context().services.Posters().Request(
        url, 400, 600, [this, queue, token, url](std::shared_ptr<IBitmap> bitmap) {
          if (!bitmap) return;
          queue->Post(0, [this, token, url, bitmap = std::move(bitmap)]() {
            if (!token->alive) return;
            m_posters[url] = bitmap;
          });
        });
  }

  void DrawStatus(IDrawContext& dc)
  {
    const Rect toast{(kDesignWidth - 760.0f) * 0.5f, 952.0f, 760.0f, 64.0f};
    dc.FillRoundedRect(toast, 32.0f, style::overlayDim);
    TextStyle text = Text(28.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Middle);
    dc.DrawText(m_status, toast, text);
  }

  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  // 目录详情 / play/info / logo 的独立代次：只在进屏时递增，不随列表 Reload / 筛选 / 排序变化。
  unsigned m_folderEpoch = 0;
  // issue #62：当前页的账号偏好 key（分类页/无 key 时为空，只走内存）。
  accountpref::ListKey m_prefKey{};
  bool m_prefDirectory = false;
  bool m_libraryTiled = false;
  bool m_forceIptvSort = false;
  uint64_t m_prefSeq = 0;
  std::string m_guid;
  std::string m_title;
  std::string m_libraryName;
  std::string m_parentTitle;
  std::string m_favoriteType;
  bool m_folder = false;
  bool m_favorite = false;
  // 首页「分类」卡进来的整类列表：`m_classifyType` 空 = 全部
  bool m_classify = false;
  std::string m_classifyType;
  LibraryCategory m_category = LibraryCategory::All;
  LibraryKind m_libraryKind = LibraryKind::Unknown;
  LibrarySort m_sort = LibrarySort::DateAdded;
  bool m_ascending = false;
  std::vector<MediaCard> m_cards;
  std::map<std::string, std::shared_ptr<IBitmap>> m_posters;
  std::set<std::string> m_requested;
  std::vector<Rect> m_cardsRect;
  GridMetrics m_grid;
  HeaderBand m_header;
  ScrollAnim m_scroll;
  double m_clock = 0.0;
  int m_page = 0;
  int m_total = 0;
  bool m_loading = false;
  bool m_hasMore = true;
  CardBadgeStyle m_badges{};
  std::uint64_t m_watchedRevision = 0;
  bool m_pendingWatchedRefresh = false;
  double m_prefsTimer = 0.0;
  std::string m_error;
  std::wstring m_status;
  double m_statusSeconds = 0.0;
  double m_blink = 0.0;
  std::string m_lastFocus;
  // 首屏数据未到时默认焦点只能落在筛选/排序上；卡片到达后用它把焦点挪到第一张。
  bool m_pendingInitialCard = true;
  // 弹窗打开后要把焦点放到「当前值」那一行，等面板排好版再设。
  bool m_panelFocusPending = false;

  // 目录页 `ll_folder_info`（issue #126）：面包屑、详情（收藏 / 已看）、play/info、续播。
  std::string m_folderRoot;
  std::vector<std::string> m_folderTrail;
  std::string m_folderAncestorName;
  MediaDetail m_folderDetail{};
  bool m_folderDetailOk = false;
  int m_folderDetailCode = 0;
  bool m_folderDetailDone = false;
  bool m_folderPlayInfoDone = false;
  bool m_folderFavorite = false;
  bool m_folderWatched = false;
  bool m_folderFavoriteTouched = false;
  bool m_folderWatchedTouched = false;
  bool m_folderFavBusy = false;
  bool m_folderWatchedBusy = false;
  std::string m_folderLogoUrl;
  std::string m_folderLogoRequested;
  std::shared_ptr<IBitmap> m_folderLogo;
  bool m_folderPlayable = false;
  bool m_folderResumeVisible = false;
  std::wstring m_folderResumeText;
  int m_folderResumeProgress = 0;
  float m_folderInfoH = 0.0f;
  bool m_pendingFolderFocus = false;
  std::vector<FolderPathPiece> m_folderPathPieces;

  Rect m_headerRect{};
  Rect m_titleRect{};
  Rect m_countRect{};
  Rect m_subtitleRect{};
  Rect m_titleDividerRect{};
  Rect m_filterRect{};
  Rect m_sortRect{};
  Rect m_layoutRect{};
  Rect m_pathRect{};
  Rect m_logoRect{};
  Rect m_folderPlayRect{};
  Rect m_folderFavRect{};
  Rect m_folderWatchRect{};
  Rect m_resumeTextRect{};
  Rect m_resumeBarRect{};
  Rect m_emptyArea{};
  std::string m_subtitleText;
  std::vector<Rect> m_favoriteTabs;
  Rect m_favBarRect{};

  // 官方每个 tab 一个 Fragment，各自持有列表；切页只是换 View。这里按类型缓存一份等价状态，
  // 焦点在条上连续移动时不重拉、不闪骨架。
  struct FavoriteTabCache
  {
    std::vector<MediaCard> cards;
    int total = 0;
    int page = 0;
    bool hasMore = false;
    float scroll = 0.0f;
    ViewMode viewMode = ViewMode::Vertical;  // 该 tab 的版式（m_viewMode 是跨 tab 共享的成员）
    bool loaded = false;
  };
  std::map<std::string, FavoriteTabCache> m_favCache;
  // 收藏页每个 tab 自己的排序（官方 `favorite:list:setting:<type>`；这里只做会话内记忆，
  // 跨重启的持久化沿用官方 User2SettingData 属于另一件事）。
  std::map<std::string, std::pair<LibrarySort, bool>> m_favoriteSort;
  std::string m_pendingFavoriteType;
  bool m_pendingFavoriteSwitch = false;

  enum class PanelKind
  {
    None = 0,
    Sort,
    Layout,
  };

  // 官方每个收藏 tab 一个 Fragment，各自持有筛选分组和已选条件。
  struct FavoriteFilterState
  {
    std::vector<FilterGroup> groups;
    std::map<std::string, std::string> selected;
    bool loaded = false;
  };
  std::map<std::string, FavoriteFilterState> m_favFilters;

  bool m_filterOpen = false;
  float m_filterReveal = 0.0f;
  bool m_filterExitToGrid = false;
  std::string m_filterExitCardId;
  bool m_filterGroupsLoaded = false;
  bool m_filterGroupsLoading = false;
  std::vector<FilterGroup> m_filterGroups;
  std::map<std::string, std::string> m_selectedTags;
  // 筛选标签的实测宽度（Layout 算一次，Render 复用；绘制期拿不到 TextMetrics）。
  std::map<std::wstring, float> m_tagWidths;
  // 每个分组横向标签的滚动偏移，保证聚焦标签落在 320..1790。
  std::vector<float> m_tagScroll;
  FilterBandMetrics m_filterMetrics;
  ViewMode m_viewMode = ViewMode::Vertical;
  PanelKind m_panel = PanelKind::None;
  std::vector<PanelRow> m_panelRows;
  Rect m_panelRect{};
  Rect m_filterBarRect{};
};

UI_REGISTER_SCREEN("library", LibraryScreen, false);

} // namespace
} // namespace ui::screens
