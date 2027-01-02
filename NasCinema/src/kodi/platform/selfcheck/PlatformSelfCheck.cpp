// SPDX-License-Identifier: GPL-2.0-or-later
// 兼容层自测编译单元（t3 交付物之一）。
//
// 目的：让「线程 / 事件 / 事件组 / 消息队列 / 引用计数 / 日志 / 字符串格式化 / EndTime /
// DemuxPacket 分配」各实例化一次，保证这些实现真的被编译和链接过，而不是只有头文件通过。
//
// 不在启动路径上调用：Xbox 上起线程做烟测会干扰播放管线；
// 真正的行为验证在桌面用同一批源码跑。

#include "kodi/platform/CriticalSection.h"
#include "kodi/platform/DVDMessage.h"
#include "kodi/platform/DVDMessageQueue.h"
#include "kodi/platform/Event.h"
#include "kodi/platform/KodiLog.h"
#include "kodi/platform/MathUtils.h"
#include "kodi/platform/RefCounted.h"
#include "kodi/platform/ServiceBroker.h"
#include "kodi/platform/StringUtils.h"
#include "kodi/platform/Thread.h"
#include "kodi/platform/TimeUtils.h"

#include <atomic>
#include <memory>
#include <string>
#include <thread>

namespace KodiCompat
{
namespace
{
// 最小 CThread 子类：覆盖 Process/OnStartup/OnExit 三条路径
class CSelfCheckThread : public CThread
{
public:
  CSelfCheckThread() : CThread("SelfCheck") {}

  std::atomic<int> startups{0};
  std::atomic<int> loops{0};
  std::atomic<int> exits{0};

protected:
  void OnStartup() override { startups++; }

  void Process() override
  {
    while (!m_bStop)
    {
      loops++;
      Sleep(std::chrono::milliseconds(5));
    }
  }

  void OnExit() override { exits++; }
};

// 引用计数：IDVDResourceCounted 的 Acquire/Release 各一次
class CSelfCheckCounted : public IDVDResourceCounted<CSelfCheckCounted>
{
public:
  int value{0};
};
} // namespace

// 被 App（或未来的集成测试）显式调用才会执行；默认没人调。
bool PlatformSelfCheck()
{
  bool ok = true;

  // 1) 临界区（递归锁）
  {
    CCriticalSection cs;
    {
      std::unique_lock<CCriticalSection> lock(cs);
      std::unique_lock<CCriticalSection> nested(cs); // 递归：不得死锁
      ok = ok && nested.owns_lock();
    }
    CSingleLock single(cs);
  }

  // 2) 事件：Set 后 Wait 立即返回；超时返回 false
  {
    CEvent evt;
    ok = ok && !evt.Wait(std::chrono::milliseconds(1));
    evt.Set();
    ok = ok && evt.Wait(std::chrono::milliseconds(1));
    ok = ok && !evt.Wait(std::chrono::milliseconds(1)); // 自动复位

    CEventAutoReset autoEvt;
    autoEvt.Set();
    ok = ok && autoEvt.Wait();
  }

  // 3) 事件组：任意一个被 Set 即返回，并指回那一个
  {
    CEvent a;
    CEvent b;
    XbmcThreads::CEventGroup group{&a, &b};
    b.Set();
    CEvent* hit = group.wait(std::chrono::milliseconds(50));
    ok = ok && hit == &b;
  }

  // 4) 线程：Create → 跑若干轮 → StopThread(true) 后计数齐全
  {
    CSelfCheckThread thread;
    thread.Create();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    thread.StopThread(true);
    ok = ok && thread.startups.load() == 1;
    ok = ok && thread.loops.load() > 0;
    ok = ok && thread.exits.load() == 1;
    ok = ok && !thread.IsRunning();
  }

  // 4b) issue #95：线程自己退出（Process 返回）且没人 join，再 Create 不得触发 std::terminate。
  {
    class COneShotThread : public CThread
    {
    public:
      COneShotThread() : CThread("OneShot") {}
      std::atomic<int> runs{0};

    protected:
      void Process() override { runs++; }
    };
    COneShotThread thread;
    thread.Create();
    for (int i = 0; i < 200 && thread.IsRunning(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ok = ok && !thread.IsRunning() && thread.runs.load() == 1;
    thread.Create();  // 旧句柄仍 joinable：先 join 再起新线程
    for (int i = 0; i < 200 && thread.IsRunning(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ok = ok && thread.runs.load() == 2;
    thread.StopThread(true);
  }

  // 5) 消息队列：Put/Get 顺序、水位、Abort 打断等待
  {
    CDVDMessageQueue queue("SelfCheck");
    queue.Init();
    queue.SetMaxDataSize(1024 * 1024);

    // 22.0 契约对齐（#138 S2）：时间窗默认 1/4 秒；SetMaxTimeSize 不再 clamp 到 ≥1s；
    // 时间戳全无效（数据型队列）时 GetTimeSize 返回 0.0、GetLevel(true) 走数据量分支
    ok = ok && queue.GetMaxTimeSize() == 0.25;
    queue.SetMaxTimeSize(2.0);
    ok = ok && queue.GetMaxTimeSize() == 0.5;
    ok = ok && queue.GetTimeSize() == 0.0;
    ok = ok && queue.GetLevel(true) == 0;

    auto msg = std::make_shared<CDVDMsgInt>(CDVDMsg::GENERAL_PAUSE, 42);
    ok = ok && queue.Put(msg) == MSGQ_OK;

    std::shared_ptr<CDVDMsg> got;
    ok = ok && queue.Get(got, std::chrono::milliseconds(50)) == MSGQ_OK;
    ok = ok && std::static_pointer_cast<CDVDMsgInt>(got)->m_value == 42;

    ok = ok && queue.Get(got, std::chrono::milliseconds(1)) == MSGQ_TIMEOUT;

    std::thread aborter([&queue] {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      queue.Abort();
    });
    ok = ok && queue.Get(got, std::chrono::milliseconds(500)) == MSGQ_ABORT;
    aborter.join();
    queue.End();
  }

  // 6) DemuxPacket 分配/释放（带 padding）
  {
    DemuxPacket* packet = CDVDDemuxUtils::AllocateDemuxPacket(64);
    ok = ok && packet != nullptr && packet->pData != nullptr;
    CDVDDemuxUtils::FreeDemuxPacket(packet);
  }

  // 7) 引用计数
  {
    auto* counted = new CSelfCheckCounted();
    counted->Acquire();
    ok = ok && counted->Release() == 1;
    counted->Release(); // 归零 → 自删
  }

  // 8) 日志与格式化（走的是真实的 CLog → FnTv::LogW 通路）
  CLog::LogF(LOGDEBUG, "selfcheck: {} {} {:x} {:.2f} {}", "a", 1, 255, 3.14159, true);
  CLog::Log(LOGDEBUG, "selfcheck: printf %s %d", "ok", 7);
  ok = ok && !StringUtils::Format("{}", 1).empty();

  // 9) EndTime（t15 补了默认构造与 Set）
  {
    XbmcThreads::EndTime<> t(std::chrono::milliseconds(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    ok = ok && t.IsTimePast();
    ok = ok && t.GetTimeLeft().count() == 0;

    // 默认构造 = 等待 0，构造出来即到期（Kodi threads/SystemClock.h:40-42）
    XbmcThreads::EndTime<> tDefault;
    ok = ok && tDefault.IsTimePast();

    // Set 以当前时刻重新计时
    XbmcThreads::EndTime<> tSet;
    tSet.Set(std::chrono::milliseconds(200));
    ok = ok && !tSet.IsTimePast();
    ok = ok && tSet.GetTimeLeft().count() > 0;
    tSet.SetExpired();
    ok = ok && tSet.IsTimePast();
  }

  // 10) 数学/字符串工具
  ok = ok && MathUtils::round_int(2.5) == 3;
  ok = ok && MathUtils::FloatEquals(23.976f, 23.9759999f, 0.01f);

  // 11) CVideoSettings 默认值必须与 Kodi VideoSettings.cpp:15-46 逐字段一致（t16 审计）。
  //     尤其 m_ToneMapMethod：默认 OFF 会让 HDR 片源在 SDR 屏上不做色调映射（高光死白）。
  {
    CVideoSettings vs;
    ok = ok && vs.m_InterlaceMethod == VS_INTERLACEMETHOD_AUTO;   // Kodi: VS_INTERLACEMETHOD_AUTO
    ok = ok && vs.m_ScalingMethod == VS_SCALINGMETHOD_LINEAR;     // Kodi: VS_SCALINGMETHOD_LINEAR
    ok = ok && vs.m_ViewMode == ViewModeNormal;
    ok = ok && vs.m_CustomZoomAmount == 1.0f;
    ok = ok && vs.m_CustomPixelRatio == 1.0f;
    ok = ok && vs.m_CustomVerticalShift == 0.0f;
    ok = ok && !vs.m_CustomNonLinStretch;
    ok = ok && vs.m_AudioStream == -1;
    ok = ok && vs.m_VolumeAmplification == 0.0f;
    ok = ok && vs.m_SubtitleStream == -1;
    ok = ok && vs.m_SubtitleDelay == 0.0f;
    ok = ok && vs.m_subtitleVerticalPosition == 0;
    ok = ok && !vs.m_subtitleVerticalPositionSave;
    ok = ok && vs.m_SubtitleOn;
    ok = ok && vs.m_Brightness == 50.0f;
    ok = ok && vs.m_Contrast == 50.0f;
    ok = ok && vs.m_Gamma == 20.0f;
    ok = ok && vs.m_NoiseReduction == 0.0f;
    ok = ok && !vs.m_PostProcess;
    ok = ok && vs.m_Sharpness == 0.0f;
    ok = ok && vs.m_AudioDelay == 0.0f;
    ok = ok && vs.m_ResumeTime == 0;
    ok = ok && vs.m_StereoMode == 0;
    ok = ok && !vs.m_StereoInvert;
    ok = ok && vs.m_VideoStream == -1;
    ok = ok && vs.m_ToneMapMethod == CVideoSettings::VS_TONEMAPMETHOD_REINHARD;
    ok = ok && vs.m_ToneMapParam == "1.0"; // Kodi 是 float 1.0f；契约里用字符串，render 侧解析
    ok = ok && vs.m_Orientation == 0;
    ok = ok && vs.m_CenterMixLevel == 0;
  }

  return ok;
}
} // namespace KodiCompat
