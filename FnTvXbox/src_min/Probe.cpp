// 最小启动探针：只验证「纯 C++ CoreWindow 包能否在 Xbox 上启动」。
// 与 tmp/MinUwpD3D 的 App.cpp 等价，不带 ffmpeg、不带日志。
// 目的是把「包配置问题」和「播放代码崩溃」彻底分开。

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <winrt/base.h>
#include <winrt/Windows.ApplicationModel.Activation.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.UI.Core.h>

using Microsoft::WRL::ComPtr;
using namespace winrt;
using namespace winrt::Windows::ApplicationModel::Core;
using namespace winrt::Windows::UI::Core;

namespace
{
    CoreWindow g_window{ nullptr };
    ComPtr<ID3D11Device> g_device;
    ComPtr<ID3D11DeviceContext> g_context;
    ComPtr<IDXGISwapChain1> g_swapChain;
    ComPtr<ID3D11RenderTargetView> g_rtv;
    bool g_ready = false;
    int g_frames = 0;

    bool InitD3D()
    {
        UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL got{};

        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       flags, levels, _countof(levels), D3D11_SDK_VERSION,
                                       g_device.GetAddressOf(), &got, g_context.GetAddressOf());
        if (FAILED(hr)) return false;

        ComPtr<IDXGIDevice> dxgiDev;
        if (FAILED(g_device.As(&dxgiDev))) return false;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(dxgiDev->GetAdapter(&adapter))) return false;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;

        DXGI_SWAP_CHAIN_DESC1 desc = {};
        desc.Width = 0;
        desc.Height = 0;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 3;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        desc.SampleDesc.Count = 1;
        desc.Scaling = DXGI_SCALING_STRETCH;

        hr = factory->CreateSwapChainForCoreWindow(g_device.Get(), get_unknown(g_window),
                                                   &desc, nullptr, g_swapChain.GetAddressOf());
        if (FAILED(hr)) return false;

        ComPtr<ID3D11Texture2D> back;
        if (FAILED(g_swapChain->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
        if (FAILED(g_device->CreateRenderTargetView(back.Get(), nullptr, g_rtv.GetAddressOf()))) return false;
        return true;
    }

    struct App : implements<App, IFrameworkView, IFrameworkViewSource>
    {
        IFrameworkView CreateView() { return *this; }

        void Initialize(CoreApplicationView const&) {}

        void SetWindow(CoreWindow const& w)
        {
            g_window = w;
            g_window.Activate();
        }
        void Load(hstring const&) {}

        void Run()
        {
            g_ready = InitD3D();
            while (true)
            {
                g_window.Dispatcher().ProcessEvents(CoreProcessEventsOption::ProcessAllIfPresent);
                if (g_ready && g_rtv)
                {
                    const float c[4] = { 0.05f, 0.08f, 0.16f, 1.0f };
                    g_context->ClearRenderTargetView(g_rtv.Get(), c);
                    g_swapChain->Present(1, 0);
                    ++g_frames;
                }
                Sleep(16);
            }
        }

        void Uninitialize() {}
    };
}

int __stdcall wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    // 堆分配：winrt::implements 引用计数归零时 delete this，栈对象会崩。
    //
    // 不能在这里调 winrt::init_apartment：CoreWindow 应用的主线程由框架预先放进
    // 单线程套间，再初始化一次会返回 RPC_E_CHANGED_MODE，winrt:: 抛出异常穿过
    // wWinMain → 进程直接终止，连一行日志都写不出来（外部只看到 0x8027025B）。
    auto app = make<App>();
    CoreApplication::Run(app.as<IFrameworkViewSource>());
    return 0;
}
