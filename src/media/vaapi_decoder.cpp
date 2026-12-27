#include "media/vaapi_decoder.h"
#include "common/log.h"

#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#ifdef HG_ENABLE_VAAPI
#include <libavutil/hwcontext_vaapi.h>
#include <va/va.h>
#endif
}

namespace hg {

namespace {
constexpr const char* kTag = "vdec";

#ifdef HG_ENABLE_VAAPI
enum AVPixelFormat choose_vaapi_format(AVCodecContext*, const enum AVPixelFormat* pix_fmts) {
    for (const enum AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_VAAPI) return *p;
    }
    return pix_fmts[0];
}
#endif
} // namespace

DecodedVideoFrame::~DecodedVideoFrame() {
    if (va_frame) {
        av_frame_free(&va_frame);
        va_frame = nullptr;
    }
}

VideoDecoder::VideoDecoder() = default;

VideoDecoder::~VideoDecoder() {
    close();
    if (hw_dev_) {
        av_buffer_unref(&hw_dev_);
        hw_dev_ = nullptr;
    }
}

void VideoDecoder::close() {
    if (pkt_) { av_packet_free(&pkt_); pkt_ = nullptr; }
    if (hw_frame_) { av_frame_free(&hw_frame_); hw_frame_ = nullptr; }
    if (sw_frame_) { av_frame_free(&sw_frame_); sw_frame_ = nullptr; }
    if (ctx_) { avcodec_free_context(&ctx_); ctx_ = nullptr; }
    vaapi_active_ = false;
}

void VideoDecoder::flush() {
    if (ctx_) avcodec_flush_buffers(ctx_);
}

bool VideoDecoder::open(VideoCodec codec, const std::vector<uint8_t>& extradata) {
    close();

#ifdef HG_ENABLE_VAAPI
    if (!hw_dev_) {
        int rc = av_hwdevice_ctx_create(&hw_dev_, AV_HWDEVICE_TYPE_VAAPI,
                                        "/dev/dri/renderD128", nullptr, 0);
        if (rc < 0) {
            HG_LOGW(kTag, "VA-API /dev/dri/renderD128 unavailable (%d), using software decode", rc);
            hw_dev_ = nullptr;
        } else {
            HG_LOGI(kTag, "VA-API hardware device opened (/dev/dri/renderD128)");
        }
    }
#endif

    const AVCodecID cid = (codec == VideoCodec::H265) ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    const AVCodec* dec = avcodec_find_decoder(cid);
    if (!dec) {
        HG_LOGE(kTag, "avcodec decoder not found for codec=%d", static_cast<int>(codec));
        return false;
    }

    ctx_ = avcodec_alloc_context3(dec);
    if (!ctx_) return false;

    if (!extradata.empty()) {
        ctx_->extradata = static_cast<uint8_t*>(
            av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!ctx_->extradata) { close(); return false; }
        std::memcpy(ctx_->extradata, extradata.data(), extradata.size());
        ctx_->extradata_size = static_cast<int>(extradata.size());
    }

    ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
#ifdef HG_ENABLE_VAAPI
    if (hw_dev_) {
        ctx_->hw_device_ctx = av_buffer_ref(hw_dev_);
        ctx_->get_format = choose_vaapi_format;
        ctx_->thread_count = 1;
        vaapi_active_ = true;
    } else
#endif
    {
        ctx_->thread_count = 2;
        vaapi_active_ = false;
    }

    int rc = avcodec_open2(ctx_, dec, nullptr);
    if (rc < 0) {
        HG_LOGE(kTag, "avcodec_open2 failed rc=%d", rc);
        close();
        return false;
    }

    hw_frame_ = av_frame_alloc();
    sw_frame_ = av_frame_alloc();
    pkt_ = av_packet_alloc();
    if (!hw_frame_ || !sw_frame_ || !pkt_) {
        close();
        return false;
    }

    HG_LOGI(kTag, "Opened %s decoder (vaapi=%d, extradata=%zuB)",
            codec == VideoCodec::H265 ? "HEVC" : "H264", vaapi_active_ ? 1 : 0, extradata.size());
    return true;
}

bool VideoDecoder::decode(const uint8_t* data, size_t size, double pts_sec,
                          std::vector<std::shared_ptr<DecodedVideoFrame>>& out_frames) {
    if (!ctx_ || !pkt_ || !data || size == 0) return false;
    av_packet_unref(pkt_);
    if (av_new_packet(pkt_, static_cast<int>(size)) < 0) return false;
    std::memcpy(pkt_->data, data, size);
    pkt_->pts = static_cast<int64_t>(pts_sec * 1'000'000.0);
    pkt_->dts = pkt_->pts;

    int rc = avcodec_send_packet(ctx_, pkt_);
    av_packet_unref(pkt_);
    if (rc < 0 && rc != AVERROR(EAGAIN)) return false;
    return collect_frames(out_frames);
}

bool VideoDecoder::drain(std::vector<std::shared_ptr<DecodedVideoFrame>>& out_frames) {
    if (!ctx_) return false;
    avcodec_send_packet(ctx_, nullptr);
    return collect_frames(out_frames);
}

bool VideoDecoder::collect_frames(std::vector<std::shared_ptr<DecodedVideoFrame>>& out_frames) {
    while (true) {
        int rc = avcodec_receive_frame(ctx_, hw_frame_);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) break;
        if (rc < 0) return false;

        auto frame = std::make_shared<DecodedVideoFrame>();
        frame->width = hw_frame_->width;
        frame->height = hw_frame_->height;
        int64_t ts = (hw_frame_->pts != AV_NOPTS_VALUE) ? hw_frame_->pts : hw_frame_->best_effort_timestamp;
        frame->pts_sec = (ts != AV_NOPTS_VALUE) ? (static_cast<double>(ts) / 1'000'000.0) : 0.0;

#ifdef HG_ENABLE_VAAPI
        if (hw_frame_->format == AV_PIX_FMT_VAAPI && hw_dev_) {
            AVHWDeviceContext* dev_ctx = reinterpret_cast<AVHWDeviceContext*>(hw_dev_->data);
            AVVAAPIDeviceContext* va_ctx = reinterpret_cast<AVVAAPIDeviceContext*>(dev_ctx->hwctx);
            frame->is_vaapi = true;
            frame->va_display = va_ctx->display;
            frame->va_frame = av_frame_clone(hw_frame_);
            if (frame->va_frame) {
                out_frames.push_back(std::move(frame));
            }
            av_frame_unref(hw_frame_);
            continue;
        }
#endif

        // Software fallback: convert YUV420P or NV12 into tight NV12 planes
        AVFrame* src = hw_frame_;
        if (hw_frame_->format == AV_PIX_FMT_VAAPI) {
            av_frame_unref(sw_frame_);
            if (av_hwframe_transfer_data(sw_frame_, hw_frame_, 0) < 0) {
                av_frame_unref(hw_frame_);
                continue;
            }
            src = sw_frame_;
        }

        const int w = src->width;
        const int h = src->height;
        frame->width = w;
        frame->height = h;
        frame->y_plane.resize(static_cast<size_t>(w) * h);
        frame->uv_plane.resize(static_cast<size_t>(w) * (h / 2));

        for (int y = 0; y < h; ++y) {
            std::memcpy(frame->y_plane.data() + static_cast<size_t>(y) * w,
                        src->data[0] + y * src->linesize[0], static_cast<size_t>(w));
        }

        if (src->format == AV_PIX_FMT_NV12) {
            for (int y = 0; y < h / 2; ++y) {
                std::memcpy(frame->uv_plane.data() + static_cast<size_t>(y) * w,
                            src->data[1] + y * src->linesize[1], static_cast<size_t>(w));
            }
        } else if (src->format == AV_PIX_FMT_YUV420P || src->format == AV_PIX_FMT_YUVJ420P) {
            for (int y = 0; y < h / 2; ++y) {
                const uint8_t* urow = src->data[1] + y * src->linesize[1];
                const uint8_t* vrow = src->data[2] + y * src->linesize[2];
                uint8_t* dst = frame->uv_plane.data() + static_cast<size_t>(y) * w;
                for (int x = 0; x < w / 2; ++x) {
                    dst[x * 2] = urow[x];
                    dst[x * 2 + 1] = vrow[x];
                }
            }
        }
        out_frames.push_back(std::move(frame));
        av_frame_unref(hw_frame_);
    }
    return true;
}

} // namespace hg
