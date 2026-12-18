// WinRT and std::future need exception support inside this translation unit.
// Every method exposed to WebCore catches failures at the ABI boundary.
#ifdef _HAS_EXCEPTIONS
#undef _HAS_EXCEPTIONS
#endif
#define _HAS_EXCEPTIONS 1
#include "NebulaVideo.h"
#include "NebulaSourceBuffer.h"
#include "NebulaBridge.h"
#include "NebulaFFmpeg.h"
#include "NebulaTrace.h"
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.h>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <thread>
#include <map>
#include <string_view>
extern "C" {
#include <libavutil/pixdesc.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
}
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "avcodec.lib")
#pragma comment(lib, "avformat.lib")
#pragma comment(lib, "avutil.lib")
#pragma comment(lib, "swscale.lib")
#pragma comment(lib, "swresample.lib")

namespace Nebula {
#include "NebulaAudio.inc"
using namespace Media::Core;
using Time = winrt::Windows::Foundation::TimeSpan;
static Time ticks(double seconds)
{
    if (!std::isfinite(seconds) || std::abs(seconds) > 9e11)
        throw winrt::hresult_invalid_argument();
    return Time(std::llround(seconds * 1e7));
}

class Buffer final : public Track {
    MseStreamSource source;
    MseSourceBuffer native;
    SourceBuffer buffer;
    std::future<SourceBuffer::Result> pending;
public:
    Buffer(MseStreamSource s, MseSourceBuffer b) : source(s), native(b), buffer(b) { }
    ~Buffer() {
        try { source.RemoveSourceBuffer(native); } catch (...) { }
    }
    bool append(std::span<const uint8_t> bytes, double offset, double start, double end) noexcept final {
        if (pending.valid()) return false;
        try {
            if (native.TimestampOffset() != ticks(offset)) native.TimestampOffset(ticks(offset));
            native.AppendWindowStart(Time::zero());
            if (std::isinf(end)) native.AppendWindowEnd(nullptr);
            else native.AppendWindowEnd(ticks(end));
            native.AppendWindowStart(ticks(start));
            pending = buffer.append(bytes);
            return true;
        } catch (...) { return false; }
    }
    bool remove(double start, double end) noexcept final {
        if (pending.valid()) return false;
        try {
            pending = buffer.remove(ticks(start), std::isinf(end) ? (Time::max)() : ticks(end));
            return true;
        } catch (...) { return false; }
    }
    void abort() noexcept final {
        try { buffer.abort(); } catch (...) { }
    }
    Status poll(std::vector<Range>& ranges) noexcept final {
        try {
            if (!pending.valid()) return Status::Failed;
            if (pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return Status::Pending;
            if (pending.get() != SourceBuffer::Result::Updated) return Status::Failed;
            for (auto r : buffer.buffered())
                ranges.push_back({r.Start.count() / 1e7, r.End.count() / 1e7});
            return Status::Complete;
        } catch (...) { return Status::Failed; }
    }
};

#include "NebulaPresenter.inc"

struct Frames {
    std::atomic_bool failed{false}, ended{false};
    std::mutex mutex;
    std::shared_ptr<const Frame> latest;
    std::function<void()> notify;
    // Only the serialized VideoTarget callback touches these slots. WebCore
    // and Skia may retain a published frame across several display ticks.
    Presenter presenter;
    std::atomic<uint64_t> serial{0};
    HardwareFrames hardware;
    std::mutex capture;
    std::unique_ptr<VideoTarget> fallback;

    template<typename Consumer>
    void present(const Media::Playback::MediaPlayer& player, Consumer&&) {
        std::lock_guard guard(capture);
        if (!fallback) {
            auto session = player.PlaybackSession();
            auto w = session.NaturalVideoWidth(), h = session.NaturalVideoHeight();
            if (!w || !h) return;
            try {
                if (auto gpu = hardware.produce(player, w, h)) {
                    static std::atomic<unsigned> exports { 0 };
                    traceFrame("FFmpeg export\n", exports);
                    gpu->serial = ++serial;
                    publish(std::move(gpu));
                    return;
                }
            } catch (...) { }
            static std::atomic<unsigned> fallbacks { 0 };
            traceFrame("Raster fallback\n", fallbacks);
            fallback = std::make_unique<VideoTarget>();
        }
        fallback->present(player, [this](auto const& surface, auto w, auto h) { receive(surface, w, h); });
    }

    // Submit while the WinRT surface is valid. Wait for D3D11 on a dedicated
    // thread, retaining only the newest queued copy under back pressure.
    std::condition_variable ready;
    std::shared_ptr<Presenter::Slot> pending;
    bool stop = false;
    std::thread worker;
    ~Frames() {
        {
            std::lock_guard guard(mutex);
            stop = true;
        }
        ready.notify_one();
        if (worker.joinable()) worker.join();
    }

    void receive(const Surface& surface, uint32_t width, uint32_t height) {
        auto slot = presenter.submit(surface, width, height, ++serial);
        if (!slot) return;
        if (!worker.joinable())
            worker = std::thread([this] {
                try {
                    for (;;) {
                        std::unique_lock guard(mutex);
                        ready.wait(guard, [this] { return stop || pending; });
                        if (stop) return;
                        auto next = std::move(pending);
                        guard.unlock();
                        publish(Presenter::read(next));
                    }
                } catch (...) { failed = true; }
            });
        {
            std::lock_guard guard(mutex);
            pending = std::move(slot);
        }
        ready.notify_one();
    }

    void publish(std::shared_ptr<const Frame> frame) {
        std::function<void()> callback;
        {
            std::lock_guard guard(mutex);
            latest = std::move(frame);
            callback = notify;
        }
        if (callback) callback();
    }
};

// Audio position drives A/V sync when an audio track exists. Video-only MSE
// sessions have no Windows timeline, so a monotonic clock advances the frames.
struct PlaybackClock {
    Media::Playback::MediaPlaybackSession session{nullptr};
    mutable std::mutex lock;
    bool wall = false, playing = false;
    double base = 0, rate = 1;
    std::chrono::steady_clock::time_point anchor{};
    explicit PlaybackClock(Media::Playback::MediaPlaybackSession s) : session(std::move(s)) { }
    double positionLocked() const {
        if (!wall) {
            try { return session ? session.Position().count() / 1e7 : 0.0; } catch (...) { return 0.0; }
        }
        if (!playing) return base;
        double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - anchor).count() * rate;
        return base + elapsed;
    }
    double position() const {
        std::lock_guard guard(lock);
        return positionLocked();
    }
    bool isWall() const { std::lock_guard guard(lock); return wall; }
    void setWall(bool on) {
        std::lock_guard guard(lock);
        if (wall == on) return;
        base = positionLocked();
        anchor = std::chrono::steady_clock::now();
        wall = on;
    }
    void play(bool value) {
        std::lock_guard guard(lock);
        base = positionLocked();
        anchor = std::chrono::steady_clock::now();
        playing = value;
    }
    void seek(double time) {
        std::lock_guard guard(lock);
        base = time;
        anchor = std::chrono::steady_clock::now();
    }
    void setRate(double value) {
        std::lock_guard guard(lock);
        base = positionLocked();
        anchor = std::chrono::steady_clock::now();
        rate = value;
    }
};

#include "NebulaDecoder.inc"

class PlaybackSession final : public Session {
    std::shared_ptr<Frames> frames = std::make_shared<Frames>();
    MseStreamSource mse{nullptr};
    VideoPipeline pipeline;
    Media::Playback::MediaPlayer player;
    std::shared_ptr<PlaybackClock> clock;
    std::shared_ptr<VideoStream> decoder;
    std::atomic<int> nativeBuffers{0};
    std::atomic<double> durationValue{0};
    using Adaptive = Media::Streaming::Adaptive::AdaptiveMediaSource;
    winrt::Windows::Foundation::IAsyncOperation<Media::Streaming::Adaptive::AdaptiveMediaSourceCreationResult> loading{nullptr};
public:
    explicit PlaybackSession(const char* url)
        : pipeline(frames, [](auto const&, auto, auto) { },
            [f=frames](auto) { f->failed = true; })
        , player(pipeline.playback())
        , clock(std::make_shared<PlaybackClock>(player.PlaybackSession())) {
        player.MediaFailed([f=frames](auto&&,auto&&){ f->failed = true; });
        player.MediaEnded([f=frames](auto&&,auto&&){ f->ended = true; });
        player.AutoPlay(false);
        if (url)
            loading = Adaptive::CreateFromUriAsync(winrt::Windows::Foundation::Uri(winrt::to_hstring(url)));
        else {
            mse = MseStreamSource();
            pipeline.open(mse);
        }
    }
    ~PlaybackSession() final {
        // SourceBuffer can outlive the player. Join while its audio clock is valid.
        if (decoder) decoder->close();
    }
    void onFrame(std::function<void()> callback) noexcept final {
        std::lock_guard guard(frames->mutex);
        frames->notify = std::move(callback);
    }
    Snapshot snapshot() noexcept final {
        Snapshot state;
        try {
            if (loading) {
                if (loading.Status() == winrt::Windows::Foundation::AsyncStatus::Started) return state;
                auto result = loading.GetResults();
                loading = nullptr;
                if (!result.MediaSource()) frames->failed = true;
                else pipeline.open(result.MediaSource());
            }
            // EndOfStream closes appends, but buffered samples can still be played.
            state.open = !mse || mse.ReadyState() != MseReadyState::Closed;
            auto session = player.PlaybackSession();
            state.position = clock->position();
            state.duration = session.NaturalDuration().count()/1e7;
            if (!std::isfinite(state.duration) || state.duration <= 0)
                state.duration = durationValue.load();
            if (clock->isWall() && state.duration > 0 && state.position >= state.duration)
                frames->ended = true;
            state.failed = frames->failed;
            state.ended = frames->ended;
            std::lock_guard guard(frames->mutex);
            state.frame = frames->latest;
        } catch (...) { state.failed = true; }
        return state;
    }
    std::unique_ptr<Track> add(const char* mime) noexcept final {
        try {
            if (mse && supportsFFmpeg(mime)) {
                if (decoder) return {};
                if (nativeBuffers.load() == 0) clock->setWall(true);
                auto c = clock;
                decoder = std::make_shared<VideoStream>(frames, [c] { return c->position(); }, mime);
                return std::make_unique<VideoBuffer>(decoder);
            }
            if (mse) {
                ++nativeBuffers;
                clock->setWall(false);
                return std::make_unique<Buffer>(mse, mse.AddSourceBuffer(winrt::to_hstring(mime)));
            }
        } catch (...) { }
        return {};
    }
    void play(bool playing) noexcept final {
        clock->play(playing);
        try { if (playing) player.Play(); else player.Pause(); }
        catch (...) { if (nativeBuffers.load() > 0) frames->failed = true; }
    }
    void finish() noexcept final {
        if (decoder) decoder->finish();
        try { if (mse) mse.EndOfStream(MseEndOfStreamStatus::Success); } catch (...) { if (nativeBuffers.load() > 0) frames->failed = true; }
    }
    void seek(double time) noexcept final {
        if (decoder) decoder->seek(time);
        clock->seek(time);
        try { frames->ended = false; player.PlaybackSession().Position(ticks(time)); }
        catch (...) { if (nativeBuffers.load() > 0) frames->failed = true; }
    }
    void duration(double seconds) noexcept final {
        if (std::isfinite(seconds) && seconds > 0) durationValue.store(seconds);
        try { if (mse && std::isfinite(seconds)) mse.Duration(ticks(seconds)); } catch (...) { }
    }
    void volume(double level, bool muted) noexcept final {
        try { player.IsMuted(muted); player.Volume(level); } catch (...) { }
    }
    void rate(double value) noexcept final {
        clock->setRate(value);
        try { player.PlaybackSession().PlaybackRate(value); } catch (...) { }
    }
};
std::shared_ptr<Session> Session::create(const char* url) noexcept {
    try { return std::make_shared<PlaybackSession>(url); } catch (...) { return {}; }
}
bool supportsNativeAudio(const char* mime) noexcept {
    if (!mime || !*mime) return false;
    try {
        std::string_view view(mime);
        if (!view.starts_with("audio/mp4") && !view.starts_with("audio/webm"))
            return false;
        return MseStreamSource::IsContentTypeSupported(winrt::to_hstring(mime));
    } catch (...) {
        return false;
    }
}
}
