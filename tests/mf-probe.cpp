// Inspect Windows' own MSE support independently of WebKit's HTMLMediaElement.
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <wrl.h>
#include <cstdio>

using namespace Microsoft::WRL;
struct Events final : RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFMediaSourceExtensionNotify> {
    void STDMETHODCALLTYPE OnSourceOpen() override { }
    void STDMETHODCALLTYPE OnSourceEnded() override { }
    void STDMETHODCALLTYPE OnSourceClose() override { }
};

#define CHECK(expr) do { HRESULT hr = (expr); if (FAILED(hr)) { \
    std::fprintf(stderr, "%s failed (0x%08lx)\n", #expr, hr); return 1; } } while (false)

int probe()
{
    ComPtr<IMFMediaEngineClassFactoryEx> factory;
    CHECK(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
    ComPtr<IMFAttributes> attrs;
    CHECK(MFCreateAttributes(&attrs, 3));
    auto events = Make<Events>();
    CHECK(attrs->SetUnknown(MF_MSE_CALLBACK, events.Get()));
    CHECK(attrs->SetUINT32(MF_MSE_VP9_SUPPORT, MF_MSE_VP9_SUPPORT_ON));
    CHECK(attrs->SetUINT32(MF_MSE_OPUS_SUPPORT, TRUE));
    ComPtr<IMFMediaSourceExtension> mse;
    CHECK(factory->CreateMediaSourceExtension(0, attrs.Get(), &mse));
    ComPtr<IMFMediaSource> source;
    HRESULT result = mse.As(&source);
    std::printf("MSE IMFMediaSource %08lx\n", result);
    static constexpr const wchar_t* types[] = {
        L"video/mp4; codecs=\"avc1.42E01E\"", L"audio/mp4; codecs=\"mp4a.40.2\"",
        L"video/mp4; codecs=\"av01.0.04M.08\"", L"video/webm; codecs=\"vp9\"",
        L"audio/webm; codecs=\"opus\"", L"audio/mpeg", L"application/vnd.apple.mpegurl",
        L"video/x-matroska", L"video/x-not-a-real-format"
    };
    for (const auto* type : types) {
        BSTR value = SysAllocString(type);
        if (!value) return 2;
        bool supported = mse->IsTypeSupported(value);
        SysFreeString(value);
        std::printf("%s %ls\n", supported ? "yes" : "no ", type);
        if (type == types[8] && supported) return 3;
    }
    return 0;
}

int main()
{
    CHECK(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    CHECK(MFStartup(MF_VERSION));
    int result = probe();
    MFShutdown();
    CoUninitialize();
    return result;
}
