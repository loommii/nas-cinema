#pragma once

// SPDX-License-Identifier: AGPL-3.0-or-later

// 系统虚拟键盘（OSK）探针 v2 —— 帧循环驱动。
//
// 背景：t72 那版在 App::Run 里同步跑完三条路径（每条约 2 秒），期间不 Present 帧、
// 只 ProcessEvents。C# 版（XAML 宿主 + 隐藏 TextBox + InputPane.TryShow）在同一台主机上
// 确实弹出了系统键盘（#13，截图 tmp/xbox-search-03.png）。两者差两处：① 输入面板请求时
// 有没有可获取焦点的编辑上下文；② 探针阻塞了渲染循环。
// 所以本版在渲染循环里跑状态机，并且只测「编辑上下文已聚焦 + 显式 TryShow」这一组合。
//
// 只在 DEVHOOKS 构建里编入（非 -Dev 构建不含本文件，见 vcxproj 条件）。

namespace FnTv::DevProbe
{
    // 建编辑上下文、挂回调，进入第一阶段（不阻塞，立即返回）。
    void StartOskSpike();

    // 每帧调用：按时间推进阶段，1 Hz 打一行状态。
    void TickOskSpike();
}
