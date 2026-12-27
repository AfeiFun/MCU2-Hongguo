#pragma once

#include "media/mp4_demuxer.h"

#include <cstdint>
#include <memory>
#include <vector>

struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace hg {

struct DecodedVideoFrame {
    int width = 0;
    int height = 0;
    double pts_sec = 0.0;
    bool is_vaapi = false;
    void* va_display = nullptr;   // VADisplay when is_vaapi == true
    AVFrame* va_frame = nullptr;  // Owned AVFrame ref keeping VASurfaceID alive
    std::vector<uint8_t> y_plane; // NV12 Y plane (SW fallback)
    std::vector<uint8_t> uv_plane;// NV12 UV interleaved plane (SW fallback)

    ~DecodedVideoFrame();
};

class VideoDecoder {
public:
    VideoDecoder();
    ~VideoDecoder();

    bool open(VideoCodec codec, const std::vector<uint8_t>& extradata);
    void flush();
    void close();

    // Feed one length-prefixed NALU sample and collect any decoded frames (handles B-frame reordering).
    bool decode(const uint8_t* data, size_t size, double pts_sec,
                std::vector<std::shared_ptr<DecodedVideoFrame>>& out_frames);
    bool drain(std::vector<std::shared_ptr<DecodedVideoFrame>>& out_frames);

    bool is_vaapi() const { return vaapi_active_; }

private:
    bool collect_frames(std::vector<std::shared_ptr<DecodedVideoFrame>>& out_frames);

    AVBufferRef* hw_dev_ = nullptr;
    AVCodecContext* ctx_ = nullptr;
    AVFrame* hw_frame_ = nullptr;
    AVFrame* sw_frame_ = nullptr;
    AVPacket* pkt_ = nullptr;
    bool vaapi_active_ = false;
};

} // namespace hg
