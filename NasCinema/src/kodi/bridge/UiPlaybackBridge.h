// SPDX-License-Identifier: AGPL-3.0-or-later
//
// 播放桥：`ui::IPlaybackBridge` 的 kodi 侧实现（t82）。
//
// 【为什么放在 src/kodi/bridge/】
//   · 现有 `src\kodi\**\*.cpp` 通配直接收编，不用改 vcxproj（t66 正在改工程文件）；
//   · 它是 kodi 侧的适配层 —— 对外只暴露 `ui::IPlaybackBridge`，kodi 类型不出现在本头文件里。
//
// 【并发模型】
//   · OpenAsync/CloseAsync/Pause/Resume/SetSpeed/SeekTo：全部投到内部工作线程执行。
//     `CVideoPlayer` 的状态不是多线程安全的（Open/Close/Seek/SetSpeed 会碰同一批成员），
//     所以这些入口一律只入队、不直接碰它（代码评审 P0-4：Pause/Resume/SetSpeed 曾从 UI 线程直调）。
//   · Info()：读 `PlaybackInfo` 快照（mutex 保护），UI 每帧读也不阻塞；位置/时长/缓存态
//     由 worker 在每次执行任务后与渲染循环旁路刷新，不在 UI 线程碰播放器。
//   · RenderVideo()：只在渲染线程（= UI 主线程）调用；与 Open/Close 用同一把锁互斥。
//     Open/Close 跨整个阻塞调用持锁，渲染端用 try_lock —— 拿不到锁就跳过本帧，
//     主循环绝不会卡在几十秒的 HLS 冷启动上（代码评审 P0-3）。
//
// 【为什么用一个单线程队列而不是每条命令开线程】
//   播放层的 Open/Close/Seek 都必须在同一条线程上串行执行（CVideoPlayer 内部状态不是
//   多线程安全的）。所以桥内部只有一个工作线程 + 一个任务队列，命令按投递顺序执行。
#pragma once

#include <memory>

#include "ui/contracts/IPlaybackBridge.h"

namespace FnTv::KodiBridge
{
    // 创建播放桥。返回的对象持有自己的 worker 线程，析构时会停止并 join。
    //
    // 调用方（t68 的 App 接线）职责：
    //   1. 在 `InitPlaybackLayer()` 之后创建（此时 CServiceBroker/渲染器注册已完成）；
    //   2. 把裸引用交给 `IUiHost::Init(bridge, ...)`，自己保留 unique_ptr 管理生命周期；
    //   3. 关闭顺序：先 `CloseAsync()` 并等一个短超时，再销毁桥（析构会 join worker）。
    std::unique_ptr<ui::IPlaybackBridge> CreatePlaybackBridge();
}
