#include <windows.h>
#include <roapi.h>
#include "../media/NebulaBridge.h"
#include <fstream>
#include <cstdio>
#include <cmath>
#include <algorithm>
using namespace Nebula;

bool feed(Track& track, const char* path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    std::vector<uint8_t> bytes(524291);
    std::vector<Range> ranges;
    while (file) {
        file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
        if (!file.gcount()) break;
        if (!track.append({bytes.data(), static_cast<size_t>(file.gcount())}, 0, 0, INFINITY)) return false;
        ranges.clear();
        auto deadline = GetTickCount64() + 4000;
        auto result = track.poll(ranges);
        while (result == Track::Status::Pending && GetTickCount64() < deadline) {
            Sleep(1);
            result = track.poll(ranges);
        }
        if (result != Track::Status::Complete) return false;
    }
    return !ranges.empty();
}

int main(int argc, char** argv) {
    if (argc < 2 || argc > 5 || FAILED(RoInitialize(RO_INIT_MULTITHREADED))) return 1;
    auto session = Session::create(argc == 2 ? argv[1] : nullptr);
    if (!session) return 2;
    session->volume(0, true);
    for (int i=0; i<500 && !session->snapshot().open; ++i) Sleep(10);
    if (!session->snapshot().open) return 3;
    std::unique_ptr<Track> video, audio;
    if (argc >= 3) {
        video = session->add(argc >= 4 ? argv[3] : "video/mp4; codecs=\"avc1.42C028\"");
        audio = session->add(argc >= 5 ? argv[4] : "audio/mp4; codecs=\"mp4a.40.2\"");
        if (!video || !audio) return 4;
        if (!feed(*video,argv[1]) || !feed(*audio,argv[2])) return 5;
        session->finish();
    }
    session->play(true);
    for (int i=0; i<500 && session->snapshot().position < 1; ++i) Sleep(10);
    auto start = session->snapshot();
    if (!start.frame || start.failed) return 6;
    auto retained = start.frame;
    if (retained->rowBytes < retained->width * 4u ||
        retained->pixels.size() < retained->rowBytes * (retained->height - 1) + retained->width * 4u) return 9;
    auto serial = retained->serial;
    // Hold a frame like a deferred Skia draw. Check active pixels, not row padding.
    auto row = retained->pixels.subspan((retained->height / 2) * retained->rowBytes, retained->width * 4u);
    std::vector<uint8_t> saved(row.begin(), row.end());
    Sleep(4000);
    if (serial != retained->serial || !std::equal(saved.begin(), saved.end(), row.begin())) return 10;
    auto end = session->snapshot();
    if (!end.frame || end.failed) return 7;
    auto count = end.frame->serial - start.frame->serial;
    printf("%ux%u frames=%llu time=%.3f\n", end.frame->width,end.frame->height,count,end.position-start.position);
    return count >= 114 && end.position-start.position >= 3.8 && end.frame->height == 1080 ? 0 : 8;
}
