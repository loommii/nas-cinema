// SPDX-License-Identifier: AGPL-3.0-or-later
// 骨架屏：官方加载态是「按页面版式铺灰色圆角块 + 一道斜向扫光」
// （`skeleton_*` 布局 + `ShimmerLayout`，见 `MultipleStatusView.java:246-278`）。
//
// 官方 24° 斜光靠 ShimmerLayout 的旋转渐变；我们的绘制后端 `PushTransform` 只有平移/缩放、
// 没有旋转，所以用条带错位近似：每块按 `stripeH` 切成水平条，第 i 条的高光按 tan(24°)
// 错开，视觉上就是一道 24° 斜光。这样不用动 `IDrawContext` 契约，后端也不用改。
//
// 两条使用约束：
//   · 纯函数：给定 clock 就是确定画面（离线自检直接给固定 clock 截图，不依赖动画推进）；
//   · 只在加载态用：渐变画刷每次调用都新建（`D2DDrawContext::FillGradientRect`），
//     常驻态别挂这个（加载态是暂态，几百次填充/帧可以接受）。
#pragma once

#include "ui/contracts/IDrawContext.h"
#include "ui/framework/Style.h"

#include <algorithm>
#include <cmath>

namespace ui::screens
{

struct SkeletonStyle
{
  float radius = 16.0f;     // 官方 `shape_fill_fill1_16_corners`（首页标题条是 6）
  float periodSec = 1.0f;   // 官方 ShimmerLayout duration = 1000 ms
  float slope = 0.445f;     // tan(24°)：官方扫光角度，用条带错位近似
  float bandWidth = 320.0f;
  float stripeH = 32.0f;    // 条带高度：越小越平滑，绘制次数越多
  float shineAlpha = 0.10f;
  Color block = style::fillFill1;
};

// 扫光相位：0 → 1 一个周期（官方 1 s 一圈）。
inline float SkeletonPhase(double clock, float periodSec)
{
  if (periodSec <= 0.0f) return 0.0f;
  double wrapped = std::fmod(clock, static_cast<double>(periodSec));
  if (wrapped < 0.0) wrapped += periodSec;
  return static_cast<float>(wrapped / periodSec);
}

// 一个骨块 + 逐条扫光。radius 由调用方给（列表页 16、首页标题条 6）。
inline void DrawSkeletonBlock(IDrawContext& dc, Rect const& block, float radius,
                              SkeletonStyle const& st, float phase)
{
  if (block.IsEmpty()) return;
  dc.FillRoundedRect(block, radius, st.block);

  const float travel = block.w + st.bandWidth;
  const float baseX = block.x - st.bandWidth + phase * travel;
  const auto alpha = static_cast<uint8_t>(std::clamp(st.shineAlpha, 0.0f, 1.0f) * 255.0f);
  const Color clear = Color::FromBytes(0xFF, 0xFF, 0xFF, 0x00);
  const Color shine = Color::FromBytes(0xFF, 0xFF, 0xFF, alpha);
  const float half = st.bandWidth * 0.5f;

  dc.PushClipRounded(block, radius);
  const int stripes = std::max(1, static_cast<int>(std::ceil(block.h / st.stripeH)));
  for (int i = 0; i < stripes; ++i)
  {
    const float y = block.y + static_cast<float>(i) * st.stripeH;
    const float h = std::min(st.stripeH, block.Bottom() - y);
    if (h <= 0.0f) break;
    const float x0 = baseX + (y - block.y) * st.slope;
    const Rect left{x0, y, half, h};
    const Rect right{x0 + half, y, half, h};
    // 「透明 → 白 → 透明」两段：柔边高光带。
    if (left.Right() > block.x && left.x < block.Right())
      dc.FillGradientRect(left, clear, shine, Gradient::Horizontal);
    if (right.Right() > block.x && right.x < block.Right())
      dc.FillGradientRect(right, shine, clear, Gradient::Horizontal);
  }
  dc.PopClip();
}

// 列表页 / 目录页 / 收藏页共用的骨块阵：官方 `skeleton_vertical_poster` 与 `skeleton_favorite`
// 都是固定几何 —— 6 列 260×378、列间 40、行间 40，只有上边距不同。
// 它是官方骨架自己的近似图（真卡片是 260×390 + 标题行、行距 526.8），不要跟着内容网格走：
// 跟着内容走反而与官方对不上，切换版式时块高还会跳。
inline void DrawSkeletonPosterGrid(IDrawContext& dc, float topPad, int rows,
                                   SkeletonStyle const& st, float phase)
{
  constexpr float kSide = 80.0f;
  constexpr float kBlockW = 260.0f;
  constexpr float kBlockH = 378.0f;
  constexpr float kGap = 40.0f;
  for (int r = 0; r < rows; ++r)
  {
    for (int c = 0; c < 6; ++c)
    {
      const Rect block{kSide + static_cast<float>(c) * (kBlockW + kGap),
                       topPad + static_cast<float>(r) * (kBlockH + kGap), kBlockW, kBlockH};
      DrawSkeletonBlock(dc, block, st.radius, st, phase);
    }
  }
}

// 列表页/目录页：官方 `skeleton_vertical_poster`，上边距 132（比真内容 180 高，因为加载时标题栏不在）。
inline void DrawSkeletonListPage(IDrawContext& dc, SkeletonStyle const& st, float phase)
{
  DrawSkeletonPosterGrid(dc, 132.0f, 2, st, phase);
}

// 收藏页：官方 `skeleton_favorite`，上边距 220 + 行 marginTop 40 = 260（标题带下移 80 的结果）。
inline void DrawSkeletonFavorite(IDrawContext& dc, SkeletonStyle const& st, float phase)
{
  DrawSkeletonPosterGrid(dc, 260.0f, 2, st, phase);
}

// 首页：官方 `skeleton_home` = 3 组「标题条 141×44（r6）+ 一排 4 张 410×220」，
// 左右 80、上 190、组内间距 24、组间 44。
inline void DrawSkeletonHome(IDrawContext& dc, SkeletonStyle const& st, float phase)
{
  constexpr float kSide = 80.0f;
  constexpr float kTop = 190.0f;
  constexpr float kTitleW = 141.0f;
  constexpr float kTitleH = 44.0f;
  constexpr float kTitleGap = 24.0f;
  constexpr float kRowH = 220.0f;
  constexpr float kSectionGap = 44.0f;
  constexpr float kCardGap = 40.0f;
  constexpr float kContentW = 1920.0f - kSide * 2.0f;
  constexpr float kCardW = (kContentW - kCardGap * 3.0f) / 4.0f;

  float y = kTop;
  for (int section = 0; section < 3; ++section)
  {
    DrawSkeletonBlock(dc, Rect{kSide, y, kTitleW, kTitleH}, 6.0f, st, phase);
    y += kTitleH + kTitleGap;
    for (int i = 0; i < 4; ++i)
    {
      const Rect card{kSide + static_cast<float>(i) * (kCardW + kCardGap), y, kCardW, kRowH};
      DrawSkeletonBlock(dc, card, st.radius, st, phase);
    }
    y += kRowH + kSectionGap;
  }
}

// 详情页：官方 `skeleton_movie_episode_detail` —— 内边距 104 的块阵：
//   540×180（Logo/标题）→ 747×64（副标题）→ 1093×199（简介）→ 264×88 + 三个 88 圆（按钮行）
//   → 三组「122×36 标签 + 200×64 卡片」。间距 44（组内 8、列间 48）。
inline void DrawSkeletonDetail(IDrawContext& dc, SkeletonStyle const& st, float phase)
{
  constexpr float kPad = 104.0f;
  constexpr float kGap = 44.0f;
  float y = kPad;

  DrawSkeletonBlock(dc, Rect{kPad, y, 540.0f, 180.0f}, st.radius, st, phase);  // Logo/标题
  y += 180.0f + kGap;
  DrawSkeletonBlock(dc, Rect{kPad, y, 747.0f, 64.0f}, st.radius, st, phase);  // 副标题
  y += 64.0f + kGap;
  DrawSkeletonBlock(dc, Rect{kPad, y, 1093.0f, 199.0f}, st.radius, st, phase);  // 简介
  y += 199.0f + kGap;

  // 按钮行：播放胶囊 + 三个圆形按钮（收藏 / 已看 / 更多）
  DrawSkeletonBlock(dc, Rect{kPad, y, 264.0f, 88.0f}, st.radius, st, phase);
  for (int i = 0; i < 3; ++i)
  {
    const float x = kPad + 264.0f + 36.0f + static_cast<float>(i) * (88.0f + 36.0f);
    DrawSkeletonBlock(dc, Rect{x, y, 88.0f, 88.0f}, 44.0f, st, phase);
  }
  y += 88.0f + kGap;

  // 三组「标签 + 卡片」：第一组三张卡，后两组各一张
  constexpr float kCardH = 64.0f;
  constexpr float kCardW = 200.0f;
  constexpr float kCardGap = 24.0f;
  constexpr float kColGap = 48.0f;
  float x = kPad;
  for (int col = 0; col < 3; ++col)
  {
    DrawSkeletonBlock(dc, Rect{x, y, 122.0f, 36.0f}, 6.0f, st, phase);
    const int cards = (col == 0) ? 3 : 1;
    float cardX = x;
    for (int i = 0; i < cards; ++i)
    {
      DrawSkeletonBlock(dc, Rect{cardX, y + 36.0f + 8.0f, kCardW, kCardH}, st.radius, st, phase);
      cardX += kCardW + kCardGap;
    }
    x += static_cast<float>(cards) * (kCardW + kCardGap) + kColGap;
  }
}

// 人物页：官方 `skeleton_person_detail` —— 内边距左上 104，`316×474` 头像块 + 右列
// （`442×101` 姓名 → `234×50` 原名(+20) → `1208×167` 简介(+20) → 88 圆按钮(+20)），
// 然后 `187×41` 小标题(+44)、6 张 `252×378` 作品卡（列间 40，+44）。
// 这些都是官方骨架自己写的近似值（真卡片 260×390、行距也不一样），按原值用即可。
inline void DrawSkeletonPerson(IDrawContext& dc, SkeletonStyle const& st, float phase)
{
  constexpr float kPad = 104.0f;
  constexpr float kPosterW = 316.0f;
  constexpr float kPosterH = 474.0f;
  constexpr float kColGap = 44.0f;
  constexpr float kColX = kPad + kPosterW + kColGap;

  DrawSkeletonBlock(dc, Rect{kPad, kPad, kPosterW, kPosterH}, st.radius, st, phase);

  float y = kPad;
  DrawSkeletonBlock(dc, Rect{kColX, y, 442.0f, 101.0f}, st.radius, st, phase);  // 姓名
  y += 101.0f + 20.0f;
  DrawSkeletonBlock(dc, Rect{kColX, y, 234.0f, 50.0f}, 6.0f, st, phase);        // 原名
  y += 50.0f + 20.0f;
  DrawSkeletonBlock(dc, Rect{kColX, y, 1208.0f, 167.0f}, 6.0f, st, phase);      // 简介
  y += 167.0f + 20.0f;
  DrawSkeletonBlock(dc, Rect{kColX, y, 88.0f, 88.0f}, 44.0f, st, phase);        // 收藏按钮

  // 顶部区高度取头像（474）与右列（466）的较大者。
  float cursor = kPad + kPosterH + 44.0f;
  DrawSkeletonBlock(dc, Rect{kPad, cursor, 187.0f, 41.0f}, st.radius, st, phase);  // 分段小标题
  cursor += 41.0f + 44.0f;
  for (int i = 0; i < 6; ++i)
  {
    const float x = kPad + static_cast<float>(i) * (252.0f + 40.0f);
    DrawSkeletonBlock(dc, Rect{x, cursor, 252.0f, 378.0f}, st.radius, st, phase);
  }
}

} // namespace ui::screens
