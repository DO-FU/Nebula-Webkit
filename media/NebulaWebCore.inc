#if ENABLE(MEDIA_SOURCE) && USE(MEDIA_FOUNDATION)
#include "AudioTrackPrivate.h"
#include "ColorSpace.h"
#include "GraphicsContext.h"
#include "Logging.h"
#include "MediaDescription.h"
#include "MediaPlayerPrivate.h"
#include "MediaSourcePrivate.h"
#include "MediaSourcePrivateClient.h"
#include "NativeImage.h"
#include "NebulaBridge.h"
#include "NebulaLayer.h"
#include "NebulaFrameClock.h"
#include "SharedBuffer.h"
#include "SourceBufferPrivate.h"
#include "Timer.h"
#include "VideoTrackPrivate.h"
#include <skia/core/SkImage.h>
#include <skia/core/SkData.h>
#include <wtf/MainThread.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebCore {
namespace {
class Description final : public MediaDescription {
public:
    Description(String codec, bool video) : MediaDescription(WTF::move(codec)), m_video(video) { }
    bool isVideo() const final { return m_video; }
    bool isAudio() const final { return !m_video; }
    bool isText() const final { return false; }
private:
    bool m_video;
};

template<class Base> class Track final : public Base {
public:
    explicit Track(TrackID id) : m_id(id) { }
    TrackID id() const final { return m_id; }
private:
    TrackID m_id;
};

static bool isAvcCodec(StringView s)
{
    return s.startsWithIgnoringASCIICase("avc1."_s) || s.startsWithIgnoringASCIICase("avc3."_s);
}

static bool isAacCodec(StringView s)
{
    return s.startsWithIgnoringASCIICase("mp4a."_s);
}

static bool supportsSegment(const MIMEType& type)
{
    auto mime = makeUTF8CString(type.serialize());
    const char* mimeUtf8 = reinterpret_cast<const char*>(mime.data());
    auto codecs = type.codecs();
    if (codecs.size() == 1 && Nebula::supportsFFmpeg(mimeUtf8))
        return true;
    if (type.essence() == "audio/mp4"_s || type.essence() == "audio/webm"_s)
        return codecs.size() <= 1 && Nebula::supportsNativeAudio(mimeUtf8);
    bool video = type.essence() == "video/mp4"_s;
    if (!video)
        return false;
    if (codecs.isEmpty())
        return true;
    if (codecs.size() == 1)
        return isAvcCodec(codecs[0]);
    if (codecs.size() == 2)
        return (isAvcCodec(codecs[0]) && isAacCodec(codecs[1])) || (isAacCodec(codecs[0]) && isAvcCodec(codecs[1]));
    return false;
}

class NativeBuffer final : public SourceBufferPrivate {
public:
    NativeBuffer(MediaSourcePrivate& owner, std::unique_ptr<Nebula::Track>&& track, const MIMEType& type, TrackID vidId, TrackID audId)
        : SourceBufferPrivate(owner), m_track(WTF::move(track)), m_timer(*this, &NativeBuffer::check)
        , m_id(vidId), m_audioId(audId)
    {
        auto codecs = type.codecs();
        bool isVidType = type.essence().startsWith("video/"_s);
        if (codecs.isEmpty()) {
            m_hasVideo = isVidType;
            m_hasAudio = !isVidType;
            m_videoCodec = "avc1"_s;
            m_audioCodec = "mp4a"_s;
            return;
        }
        for (const auto& c : codecs) {
            if (isAacCodec(c) || c == "opus"_s || c == "vorbis"_s) {
                m_hasAudio = true;
                m_audioCodec = c;
            } else {
                m_hasVideo = true;
                m_videoCodec = c;
            }
        }
        if (!m_hasVideo && !m_hasAudio) {
            m_hasVideo = isVidType;
            m_hasAudio = !isVidType;
            m_videoCodec = codecs[0];
            m_audioCodec = codecs[0];
        }
    }
    constexpr MediaPlatformType platformType() const final { return MediaPlatformType::Nebula; }
    Vector<PlatformTimeRanges> trackBuffersRanges() const final { return { m_ranges }; }
    Ref<MediaPromise> appendInternal(Ref<SharedBuffer>&& bytes) final
    {
        auto [start, end] = appendWindow();
        if (m_pending || !m_track->append(bytes->span(), timestampOffset().toDouble(), start.toDouble(), end.toDouble()))
            return MediaPromise::createAndReject(PlatformMediaError::AppendError);
        return wait(false);
    }
    Ref<MediaPromise> removeCodedFrames(const MediaTime& start, const MediaTime& end, const MediaTime&) final
    {
        if (m_pending || !m_track->remove(start.toDouble(), end.toDouble()))
            return MediaPromise::createAndReject(PlatformMediaError::AppendError);
        return wait(true);
    }
    void resetParserStateInternal() final { m_track->abort(); }
#if !RELEASE_LOG_DISABLED
    const Logger& logger() const final { return emptyLogger(); }
    ASCIILiteral logClassName() const final { return "NebulaSourceBuffer"_s; }
    WTFLogChannel& logChannel() const final { return LogMediaSource; }
    uint64_t logIdentifier() const final { return m_id; }
    const Logger& sourceBufferLogger() const final { return logger(); }
    uint64_t sourceBufferLogIdentifier() final { return m_id; }
#endif
private:
    Ref<MediaPromise> wait(bool removing)
    {
        m_removing = removing;
        m_pending.emplace(PlatformMediaError::Cancelled);
        m_deadline = MonotonicTime::now() + 15_s;
        m_timer.startOneShot(1_ms);
        return *m_pending;
    }
    void check()
    {
        Ref protectedThis { *this };
        std::vector<Nebula::Range> ranges;
        auto status = m_track->poll(ranges);
        if (status == Nebula::Track::Status::Pending && MonotonicTime::now() < m_deadline) {
            m_timer.startOneShot(4_ms);
            return;
        }
        auto pending = std::exchange(m_pending, std::nullopt);
        if (status != Nebula::Track::Status::Complete) {
            m_track->abort();
            pending->reject(PlatformMediaError::AppendError);
            return;
        }
        m_ranges = { };
        for (auto r : ranges)
            m_ranges.add(MediaTime::createWithDouble(r.start), MediaTime::createWithDouble(r.end));
        if (m_removing) {
            if (RefPtr source = m_mediaSource.get())
                source->trackBufferedChanged(*this, trackBuffersRanges());
            if (RefPtr receiver = client()) {
                receiver->sourceBufferPrivateBufferedChanged(trackBuffersRanges())->chainTo(WTF::move(*pending));
                return;
            }
        } else if (!m_initialized) {
            InitializationSegment segment;
            segment.duration = MediaTime::positiveInfiniteTime();
            if (RefPtr source = m_mediaSource.get(); source && source->duration().isValid())
                segment.duration = source->duration();
            if (m_hasVideo) {
                auto vDesc = adoptRef(*new Description(m_videoCodec, true));
                segment.videoTracks.append(InitializationSegment::VideoTrackInformation { vDesc.copyRef(), adoptRef(*new Track<VideoTrackPrivate>(m_id)) });
            }
            if (m_hasAudio) {
                auto aDesc = adoptRef(*new Description(m_audioCodec, false));
                segment.audioTracks.append(InitializationSegment::AudioTrackInformation { aDesc.copyRef(), adoptRef(*new Track<AudioTrackPrivate>(m_audioId)) });
            }
            m_initialized = true;
            didReceiveInitializationSegment(WTF::move(segment));
        }
        pending->resolve();
    }
    std::unique_ptr<Nebula::Track> m_track;
    Timer m_timer;
    MonotonicTime m_deadline;
    std::optional<MediaPromise::AutoRejectProducer> m_pending;
    bool m_hasVideo { false }, m_hasAudio { false }, m_initialized { false }, m_removing { false };
    TrackID m_id, m_audioId;
    String m_videoCodec, m_audioCodec;
    PlatformTimeRanges m_ranges;
};

class Player;
class Source final : public MediaSourcePrivate {
public:
    Source(MediaSourcePrivateClient& client, Player&, std::shared_ptr<Nebula::Session>);
    RefPtr<MediaPlayerPrivateInterface> player() const final;
    void setPlayer(MediaPlayerPrivateInterface*) final;
    constexpr MediaPlatformType platformType() const final { return MediaPlatformType::Nebula; }
    void notifyActiveSourceBuffersChanged() final { }
    AddStatus addSourceBuffer(const MIMEType& type, const MediaSourceConfiguration&, RefPtr<SourceBufferPrivate>& result) final
    {
        if (!supportsSegment(type))
            return AddStatus::NotSupported;
        auto track = session->add(reinterpret_cast<const char*>(makeUTF8CString(type.serialize()).data()));
        if (!track)
            return AddStatus::NotSupported;
        auto vidId = ++m_id;
        auto audId = ++m_id;
        result = adoptRef(*new NativeBuffer(*this, WTF::move(track), type, vidId, audId));
        {
            Locker locker { m_lock };
            m_sourceBuffers.append(result);
        }
        result->setMediaSourceDuration(duration());
        return AddStatus::Ok;
    }
    void durationChanged(const MediaTime& value) final
    {
        MediaSourcePrivate::durationChanged(value);
        session->duration(value.toDouble());
    }
    void markEndOfStream(EndOfStreamStatus status) final
    {
        MediaSourcePrivate::markEndOfStream(status);
        if (status == EndOfStreamStatus::NoError)
            session->finish();
    }
    std::shared_ptr<Nebula::Session> session;
private:
    WeakPtr<Player> m_player;
    TrackID m_id { 0 };
};
class Player final : public MediaPlayerPrivateInterface, public RefCounted<Player>, public CanMakeWeakPtr<Player> {
    using Network = MediaPlayer::NetworkState;
    using Ready = MediaPlayer::ReadyState;
public:
    explicit Player(MediaPlayer& owner) : m_owner(owner), m_timer(*this, &Player::tick), m_presentTimer(*this, &Player::advanceFrame) { }
    void ref() const final { RefCounted::ref(); }
    void deref() const final { RefCounted::deref(); }
    constexpr MediaPlayerType mediaPlayerType() const final { return MediaPlayerType::Nebula; }
    void load(const URL&, const LoadOptions&, MediaSourcePrivateClient& client) final
    {
        cancelLoad();
        if (auto prior = client.mediaSourcePrivate()) {
            if (prior->platformType() != MediaPlatformType::Nebula)
                return fail();
            m_source = static_cast<Source*>(prior.get());
            m_source->setPlayer(this);
            m_session = m_source->session;
            client.reOpen();
        } else {
            m_session = Nebula::Session::create();
            if (!m_session)
                return fail();
            m_waiting = &client;
        }
        start();
    }
    void load(const String& url) final
    {
        cancelLoad();
        URL address { url };
        if (!address.protocolIsInHTTPFamily() || address.hasCredentials())
            return fail();
        m_session = Nebula::Session::create(reinterpret_cast<const char*>(makeUTF8CString(url).data()));
        if (!m_session)
            return fail();
        start();
    }
    bool supportsAcceleratedRendering() const final
    {
        return m_snapshot.frame && m_snapshot.frame->sharedTexture;
    }
    PlatformLayer* platformLayer() final { return supportsAcceleratedRendering() ? &m_layer : nullptr; }
    void cancelLoad() final
    {
        m_layer.update(nullptr);
        m_timer.stop();
        m_presentTimer.stop();
        m_waiting = nullptr;
        if (m_source)
            m_source->setPlayer(nullptr);
        m_source = nullptr;
        if (m_session)
            m_session->play(false);
        m_session.reset();
        m_snapshot = { };
        m_presenting.reset();
        m_clock.reset();
        m_metrics = { };
        m_image = nullptr;
        m_network = Network::Empty;
        m_paused = true;
    }
    void play() final { m_paused = false; if (m_session && m_snapshot.open) m_session->play(true); }
    void pause() final { m_paused = true; if (m_session) m_session->play(false); }
    void setMuted(bool muted) final { m_muted = muted; if (m_session) m_session->volume(m_volume, muted); }
    void setVolume(float volume) final { m_volume = volume; if (m_session) m_session->volume(volume, m_muted); }
    void setRate(float value) final { m_rate = value; if (m_session) m_session->rate(value); }
    double rate() const final { return m_rate; }
    std::optional<bool> isCrossOrigin(const SecurityOrigin&) const final { return !m_source; }
    bool paused() const final { return m_paused; }
    bool hasAudio() const final { return m_source ? m_source->hasAudio() : m_snapshot.duration > 0; }
    bool hasVideo() const final { return m_source ? m_source->hasVideo() : !!m_snapshot.frame; }
    void setPageIsVisible(bool) final { }
    FloatSize naturalSize() const final
    {
        return m_snapshot.frame ? FloatSize(m_snapshot.frame->width, m_snapshot.frame->height) : FloatSize();
    }
    ColorSpace colorSpace() final { return ColorSpace::SRGB(); }
    MediaTime currentTime() const final { return MediaTime::createWithDouble(m_snapshot.position); }
    MediaTime duration() const final { return m_source ? m_source->duration() : MediaTime::createWithDouble(m_snapshot.duration); }
    MediaTime maxTimeSeekable() const final { return duration(); }
    Ref<MediaTimePromise> seekToTarget(const SeekTarget& target) final
    {
        if (!m_session)
            return MediaTimePromise::createAndReject(PlatformMediaError::Cancelled);
        m_clock.reset();
        m_presentTimer.stop();
        m_session->seek(target.time.toDouble());
        return MediaTimePromise::createAndResolve(target.time);
    }
    Network networkState() const final { return m_network; }
    Ready readyState() const final
    {
        if (m_source)
            return m_source->mediaPlayerReadyState();
        if (m_snapshot.frame)
            return Ready::HaveEnoughData;
        return m_snapshot.duration > 0 ? Ready::HaveMetadata : Ready::HaveNothing;
    }
    void readyStateFromMediaSourceChanged() final { if (RefPtr p = m_owner.get()) p->readyStateChanged(); }
    void characteristicsFromMediaSourceChanged() final { if (RefPtr p = m_owner.get()) p->characteristicChanged(); }
    void seekableRangesFromMediaSourceChanged() final { if (RefPtr p = m_owner.get()) p->seekableTimeRangesChanged(); }
    const PlatformTimeRanges& buffered() const final
    {
        if (m_source)
            m_buffered = m_source->buffered();
        return m_buffered;
    }
    bool didLoadingProgress() const final { return std::exchange(m_progress, false); }
    std::optional<VideoPlaybackQualityMetrics> videoPlaybackQualityMetrics() final { return m_metrics; }
    void paint(GraphicsContext& context, const FloatRect& rect) final
    {
        if (!m_presenting || m_presenting->sharedTexture)
            return;
        auto& frame = *m_presenting;
        if (!m_image) {
            auto info = SkImageInfo::Make(frame.width, frame.height, kBGRA_8888_SkColorType, kOpaque_SkAlphaType);
            // Pin the immutable frame while Skia holds the pixels, including deferred draws.
            using Pin = std::shared_ptr<const Nebula::Frame>;
            auto data = SkData::MakeWithProc(frame.pixels.data(), frame.pixels.size(),
                [](const void*, void* pin) { delete static_cast<Pin*>(pin); }, new Pin(m_presenting));
            auto image = SkImages::RasterFromData(info, WTF::move(data), frame.rowBytes);
            if (!image)
                return;
            m_image = NativeImage::create(WTF::move(image));
            ++m_metrics.displayCompositedVideoFrames;
        }
        context.drawNativeImage(*m_image, rect, FloatRect(0, 0, frame.width, frame.height));
        if (m_presenting != m_snapshot.frame && !m_presentTimer.isActive())
            m_presentTimer.startOneShot(0_s);
    }
private:
    // Finish a tiled paint before switching images. Keep at most one successor.
    void advanceFrame()
    {
        if (!m_session || !m_image || m_presenting == m_snapshot.frame)
            return;
        m_presentPosition = m_snapshot.position;
        m_presenting = m_snapshot.frame;
        m_presentSince = MonotonicTime::now();
        m_image = nullptr;
        if (RefPtr owner = m_owner.get())
            owner->repaint();
    }
    void start()
    {
        m_network = Network::Loading;
        m_session->volume(m_volume, m_muted);
        // Deliver frame notifications promptly. Coalesce when the web thread is busy.
        auto queued = std::make_shared<std::atomic_bool>(false);
        m_session->onFrame([queued, weak = WeakPtr { *this }, session = std::weak_ptr { m_session }] {
            if (queued->exchange(true))
                return;
            callOnMainThread([queued, weak, session] {
                queued->store(false);
                if (auto active = session.lock(); active && weak && weak->m_session == active)
                    weak->tick();
            });
        });
        // Continue observing initial load, audio-only playback and end of stream.
        m_timer.startRepeating(100_ms);
    }
    void fail()
    {
        m_timer.stop();
        m_presentTimer.stop();
        m_network = Network::FormatError;
        if (RefPtr owner = m_owner.get())
            owner->networkStateChanged();
    }
    void tick()
    {
        Ref protect { *this };
        RefPtr owner = m_owner.get();
        if (!owner)
            return cancelLoad();
        auto next = m_session->snapshot();
        if (next.failed)
            return fail();
        auto size = naturalSize();
        auto oldReady = readyState();
        auto oldDuration = m_snapshot.duration;
        bool firstOpen = !m_snapshot.open && next.open;
        bool ended = next.ended && !m_snapshot.ended;
        bool repaint = next.frame && next.frame != m_snapshot.frame;
        bool wasGPU = supportsAcceleratedRendering();
        if (repaint && next.frame->sharedTexture) {
            auto delta = next.frame->serial - (m_snapshot.frame ? m_snapshot.frame->serial : 0);
            m_metrics.totalVideoFrames += delta;
            m_metrics.droppedVideoFrames += delta - 1;
            m_layer.update(next.frame->sharedTexture.get());
            m_progress = true;
            repaint = false;
        } else if (repaint) {
            if (wasGPU)
                m_layer.update(nullptr);
            auto delta = next.frame->serial - (m_snapshot.frame ? m_snapshot.frame->serial : 0);
            m_metrics.totalVideoFrames += delta;
            m_metrics.droppedVideoFrames += delta - 1;
            if (m_presenting != m_snapshot.frame)
                ++m_metrics.droppedVideoFrames; // A pending successor was superseded.
            auto now = MonotonicTime::now();
            bool continuous = m_clock.observe(next.position, next.frame->serial);
            if (continuous && m_presenting && !m_image && !m_paused && !ended
                && m_clock.keepPending(m_presentPosition, next.position, (now - m_presentSince).seconds(), m_rate)) {
                // Keep the image already queued for this paint. The latest
                // snapshot becomes the successor without delaying the audio clock.
                repaint = false;
            } else {
                if (m_presenting && !m_image)
                    ++m_metrics.droppedVideoFrames;
                m_presentPosition = next.position;
                m_presenting = next.frame;
                m_presentSince = now;
                m_image = nullptr;
            }
            m_progress = true;
        }
        m_snapshot = WTF::move(next);
        if (wasGPU != supportsAcceleratedRendering())
            owner->renderingModeChanged();
        if (firstOpen && !m_paused)
            m_session->play(true);
        if (firstOpen && m_waiting) {
            RefPtr client = std::exchange(m_waiting, nullptr);
            m_source = adoptRef(*new Source(*client, *this, m_session));
            client->setPrivateAndOpen(Ref { *m_source });
            return;
        }
        if (size != naturalSize())
            owner->sizeChanged();
        if (!m_source && oldDuration != m_snapshot.duration)
            owner->durationChanged();
        if (oldReady != readyState())
            owner->readyStateChanged();
        if (repaint)
            owner->repaint();
        if (ended) {
            m_paused = true;
            owner->timeChanged();
        }
    }
    ThreadSafeWeakPtr<MediaPlayer> m_owner;
    Timer m_timer;
    Timer m_presentTimer;
    Nebula::FrameClock m_clock;
    double m_presentPosition { 0 };
    MonotonicTime m_presentSince;
    std::shared_ptr<const Nebula::Frame> m_presenting;
    RefPtr<Source> m_source;
    RefPtr<MediaSourcePrivateClient> m_waiting;
    std::shared_ptr<Nebula::Session> m_session;
    Nebula::Snapshot m_snapshot;
    NebulaLayer m_layer;
    RefPtr<NativeImage> m_image;
    VideoPlaybackQualityMetrics m_metrics { };
    mutable PlatformTimeRanges m_buffered;
    mutable bool m_progress { false };
    Network m_network { Network::Empty };
    bool m_paused { true }, m_muted { false };
    float m_volume { 1 }, m_rate { 1 };
};

Source::Source(MediaSourcePrivateClient& client, Player& player, std::shared_ptr<Nebula::Session> native)
    : MediaSourcePrivate(client), session(WTF::move(native)), m_player(player) { }
RefPtr<MediaPlayerPrivateInterface> Source::player() const { return m_player.get(); }
void Source::setPlayer(MediaPlayerPrivateInterface* player) { m_player = static_cast<Player*>(player); }

class Factory final : public MediaPlayerFactory {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(Factory);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(Factory);
    MediaPlayerEnums::MediaEngineIdentifier identifier() const final { return MediaPlayerEnums::MediaEngineIdentifier::MediaFoundation; }
    Ref<MediaPlayerPrivateInterface> createMediaEnginePlayer(MediaPlayer& player) const final { return adoptRef(*new Player(player)); }
    void getSupportedTypes(HashSet<String>& types) const final
    {
        types.add("application/vnd.apple.mpegurl"_s);
        types.add("application/x-mpegurl"_s);
    }
    MediaPlayer::SupportsType supportsTypeAndCodecs(const MediaEngineSupportParameters& p) const final
    {
        using Support = MediaPlayer::SupportsType;
        if (p.platformType == PlatformMediaDecodingType::MediaSource)
            return !p.type || supportsSegment(*p.type) ? Support::IsSupported : Support::IsNotSupported;
        if (p.type && (p.type->essence() == "application/vnd.apple.mpegurl"_s || p.type->essence() == "application/x-mpegurl"_s))
            return Support::IsSupported;
        return Support::IsNotSupported;
    }
};
} // namespace

void registerNebulaEngine(MediaEngineRegistrar registrar)
{
    registrar(makeUnique<Factory>());
}
}
#endif
