#include "../media/NebulaVideo.h"
#include "../media/NebulaSourceBuffer.h"
#include <winrt/Windows.Foundation.Collections.h>
#include <fstream>
#include <cstdio>
#include <vector>
#include <atomic>
#include <memory>
using namespace winrt;
using namespace winrt::Windows::Media;
using namespace winrt::Windows::Media::Core;

template<typename F> bool waitUntil(F ready) {
    for (int i = 0; i < 500; ++i) {
        if (ready()) return true;
        Sleep(10);
    }
    return false;
}

// Feed fragmented MP4 in independent chunks, including split box headers.
void complete(std::future<Nebula::SourceBuffer::Result> result) {
    if (result.wait_for(std::chrono::seconds(5)) != std::future_status::ready
        || result.get() != Nebula::SourceBuffer::Result::Updated)
        throw hresult_error(E_FAIL);
}

void appendFile(Nebula::SourceBuffer& buffer, const wchar_t* path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw hresult_error(E_INVALIDARG);
    std::vector<uint8_t> chunk(512 * 1024 + 3);
    while (input) {
        input.read(reinterpret_cast<char*>(chunk.data()), chunk.size());
        if (!input.gcount()) break;
        complete(buffer.append({chunk.data(), static_cast<size_t>(input.gcount())}));
    }
    if (input.bad()) throw hresult_error(E_FAIL);
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2 || argc > 3) return 1;
    init_apartment();
    try {
        MseStreamSource source;
        auto frames = std::make_shared<std::atomic_uint>(0);
        auto errors = std::make_shared<std::atomic_uint>(0);
        Nebula::VideoPipeline videoOutput(
            [frames](auto const&, auto, auto) { ++*frames; },
            [errors](hresult hr) { if (!(*errors)++) printf("D3D11 %08lx\n", (long)hr); });
        auto player = videoOutput.playback();
        player.IsMuted(true);
        videoOutput.open(source);
        player.Play();
        if (!waitUntil([&]{ return source.ReadyState() == MseReadyState::Open; })) return 2;
        auto video = source.AddSourceBuffer(L"video/mp4; codecs=\"avc1.42C028\"");
        MseSourceBuffer audio{nullptr};
        if (argc == 3) audio = source.AddSourceBuffer(L"audio/mp4; codecs=\"mp4a.40.2\"");
        Nebula::SourceBuffer picture(video);
        appendFile(picture, argv[1]);
        if (audio) {
            Nebula::SourceBuffer sound(audio);
            appendFile(sound, argv[2]);
        }
        if (!picture.buffered().Size()) return 6;
        complete(picture.remove(std::chrono::seconds(24), std::chrono::seconds(31)));
        source.EndOfStream(MseEndOfStreamStatus::Success);
        auto session = player.PlaybackSession();
        if (!waitUntil([&]{ return session.Position().count() > 10000000; })) return 3;
        auto w = session.NaturalVideoWidth(), h = session.NaturalVideoHeight();
        auto start = session.Position();
        auto initial = frames->load();
        Sleep(4000);
        auto delivered = frames->load() - initial;
        double advanced = (session.Position() - start).count() / 1e7;
        printf("MSE %ux%u tracks=%d advanced=%.3fs in 4s\n", w, h, argc-1, advanced);
        printf("D3D11 frames=%u errors=%u\n", delivered, errors->load());
        return w == 1920 && h == 1080 && advanced > 3.8 && delivered >= 114 && !errors->load() ? 0 : 4;
    } catch (hresult_error const& e) {
        wprintf(L"%08lx %ls\n", (long)e.code(), e.message().c_str());
        return 5;
    }
}
