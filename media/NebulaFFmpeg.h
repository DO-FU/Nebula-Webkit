#pragma once
#include <string>
extern "C" {
#include "libavutil/frame.h"
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_d3d11va.h"
}

namespace Nebula {
// Resolve only the matching libavutil next to the running engine. The original
// Media Foundation presenter stays available if the runtime is absent.
struct FFmpeg {
    HMODULE module = nullptr;
    decltype(&av_hwdevice_ctx_create) create = nullptr;
    decltype(&av_hwframe_ctx_alloc) allocate = nullptr;
    decltype(&av_hwframe_ctx_init) initialize = nullptr;
    decltype(&av_hwframe_get_buffer) get = nullptr;
    decltype(&av_frame_alloc) frame = nullptr;
    decltype(&av_frame_free) freeFrame = nullptr;
    decltype(&av_buffer_unref) unref = nullptr;
    FFmpeg() {
        if (GetEnvironmentVariableW(L"NEBULA_RASTER", nullptr, 0)) return;
        wchar_t path[32768];
        auto length = GetModuleFileNameW(GetModuleHandleW(L"WebKit2.dll"), path, 32768);
        if (!length || length >= 32768) return;
        std::wstring file(path, length);
        file.resize(file.find_last_of(L"\\") + 1);
        module = LoadLibraryExW((file + L"avutil-61.dll").c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return;
        create = reinterpret_cast<decltype(create)>(GetProcAddress(module, "av_hwdevice_ctx_create"));
        allocate = reinterpret_cast<decltype(allocate)>(GetProcAddress(module, "av_hwframe_ctx_alloc"));
        initialize = reinterpret_cast<decltype(initialize)>(GetProcAddress(module, "av_hwframe_ctx_init"));
        get = reinterpret_cast<decltype(get)>(GetProcAddress(module, "av_hwframe_get_buffer"));
        frame = reinterpret_cast<decltype(frame)>(GetProcAddress(module, "av_frame_alloc"));
        freeFrame = reinterpret_cast<decltype(freeFrame)>(GetProcAddress(module, "av_frame_free"));
        unref = reinterpret_cast<decltype(unref)>(GetProcAddress(module, "av_buffer_unref"));
    }
    bool available() const { return create && allocate && initialize && get && frame && freeFrame && unref; }
};

class HardwareFrames {
    static const FFmpeg& runtime() { static FFmpeg ff; return ff; }

    struct TexSlot {
        AVBufferRef* pool = nullptr;
        AVFrame* av = nullptr;
        winrt::com_ptr<ID3D11Texture2D> tex;
        winrt::com_ptr<ID3D11Device> d3d;
        winrt::com_ptr<IDXGIKeyedMutex> key;
        winrt::com_ptr<ID3D11VideoProcessorOutputView> outView;
        HANDLE handle = nullptr;
        uint32_t w = 0, h = 0;

        ~TexSlot() {
            if (handle) CloseHandle(handle);
            outView = nullptr;
            key = nullptr;
            tex = nullptr;
            d3d = nullptr;
            auto& ff = runtime();
            if (av && ff.freeFrame) ff.freeFrame(&av);
            if (pool && ff.unref) ff.unref(&pool);
        }
    };

    static constexpr size_t kPoolSize = 10;
    AVBufferRef* device = nullptr;
    bool disabled = false;
    std::shared_ptr<TexSlot> slots[kPoolSize];
    size_t nextReplacement = 0;
    winrt::com_ptr<ID3D11Texture2D> source;
    Surface target { nullptr };
    uint32_t width = 0, height = 0;
    std::mutex lock;
    winrt::com_ptr<ID3D11VideoProcessorEnumerator> enumerator;
    winrt::com_ptr<ID3D11VideoProcessor> processor;
    winrt::com_ptr<ID3D11Texture2D> upload;
    uint32_t videoWidth = 0, videoHeight = 0, outputWidth = 0, outputHeight = 0;

    // Convert the decoder array slice directly into the cached shared texture.
    // No per-frame staging, CPU mapping, or output view reallocation.
    void convert(ID3D11Device* d3d, ID3D11DeviceContext* context, const AVFrame& image, TexSlot& slot) {
        winrt::com_ptr<ID3D11VideoDevice> video;
        winrt::com_ptr<ID3D11VideoContext> commands;
        winrt::check_hresult(d3d->QueryInterface(IID_PPV_ARGS(video.put())));
        winrt::check_hresult(context->QueryInterface(IID_PPV_ARGS(commands.put())));
        auto w = static_cast<UINT>(image.width), h = static_cast<UINT>(image.height);
        if (!processor || w != videoWidth || h != videoHeight || slot.w != outputWidth || slot.h != outputHeight) {
            D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
            desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
            desc.InputWidth = w;
            desc.InputHeight = h;
            desc.OutputWidth = slot.w;
            desc.OutputHeight = slot.h;
            desc.InputFrameRate = desc.OutputFrameRate = {60,1};
            desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
            processor = nullptr;
            enumerator = nullptr;
            winrt::check_hresult(video->CreateVideoProcessorEnumerator(&desc, enumerator.put()));
            winrt::check_hresult(video->CreateVideoProcessor(enumerator.get(), 0, processor.put()));
            videoWidth = w;
            videoHeight = h;
            outputWidth = slot.w;
            outputHeight = slot.h;
            RECT rect {0,0,image.width,image.height};
            commands->VideoProcessorSetStreamSourceRect(processor.get(),0,TRUE,&rect);
            RECT destination {0,0,static_cast<LONG>(slot.w),static_cast<LONG>(slot.h)};
            commands->VideoProcessorSetStreamDestRect(processor.get(),0,TRUE,&destination);
            commands->VideoProcessorSetStreamFrameFormat(processor.get(),0,D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
            commands->VideoProcessorSetStreamAutoProcessingMode(processor.get(),0,FALSE);
            for (auto& s : slots) {
                if (s) s->outView = nullptr;
            }
        }
        if (!slot.outView) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC dst{};
            dst.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            winrt::check_hresult(video->CreateVideoProcessorOutputView(slot.tex.get(), enumerator.get(), &dst, slot.outView.put()));
        }
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE color{};
        color.YCbCr_Matrix = image.colorspace == AVCOL_SPC_BT709 || (image.colorspace == AVCOL_SPC_UNSPECIFIED && h >= 720);
        color.Nominal_Range = image.color_range == AVCOL_RANGE_JPEG ? 2 : 1;
        commands->VideoProcessorSetStreamColorSpace(processor.get(),0,&color);
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC src{};
        src.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        src.Texture2D.ArraySlice = static_cast<UINT>(reinterpret_cast<uintptr_t>(image.data[1]));
        winrt::com_ptr<ID3D11VideoProcessorInputView> input;
        winrt::check_hresult(video->CreateVideoProcessorInputView(reinterpret_cast<ID3D11Texture2D*>(image.data[0]),
            enumerator.get(), &src, input.put()));
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = input.get();
        winrt::check_hresult(commands->VideoProcessorBlt(processor.get(), slot.outView.get(), 0, 1, &stream));
    }

    std::shared_ptr<TexSlot> acquireSlot(const FFmpeg& ff, uint32_t w, uint32_t h) {
        // Only take a slot whose consumer has already released it. Waiting for
        // a held key blocks the decoder and drops frames; retire a free slot
        // and create another texture instead.
        for (size_t i = 0; i < kPoolSize; ++i) {
            auto& s = slots[i];
            if (s && s->w == w && s->h == h && s.use_count() == 1 && s->key && s->key->AcquireSync(0, 0) == S_OK)
                return s;
        }
        for (size_t i = 0; i < kPoolSize; ++i) {
            auto& s = slots[i];
            if (s && (s->w != w || s->h != h) && s.use_count() == 1)
                s.reset();
            if (!s) {
                auto slot = std::make_shared<TexSlot>();
                slot->pool = ff.allocate(device);
                if (!slot->pool) return {};
                auto* ctx = reinterpret_cast<AVHWFramesContext*>(slot->pool->data);
                ctx->format = AV_PIX_FMT_D3D11;
                ctx->sw_format = AV_PIX_FMT_BGRA;
                ctx->width = w;
                ctx->height = h;
                auto* dx = static_cast<AVD3D11VAFramesContext*>(ctx->hwctx);
                dx->BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                dx->MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
                if (ff.initialize(slot->pool) < 0) return {};
                slot->av = ff.frame();
                if (!slot->av || ff.get(slot->pool, slot->av, 0) < 0 || !slot->av->data[0] || slot->av->data[1])
                    return {};
                slot->tex.copy_from(reinterpret_cast<ID3D11Texture2D*>(slot->av->data[0]));
                slot->tex->GetDevice(slot->d3d.put());
                slot->key = slot->tex.as<IDXGIKeyedMutex>();
                winrt::check_hresult(slot->tex.as<IDXGIResource1>()->CreateSharedHandle(nullptr,
                    DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &slot->handle));
                if (slot->key->AcquireSync(0, 0) != S_OK) return {};
                slot->w = w;
                slot->h = h;
                s = slot;
                return s;
            }
        }
        return {};
    }

public:
    static bool halfSizeOutput(uint32_t w, uint32_t h) {
        if (w < 3840 || h < 2160) return false;
        auto screen = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        auto lines = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        return screen > 0 && lines > 0 && screen <= 1920 && lines <= 1080;
    }
    AVBufferRef* decoderDevice() {
        std::lock_guard guard(lock);
        auto& ff = runtime();
        if (!ff.available() || (!device && ff.create(&device,AV_HWDEVICE_TYPE_D3D11VA,nullptr,nullptr,0) < 0))
            return nullptr;
        return av_buffer_ref(device);
    }
    ~HardwareFrames() {
        for (auto& s : slots) s.reset();
        if (device) runtime().unref(&device);
    }
    std::shared_ptr<Frame> produce(const Media::Playback::MediaPlayer& player, uint32_t w, uint32_t h, const uint8_t* bgra = nullptr, const AVFrame* decoded = nullptr, uint32_t outW = 0, uint32_t outH = 0) {
        std::lock_guard guard(lock);
        auto& ff = runtime();
        if (disabled || !ff.available()) return {};
        disabled = true;
        struct BusyGuard {
            bool& flag;
            ~BusyGuard() { flag = false; }
        } busy { disabled };
        if (!device && ff.create(&device, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) < 0) return {};
        // A skipped composite can leave the consumer key pending forever.
        // Retire an unreferenced slot only when the whole pool is occupied.
        // Never overwrite a texture whose duplicated handle may still be in IPC.
        uint32_t texW = outW ? outW : w, texH = outH ? outH : h;
        if (decoded && halfSizeOutput(w,h)) {
            texW = w / 2;
            texH = h / 2;
        }
        auto slot = acquireSlot(ff, texW, texH);
        if (!slot) {
            for (size_t i = 0; i < kPoolSize; ++i) {
                auto& old = slots[nextReplacement++ % kPoolSize];
                if (!old || old.use_count() != 1) continue;
                old.reset();
                slot = acquireSlot(ff, texW, texH);
                break;
            }
        }
        if (!slot)
            return {};
        if (!decoded && !bgra && (!source || width != w || height != h)) {
            D3D11_TEXTURE2D_DESC desc{};
            slot->tex->GetDesc(&desc);
            desc.MiscFlags = 0;
            winrt::com_ptr<ID3D11DeviceContext> immediate;
            slot->d3d->GetImmediateContext(immediate.put());
            immediate.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
            source = nullptr;
            winrt::check_hresult(slot->d3d->CreateTexture2D(&desc, nullptr, source.put()));
            winrt::com_ptr<::IInspectable> surface;
            winrt::check_hresult(CreateDirect3D11SurfaceFromDXGISurface(source.as<IDXGISurface>().get(), surface.put()));
            target = surface.as<Surface>();
            width = w;
            height = h;
        }
        if (!decoded && !bgra) player.CopyFrameToVideoSurface(target);
        winrt::com_ptr<ID3D11DeviceContext> context;
        slot->d3d->GetImmediateContext(context.put());
        if (decoded && decoded->format == AV_PIX_FMT_YUV420P && bgra) {
            D3D11_TEXTURE2D_DESC desc{};
            if (upload) upload->GetDesc(&desc);
            if (!upload || desc.Width != w || desc.Height != h) {
                desc.Width = w;
                desc.Height = h;
                desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
                desc.Format = DXGI_FORMAT_NV12;
                desc.Usage = D3D11_USAGE_DEFAULT;
                upload = nullptr;
                winrt::check_hresult(slot->d3d->CreateTexture2D(&desc, nullptr, upload.put()));
            }
            context->UpdateSubresource(upload.get(), 0, nullptr, bgra, w, 0);
            AVFrame view{};
            view.width = decoded->width;
            view.height = decoded->height;
            view.colorspace = decoded->colorspace;
            view.color_range = decoded->color_range;
            view.data[0] = reinterpret_cast<uint8_t*>(upload.get());
            convert(slot->d3d.get(), context.get(), view, *slot);
        } else if (decoded)
            convert(slot->d3d.get(), context.get(), *decoded, *slot);
        else if (bgra)
            context->UpdateSubresource(slot->tex.get(), 0, nullptr, bgra, texW * 4, 0);
        else
            context->CopyResource(slot->tex.get(), source.get());
        winrt::check_hresult(slot->key->ReleaseSync(1));
        auto result = std::make_shared<Frame>();
        // KEEP SLOT PINNED UNTIL EVERY IPC/COMPOSITOR CONSUMER RELEASES THE FRAME
        result->sharedTexture = std::shared_ptr<void>(slot->handle, [slot](void*) {});
        result->width = w;
        result->height = h;
        return result;
    }
};
}
