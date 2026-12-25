// SPDX-License-Identifier: AGPL-3.0-or-later
// `IPlayerCallback` → 桥层回调的中继。从 UiPlaybackBridge.cpp 抽出来（代码评审 P0-2）：
//
// 【为什么单独一个头】`OnPlayBackEnded` 与 `OnPlayBackStopped` 的语义必须分开：
//   · Ended   = 片子自然播完 → 屏要弹播完页 / 自动连播；
//   · Stopped = 用户主动关闭或换片 → 绝不能弹播完页。
// 这条约束以前只写在桥的匿名命名空间里，而桥依赖 winrt，桌面自测编不进来 ——
// 屏幕自测用假桥直接调 `OnEnded()`，于是「生产路径从不调 OnEnded」这个断线
// 在自测里完全不可见。抽出来后 PlayerSelfCheck 可以直接接一组假回调验证接线。
//
// `State` 由调用方定：桥用 `ui::PlaybackState`，桌面自测用自己的小枚举 —— 本头因此
// 不需要 include 任何 ui 契约，kodi 侧的分层不受影响。
#pragma once

#include "kodi/player/IVideoPlayer.h"

#include <functional>
#include <utility>

namespace FnTv::KodiBridge
{
template<typename State>
class PlayerEventRelay final : public IPlayerCallback
{
public:
    using StateFn = std::function<void(State)>;
    using SimpleFn = std::function<void()>;
    using ErrorFn = std::function<void(int)>;
    using SubtitleFn = std::function<void(uint64_t, uint64_t, int)>;
    using SubtitleErrorFn = std::function<void(uint64_t, uint64_t, int, std::string const&)>;
    using SubtitleEffectiveFn = std::function<void(uint64_t, int)>;

    PlayerEventRelay(State playing, State paused, State stopped, State error,
                     StateFn onState, SimpleFn onEnded, SimpleFn onAVStarted = {},
                     SubtitleFn onSubtitleApplied = {}, SubtitleErrorFn onSubtitleError = {},
                     SubtitleEffectiveFn onSubtitleEffective = {}, ErrorFn onError = {})
        : m_playing(playing)
        , m_paused(paused)
        , m_stopped(stopped)
        , m_error(error)
        , m_onState(std::move(onState))
        , m_onEnded(std::move(onEnded))
        , m_onAVStarted(std::move(onAVStarted))
        , m_onSubtitleApplied(std::move(onSubtitleApplied))
        , m_onSubtitleError(std::move(onSubtitleError))
        , m_onSubtitleEffective(std::move(onSubtitleEffective))
        , m_onError(std::move(onError))
    {
    }

    void OnPlayBackStarted() override { Emit(m_playing); }
    void OnPlayBackEnded() override
    {
        Emit(m_stopped);
        if (m_onEnded)
        {
            try { m_onEnded(); }
            catch (...) { /* 与桥一致：回调异常不外溢到播放线程 */ }
        }
    }
    void OnPlayBackStopped() override { Emit(m_stopped); }
    void OnPlayBackError() override { OnPlayBackError(-1); }
    void OnPlayBackError(int code) override
    {
        Emit(m_error);
        if (m_onError)
        {
            try { m_onError(code); }
            catch (...) { /* 与桥一致：回调异常不外溢到播放线程 */ }
        }
    }
    void OnPlayBackPaused() override { Emit(m_paused); }
    void OnPlayBackResumed() override { Emit(m_playing); }
    void OnAVStarted() override
    {
        if (m_onAVStarted)
        {
            try { m_onAVStarted(); }
            catch (...) { /* 与桥一致：回调异常不外溢到播放线程 */ }
        }
    }
    void OnSubtitleApplied(uint64_t sessionId, uint64_t opId, int index) override
    {
        if (m_onSubtitleApplied)
        {
            try { m_onSubtitleApplied(sessionId, opId, index); }
            catch (...) { /* 与桥一致：回调异常不外溢到播放线程 */ }
        }
    }
    void OnSubtitleError(uint64_t sessionId, uint64_t opId, int index,
                         std::string const& message) override
    {
        if (m_onSubtitleError)
        {
            try { m_onSubtitleError(sessionId, opId, index, message); }
            catch (...) { /* 与桥一致：回调异常不外溢到播放线程 */ }
        }
    }
    void OnSubtitleEffectiveChanged(uint64_t sessionId, int index) override
    {
        if (m_onSubtitleEffective)
        {
            try { m_onSubtitleEffective(sessionId, index); }
            catch (...) { /* 与桥一致：回调异常不外溢到播放线程 */ }
        }
    }

private:
    void Emit(State state)
    {
        if (m_onState) m_onState(state);
    }

    State m_playing;
    State m_paused;
    State m_stopped;
    State m_error;
    StateFn m_onState;
    SimpleFn m_onEnded;
    SimpleFn m_onAVStarted;
    SubtitleFn m_onSubtitleApplied;
    SubtitleErrorFn m_onSubtitleError;
    SubtitleEffectiveFn m_onSubtitleEffective;
    ErrorFn m_onError;
};
} // namespace FnTv::KodiBridge
