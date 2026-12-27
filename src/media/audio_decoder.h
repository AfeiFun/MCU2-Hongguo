#pragma once

#include <cstdint>
#include <vector>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwrContext;

namespace hg {

class AudioDecoder {
public:
    static constexpr int kOutRate = 48000;
    static constexpr int kOutChannels = 2;

    AudioDecoder();
    ~AudioDecoder();

    bool open(const std::vector<uint8_t>& asc_extradata, int fallback_rate, int fallback_channels);
    void flush();
    void close();

    // Decode one raw AAC frame into 48kHz stereo S16LE interleaved PCM samples.
    bool decode(const uint8_t* data, size_t size, std::vector<int16_t>& out_pcm);

private:
    AVCodecContext* ctx_ = nullptr;
    AVFrame* frame_ = nullptr;
    AVPacket* pkt_ = nullptr;
    SwrContext* swr_ = nullptr;
    int swr_in_rate_ = 0;
    int swr_in_ch_ = 0;
    int swr_in_fmt_ = -1;
};

} // namespace hg
