#include "media/audio_decoder.h"
#include "common/log.h"

#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace hg {

namespace {
constexpr const char* kTag = "adec";
} // namespace

AudioDecoder::AudioDecoder() = default;

AudioDecoder::~AudioDecoder() {
    close();
}

void AudioDecoder::close() {
    if (swr_) { swr_free(&swr_); swr_ = nullptr; }
    if (pkt_) { av_packet_free(&pkt_); pkt_ = nullptr; }
    if (frame_) { av_frame_free(&frame_); frame_ = nullptr; }
    if (ctx_) { avcodec_free_context(&ctx_); ctx_ = nullptr; }
    swr_in_rate_ = 0;
    swr_in_ch_ = 0;
    swr_in_fmt_ = -1;
}

void AudioDecoder::flush() {
    if (ctx_) avcodec_flush_buffers(ctx_);
}

bool AudioDecoder::open(const std::vector<uint8_t>& asc_extradata, int fallback_rate, int fallback_channels) {
    close();
    const AVCodec* dec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    if (!dec) {
        HG_LOGE(kTag, "AAC decoder not found");
        return false;
    }
    ctx_ = avcodec_alloc_context3(dec);
    if (!ctx_) return false;

    ctx_->sample_rate = fallback_rate > 0 ? fallback_rate : 44100;
#if LIBAVUTIL_VERSION_MAJOR >= 57
    av_channel_layout_default(&ctx_->ch_layout, fallback_channels > 0 ? fallback_channels : 2);
#else
    ctx_->channels = fallback_channels > 0 ? fallback_channels : 2;
    ctx_->channel_layout = av_get_default_channel_layout(ctx_->channels);
#endif

    if (!asc_extradata.empty()) {
        ctx_->extradata = static_cast<uint8_t*>(
            av_mallocz(asc_extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!ctx_->extradata) { close(); return false; }
        std::memcpy(ctx_->extradata, asc_extradata.data(), asc_extradata.size());
        ctx_->extradata_size = static_cast<int>(asc_extradata.size());
    }

    if (avcodec_open2(ctx_, dec, nullptr) < 0) {
        HG_LOGE(kTag, "avcodec_open2(AAC) failed");
        close();
        return false;
    }
    frame_ = av_frame_alloc();
    pkt_ = av_packet_alloc();
    if (!frame_ || !pkt_) {
        close();
        return false;
    }
    return true;
}

bool AudioDecoder::decode(const uint8_t* data, size_t size, std::vector<int16_t>& out_pcm) {
    out_pcm.clear();
    if (!ctx_ || !pkt_ || !data || size == 0) return false;

    av_packet_unref(pkt_);
    if (av_new_packet(pkt_, static_cast<int>(size)) < 0) return false;
    std::memcpy(pkt_->data, data, size);
    int rc = avcodec_send_packet(ctx_, pkt_);
    av_packet_unref(pkt_);
    if (rc < 0 && rc != AVERROR(EAGAIN)) return false;

    while (true) {
        rc = avcodec_receive_frame(ctx_, frame_);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) break;
        if (rc < 0) return false;

#if LIBAVUTIL_VERSION_MAJOR >= 57
        int in_ch = frame_->ch_layout.nb_channels;
#else
        int in_ch = frame_->channels;
#endif
        int in_rate = frame_->sample_rate > 0 ? frame_->sample_rate : ctx_->sample_rate;
        int in_fmt = frame_->format;

        if (!swr_ || swr_in_rate_ != in_rate || swr_in_ch_ != in_ch || swr_in_fmt_ != in_fmt) {
            if (swr_) swr_free(&swr_);
#if LIBAVUTIL_VERSION_MAJOR >= 57
            AVChannelLayout out_layout;
            av_channel_layout_default(&out_layout, kOutChannels);
            AVChannelLayout in_layout;
            if (frame_->ch_layout.nb_channels > 0) {
                av_channel_layout_copy(&in_layout, &frame_->ch_layout);
            } else {
                av_channel_layout_default(&in_layout, in_ch > 0 ? in_ch : 2);
            }
            int sret = swr_alloc_set_opts2(&swr_, &out_layout, AV_SAMPLE_FMT_S16, kOutRate,
                                           &in_layout, static_cast<AVSampleFormat>(in_fmt), in_rate, 0, nullptr);
            av_channel_layout_uninit(&out_layout);
            av_channel_layout_uninit(&in_layout);
            if (sret < 0 || !swr_ || swr_init(swr_) < 0) {
                if (swr_) swr_free(&swr_);
                av_frame_unref(frame_);
                return false;
            }
#else
            swr_ = swr_alloc_set_opts(nullptr, AV_CH_LAYOUT_STEREO, AV_SAMPLE_FMT_S16, kOutRate,
                                      av_get_default_channel_layout(in_ch > 0 ? in_ch : 2),
                                      static_cast<AVSampleFormat>(in_fmt), in_rate, 0, nullptr);
            if (!swr_ || swr_init(swr_) < 0) {
                if (swr_) swr_free(&swr_);
                av_frame_unref(frame_);
                return false;
            }
#endif
            swr_in_rate_ = in_rate;
            swr_in_ch_ = in_ch;
            swr_in_fmt_ = in_fmt;
        }

        int dst_samples = static_cast<int>(av_rescale_rnd(
            swr_get_delay(swr_, in_rate) + frame_->nb_samples, kOutRate, in_rate, AV_ROUND_UP));
        size_t prev_sz = out_pcm.size();
        out_pcm.resize(prev_sz + static_cast<size_t>(dst_samples) * kOutChannels);
        uint8_t* out_ptr[1] = {reinterpret_cast<uint8_t*>(out_pcm.data() + prev_sz)};
        int got = swr_convert(swr_, out_ptr, dst_samples,
                              const_cast<const uint8_t**>(frame_->extended_data), frame_->nb_samples);
        if (got > 0) {
            out_pcm.resize(prev_sz + static_cast<size_t>(got) * kOutChannels);
        } else {
            out_pcm.resize(prev_sz);
        }
        av_frame_unref(frame_);
    }
    return true;
}

} // namespace hg
