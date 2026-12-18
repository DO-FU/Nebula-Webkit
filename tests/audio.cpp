#include <algorithm>
#include <cstdio>
#include <fstream>
#include <span>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
}
namespace Nebula {
#include "../media/NebulaAudio.inc"
}
int main(int argc, char** argv) {
    if (argc < 2 || !Nebula::decodeAudio({}).empty()) return 1;
    bool ok = true;
    for (int i = 1; i < argc; ++i) {
        std::ifstream stream(argv[i], std::ios::binary);
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(stream)), {});
        auto wav = Nebula::decodeAudio(data);
        printf("%s decoded %zu bytes\n", argv[i], wav.size());
        if (wav.size() < 180000 || wav.size() > 205000 || memcmp(wav.data(),"RIFF",4)) ok = false;
    }
    return !ok;
}
