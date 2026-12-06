// SPDX-License-Identifier: AGPL-3.0-or-later
// 搜索（C# SearchPage）：左栏官方 6×6 字母网格 + 输入框（按 A 起系统键盘）+ 历史，
// 右栏 4 列结果网格。布局照 SearchPage.xaml：左栏 696、输入 520 圆角 16、历史胶囊 64 高。
#include "ui/framework/Focus.h"
#include "ui/framework/FocusZoom.h"
#include "ui/framework/GridMetrics.h"
#include "ui/framework/Navigation.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollAnim.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/CardRouter.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"
#include "ui/screens/TextEditBox.h"

#include "Log.h"

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ui::screens
{
namespace
{

// 结果面板：官方 `view_search_result.xml` 的网格在标题下沿 194 起、到屏底（高 886）；
// 网格自己可滚动，滚动量只在面板内消费（绘制裁剪同区间）。
inline constexpr float kSearchGridTop = 194.0f;
inline constexpr float kSearchGridH = kDesignHeight - kSearchGridTop;

class SearchScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "search"; }
  char const* DebugName() const override { return "搜索"; }
  // 官方输入框不可聚焦（`et_search` enabled=false），初始选中键位 14（`setSelectedPosition(14)`，即「O」）。
  std::string_view InitialFocusId() const override { return {}; }

  void OnEnter(ScreenContext& ctx, ScreenParams const&) override
  {
    m_autoFocus = true;
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_text.Configure(&ctx.textInput, L"", [this]() { OnTextChanged(); },
                     [this](TextInputCloseReason reason) { OnClosed(reason); });
    m_keyword.clear();
    m_results.clear();
    m_error.clear();
    m_status.clear();
    m_searchSeq = 0;
    m_lastQuery.clear();
    m_debounce = -1.0;
    m_blink = 0.0;
    m_history = ctx.search.List();
    FnTv::Log("UI 搜索：进入（历史 %zu 条）", m_history.size());
  }

  void OnLeave(ScreenContext& ctx) override
  {
    (void)ctx;
    if (m_editing) m_text.EndEdit(false);
    m_editing = false;
    if (m_token) m_token->alive = false;
    ++m_epoch;
  }

  void Frame(ScreenContext& ctx, double dtSeconds) override
  {
    m_clock += dtSeconds;
    m_blink += dtSeconds;
    if (m_debounce >= 0.0)
    {
      m_debounce -= dtSeconds;
      if (m_debounce <= 0.0)
      {
        m_debounce = -1.0;
        DoSearch(ctx);
      }
    }

    // 结果网格的滚动：官方 `SearchResultView` 是 Leanback 网格（4 列、间距 40/48），
    // 与列表页同一套语义 —— 焦点项中心对到视口 1/2，两端由 clamp 退化。
    // 每帧按当前焦点重算而不是只在焦点变化时算：Layout 在 Frame 之后，数据刚到的那一帧
    // m_grid 还是旧值（列数/边距不同），只在变化时算会算错目标且不再纠正。
    // Aim 对「目标未变」是空操作，重复调用不会重启动画。
    const int index = ResultIndexOf(Host().Focus().FocusedId());
    if (index >= 0)
      m_scroll.Aim(m_grid.TargetOffset(static_cast<size_t>(index), m_results.size()), kSearchGridH,
                   m_clock, ScrollCurve::Quad);
    m_scroll.Step(m_clock);
  }

  void Layout(ScreenContext&, TextMetrics& tm, Size) override
  {
    // 官方 `activity_search_layout.xml` + `view_keyboard.xml`：左栏 padding 96/80，
    // 键盘列 520 宽（96..616）：输入胶囊 520×88（内边距 42/20、图标 48、文字 36sp）→
    // 「清空 / 退格」两枚 weight=1（各 253、间隔 14）×64 → 6×6 键位（76×76、列距 86.67、行距 88）
    // → 底部「系统键盘」520×88。右侧面板从 696 起（官方 `SearchHistoryView` padding 30/96/96/96）。
    m_inputRect = Rect{96.0f, 96.0f, 520.0f, 88.0f};
    m_clearRect = Rect{96.0f, 224.0f, 253.0f, 64.0f};
    m_backRect = Rect{363.0f, 224.0f, 253.0f, 64.0f};
    AddFocus("search-clear", m_clearRect, [this]() { ClearQuery(); }, 8.0f);
    AddFocus("search-back", m_backRect, [this]() { Backspace(); }, 8.0f);

    m_keyRects.clear();
    for (int r = 0; r < 6; ++r)
    {
      for (int c = 0; c < 6; ++c)
      {
        // 官方网格 520 宽 6 列 → 列距 86.67，键 76 居中（左右各 5.33）；行距 88（328..856）。
        const Rect rect{96.0f + static_cast<float>(c) * 86.6667f + 5.3333f,
                        328.0f + static_cast<float>(r) * 88.0f + 6.0f, 76.0f, 76.0f};
        m_keyRects.push_back(rect);
        const wchar_t key = kKeyGrid[r * 6 + c];
        const std::string id = "search-key-" + std::to_string(r * 6 + c);
        AddFocus(id, rect, [this, key]() { AppendKey(key); }, -1.0f);
      }
    }
    m_systemKeyRect = Rect{96.0f, 896.0f, 520.0f, 88.0f};
    AddFocus("search-system-key", m_systemKeyRect, [this]() { BeginEdit(); }, 12.0f);

    // 历史（官方 `view_search_history.xml` + `item_search_history.xml`）：内容原点 (726, 96)、
    // 标题 36sp、右上「清空」高 64（左右 padding 32、圆角 12）、胶囊 64 高、行距 96。
    const bool showHistory = m_keyword.empty() && m_results.empty();
    const TextStyle chipStyle = Text(32.0f, style::textDesc);
    m_historyTitleRect = Rect{726.0f, 96.0f, 400.0f, 48.0f};
    const float clearW = tm.MeasureText(L"清空", chipStyle).w + 64.0f;
    m_historyClearRect = Rect{1824.0f - clearW, 96.0f, clearW, 64.0f};
    // 历史为空时「清空」不该能聚焦（巡检实测：从输入框按 UP 会跳到这个空按钮上）。
    if (showHistory && !m_history.empty())
      AddFocus("search-history-clear", m_historyClearRect, [this]() { ClearHistory(); }, 12.0f);
    m_historyRects.clear();
    float x = 726.0f;
    float y = 180.0f;
    for (size_t i = 0; i < m_history.size() && i < 10; ++i)
    {
      const float width = std::min(480.0f,
                                   tm.MeasureText(Wide(m_history[i]), chipStyle).w + 64.0f);
      if (x + width > 1824.0f)
      {
        x = 726.0f;
        y += 96.0f;
      }
      const Rect rect{x, y, width, 64.0f};
      if (showHistory) m_historyRects.push_back(rect);
      if (!showHistory) continue;
      const std::string keyword = m_history[i];
      AddFocus("search-chip-" + std::to_string(i), rect, [this, keyword]() {
        m_text.SetText(Wide(keyword));
        m_keyword = keyword;
        DoSearch(Host().Context());
      }, 12.0f);
      x += width + 32.0f;
    }

    // 官方结果栏：`view_search_result.xml` 的网格 padding 30/96/40/96、4 列、间距 40/48，
    // 列宽 =(1824−726−3×40)/4 → 列距 274.5；卡片 250×330 + 标题行（图来自 `item_movies` 那一套）。
    // 网格是 Leanback 视图，可滚动（滚动语义见 Frame）；这里把「面板内坐标」交给 GridMetrics，
    // 绘制时整体下移 kSearchGridTop，滚动量由 m_scroll 提供。
    m_resultTitleRect = Rect{726.0f, 96.0f, 600.0f, 48.0f};
    m_resultRects.clear();
    m_grid = GridMetrics{};
    m_grid.spans = 4;
    m_grid.itemW = 250.0f;
    m_grid.itemH = 330.0f;   // 命中框只到海报（与官方 item 的焦点框一致）
    m_grid.gapY = 106.0f;    // 12 + 标题 40 + 年份 32 + 行距 22 → 行距 436
    m_grid.padTop = 0.0f;
    m_grid.padBottom = 96.0f;
    m_grid.padLeft = 726.0f;
    m_grid.padRight = 96.0f;
    m_grid.viewportW = kDesignWidth;
    m_grid.viewportH = kSearchGridH;   // 194..1080 的面板高度
    m_scroll.Clamp(m_grid.ContentHeight(m_results.size()), kSearchGridH);
    for (size_t i = 0; i < m_results.size(); ++i)
    {
      const Rect cell = m_grid.ItemRect(i, m_scroll.value);
      const Rect rect{cell.x, cell.y + kSearchGridTop, cell.w, cell.h};
      m_resultRects.push_back(rect);
      const MediaCard& card = m_results[i];
      // 官方 SearchResultView 把 FocusHighlightHelper 的档位设成 2（medium 114%），
      // 与其他页的 1.10 不同 —— 这里保持官方的 medium + Leanback 150 ms。
      AddFocus("search-card-" + card.guid, rect,
               [this, i]() { ActivateResult(static_cast<int>(i)); }, 16.0f,
               "search-row-" + std::to_string(i / 4), false, style::focusZoomMedium);
    }
    m_stateArea = Rect{760.0f, 200.0f, 1124.0f, 400.0f};
    // 官方 KeyboardView 建好后 `setSelectedPosition(14)`：初始焦点落在键位 14（「O」）。
    if (m_autoFocus)
    {
      m_autoFocus = false;
      Host().Focus().SetFocusById("search-key-14");
    }
    if (!m_error.empty())
      AddFocus("search-retry", Rect{1200.0f, 560.0f, 200.0f, 64.0f}, [this]() { Retry(); }, 32.0f);
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent1);

    // 官方 `bg_search_input`：纯色胶囊（radius 100、`bg_search` #23252B），没有描边；
    // 输入框本身不可聚焦（打字走 6×6 网格或「系统键盘」按钮）。
    dc.FillRoundedRect(m_inputRect, 100.0f, style::btnDefaultDim);
    // 官方 `ll_search`：paddingLeft 42、图标 48、图标与文字间距 28、文字 36sp。
    IconStyle icon;
    icon.size = 48.0f;
    icon.color = style::textDesc;
    dc.DrawIcon(kIconSearch, Rect{m_inputRect.x + 42.0f, m_inputRect.y + 20.0f, 48.0f, 48.0f},
                icon);
    const std::wstring shown = m_text.Text().empty() ? L"首字母 或 关键字" : m_text.Text();
    TextStyle text = Text(36.0f, m_text.Text().empty() ? style::textTips : style::textTitle,
                          400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(shown, Rect{m_inputRect.x + 118.0f, m_inputRect.y, m_inputRect.w - 142.0f,
                            m_inputRect.h},
                text);
    if (m_editing && m_blink < 0.5)
    {
      const std::wstring prefix = m_text.Text().substr(0, std::min(m_text.Caret(), m_text.Text().size()));
      TextStyle measure = Text(36.0f, style::textTitle);
      const float caretX = m_inputRect.x + 118.0f + dc.MeasureText(prefix, measure).w + 2.0f;
      dc.FillRect(Rect{caretX, m_inputRect.y + 20.0f, 2.0f, 48.0f}, style::textTitle);
    }

    DrawKeyAction(dc, m_clearRect, L"清空", kIconTrash, "search-clear");
    DrawKeyAction(dc, m_backRect, L"退格", kIconBackspace, "search-back");

    // 6×6 键位（官方键盘：聚焦格为白底圆角方块 + 深色字母）。
    for (size_t i = 0; i < m_keyRects.size() && i < std::size(kKeyGrid); ++i)
    {
      const bool keyFocused = Host().Focus().IsFocused("search-key-" + std::to_string(i));
      if (keyFocused) dc.FillRoundedRect(m_keyRects[i], 16.0f, style::bgTabFocus);
      TextStyle letter = Text(48.0f, keyFocused ? style::textTitleFix : style::textTitle, 400.0f,
                              HAlign::Center, VAlign::Middle);
      dc.DrawText(std::wstring(1, kKeyGrid[i]), m_keyRects[i], letter);
    }
    // 底部「系统键盘」按钮：拉起 Xbox 系统键盘（`ITextInput` → CoreTextEditContext +
    // InputPane.TryShow），中文搜索只能走这条。
    {
      const bool systemFocused = Host().Focus().IsFocused("search-system-key");
      dc.FillRoundedRect(m_systemKeyRect, 12.0f, systemFocused ? style::bgTabFocus : style::btnDefaultDim);
      TextStyle label = Text(32.0f, systemFocused ? style::textTitleFix : color::textProse, 400.0f,
                             HAlign::Center, VAlign::Middle);
      dc.DrawText(L"系统键盘", m_systemKeyRect, label);
    }

    // 历史（只在没有搜索词/结果时显示）
    const bool showHistory = m_keyword.empty() && m_results.empty();
    TextStyle historyTitle = Text(36.0f, color::textProse); // 官方 36sp `text_prose`，不加粗
    if (showHistory) dc.DrawText(L"搜索历史", m_historyTitleRect, historyTitle);
    if (showHistory)
      DrawPill(dc, m_historyClearRect, L"清空",
               Host().Focus().IsFocused("search-history-clear"), false, 32.0f);
    if (showHistory && m_history.empty())
    {
      TextStyle empty = Text(26.0f, style::textDesc);
      dc.DrawText(L"暂无搜索历史", Rect{726.0f, 180.0f, 400.0f, 40.0f}, empty);
    }
    for (size_t i = 0; i < m_historyRects.size() && i < m_history.size(); ++i)
    {
      const bool chipFocused = Host().Focus().IsFocused("search-chip-" + std::to_string(i));
      dc.FillRoundedRect(m_historyRects[i], 12.0f,
                         chipFocused ? style::bgTabFocus : style::btnDefaultDim);
      TextStyle style = Text(32.0f, chipFocused ? style::textTitleFix : style::textDesc, 400.0f,
                             HAlign::Center, VAlign::Middle);
      dc.DrawText(Wide(m_history[i]), m_historyRects[i], style);
    }

    // 右栏结果：顶部计数 + 4 列卡片（官方 `view_search_result.xml`）
    if (!m_results.empty())
    {
      TextStyle count = Text(32.0f, style::textTitle, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(L"共 " + std::to_wstring(m_results.size()) + L" 个结果", m_resultTitleRect,
                  count);
    }
    // 结果网格只在自己的面板里画（官方 `SearchResultView` 是右栏 ConstraintLayout，
    // 网格滚出面板的部分被裁掉，不会压到左边的键盘）。
    dc.PushClip(Rect{696.0f, kSearchGridTop, kDesignWidth - 696.0f, kSearchGridH});
    // 聚焦卡最后画（官方 Leanback 网格 getChildDrawingOrder），放大后压住相邻卡。
    for (size_t i = 0; i < m_results.size() && i < m_resultRects.size(); ++i)
    {
      if (Host().Focus().IsFocused("search-card-" + m_results[i].guid)) continue;
      if (!m_grid.Visible(i, m_scroll.value)) continue;
      DrawResultCard(dc, m_results[i], m_resultRects[i]);
    }
    for (size_t i = 0; i < m_results.size() && i < m_resultRects.size(); ++i)
    {
      if (!Host().Focus().IsFocused("search-card-" + m_results[i].guid)) continue;
      DrawResultCard(dc, m_results[i], m_resultRects[i]);
    }
    dc.PopClip();

    if (!m_error.empty())
    {
      DrawStateMessage(dc, m_stateArea, Wide(m_error), L"按 A 重试", true);
      DrawPill(dc, Rect{1200.0f, 560.0f, 200.0f, 64.0f}, L"重试",
               Host().Focus().IsFocused("search-retry"), false, 28.0f);
    }
    else if (!m_keyword.empty() && m_results.empty() && !m_busy)
    {
      DrawStateMessage(dc, m_stateArea, L"没有找到相关影片", L"换个关键词试试", false);
    }
    else if (m_results.empty() && !m_busy)
    {
      DrawStateMessage(dc, m_stateArea, L"输入关键词开始搜索", L"", false);
    }
    if (m_busy)
      DrawStateMessage(dc, m_stateArea, L"搜索中…", L"", false);
    if (!m_status.empty())
    {
      TextStyle status = Text(24.0f, color::scoreGold, 400.0f, HAlign::Left, VAlign::Top);
      dc.DrawText(m_status, Rect{96.0f, 1016.0f, 1600.0f, 36.0f}, status);
    }
  }

  std::wstring InputText() const override { return m_text.Text(); }
  bool Editing() const override { return m_editing; }
  std::string DebugState() const override
  {
    return "keyword=" + m_keyword + " text=" + Narrow(m_text.Text()) +
           " results=" + std::to_string(m_results.size()) + " history=" +
           std::to_string(m_history.size()) + " editing=" + (m_editing ? "1" : "0") +
           " offset=" + std::to_string(static_cast<int>(m_scroll.value)) +
           " seq=" + std::to_string(m_searchSeq);
  }

private:
  void AddFocus(std::string id, Rect rect, std::function<void()> activate, float radius,
                std::string row = {}, bool rowWrap = false, float zoom = 1.0f)
  {
    Host().Focus().Add(id, rect, true, std::move(activate), {}, radius, std::move(row), rowWrap,
                       zoom);
  }

  // 焦点 id → 结果下标（-1 = 不在结果网格里）。
  int ResultIndexOf(std::string const& id) const
  {
    if (id.rfind("search-card-", 0) != 0) return -1;
    for (size_t i = 0; i < m_results.size(); ++i)
      if (id == "search-card-" + m_results[i].guid) return static_cast<int>(i);
    return -1;
  }

  void DrawAction(IDrawContext& dc, Rect const& rect, std::wstring_view label,
                  std::string const& focusId)
  {
    const bool focused = Host().Focus().IsFocused(focusId);
    dc.FillRoundedRect(rect, 12.0f, focused ? style::bgTabFocus : style::fillFill2);
    TextStyle text = Text(30.0f, focused ? style::textTitleFix : color::textProse, 400.0f,
                          HAlign::Center, VAlign::Middle);
    dc.DrawText(label, rect, text);
  }

  void DrawCard(IDrawContext& dc, MediaCard const& card, Rect const& rect)
  {
    const bool focused = Host().Focus().IsFocused("search-card-" + card.guid);
    Rect img{rect.x, rect.y, rect.w, style::cardHeight};
    EnsurePoster(card.posterUrl);
    auto it = m_posters.find(card.posterUrl);
    DrawCover(dc, it == m_posters.end() ? nullptr : it->second, img, style::radiusCard,
              style::bgPlaceholder);
    dc.StrokeRoundedRect(img, style::radiusCard, focused ? 4.0f : 1.0f,
                         focused ? style::borderBorder4 : style::borderBorder0);
    TextStyle title = Text(28.0f, color::textProse, 400.0f, HAlign::Center, VAlign::Top);
    dc.DrawText(Wide(card.title), Rect{rect.x, img.Bottom() + 12.0f, rect.w, 40.0f}, title);
    std::wstring subtitle;
    if (card.year > 0) subtitle = std::to_wstring(card.year);
    if (!card.badge.empty())
    {
      if (!subtitle.empty()) subtitle += L" · ";
      subtitle += Wide(card.badge);
    }
    if (!subtitle.empty())
    {
      TextStyle sub = Text(24.0f, style::textDesc, 400.0f, HAlign::Center, VAlign::Top);
      dc.DrawText(subtitle, Rect{rect.x, img.Bottom() + 52.0f, rect.w, 32.0f}, sub);
    }
  }

  void BeginEdit()
  {
    if (m_editing) return;
    m_editing = m_text.BeginEdit(m_inputRect);
    m_blink = 0.0;
    FnTv::Log("UI 搜索：开始编辑");
  }

  void OnTextChanged()
  {
    // 系统键盘带 IME（拼音/候选词），中文可以直接搜；不再做「仅 ASCII」拦截。
    m_status.clear();
    m_debounce = 0.35;  // 每输入一个字符防抖 350ms（C# SearchPage）
  }

  void OnClosed(TextInputCloseReason reason)
  {
    m_editing = false;
    FnTv::Log("UI 搜索：结束编辑 reason=%d", static_cast<int>(reason));
    if (reason == TextInputCloseReason::Submitted)
    {
      m_debounce = -1.0;
      DoSearch(Host().Context());
    }
  }

  void ClearQuery()
  {
    m_text.SetText(L"");
    m_keyword.clear();
    m_results.clear();
    m_error.clear();
    m_status.clear();
    m_debounce = -1.0;
    m_text.EndEdit(false);
    m_editing = false;
  }

  void Backspace()
  {
    if (m_editing) return;  // 编辑态由系统键盘负责，别和它抢退格
    std::wstring text = m_text.Text();
    if (text.empty()) return;
    text.pop_back();
    m_text.SetText(text);
    OnTextChanged();
  }

  void ClearHistory()
  {
    Host().Context().search.Clear();
    m_history.clear();
    FnTv::Log("UI 搜索：清空历史");
  }

  void Retry()
  {
    m_error.clear();
    DoSearch(Host().Context());
  }

  void DoSearch(ScreenContext& ctx)
  {
    const std::string keyword = Narrow(m_text.Text());
    if (keyword.empty())
    {
      m_results.clear();
      m_keyword.clear();
      return;
    }
    m_keyword = keyword;
    ++m_searchSeq;
    const unsigned seq = m_searchSeq;
    m_busy = true;
    m_error.clear();
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.search.Add(keyword);
    m_history = ctx.search.List();
    FnTv::Log("UI 搜索：q=%s seq=%u", keyword.c_str(), seq);
    ctx.vod.SearchAsync(keyword, [this, queue, token, epoch, seq, keyword](
                                     ApiResult result, std::vector<MediaCard> cards) {
      queue->Post(0, [this, token, epoch, seq, keyword, result, cards = std::move(cards)]() {
        if (!token->alive || epoch != m_epoch || seq != m_searchSeq) return;
        m_busy = false;
        if (!result.transportOk)
        {
          m_error = "连不上服务器";
          return;
        }
        if (result.code != 0)
        {
          m_error = "搜索失败（code=" + std::to_string(result.code) + "）";
          return;
        }
        m_results = std::move(cards);
        FnTv::Log("UI 搜索：%s -> %zu 条", keyword.c_str(), m_results.size());
      });
    });
  }

  void ActivateResult(int index)
  {
    if (index < 0 || index >= static_cast<int>(m_results.size())) return;
    const MediaCard& card = m_results[static_cast<size_t>(index)];
    // 搜索结果可能是混合类型（人物/影视），落点与收藏页一致，见 CardRouter.h。
    OpenMediaCard(Host(), card);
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

  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  unsigned m_searchSeq = 0;
  TextEditBox m_text;
  bool m_editing = false;
  double m_blink = 0.0;
  double m_debounce = -1.0;
  std::string m_keyword;
  std::string m_lastQuery;
  std::string m_error;
  std::wstring m_status;
  bool m_busy = false;
  std::vector<std::string> m_history;
  // 官方键盘就是 6×6：A–Z 然后 1–0（没有空格/符号，中文走「系统键盘」）。
  static inline constexpr wchar_t kKeyGrid[36] = {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I',
                                                  'J', 'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R',
                                                  'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z', '1',
                                                  '2', '3', '4', '5', '6', '7', '8', '9', '0'};
  Rect m_resultTitleRect{};
  std::vector<Rect> m_keyRects;
  Rect m_systemKeyRect{};

  void AppendKey(wchar_t key)
  {
    std::wstring text = m_text.Text();
    text.push_back(key);
    m_text.SetText(text);
    std::string keyword;
    for (wchar_t ch : text) keyword.push_back(static_cast<char>(ch));
    m_keyword = keyword;
    DoSearch(Host().Context());
  }

  // 官方结果卡：250×330 的图（等比装进灰底）+ 右下角清晰度角标 + 标题 28sp 居中。
  void DrawResultCard(IDrawContext& dc, MediaCard const& card, Rect const& rect)
  {
    FocusZoomScope zoom(dc, Host().Focus(), "search-card-" + card.guid, rect);
    const bool focused = Host().Focus().IsFocused("search-card-" + card.guid);
    dc.FillRoundedRect(rect, style::radiusCard, style::bgContent2);
    if (!card.posterUrl.empty())
    {
      EnsurePoster(card.posterUrl);
      auto it = m_posters.find(card.posterUrl);
      DrawCover(dc, it == m_posters.end() ? nullptr : it->second, rect, style::radiusCard,
                style::bgContent2);
    }
    if (!card.badge.empty())
    {
      const std::wstring badge = Wide(card.badge);
      const float w = 24.0f + static_cast<float>(badge.size()) * 13.0f;
      const Rect chip{rect.Right() - 16.0f - w, rect.Bottom() - 16.0f - 36.0f, w, 36.0f};
      dc.FillRoundedRect(chip, size::radiusChip, color::badgeBg);
      TextStyle text = Text(24.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(badge, chip, text);
    }
    if (focused) dc.StrokeRoundedRect(rect, style::radiusCard, 3.0f, style::borderBorder4);
    TextStyle title = Text(28.0f, color::textProse, 400.0f, HAlign::Center, VAlign::Top);
    dc.DrawText(Wide(card.title), Rect{rect.x, rect.Bottom() + 12.0f, rect.w, 40.0f}, title);
  }

  void DrawKeyAction(IDrawContext& dc, Rect const& rect, std::wstring_view label,
                     wchar_t const* icon, std::string const& id)
  {
    const bool focused = Host().Focus().IsFocused(id);
    if (focused) dc.FillRoundedRect(rect, 12.0f, style::bgTabFocus);
    const Color ink = focused ? style::textTitleFix : style::textDesc;
    // 官方 `ll_clear`：gravity=center，图标 36 + 间距 16 + 文字 32sp，整组水平居中。
    TextStyle text = Text(32.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
    const float textW = dc.MeasureText(label, text).w;
    const float total = 36.0f + 16.0f + textW;
    const float startX = rect.x + (rect.w - total) * 0.5f;
    IconStyle iconStyle;
    iconStyle.size = 36.0f;
    iconStyle.color = ink;
    dc.DrawIcon(icon, Rect{startX, rect.y + 14.0f, 36.0f, 36.0f}, iconStyle);
    dc.DrawText(label, Rect{startX + 52.0f, rect.y, textW + 2.0f, rect.h}, text);
  }

  std::vector<MediaCard> m_results;
  bool m_autoFocus = true; // 首次 Layout 时按官方选中键位 14
  std::map<std::string, std::shared_ptr<IBitmap>> m_posters;
  std::set<std::string> m_requested;
  GridMetrics m_grid;
  ScrollAnim m_scroll;
  double m_clock = 0.0;
  std::vector<Rect> m_resultRects;
  std::vector<Rect> m_historyRects;
  Rect m_inputRect{};
  Rect m_clearRect{};
  Rect m_backRect{};
  Rect m_historyTitleRect{};
  Rect m_historyClearRect{};
  Rect m_stateArea{};
};

UI_REGISTER_SCREEN("search", SearchScreen, false);

} // namespace
} // namespace ui::screens
