#include "../media/NebulaDirectTarget.h"
#include <cstdio>
using namespace winrt;
using namespace winrt::Windows::Media::Streaming::Adaptive;

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 1;
    init_apartment();
    try {
        auto result = AdaptiveMediaSource::CreateFromUriAsync(winrt::Windows::Foundation::Uri(argv[1])).get();
        if (result.Status() != AdaptiveMediaSourceCreationStatus::Success) return 2;
        auto hwnd = CreateWindowExW(0, L"STATIC", L"Nebula | D3D11 1080p", WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT, 960, 540, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!hwnd) return 3;
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        auto count = std::make_shared<std::atomic_uint>(0);
        auto error = std::make_shared<std::atomic_long>(0);
        unsigned initial = 0;
        double start = 0, elapsed = 0;
        {
            Nebula::VideoPipeline output(std::make_shared<Nebula::DirectTarget>(hwnd, 1920, 1080),
                [count](auto const&, auto w, auto h) { if (w == 1920 && h == 1080) ++*count; },
                [error](hresult hr) { *error = hr; });
            auto player = output.playback();
            player.IsMuted(true);
            output.open(result.MediaSource());
            player.Play();
            auto deadline = GetTickCount64() + 15000;
            while (!error->load() && GetTickCount64() < deadline && IsWindow(hwnd)) {
                MSG msg;
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
                double now = player.PlaybackSession().Position().count() / 1e7;
                if (!start && now >= 1 && count->load()) {
                    initial = count->load();
                    start = now;
                }
                if (start && (elapsed = now - start) >= 4) break;
                Sleep(5);
            }
        }
        DestroyWindow(hwnd);
        auto frames = count->load() - initial;
        printf("Direct HLS 1920x1080: %u presents in %.3fs HRESULT=%08lx\n", frames, elapsed, error->load());
        return elapsed >= 4 && frames >= 114 && !error->load() ? 0 : 4;
    } catch (hresult_error const& ex) {
        printf("Direct HRESULT %08lx\n", (long)ex.code());
        return 5;
    }
}
