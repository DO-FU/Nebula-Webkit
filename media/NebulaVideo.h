#pragma once
#include <windows.h>
#include <d3d11_4.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Core.h>
#include <winrt/Windows.Media.Streaming.Adaptive.h>
#include <winrt/Windows.Media.Playback.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <utility>

namespace Nebula {
namespace Media = winrt::Windows::Media;
using Surface = winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface;

// One D3D11 device per playback pipeline. Deliver the texture synchronously.
// A consumer retaining the frame after the callback must first copy it.
class VideoTarget {
    winrt::com_ptr<ID3D11Device> device;
    Surface surface{nullptr};
    uint32_t width = 0, height = 0;
    std::mutex lock;

    void resize(uint32_t w, uint32_t h) {
        D3D11_TEXTURE2D_DESC info{};
        info.Width = w;
        info.Height = h;
        info.ArraySize = info.MipLevels = info.SampleDesc.Count = 1;
        info.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        info.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        winrt::com_ptr<ID3D11Texture2D> texture;
        winrt::check_hresult(device->CreateTexture2D(&info, nullptr, texture.put()));
        winrt::com_ptr<::IInspectable> result;
        winrt::check_hresult(CreateDirect3D11SurfaceFromDXGISurface(texture.as<IDXGISurface>().get(), result.put()));
        surface = result.as<Surface>();
        width = w;
        height = h;
    }
public:
    VideoTarget() {
        winrt::com_ptr<ID3D11DeviceContext> context;
        winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
            device.put(), nullptr, context.put()));
        context.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
    }

    template<typename Consumer>
    void present(const Media::Playback::MediaPlayer& player, Consumer&& consume) {
        std::lock_guard guard(lock);
        auto session = player.PlaybackSession();
        auto w = session.NaturalVideoWidth(), h = session.NaturalVideoHeight();
        if (!w || !h) return;
        if (w != width || h != height) resize(w, h);
        player.CopyFrameToVideoSurface(surface);
        consume(surface, w, h);
    }
};

class VideoPipeline {
    Media::Playback::MediaPlayer player;
    Media::Playback::IMediaPlayer5::VideoFrameAvailable_revoker revoker;
public:
    VideoPipeline(const VideoPipeline&) = delete;
    VideoPipeline& operator=(const VideoPipeline&) = delete;

    template<typename Consumer, typename OnError>
    VideoPipeline(Consumer consume, OnError error)
        : VideoPipeline(std::make_shared<VideoTarget>(), consume, error) { }

    template<typename Target, typename Consumer, typename OnError>
    VideoPipeline(std::shared_ptr<Target> target, Consumer consume, OnError error) {
        player.IsVideoFrameServerEnabled(true);
        revoker = player.VideoFrameAvailable(winrt::auto_revoke,
            [target = std::move(target), consume, error](auto const& sender, auto&&) noexcept {
                try { target->present(sender, consume); }
                catch (...) { error(winrt::to_hresult()); }
            });
    }
    ~VideoPipeline() {
        revoker.revoke();
        try { player.Close(); } catch (const winrt::hresult_error&) { }
    }
    auto playback() const { return player; }
    void open(const Media::Core::MseStreamSource& mse) {
        player.Source(Media::Core::MediaSource::CreateFromMseStreamSource(mse));
    }
    void open(const Media::Streaming::Adaptive::AdaptiveMediaSource& adaptive) {
        player.Source(Media::Core::MediaSource::CreateFromAdaptiveMediaSource(adaptive));
    }
};
}
