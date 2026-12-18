// Finite audio files fetched by WebCore. No FFmpeg URL or protocol access.
std::vector<uint8_t> decodeAudio(std::span<const uint8_t> bytes) noexcept
{
    try {
        if (bytes.size() < 4 || bytes.size() > 32 * 1024 * 1024) return {};
        auto* format = av_find_input_format(!memcmp(bytes.data(), "OggS", 4) ? "ogg" : "flac");
        if (!format || (memcmp(bytes.data(), "OggS", 4) && memcmp(bytes.data(), "fLaC", 4))) return {};
        struct Resources {
            AVFormatContext* fmt = avformat_alloc_context();
            AVIOContext* io = nullptr;
            AVCodecContext* codec = nullptr;
            AVFrame* frame = av_frame_alloc();
            AVPacket* packet = av_packet_alloc();
            SwrContext* swr = nullptr;
            ~Resources() {
                swr_free(&swr);
                av_packet_free(&packet);
                av_frame_free(&frame);
                avcodec_free_context(&codec);
                avformat_close_input(&fmt);
                if (io) av_freep(&io->buffer);
                avio_context_free(&io);
            }
        } r;
        if (!r.fmt || !r.frame || !r.packet) return {};
        auto* buffer = static_cast<uint8_t*>(av_malloc(32768));
        if (!buffer) return {};
        r.io = avio_alloc_context(buffer,32768,0,&bytes,[](void* ptr,uint8_t* dest,int size){
            auto& data = *static_cast<std::span<const uint8_t>*>(ptr);
            if (data.empty()) return AVERROR_EOF;
            auto n = std::min<size_t>(size,data.size());
            memcpy(dest,data.data(),n);
            data = data.subspan(n);
            return static_cast<int>(n);
        },nullptr,nullptr);
        if (!r.io) { av_free(buffer); return {}; }
        r.fmt->pb = r.io;
        r.fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        r.fmt->max_streams = 1;
        if (avformat_open_input(&r.fmt,nullptr,format,nullptr)<0 || r.fmt->nb_streams != 1) return {};
        auto* params = r.fmt->streams[0]->codecpar;
        auto id = params->codec_id;
        if (id != AV_CODEC_ID_OPUS && id != AV_CODEC_ID_VORBIS && id != AV_CODEC_ID_FLAC) return {};
        auto* decoder = avcodec_find_decoder(id);
        if (!decoder || !(r.codec = avcodec_alloc_context3(decoder))
            || avcodec_parameters_to_context(r.codec,params)<0 || avcodec_open2(r.codec,decoder,nullptr)<0) return {};
        std::vector<uint8_t> wav(44);
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        int rate = 0, inputFormat = -1;
        AVChannelLayout inputLayout{};
        struct Cleanup { AVChannelLayout* l; ~Cleanup(){ av_channel_layout_uninit(l); } } cleanup{&inputLayout};
        auto convert = [&](AVFrame* f) {
            int n = f ? f->nb_samples : 0;
            int capacity = swr_get_out_samples(r.swr,n);
            auto pos = wav.size();
            if (capacity<0 || pos+4ull*capacity > 128ull*1024*1024) return false;
            wav.resize(pos+4ull*capacity);
            uint8_t* dest = wav.data()+pos;
            int written = swr_convert(r.swr,&dest,capacity,f ? const_cast<const uint8_t**>(f->extended_data) : nullptr,n);
            if (written < 0) return false;
            wav.resize(pos+4ull*written);
            return true;
        };
        for (;;) {
            int result = av_read_frame(r.fmt,r.packet);
            bool end = result == AVERROR_EOF;
            if (result < 0 && !end) return {};
            if (avcodec_send_packet(r.codec,end ? nullptr : r.packet)<0) return {};
            av_packet_unref(r.packet);
            auto* f = r.frame;
            while ((result = avcodec_receive_frame(r.codec,f)) >= 0) {
                if (!r.swr) {
                    rate = f->sample_rate;
                    inputFormat = f->format;
                    if (rate < 8000 || rate > 384000 || f->ch_layout.nb_channels > 8 ||
                        av_channel_layout_copy(&inputLayout,&f->ch_layout)<0 ||
                        swr_alloc_set_opts2(&r.swr,&stereo,AV_SAMPLE_FMT_S16,48000,&inputLayout,
                            static_cast<AVSampleFormat>(inputFormat),rate,0,nullptr)<0 || swr_init(r.swr)<0) return {};
                }
                if (rate != f->sample_rate || inputFormat != f->format ||
                    av_channel_layout_compare(&inputLayout,&f->ch_layout) || !convert(f)) return {};
                av_frame_unref(f);
            }
            if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) return {};
            if (end) break;
        }
        if (!r.swr || !convert(nullptr) || wav.size() <= 44) return {};
        auto put = [&](int at,uint32_t value){ memcpy(wav.data()+at,&value,4); };
        memcpy(wav.data(),"RIFF",4); put(4,static_cast<uint32_t>(wav.size()-8));
        memcpy(wav.data()+8,"WAVEfmt ",8); put(16,16); put(20,0x00020001);
        put(24,48000); put(28,192000); put(32,0x00100004);
        memcpy(wav.data()+36,"data",4); put(40,static_cast<uint32_t>(wav.size()-44));
        return wav;
    } catch (...) { return {}; }
}
