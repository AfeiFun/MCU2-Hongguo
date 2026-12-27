#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hg {

enum class VideoCodec { Unknown, H264, H265 };

struct Mp4Track {
    bool present = false;
    uint32_t timescale = 1000;
    double duration_sec = 0.0;

    // Video fields
    VideoCodec video_codec = VideoCodec::Unknown;
    int width = 0;
    int height = 0;
    int nalu_length_size = 4;

    // Audio fields
    int sample_rate = 48000;
    int channels = 2;

    // Raw codec config (avcC / hvcC for video, AudioSpecificConfig for audio)
    std::vector<uint8_t> extradata;

    struct Sample {
        uint64_t offset = 0;
        uint32_t size = 0;
        int64_t dts = 0;
        int64_t pts = 0;
        bool is_sync = false;
        bool encrypted = false;
        uint8_t iv[16] = {};
        uint8_t iv_size = 0;
    };
    std::vector<Sample> samples;
};

class Mp4Demuxer {
public:
    // Parse MP4 buffer (keeps a non-owning pointer to data; caller keeps buffer alive).
    // If cenc_key_hex is 32 hex chars, enables on-the-fly AES-128-CTR decryption.
    bool parse(const uint8_t* data, size_t size, const std::string& cenc_key_hex, std::string& err);

    const Mp4Track& video() const { return video_; }
    const Mp4Track& audio() const { return audio_; }
    double duration_sec() const { return duration_sec_; }
    bool has_cenc_key() const { return has_key_; }

    // Read & decrypt (if encrypted) a single sample into out.
    bool read_sample(const Mp4Track& track, size_t index, std::vector<uint8_t>& out) const;

    // Find nearest sync sample index at or before target_sec.
    size_t find_video_keyframe(double target_sec) const;
    size_t find_audio_sample(double target_sec) const;

    static double sample_pts_sec(const Mp4Track& track, size_t index);
    static double sample_dts_sec(const Mp4Track& track, size_t index);

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    uint8_t key_[16] = {};
    bool has_key_ = false;
    double duration_sec_ = 0.0;
    Mp4Track video_;
    Mp4Track audio_;
};

} // namespace hg
