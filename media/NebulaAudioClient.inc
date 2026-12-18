// WebCore fetches the resource using the document media policy. Only bytes reach FFmpeg.
class NebulaAudioClient final : public PlatformMediaResourceClient {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(NebulaAudioClient);
public:
    using Reply = Function<void(std::vector<uint8_t>&&)>;
    explicit NebulaAudioClient(Reply&& reply) : m_reply(WTF::move(reply)) { }
    void dataReceived(PlatformMediaResource& resource, const SharedBuffer& buffer) final
    {
        if (!m_reply) return;
        if (buffer.size() > 32 * 1024 * 1024 - m_bytes.size()) {
            fail();
            resource.shutdown();
            return;
        }
        auto bytes = buffer.span();
        m_bytes.insert(m_bytes.end(), bytes.begin(), bytes.end());
    }
    void accessControlCheckFailed(PlatformMediaResource&, const ResourceError&) final { fail(); }
    void loadFailed(PlatformMediaResource&, const ResourceError&) final { fail(); }
    void loadFinished(PlatformMediaResource&, const NetworkLoadMetrics&) final
    {
        if (!m_reply) return;
        static NeverDestroyed<Ref<WorkQueue>> queue(WorkQueue::create("org.orionce.Audio"_s));
        queue.get()->dispatch([bytes = WTF::move(m_bytes), reply = WTF::move(m_reply)]() mutable {
            auto wave = Nebula::decodeAudio(bytes);
            callOnMainThread([wave = WTF::move(wave), reply = WTF::move(reply)]() mutable {
                reply(WTF::move(wave));
            });
        });
    }
private:
    void fail()
    {
        if (m_reply)
            callOnMainThread([reply = WTF::move(m_reply)]() mutable { reply({}); });
    }
    Reply m_reply;
    std::vector<uint8_t> m_bytes;
};

bool MediaPlayerPrivateMediaFoundation::loadAudioFile(const URL& address)
{
    auto player = m_player.get();
    if (!player) return false;
    auto loader = player->mediaResourceLoader();
    m_audioResource = loader->requestResource(ResourceRequest { URL { address } }, 0);
    if (!m_audioResource) return false;
    m_audioResource->setClient(adoptRef(*new NebulaAudioClient([weakThis = m_weakThis, generation = m_audioGeneration](std::vector<uint8_t>&& wave) {
        if (!weakThis || weakThis->m_audioGeneration != generation) return;
        if (wave.empty() || !weakThis->openWave(wave))
            weakThis->onNetworkStateChanged(MediaPlayer::NetworkState::FormatError);
    })));
    return true;
}

bool MediaPlayerPrivateMediaFoundation::openWave(std::span<const uint8_t> wave)
{
    auto stream = adoptCOM(SHCreateMemStream(wave.data(), static_cast<UINT>(wave.size())));
    COMPtr<IMFByteStream> input;
    COMPtr<IMFSourceResolver> resolver;
    if (!stream || FAILED(MFCreateMFByteStreamOnStream(stream.get(), &input)) || FAILED(MFCreateSourceResolver(&resolver)))
        return false;
    auto callback = adoptCOM(new AsyncCallback([weakThis = m_weakThis, generation = m_audioGeneration, resolver](IMFAsyncResult* result) {
        MF_OBJECT_TYPE type;
        COMPtr<IUnknown> object;
        COMPtr<IMFMediaSource> source;
        if (SUCCEEDED(resolver->EndCreateObjectFromByteStream(result, &type, &object)) && object)
            object->QueryInterface(IID_PPV_ARGS(&source));
        callOnMainThread([weakThis, generation, source = WTF::move(source)]() mutable {
            if (!weakThis || weakThis->m_audioGeneration != generation) return;
            if (source) weakThis->onCreatedMediaSource(WTF::move(source), true);
            else weakThis->onNetworkStateChanged(MediaPlayer::NetworkState::FormatError);
        });
    }));
    return SUCCEEDED(resolver->BeginCreateObjectFromByteStream(input.get(), L"audio.wav", MF_RESOLUTION_MEDIASOURCE, nullptr, nullptr, callback.get(), nullptr));
}
