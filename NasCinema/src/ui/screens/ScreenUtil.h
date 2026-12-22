// SPDX-License-Identifier: AGPL-3.0-or-later
// 屏幕层公共工具：UTF-8↔UTF-16、时间/评分格式化、文本样式、封面等比裁剪。
//
// 屏参数/领域模型都是 UTF-8 std::string（契约），绘制走 UTF-16；时间与评分格式
// 必须与 C# 版一致（HomePage/PlayerPage 的显示口径）。
#pragma once

#include "ui/contracts/IDrawContext.h"
#include "ui/contracts/UiTypes.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace ui
{
struct ScreenContext;
}

namespace ui::screens
{

std::wstring Wide(std::string const& utf8);
std::string Narrow(std::wstring const& text);

// mm:ss；>=1 小时用 h:mm:ss（PlayerPage 的显示口径）。
std::wstring FmtTime(int64_t ms);
// 官方 `C2638wb0.b(int seconds)` 的时长口径：<60「N 秒」、==60「1 分钟」、
// <3600「N 分钟 M 秒」/「N 分钟」、==3600「60 分钟」、否则「N 小时 M 分钟」/「N 小时」。
// 空串表示不知道时长。播放结束页与详情页续播进度条共用。
std::wstring FmtDuration(int seconds);
// 评分固定一位小数（官方 `DecimalFormat("#.0")`，`AbstractC1454ik0.o`）。
std::wstring FmtScore(double score);

// LocalSettings 里的 0/1 开关；缺省返回 fallback。首页/列表页/人物页共用，
// 免去每屏各写一份 GetString 判断。
bool ReadBoolPref(ui::ScreenContext& ctx, char const* key, bool fallback = true);

TextStyle Text(float size, Color color, float weight = 400.0f, HAlign hAlign = HAlign::Left,
               VAlign vAlign = VAlign::Top, Overflow overflow = Overflow::Ellipsis);

// 等比铺满目标矩形（UniformToFill）所需的源矩形；bitmap 尺寸未知时返回空矩形（=整图）。
Rect CoverSrc(std::shared_ptr<IBitmap> const& bitmap, Rect const& dst);

// 给卡片/海报画圆角封面：无位图时画占位底色；有位图时按 Cover 裁切。
void DrawCover(IDrawContext& dc, std::shared_ptr<IBitmap> const& bitmap, Rect const& dst,
               float radius, Color placeholder, float opacity = 1.0f);

// 简单的胶囊按钮：normal/focused 两态（焦点态由框架焦点框再叠一层）。
void DrawPill(IDrawContext& dc, Rect const& r, std::wstring_view caption, bool focused,
              bool selected = false, float fontSize = 32.0f);

// 统一空态/错误态：标题 + 说明 + 可选重试按钮（由屏注册焦点与绘制按钮）。
void DrawStateMessage(IDrawContext& dc, Rect const& area, std::wstring_view message,
                      std::wstring_view detail, bool error);

} // namespace ui::screens
