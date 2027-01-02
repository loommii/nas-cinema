// SPDX-License-Identifier: AGPL-3.0-or-later
#include "NullPlaybackBridge.h"

#include "Log.h"

#include <atomic>

namespace ui
{
namespace
{
void WarnOnce(std::atomic<bool>& flag, char const* method)
{
  if (flag.exchange(true)) return;
  FnTv::Log("WARN UI：播放桥尚未实现（%s 为 no-op）—— t82 交付后由 CreatePlaybackBridge 替换",
            method);
}

class NullCapability final : public IPlaybackCapability
{
public:
  bool CanPlayUhdNow() const override { return false; }
  bool CanPlayHdrNow() const override { return false; }
  uint64_t MemoryLimitMB() const override { return 0; }
};

class NullDisplay final : public IDisplayMode
{
public:
  void RequestAsync(DisplayModeRequest const&, ResultCallback cb) override
  {
    WarnOnce(s_warnRequest, "IDisplayMode::RequestAsync");
    if (cb) cb(false);
  }
  void ResetAsync(ResultCallback cb) override
  {
    WarnOnce(s_warnReset, "IDisplayMode::ResetAsync");
    if (cb) cb(false);
  }
  DisplayModeRequest Current() const override { return DisplayModeRequest{}; }

private:
  std::atomic<bool> s_warnRequest{false};
  std::atomic<bool> s_warnReset{false};
};

class NullBridge final : public IPlaybackBridge
{
public:
  void SetObserver(IPlaybackObserver*) override {}
  uint64_t BeginPlaybackSession() override { return 0; }
  bool OpenAsync(std::string const&, std::vector<std::pair<std::string, std::string>> const&,
                 int64_t, uint64_t, SubtitleStartMode = SubtitleStartMode::Default, int = -1,
                 int = -1, bool = false) override
  {
    WarnOnce(s_warnOpen, "OpenAsync");
    return false;
  }
  void CloseAsync() override { WarnOnce(s_warnClose, "CloseAsync"); }
  void Pause() override {}
  void Resume() override {}
  void SetBackgroundPaused(bool) override {}
  void SetSpeed(float) override {}
  void SeekTo(int64_t) override { WarnOnce(s_warnSeek, "SeekTo"); }
  PlaybackInfo Info() const override { return PlaybackInfo{}; }
  void RenderVideo() override {}
  void SetSubtitleStyle(int, int, int) override {}
  void SupersedeSubtitle(uint64_t, uint64_t) override {}
  void ApplySubtitle(SubtitleCommand const&) override {}
  void SelectAudio(int) override {}
  void SetAspectRatio(int) override {}
  void SetDecodingMode(bool) override {}
  void SetAudioChannelMode(int) override {}
  void SetAudioPassthroughMode(int) override {}
  void SetVideoDisplayMode(int) override {}
  IPlaybackCapability& Capability() override { return m_capability; }
  IDisplayMode& Display() override { return m_display; }

private:
  NullCapability m_capability;
  NullDisplay m_display;
  std::atomic<bool> s_warnOpen{false};
  std::atomic<bool> s_warnClose{false};
  std::atomic<bool> s_warnSeek{false};
};
} // namespace

std::unique_ptr<IPlaybackBridge> CreateNullPlaybackBridge()
{
  FnTv::Log("WARN UI：使用空播放桥（t82 未交付），起播/HUD 只会得到 Idle");
  return std::make_unique<NullBridge>();
}

} // namespace ui
