// SPDX-License-Identifier: AGPL-3.0-or-later
// 设置（官方 `activity_setting`）：左 550 侧栏（播放偏好 / 外观）+ 右内容区。
//
// 播放偏好对齐官方 `fragment_setting_play.xml`：
//   · 首选字幕语言：标题 + 说明 + 四档硬编码选项（`JS.V()`）；
//   · 首选音频语言：同一套选项，布局默认隐藏，`GET /user/info` 成功且 `audio_lan` 非 null 时显示；
//   · 选项按 `GET /server/info` 的 `supported_languages` 过滤（`JS.c0` / `C1310h4` case 19），
//     「任意语言」（空串）恒显示；
//   · 点击时先做语言码归一化比较（`JS.X()`），归一化后相同就不发 POST；成功才更新选中态。
//   · 进入页面拉取 `GET /user/info` 与 `GET /server/info`；前者失败回退 `lan=""`、`audio_lan=null`，
//     即不选中任何字幕语言并隐藏音频组。
// 外观三枚开关：账号级偏好 `list:card:setting`（issue #62，官方 `R10` / `Cc0` / `FH`），
// 进入页面 getData 回显，点击时 getData→合并→setData；写失败弹「操作失败」且开关不回退
// （官方 `C2257s6` case 0）。写成功同时回写 LocalSettings 的 pref_card_score /
// pref_card_watched / pref_card_resolution，首页/列表页的角标读取口不用等账号回包。
#include "ui/framework/Focus.h"
#include "ui/framework/RenderFrame.h"
#include "ui/framework/ScrollKeys.h"
#include "ui/framework/ScrollModel.h"
#include "ui/framework/ScreenRegistry.h"
#include "ui/framework/Style.h"
#include "ui/screens/AccountPrefs.h"
#include "ui/screens/ScreenProbe.h"
#include "ui/screens/ScreenStyle.h"
#include "ui/screens/ScreenUtil.h"

#include "Log.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace ui::screens
{
namespace
{

// 官方 `JS.X()`：先 trim，再全小写做映射；不在表里的原样返回（trim 后的大小写保持原样）。
std::string NormalizeLan(std::string_view raw)
{
  while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front())))
    raw.remove_prefix(1);
  while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back())))
    raw.remove_suffix(1);
  std::string trimmed(raw);
  std::string lower = trimmed;
  for (auto& ch : lower)
  {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  if (lower == "de" || lower == "de-de") return "de-DE";
  if (lower == "en" || lower == "en-gb" || lower == "en-us") return "en";
  if (lower == "es" || lower == "es-es") return "es-ES";
  if (lower == "fr" || lower == "fr-fr") return "fr-FR";
  return trimmed;
}

class SettingsScreen final : public Screen, public ScreenProbe
{
public:
  std::string_view Id() const override { return "settings"; }
  char const* DebugName() const override { return "设置"; }
  std::string_view InitialFocusId() const override { return "set-tab-play"; }

  void OnEnter(ScreenContext& ctx, ScreenParams const&) override
  {
    m_token = std::make_shared<AsyncToken>();
    ++m_epoch;
    m_tab = Tab::Play;
    m_score = true;
    m_watchedMark = true;
    m_resolution = true;
    m_cardStyleRequestSeq = 0;
    ReadPrefs(ctx);
    LoadCardStyle(ctx);
    // 进入页面先按官方默认（`T10` 的兜底）：lan=""、audio_lan=null，等 GET 回来再落地。
    m_subtitleLanguage.clear();
    m_audioLanguage.clear();
    m_hasAudioLan = false;
    m_hasSupportedLanguages = false;
    m_supportedLanguages.clear();
    m_subtitleRequestSeq = 0;
    m_audioRequestSeq = 0;
    m_scroll = ScrollModel{};
    m_contentBottom = kDesignHeight;
    m_lastFocus.clear();
    m_subtitleRows.clear();
    m_audioRows.clear();
    m_videoEncoderRows.clear();
    // issue #104：转码视频编码（本地偏好 `pref_video_encoder`：空 = 自动 / "hevc" / "h264"）。
    m_videoEncoder.clear();
    {
      std::string stored;
      if (ctx.services.Storage().GetString("pref_video_encoder", stored) &&
          (stored == "hevc" || stored == "h264"))
        m_videoEncoder = stored;
    }
    LoadUserInfo(ctx);
    LoadServerInfo(ctx);
    FnTv::Log("UI 设置：进入（score=%d watched=%d resolution=%d venc=%s）", m_score ? 1 : 0,
              m_watchedMark ? 1 : 0, m_resolution ? 1 : 0,
              m_videoEncoder.empty() ? "auto" : m_videoEncoder.c_str());
  }

  void OnLeave(ScreenContext&) override
  {
    if (m_token) m_token->alive = false;
    ++m_epoch;
    ++m_subtitleRequestSeq;
    ++m_audioRequestSeq;
    ++m_cardStyleRequestSeq;
  }

  void Frame(ScreenContext&, double dtSeconds) override
  {
    if (m_tab != Tab::Play) return;
    m_scroll.Update(dtSeconds);
    // 官方 `TrBoxScrollView`：焦点进入滚动内容后，把焦点项中心对齐视口中心
    // （`ViewTreeObserverOnGlobalFocusChangeListenerC1835n90` case 2）。
    const std::string& focused = Host().Focus().FocusedId();
    if (focused.empty() || focused == m_lastFocus) return;
    m_lastFocus = focused;
    const std::vector<LangRow>* rows = nullptr;
    if (focused.rfind("set-lang-", 0) == 0) rows = &m_subtitleRows;
    else if (focused.rfind("set-audio-lang-", 0) == 0) rows = &m_audioRows;
    else if (focused.rfind("set-video-encoder-", 0) == 0) rows = &m_videoEncoderRows;
    if (!rows) return;
    for (auto const& row : *rows)
    {
      if (row.id != focused) continue;
      const float center = row.content.y + row.content.h * 0.5f;
      m_scroll.SetTarget(center - m_scroll.viewportExtent * 0.5f);
      break;
    }
  }

  void Layout(ScreenContext&, TextMetrics&, Size) override
  {
    m_tabPlayRect = Rect{60.0f, 158.0f, 440.0f, 80.0f};
    m_tabAppearanceRect = Rect{60.0f, 258.0f, 440.0f, 80.0f};
    // 官方 `SettingActivity` 的 tab 是聚焦即切换（`setOnFocusChangeListener` 里
    // setTabSelected + 切 Fragment），不是按 A 才切。
    Host().Focus().Add(
        "set-tab-play", m_tabPlayRect, true, [this]() { m_tab = Tab::Play; },
        [this](bool on) {
          if (on) m_tab = Tab::Play;
        },
        -1.0f);
    Host().Focus().Add(
        "set-tab-appearance", m_tabAppearanceRect, true, [this]() { m_tab = Tab::Appearance; },
        [this](bool on) {
          if (on) m_tab = Tab::Appearance;
        },
        -1.0f);

    // Layout 每帧都会重跑：所有行表必须在这里清空，漏一个就会每帧累加 —— 滚动动画中
    // 旧坐标上的残留行会和新行一起画出来（实机出现重影/重复行）。
    m_rows.clear();
    m_subtitleRows.clear();
    m_audioRows.clear();
    m_videoEncoderRows.clear();
    if (m_tab == Tab::Play)
    {
      LayoutPlay();
    }
    if (m_tab == Tab::Appearance)
    {
      m_lastFocus.clear();
      // 官方外观 Fragment 不带滚动；切过来时把上一页的滚动偏移清掉。
      m_scroll = ScrollModel{};
      m_contentBottom = kDesignHeight;
      // 官方 `fragment_setting_appearance.xml`：标题「卡片样式」，左侧 260×390 预览卡，
      // 右侧（marginStart 40）三条 100 高开关行，行间 24。
      const float x = 910.0f;
      const float w = 930.0f;
      float y = 144.0f;
      const struct
      {
        wchar_t const* label;
        bool* value;
        char const* key;
        char const* field;
        char const* id;
      } defs[3] = {{L"评分", &m_score, "pref_card_score", "score", "set-row-score"},
                   {L"“已观看”标记", &m_watchedMark, "pref_card_watched", "watched",
                    "set-row-watched"},
                   {L"分辨率", &m_resolution, "pref_card_resolution", "resolution",
                    "set-row-resolution"}};
      for (auto const& def : defs)
      {
        const Rect rect{x, y, w, 100.0f};
        m_rows.push_back(Row{rect, def.label, def.value, def.key, def.id});
        const std::string id = def.id;
        bool* value = def.value;
        const std::string field = def.field;
        Host().Focus().Add(
            id, rect, true,
            [this, value, def, field]() { Toggle(*value, def.key, field); }, {}, -1.0f);
        y += 100.0f + 24.0f;
      }
    }
  }

  void Render(ScreenContext&, RenderFrame& rf) override
  {
    IDrawContext& dc = rf.Draw();
    // 官方 `activity_setting.xml`：侧栏 `bg_sidebar`（#15171A），右侧 `fragment_setting_*` 是
    // `bg_content_0`（#101114）；两种底色不同，不能整页铺同一种。
    dc.FillRect(Rect{0, 0, kDesignWidth, kDesignHeight}, style::bgContent0);
    dc.FillRect(Rect{0, 0, 550, kDesignHeight}, style::bgContent1);

    TextStyle title = Text(48.0f, color::textProse);
    dc.DrawText(L"设置", Rect{60.0f, 80.0f, 400.0f, 60.0f}, title);
    DrawTab(dc, m_tabPlayRect, L"播放偏好", kIconPlayCircle, "set-tab-play", m_tab == Tab::Play);
    DrawTab(dc, m_tabAppearanceRect, L"外观", kIconPalette, "set-tab-appearance",
            m_tab == Tab::Appearance);

    if (m_tab == Tab::Play) DrawPlay(rf);
    else DrawAppearance(dc);
  }

  bool OnInput(ScreenContext&, InputEvent const& ev) override
  {
    if (m_tab != Tab::Play) return false;
    // 只在焦点位于滚动内容内时给页面滚动机会（官方焦点在侧栏 tab 时按键不走 ScrollView）。
    const std::string& focused = Host().Focus().FocusedId();
    if (focused.rfind("set-lang-", 0) != 0 && focused.rfind("set-audio-lang-", 0) != 0 &&
        focused.rfind("set-video-encoder-", 0) != 0)
      return false;
    return ScrollOnDirection(m_scroll, Host().Focus(), ev);
  }

  std::string DebugState() const override
  {
    return "tab=" + std::string(m_tab == Tab::Play ? "play" : "appearance") +
           " score=" + (m_score ? "1" : "0") + " watched=" + (m_watchedMark ? "1" : "0") +
           " resolution=" + (m_resolution ? "1" : "0") +
           " subLang=" + m_subtitleLanguage +
           " audioLang=" + (m_hasAudioLan ? m_audioLanguage : std::string()) +
           " audio=" + (m_hasAudioLan ? "1" : "0") +
           " subOpts=" + std::to_string(m_subtitleRows.size()) +
           " audioOpts=" + std::to_string(m_audioRows.size()) +
           " vencOpts=" + std::to_string(m_videoEncoderRows.size()) +
           " venc=" + (m_videoEncoder.empty() ? std::string("auto") : m_videoEncoder) +
           " scroll=" + std::to_string(static_cast<int>(m_scroll.offset));
  }

private:
  enum class Tab
  {
    Play,
    Appearance,
  };
  struct Row
  {
    Rect rect;
    wchar_t const* label = L"";
    bool* value = nullptr;
    char const* key = "";
    char const* id = "";
  };
  struct LangRow
  {
    std::string id;
    Rect content;  // 内容坐标（未减滚动偏移）
  };

  static constexpr float kContentX = 610.0f;
  static constexpr float kContentW = 1230.0f;
  static constexpr float kTitleH = 44.0f;
  static constexpr float kDescGap = 8.0f;
  static constexpr float kDescH = 60.0f;
  static constexpr float kOptionGap = 20.0f;
  static constexpr float kOptionH = 100.0f;
  static constexpr float kAudioGap = 60.0f;
  static constexpr float kPadTop = 80.0f;
  static constexpr float kPadBottom = 80.0f;

  void ReadPrefs(ScreenContext& ctx)
  {
    m_score = accountpref::ReadScopedBoolPref(ctx, "pref_card_score");
    m_watchedMark = accountpref::ReadScopedBoolPref(ctx, "pref_card_watched");
    m_resolution = accountpref::ReadScopedBoolPref(ctx, "pref_card_resolution");
  }

  // 进页面拉账号里的卡片样式（`list:card:setting`）；账号没有时 `LoadCardStyle` 已退回本地缓存。
  // 回调在工作线程 → 投回 UI 线程并校验 token/epoch（规则 11d）；回包前界面先显示本地值，
  // 回包到达才换成账号值（官方 `R10.a()` 也是进页异步拉一次后覆盖全局 `c`）。
  void LoadCardStyle(ScreenContext& ctx)
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    accountpref::LoadCardStyle(
        ctx, queue, [this, queue, token, epoch](services::accountsettings::CardStylePreference pref,
                                         bool hasValue) {
          if (!hasValue) return;
          queue->Post(0, [this, token, epoch, pref]() {
            if (!token->alive || epoch != m_epoch) return;
            // 回包前用户已经点过开关（有在飞写）：不用旧的回显盖掉刚点的值。
            if (m_cardStyleRequestSeq != 0) return;
            m_score = pref.score;
            m_watchedMark = pref.watched;
            m_resolution = pref.resolution;
            // 同步写本地作用域键（首页/列表页角标读取口）：换设备后只进设置页不点开关，
            // 角标也应立刻跟账号值一致。
            IStorage& storage = Host().Context().services.Storage();
            storage.SetString(accountpref::ScopedPrefKey(Host().Context(), "pref_card_score"),
                              pref.score ? "1" : "0");
            storage.SetString(accountpref::ScopedPrefKey(Host().Context(), "pref_card_watched"),
                              pref.watched ? "1" : "0");
            storage.SetString(accountpref::ScopedPrefKey(Host().Context(), "pref_card_resolution"),
                              pref.resolution ? "1" : "0");
            FnTv::Log("UI 设置：list:card:setting 回显 score=%d watched=%d resolution=%d",
                      m_score ? 1 : 0, m_watchedMark ? 1 : 0, m_resolution ? 1 : 0);
          });
        });
  }

  void LoadUserInfo(ScreenContext& ctx)
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.GetUserInfoAsync([this, queue, token, epoch](ApiResult result, UserInfo info) {
      queue->Post(0, [this, token, epoch, result, info]() {
        if (!token->alive || epoch != m_epoch) return;
        if (result.transportOk && result.code == 0)
        {
          m_subtitleLanguage = info.lan;
          m_hasAudioLan = info.hasAudioLan;
          m_audioLanguage = info.hasAudioLan ? info.audioLan : std::string();
        }
        else
        {
          // 官方 `T10` 失败分支：lan=""（任意语言）、audio_lan=null（隐藏音频组）。
          m_subtitleLanguage.clear();
          m_hasAudioLan = false;
          m_audioLanguage.clear();
        }
        FnTv::Log("UI 设置：user/info 回显 lan=%s audioLan=%s（audio=%d）",
                  m_subtitleLanguage.c_str(), m_audioLanguage.c_str(), m_hasAudioLan ? 1 : 0);
      });
    });
  }

  void LoadServerInfo(ScreenContext& ctx)
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    ctx.vod.GetServerInfoAsync(
        [this, queue, token, epoch](ApiResult result, ServerInfo info) {
          queue->Post(0, [this, token, epoch, result, info = std::move(info)]() {
            if (!token->alive || epoch != m_epoch) return;
            if (!result.transportOk || result.code != 0)
            {
              // 官方 onFail 走 null 回调：不按支持语言过滤。
              m_hasSupportedLanguages = false;
              m_supportedLanguages.clear();
              return;
            }
            m_hasSupportedLanguages = info.hasSupportedLanguages;
            m_supportedLanguages = info.supportedLanguages;
            FnTv::Log("UI 设置：server/info supported_languages=%zu（有字段=%d）",
                      m_supportedLanguages.size(), m_hasSupportedLanguages ? 1 : 0);
          });
        });
  }

  // 官方 `C1310h4` case 19：`supported_languages` 为 null 时不过滤；空数组时只剩「任意语言」。
  bool OptionVisible(std::string const& value) const
  {
    if (!m_hasSupportedLanguages) return true;
    if (value.empty()) return true;
    for (auto const& supported : m_supportedLanguages)
    {
      if (NormalizeLan(supported) == NormalizeLan(value)) return true;
    }
    return false;
  }

  void LayoutPlay()
  {
    float y = kPadTop;
    m_subtitleTitleRect = Rect{kContentX, y, kContentW, kTitleH};
    y += kTitleH + kDescGap;
    m_subtitleDescRect = Rect{kContentX, y, kContentW, kDescH};
    y += kDescH;
    for (size_t i = 0; i < std::size(kLanguages); ++i)
    {
      if (!OptionVisible(kLanguages[i].value)) continue;
      y += kOptionGap;
      const Rect content{kContentX, y, kContentW, kOptionH};
      y += kOptionH;
      const std::string id = "set-lang-" + std::to_string(i);
      m_subtitleRows.push_back(LangRow{id, content});
      const std::string value = kLanguages[i].value;
      Host().Focus().Add(id, ScreenRect(content), true, [this, value]() { SelectSubtitle(value); },
                         {}, -1.0f);
    }
    if (m_hasAudioLan)
    {
      y += kAudioGap;
      m_audioTitleRect = Rect{kContentX, y, kContentW, kTitleH};
      y += kTitleH + kDescGap;
      m_audioDescRect = Rect{kContentX, y, kContentW, kDescH};
      y += kDescH;
      for (size_t i = 0; i < std::size(kLanguages); ++i)
      {
        if (!OptionVisible(kLanguages[i].value)) continue;
        y += kOptionGap;
        const Rect content{kContentX, y, kContentW, kOptionH};
        y += kOptionH;
        const std::string id = "set-audio-lang-" + std::to_string(i);
        m_audioRows.push_back(LangRow{id, content});
        const std::string value = kLanguages[i].value;
        Host().Focus().Add(id, ScreenRect(content), true, [this, value]() { SelectAudio(value); },
                           {}, -1.0f);
      }
    }
    // issue #104：转码视频编码（本地偏好，非官方项）。三档：自动（空串 = 不传 video_encoder，
    // 官方默认） / HEVC / H264。只影响新建转码会话的 play/play 请求。
    y += kAudioGap;
    m_videoEncoderTitleRect = Rect{kContentX, y, kContentW, kTitleH};
    y += kTitleH + kDescGap;
    m_videoEncoderDescRect = Rect{kContentX, y, kContentW, kDescH};
    y += kDescH;
    for (size_t i = 0; i < std::size(kVideoEncoders); ++i)
    {
      y += kOptionGap;
      const Rect content{kContentX, y, kContentW, kOptionH};
      y += kOptionH;
      const std::string id = "set-video-encoder-" + std::to_string(i);
      m_videoEncoderRows.push_back(LangRow{id, content});
      const std::string value = kVideoEncoders[i].value;
      Host().Focus().Add(id, ScreenRect(content), true, [this, value]() { SelectVideoEncoder(value); },
                         {}, -1.0f);
    }
    m_contentBottom = y + kPadBottom;
    m_scroll.SetExtents(kDesignHeight, std::max(kDesignHeight, m_contentBottom));
  }

  void SelectVideoEncoder(std::string const& value)
  {
    if (value == m_videoEncoder) return;
    m_videoEncoder = value;
    Host().Context().services.Storage().SetString("pref_video_encoder", value);
    FnTv::Log("UI 设置：pref_video_encoder -> %s", value.empty() ? "auto" : value.c_str());
  }

  Rect ScreenRect(Rect const& content) const
  {
    return Rect{content.x, content.y - m_scroll.offset, content.w, content.h};
  }

  void SelectSubtitle(std::string const& value)
  {
    if (NormalizeLan(value) == NormalizeLan(m_subtitleLanguage)) return;
    SendLanguageUpdate(false, value);
  }

  void SelectAudio(std::string const& value)
  {
    if (m_hasAudioLan && NormalizeLan(value) == NormalizeLan(m_audioLanguage)) return;
    SendLanguageUpdate(true, value);
  }

  void SendLanguageUpdate(bool audio, std::string const& value)
  {
    auto token = m_token;
    const unsigned epoch = m_epoch;
    const uint64_t seq = audio ? ++m_audioRequestSeq : ++m_subtitleRequestSeq;
    MessageQueue* queue = &Host().Messages();
    UserLanguageUpdate update;
    update.audio = audio;
    update.value = value;
    // 音频 body 的 `lan` 取缓存的字幕偏好（官方 `DS.java` case 1）；GET 失败时为 ""。
    update.cachedLan = m_subtitleLanguage;
    Host().Context().vod.UpdateUserLanguageAsync(
        update, [this, queue, token, epoch, seq, audio, value](ApiResult response) {
          queue->Post(0, [this, token, epoch, seq, audio, value, response]() {
            if (!token->alive || epoch != m_epoch) return;
            // 同一组连续点击时只认最新一笔，旧回包不覆盖新选择；字幕/音频两组互不干扰。
            if (seq != (audio ? m_audioRequestSeq : m_subtitleRequestSeq)) return;
            if (!response.transportOk || response.code != 0)
            {
              // 官方 `C0637Yf` case 20/21：失败只弹 toast，不改选中态。
              Host().ShowToast(L"操作失败");
              FnTv::Log("UI 设置：user/info 保存失败（audio=%d value=%s code=%d）", audio ? 1 : 0,
                        value.c_str(), response.code);
              return;
            }
            if (audio)
            {
              m_audioLanguage = value;
              Host().Context().services.Storage().SetString("pref_audio_language", value);
              FnTv::Log("UI 设置：audio_lan -> %s", value.c_str());
            }
            else
            {
              m_subtitleLanguage = value;
              Host().Context().services.Storage().SetString("pref_subtitle_language", value);
              FnTv::Log("UI 设置：lan -> %s", value.c_str());
            }
          });
        });
  }

  // 官方 `ViewOnClickListenerC2171r6` case 0 + `FH` + `X7` case 8：
  // 点击当场翻转开关与预览，再把新值合并进账号 `list:card:setting`（getData→合并→setData）。
  // 写失败只弹「操作失败」，开关不回退（官方 `C2257s6` case 0 的 `T80.c(operate_fail)`）。
  // 成功才回写本地 `pref_card_*`（首页/列表页角标读取口）；失败不写、账号值保持旧值。
  void Toggle(bool& value, char const* key, std::string const& field)
  {
    value = !value;
    const bool next = value;
    const uint64_t seq = ++m_cardStyleRequestSeq;
    auto token = m_token;
    const unsigned epoch = m_epoch;
    MessageQueue* queue = &Host().Messages();
    IStorage* storage = &Host().Context().services.Storage();
    const std::string scopedKey = accountpref::ScopedPrefKey(Host().Context(), key);
    FnTv::Log("UI 设置：%s -> %d", key, next ? 1 : 0);
    accountpref::UpdateCardStyle(
        Host().Context(), queue, field, next,
        [this, queue, token, epoch, seq, key, scopedKey, storage, next](bool ok) {
          queue->Post(0, [this, token, epoch, seq, key, scopedKey, storage, next, ok]() {
            if (!token->alive || epoch != m_epoch) return;
            if (seq != m_cardStyleRequestSeq) return;  // 连续点只认最新一笔（本地兜底也只写最新值）
            if (ok && storage) storage->SetString(scopedKey, next ? "1" : "0");
            if (!ok)
            {
              Host().ShowToast(L"操作失败");
              FnTv::Log("UI 设置：%s 保存失败（保持 %d）", key, next ? 1 : 0);
              return;
            }
            FnTv::Log("UI 设置：%s 已保存 = %d", key, next ? 1 : 0);
          });
        });
  }

  void DrawTab(IDrawContext& dc, Rect const& rect, std::wstring_view label, wchar_t const* icon,
               std::string const& id, bool selected)
  {
    const bool focused = Host().Focus().IsFocused(id);
    if (focused)
      dc.FillRoundedRect(rect, 12.0f, style::bgTabFocus);
    else if (selected)
      dc.FillRoundedRect(rect, 12.0f, style::fillFill2);
    IconStyle iconStyle;
    iconStyle.size = 40.0f;
    iconStyle.color = focused ? style::textTitleFix : (selected ? style::textTitle : style::textDesc);
    dc.DrawIcon(icon, Rect{rect.x + 12.0f, rect.y + 20.0f, 40.0f, 40.0f}, iconStyle);
    TextStyle text = Text(28.0f,
                          focused ? style::textTitleFix
                                  : (selected ? style::textTitle : style::textDesc),
                          400.0f, HAlign::Left, VAlign::Middle);
    dc.DrawText(label, Rect{rect.x + 72.0f, rect.y, rect.w - 84.0f, rect.h}, text);
  }

  void DrawPlay(RenderFrame& rf)
  {
    IDrawContext& dc = rf.Draw();
    // 官方根是 `TrBoxScrollView`（paddingTop/Bottom 80），音频组展开后内容超过 1080：
    // 只滚右侧内容区，左侧 550 侧栏固定。
    PushScroll(rf, Rect{550.0f, 0.0f, kDesignWidth - 550.0f, kDesignHeight}, m_scroll);
    TextStyle title = Text(32.0f, style::textTitle);
    TextStyle desc = Text(24.0f, style::textDesc, 400.0f, HAlign::Left, VAlign::Top,
                          Overflow::Ellipsis);
    dc.DrawText(L"首选字幕语言", m_subtitleTitleRect, title);
    dc.DrawText(L"优先下载及使用首选语言的字幕，播放时可切换至其他语言。", m_subtitleDescRect, desc);
    DrawOptions(dc, m_subtitleRows, m_subtitleLanguage);

    if (m_hasAudioLan)
    {
      dc.DrawText(L"首选音频语言", m_audioTitleRect, title);
      dc.DrawText(L"优先使用首选语言的音频，播放时可切换至其他语言。", m_audioDescRect, desc);
      DrawOptions(dc, m_audioRows, m_audioLanguage);
    }
    dc.DrawText(L"视频编码", m_videoEncoderTitleRect, title);
    dc.DrawText(L"转码播放时使用的视频编码，自动由服务器决定（与官方默认一致）。",
                m_videoEncoderDescRect, desc);
    DrawVideoEncoderOptions(dc);
    PopScroll(rf);
  }

  void DrawVideoEncoderOptions(IDrawContext& dc)
  {
    for (auto const& row : m_videoEncoderRows)
    {
      const size_t optionIndex =
          static_cast<size_t>(std::atoi(row.id.c_str() + row.id.rfind('-') + 1));
      if (optionIndex >= std::size(kVideoEncoders)) continue;
      const Rect& rect = row.content;
      const bool focused = Host().Focus().IsFocused(row.id);
      const bool selected = std::string(kVideoEncoders[optionIndex].value) == m_videoEncoder;
      dc.FillRoundedRect(rect, 16.0f,
                         focused ? style::bgTabFocus : Color::FromBytes(0x2F, 0x30, 0x35, 0x99));
      const Color ink = focused ? style::textTitleFix : style::textDesc;
      TextStyle label = Text(28.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(kVideoEncoders[optionIndex].label,
                  Rect{rect.x + 56.0f, rect.y, rect.w - 160.0f, rect.h}, label);
      if (selected)
      {
        IconStyle check;
        check.size = 40.0f;
        check.color = ink;
        dc.DrawIcon(kIconCheck, Rect{rect.Right() - 36.0f - 40.0f, rect.y + 30.0f, 40.0f, 40.0f},
                    check);
      }
    }
  }

  void DrawOptions(IDrawContext& dc, std::vector<LangRow> const& rows, std::string const& current)
  {
    // 官方 `bg_setting_tab_selector`：聚焦白底圆角 16、常态 #992F3035 圆角 16；
    // 文本/勾选走 `setting_listtile_text_color_selector`（聚焦选中态 text_title_fix，否则 text_desc）。
    const std::string normalizedCurrent = NormalizeLan(current);
    for (auto const& row : rows)
    {
      const size_t optionIndex =
          static_cast<size_t>(std::atoi(row.id.c_str() + row.id.rfind('-') + 1));
      if (optionIndex >= std::size(kLanguages)) continue;
      // 内容坐标：外层已 PushScroll 平移 offset（焦点用的屏幕坐标见 ScreenRect）。
      const Rect& rect = row.content;
      const bool focused = Host().Focus().IsFocused(row.id);
      const bool selected = NormalizeLan(kLanguages[optionIndex].value) == normalizedCurrent;
      dc.FillRoundedRect(rect, 16.0f,
                         focused ? style::bgTabFocus : Color::FromBytes(0x2F, 0x30, 0x35, 0x99));
      const Color ink = focused ? style::textTitleFix : style::textDesc;
      TextStyle label = Text(28.0f, ink, 400.0f, HAlign::Left, VAlign::Middle);
      dc.DrawText(kLanguages[optionIndex].label, Rect{rect.x + 56.0f, rect.y, rect.w - 160.0f, rect.h},
                  label);
      if (selected)
      {
        IconStyle check;
        check.size = 40.0f;
        check.color = ink;
        dc.DrawIcon(kIconCheck, Rect{rect.Right() - 36.0f - 40.0f, rect.y + 30.0f, 40.0f, 40.0f},
                    check);
      }
    }
  }

  void DrawAppearance(IDrawContext& dc)
  {
    TextStyle title = Text(32.0f, style::textTitle);
    dc.DrawText(L"卡片样式", Rect{610.0f, 80.0f, 1000.0f, 44.0f}, title);
    DrawCardPreview(dc, Rect{610.0f, 144.0f, 260.0f, 390.0f});

    for (auto const& row : m_rows)
    {
      const bool focused = Host().Focus().IsFocused(row.id);
      dc.FillRoundedRect(row.rect, 16.0f,
                         focused ? style::bgTabFocus : Color::FromBytes(0x2F, 0x30, 0x35, 0x99));
      TextStyle text = Text(28.0f, focused ? style::textTitleFix : color::textProse, 400.0f,
                            HAlign::Left, VAlign::Middle);
      dc.DrawText(row.label, Rect{row.rect.x + 36.0f, row.rect.y, row.rect.w - 220.0f, row.rect.h},
                  text);
      // 开关：官方 SwitchCompat switchMinWidth=66 → 66×36 轨道 + 36 圆点。
      const Rect track{row.rect.Right() - 36.0f - 66.0f, row.rect.y + 32.0f, 66.0f, 36.0f};
      const bool on = row.value && *row.value;
      dc.FillRoundedRect(track, 18.0f,
                         on ? Color::FromBytes(0x33, 0x74, 0xDB)
                            : style::borderBorder1);
      const float thumbX = on ? track.Right() - 36.0f : track.x;
      dc.FillRect(Rect{thumbX + 2.0f, track.y + 2.0f, 32.0f, 32.0f}, style::textTitle);
    }
  }

  // 官方 `JS.V()`：四档字幕语言，值是 `""`/`zh-CN`/`en`/`ja-JP`，第一档显示「任意语言」。
  // `set-lang-<i>` / `set-audio-lang-<i>` 的下标就是这里的序号，绘制按后缀取回。
  struct LangOption
  {
    char const* value;
    wchar_t const* label;
  };
  static inline constexpr LangOption kLanguages[] = {{"", L"任意语言"},
                                                     {"zh-CN", L"简体中文"},
                                                     {"en", L"English"},
                                                     {"ja-JP", L"日本語"}};
  // issue #104：转码视频编码默认值（非官方项）。服务端只认蛇形 `video_encoder` 的
  // `hevc` / `h264`；空串 = 不传字段，由服务端决定（与官方一致）。
  struct VideoEncoderOption
  {
    char const* value;
    wchar_t const* label;
  };
  static inline constexpr VideoEncoderOption kVideoEncoders[] = {{"", L"自动"},
                                                                 {"hevc", L"H.265（HEVC）"},
                                                                 {"h264", L"H.264"}};

  // 官方预览卡（`fragment_setting_appearance.xml` 左侧那 260×390 的示例卡）：
  // 占位图 + 评分角标 8.8 + 底部 4K/1080 角标 + 已看眼睛。
  void DrawCardPreview(IDrawContext& dc, Rect const& rect)
  {
    dc.FillRoundedRect(rect, style::radiusCard, style::bgContent2);
    dc.StrokeRoundedRect(rect, style::radiusCard, 1.0f, style::borderBorder0);
    if (m_score)
    {
      const Rect badge{rect.x + 12.0f, rect.y + 12.0f, 64.0f, 40.0f};
      dc.FillRoundedRect(badge, size::radiusChip, color::scoreBg);
      TextStyle score = Text(22.0f, color::scoreGold, 400.0f, HAlign::Center, VAlign::Middle);
      dc.DrawText(L"8.8", badge, score);
    }
    if (m_watchedMark)
    {
      IconStyle eye;
      eye.size = 36.0f;
      eye.color = style::textDesc;
      dc.DrawIcon(kIconEyeCheck, Rect{rect.x + 16.0f, rect.Bottom() - 60.0f, 36.0f, 36.0f}, eye);
    }
    if (m_resolution)
    {
      TextStyle tag = Text(22.0f, style::textTitle, 400.0f, HAlign::Center, VAlign::Middle);
      float right = rect.Right() - 16.0f;
      for (wchar_t const* label : {L"1080", L"4K"})
      {
        const Rect chip{right - 56.0f, rect.Bottom() - 49.0f, 56.0f, 44.0f};
        dc.FillRoundedRect(chip, size::radiusChip, color::badgeBg);
        dc.DrawText(label, chip, tag);
        right = chip.x - 12.0f;
      }
    }
  }

  Tab m_tab = Tab::Play;
  bool m_score = true;
  bool m_watchedMark = true;
  bool m_resolution = true;
  std::string m_subtitleLanguage;
  std::string m_audioLanguage;
  bool m_hasAudioLan = false;
  bool m_hasSupportedLanguages = false;
  std::vector<std::string> m_supportedLanguages;
  uint64_t m_subtitleRequestSeq = 0;
  uint64_t m_audioRequestSeq = 0;
  uint64_t m_cardStyleRequestSeq = 0;
  std::shared_ptr<AsyncToken> m_token;
  unsigned m_epoch = 0;
  ScrollModel m_scroll;
  float m_contentBottom = kDesignHeight;
  std::string m_lastFocus;
  Rect m_subtitleTitleRect{};
  Rect m_subtitleDescRect{};
  Rect m_audioTitleRect{};
  Rect m_audioDescRect{};
  std::vector<LangRow> m_subtitleRows;
  std::vector<LangRow> m_audioRows;
  std::vector<LangRow> m_videoEncoderRows;
  Rect m_videoEncoderTitleRect{};
  Rect m_videoEncoderDescRect{};
  std::string m_videoEncoder;  // `pref_video_encoder`：空 = 自动 / "hevc" / "h264"
  Rect m_tabPlayRect{};
  Rect m_tabAppearanceRect{};
  std::vector<Row> m_rows;
};

UI_REGISTER_SCREEN("settings", SettingsScreen, false);

} // namespace
} // namespace ui::screens
