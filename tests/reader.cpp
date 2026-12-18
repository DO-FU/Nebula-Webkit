#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <cwchar>
#include <d3d11.h>
#pragma comment(lib,"d3d11.lib")

using Microsoft::WRL::ComPtr;
static HRESULT sample(const wchar_t* file, bool video, bool dxva = false)
{
    ComPtr<IMFSourceReader> reader;
    ComPtr<IMFAttributes> attrs;
    HRESULT hr = MFCreateAttributes(&attrs, 2);
    if (FAILED(hr)) return hr;
    ComPtr<ID3D11Device> device;
    ComPtr<IMFDXGIDeviceManager> manager;
    if (dxva) {
        UINT token;
        if (FAILED(hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr))) return hr;
        if (FAILED(hr = MFCreateDXGIDeviceManager(&token, &manager))) return hr;
        if (FAILED(hr = manager->ResetDevice(device.Get(), token))) return hr;
        if (FAILED(hr = attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, manager.Get()))) return hr;
        if (FAILED(hr = attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE))) return hr;
    }
    hr = MFCreateSourceReaderFromURL(file, attrs.Get(), &reader);
    if (FAILED(hr)) return hr;
    ComPtr<IMFMediaType> type;
    if (FAILED(hr = MFCreateMediaType(&type))) return hr;
    if (FAILED(hr = type->SetGUID(MF_MT_MAJOR_TYPE, video ? MFMediaType_Video : MFMediaType_Audio))) return hr;
    if (FAILED(hr = type->SetGUID(MF_MT_SUBTYPE, video ? MFVideoFormat_NV12 : MFAudioFormat_PCM))) return hr;
    DWORD stream = video ? MF_SOURCE_READER_FIRST_VIDEO_STREAM : MF_SOURCE_READER_FIRST_AUDIO_STREAM;
    if (FAILED(hr = reader->SetCurrentMediaType(stream, nullptr, type.Get()))) return hr;
    for (int n = 0; n < 30; ++n) {
        ComPtr<IMFSample> output;
        DWORD flags = 0;
        if (FAILED(hr = reader->ReadSample(stream, 0, nullptr, &flags, nullptr, &output))) return hr;
        if (output && dxva) {
            ComPtr<IMFMediaBuffer> buffer;
            ComPtr<IMFDXGIBuffer> gpu;
            if (SUCCEEDED(output->GetBufferByIndex(0, &buffer)) && SUCCEEDED(buffer.As(&gpu))) return S_OK;
        }
        DWORD bytes = 0;
        if (output && SUCCEEDED(output->GetTotalLength(&bytes)) && bytes) return S_OK;
        if (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR)) break;
    }
    return E_FAIL;
}

int wmain(int argc, wchar_t** argv)
{
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 1;
    if (FAILED(MFStartup(MF_VERSION))) return 2;
    for (int i = 1; i < argc; ++i) {
        auto v = sample(argv[i], true);
        auto a = sample(argv[i], false);
        std::wprintf(L"%ls NV12=%08lx PCM=%08lx D3D11=%08lx\n", argv[i], v, a, sample(argv[i], true, true));
    }
    MFShutdown();
    CoUninitialize();
    return 0;
}
