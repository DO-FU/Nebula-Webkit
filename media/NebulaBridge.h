#pragma once
#include <cstdint>
#include <memory>
#include <functional>
#include <span>
#include <vector>

namespace Nebula {
std::vector<uint8_t> decodeAudio(std::span<const uint8_t>) noexcept;
bool supportsFFmpeg(const char*) noexcept;
bool supportsNativeAudio(const char*) noexcept;
struct Frame {
    uint32_t width = 0, height = 0;
    std::shared_ptr<void> sharedTexture;
    uint64_t serial;
    size_t rowBytes = 0;
    // Valid for the entire lifetime of a shared frame, including deferred Skia reads.
    std::span<const uint8_t> pixels;
};
struct Snapshot {
    bool failed = false, open = false, ended = false;
    double position = 0, duration = 0;
    std::shared_ptr<const Frame> frame;
};
struct Range { double start, end; };
class Track {
public:
    enum class Status { Pending, Complete, Failed };
    virtual ~Track() = default;
    virtual bool append(std::span<const uint8_t>, double offset, double start, double end) noexcept = 0;
    virtual bool remove(double start, double end) noexcept = 0;
    virtual void abort() noexcept = 0;
    virtual Status poll(std::vector<Range>&) noexcept = 0;
};
class Session {
public:
    static std::shared_ptr<Session> create(const char* hls = nullptr) noexcept;
    virtual ~Session() = default;
    virtual void onFrame(std::function<void()>) noexcept = 0;
    virtual Snapshot snapshot() noexcept = 0;
    virtual std::unique_ptr<Track> add(const char*) noexcept = 0;
    virtual void finish() noexcept = 0;
    virtual void play(bool) noexcept = 0;
    virtual void seek(double) noexcept = 0;
    virtual void volume(double, bool) noexcept = 0;
    virtual void rate(double) noexcept = 0;
    virtual void duration(double) noexcept = 0;
};
}
