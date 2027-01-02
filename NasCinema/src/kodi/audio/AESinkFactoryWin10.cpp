// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 22.0rc2-Piers cores/AudioEngine/Sinks/windows/AESinkFactoryWin10.cpp
// （GPL-2.0-or-later），#142 S4。
//
// 相对上游的适配（仅实现手段，调用序列不变）：
//   · 字符集转换用本文件的 ToW/FromW（项目没有 platform/win32/CharsetConverter）
//   · 上游用 Concurrency::task（ppltasks）做异步等待；这里改成
//     IActivateAudioInterfaceCompletionHandler + 事件等待（同一个 ActivateAudioInterfaceAsync 调用），
//     不引入 ppltasks（C++17 / C++/WinRT 工程）
#include "kodi/audio/AESinkFactoryWin.h"

#include "kodi/platform/KodiLog.h"

#include <mmdeviceapi.h>
#include <mmreg.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Media.Devices.h>
#include <wrl/client.h>

#include <string>

using namespace winrt::Windows::Devices::Enumeration;
using namespace winrt::Windows::Media::Devices;
using namespace Microsoft::WRL;

namespace
{
std::wstring ToW(const std::string& s)
{
  if (s.empty())
    return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

std::string FromW(const wchar_t* s)
{
  if (!s || !*s)
    return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 0)
    return {};
  std::string out(static_cast<size_t>(n - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
  return out;
}

class CAudioInterfaceActivator
    : public winrt::implements<CAudioInterfaceActivator, IActivateAudioInterfaceCompletionHandler>
{
public:
  CAudioInterfaceActivator() { m_event = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
  ~CAudioInterfaceActivator() override
  {
    if (m_event)
      CloseHandle(m_event);
  }

  STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* pAsyncOp) override
  {
    ComPtr<IUnknown> clientUnk;
    HRESULT hr = S_OK;
    HRESULT hr2 = pAsyncOp->GetActivateResult(&hr, &clientUnk);
    if (SUCCEEDED(hr) && SUCCEEDED(hr2))
    {
      // 上游：QueryInterface(IID_PPV_ARGS(&IAudioClient2)) 成功后以 IAudioClient* 交出
      HRESULT qi = clientUnk->QueryInterface(IID_PPV_ARGS(&m_client));
      if (FAILED(qi))
        m_hr = qi;
    }
    else
    {
      m_hr = FAILED(hr) ? hr : hr2;
    }
    SetEvent(m_event);
    return S_OK;
  }

  // 与上游 ActivateAsync(...).then(...).get() 等价：发起激活 → 等回调 → 取 IAudioClient*
  static winrt::com_ptr<CAudioInterfaceActivator> Activate(LPCWCH deviceId, IAudioClient** out)
  {
    auto activator = winrt::make_self<CAudioInterfaceActivator>();
    ComPtr<IActivateAudioInterfaceAsyncOperation> asyncOp;
    HRESULT hr = ActivateAudioInterfaceAsync(deviceId, __uuidof(IAudioClient2), nullptr,
                                             activator.get(), &asyncOp);
    if (FAILED(hr))
    {
      CLog::LogF(LOGERROR, "ActivateAudioInterfaceAsync failed ({:#x})", static_cast<unsigned>(hr));
      return nullptr;
    }
    if (WaitForSingleObject(activator->m_event, 5000) != WAIT_OBJECT_0)
    {
      CLog::LogF(LOGERROR, "ActivateAudioInterfaceAsync timed out");
      return nullptr;
    }
    if (FAILED(activator->m_hr) || !activator->m_client)
    {
      CLog::LogF(LOGERROR, "Audio client activation failed ({:#x})",
                 static_cast<unsigned>(activator->m_hr));
      return nullptr;
    }
    *out = activator->m_client.Detach();
    return activator;
  }

  HRESULT m_hr{S_OK};
  HANDLE m_event{nullptr};
  ComPtr<IAudioClient> m_client;
};
} // namespace

std::vector<RendererDetail> CAESinkFactoryWin::GetRendererDetails()
{
  return GetRendererDetailsWinRT();
}

std::string CAESinkFactoryWin::GetDefaultDeviceId()
{
  // Get the string identifier of the audio renderer
  auto defaultId = MediaDevice::GetDefaultAudioRenderId(AudioDeviceRole::Default);
  return FromW(defaultId.c_str());
}

HRESULT CAESinkFactoryWin::ActivateWASAPIDevice(std::string& device, IAEWASAPIDevice** ppDevice)
{
  if (!ppDevice)
    return E_POINTER;

  class AEWASAPIDeviceWin10 : public IAEWASAPIDevice
  {
  public:
    HRESULT Activate(IAudioClient** ppAudioClient) override
    {
      if (!ppAudioClient)
        return E_POINTER;

      IAudioClient* pClient = nullptr;
      std::wstring deviceIdW = ToW(deviceId);
      auto activator = CAudioInterfaceActivator::Activate(deviceIdW.c_str(), &pClient);
      if (pClient)
      {
        *ppAudioClient = pClient;
        return S_OK;
      }
      return E_UNEXPECTED;
    }

    int Release() override
    {
      delete this;
      return 0;
    }
  };

  AEWASAPIDeviceWin10* pDevice = new AEWASAPIDeviceWin10;
  pDevice->deviceId = device;

  *ppDevice = pDevice;
  return S_OK;
}
