#pragma once
#include "NebulaVideo.h"
#include <dxgi1_3.h>

namespace Nebula {
// For a dedicated video HWND. The host owns the window for the entire session.
// The decoder writes into the flip chain itself. Never map pixels for CPU access.
class DirectTarget {
    winrt::com_ptr<IDXGISwapChain1> chain;
    Surface backBuffer{nullptr};
    std::mutex lock;
public:
    DirectTarget(HWND window, uint32_t width, uint32_t height) {
        using winrt::check_hresult;
        winrt::com_ptr<ID3D11Device> device;
        winrt::com_ptr<ID3D11DeviceContext> context;
        check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
            device.put(), nullptr, context.put()));
        context.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
        winrt::com_ptr<IDXGIAdapter> adapter;
        check_hresult(device.as<IDXGIDevice>()->GetAdapter(adapter.put()));
        winrt::com_ptr<IDXGIFactory2> factory;
        check_hresult(adapter->GetParent(IID_PPV_ARGS(factory.put())));
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = width;
        desc.Height = height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT;
        desc.BufferCount = 3;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        check_hresult(factory->CreateSwapChainForHwnd(device.get(), window, &desc,
            nullptr, nullptr, chain.put()));
        check_hresult(factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER));
        winrt::com_ptr<IDXGISurface> surface;
        check_hresult(chain->GetBuffer(0, IID_PPV_ARGS(surface.put())));
        winrt::com_ptr<::IInspectable> result;
        check_hresult(CreateDirect3D11SurfaceFromDXGISurface(surface.get(), result.put()));
        backBuffer = result.as<Surface>();
    }

    template<typename Consumer>
    void present(const Media::Playback::MediaPlayer& player, Consumer&& consume) {
        std::lock_guard guard(lock);
        auto session = player.PlaybackSession();
        auto width = session.NaturalVideoWidth(), height = session.NaturalVideoHeight();
        if (!width || !height) return;
        player.CopyFrameToVideoSurface(backBuffer);
        auto result = chain->Present(0, 0);
        winrt::check_hresult(result);
        if (result == S_OK) consume(backBuffer, width, height);
    }
};
}
