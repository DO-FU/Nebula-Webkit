// Included by NebulaBridge.cpp in namespace Nebula. A slot remains mapped
// until every reader releases it. VideoTarget serializes all capture calls.
class Presenter {
    struct Slot final : Frame {
        winrt::com_ptr<ID3D11Texture2D> staging;
        winrt::com_ptr<ID3D11DeviceContext> context;
        void releaseMapping() noexcept {
            if (pixels.data()) {
                context->Unmap(staging.get(), 0);
                pixels = {};
            }
        }
        ~Slot() { releaseMapping(); }
    };
    std::shared_ptr<Slot> slots[4];
    friend struct Frames;
public:
    std::shared_ptr<Slot> submit(const Surface& surface, uint32_t w, uint32_t h, uint64_t serial) {
        std::shared_ptr<Slot> target;
        for (auto& slot : slots) {
            if (!slot) slot = std::make_shared<Slot>();
            if (slot.use_count() == 1) {
                target = slot;
                break;
            }
        }
        // All slots are pinned. Skip late frames instead of growing the queue.
        if (!target) return {};
        auto& frame = *target;
        frame.releaseMapping();
        using Access = ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;
        winrt::com_ptr<ID3D11Texture2D> texture;
        winrt::check_hresult(surface.as<Access>()->GetInterface(IID_PPV_ARGS(texture.put())));
        if (!frame.staging || frame.width != w || frame.height != h) {
            winrt::com_ptr<ID3D11Device> device;
            texture->GetDevice(device.put());
            D3D11_TEXTURE2D_DESC desc{};
            texture->GetDesc(&desc);
            if (desc.Width != w || desc.Height != h || desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM)
                throw winrt::hresult_invalid_argument();
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = desc.MiscFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            frame.staging = nullptr;
            frame.context = nullptr;
            winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, frame.staging.put()));
            device->GetImmediateContext(frame.context.put());
            frame.width = w;
            frame.height = h;
        }
        frame.context->CopyResource(frame.staging.get(), texture.get());
        frame.serial = serial;
        return target;
    }
    static std::shared_ptr<const Frame> read(const std::shared_ptr<Slot>& target) {
        auto& frame = *target;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        winrt::check_hresult(frame.context->Map(frame.staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
        frame.rowBytes = mapped.RowPitch;
        frame.pixels = {static_cast<const uint8_t*>(mapped.pData), size_t(frame.height - 1) * mapped.RowPitch + size_t(frame.width) * 4};
        return target;
    }
};
