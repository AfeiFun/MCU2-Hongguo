#include "ui/cover_cache.h"
#include "common/log.h"
#include "net/http_client.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#include <stb/stb_image.h>

#include <GLES2/gl2.h>
#include <algorithm>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
}

namespace hg {

namespace {
constexpr const char* kTag = "cover";
constexpr int kMaxDim = 320;

// Simple nearest/box downscale to keep MCU2 texture memory small
void downscale_rgba(const uint8_t* src, int sw, int sh, int& dw, int& dh, std::vector<uint8_t>& dst) {
    if (sw <= kMaxDim && sh <= kMaxDim) {
        dw = sw;
        dh = sh;
        dst.assign(src, src + static_cast<size_t>(sw) * sh * 4);
        return;
    }
    float scale = std::min(static_cast<float>(kMaxDim) / sw, static_cast<float>(kMaxDim) / sh);
    dw = std::max(1, static_cast<int>(sw * scale));
    dh = std::max(1, static_cast<int>(sh * scale));
    dst.resize(static_cast<size_t>(dw) * dh * 4);
    for (int y = 0; y < dh; ++y) {
        int sy = std::min(sh - 1, static_cast<int>(y / scale));
        for (int x = 0; x < dw; ++x) {
            int sx = std::min(sw - 1, static_cast<int>(x / scale));
            std::memcpy(&dst[(static_cast<size_t>(y) * dw + x) * 4],
                        &src[(static_cast<size_t>(sy) * sw + sx) * 4], 4);
        }
    }
}

bool decode_webp_avcodec(const std::vector<uint8_t>& raw, int& out_w, int& out_h, std::vector<uint8_t>& rgba) {
    const AVCodec* dec = avcodec_find_decoder(AV_CODEC_ID_WEBP);
    if (!dec) return false;
    AVCodecContext* ctx = avcodec_alloc_context3(dec);
    if (!ctx) return false;
    if (avcodec_open2(ctx, dec, nullptr) < 0) { avcodec_free_context(&ctx); return false; }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frm = av_frame_alloc();
    bool ok = false;
    if (pkt && frm && av_new_packet(pkt, static_cast<int>(raw.size())) == 0) {
        std::memcpy(pkt->data, raw.data(), raw.size());
        if (avcodec_send_packet(ctx, pkt) == 0 && avcodec_receive_frame(ctx, frm) == 0) {
            int w = frm->width, h = frm->height;
            if (w > 0 && h > 0 && w <= 4096 && h <= 4096) {
                std::vector<uint8_t> tmp(static_cast<size_t>(w) * h * 4);
                if (frm->format == AV_PIX_FMT_RGBA || frm->format == AV_PIX_FMT_RGB0) {
                    for (int y = 0; y < h; ++y) {
                        std::memcpy(tmp.data() + static_cast<size_t>(y) * w * 4,
                                    frm->data[0] + y * frm->linesize[0], static_cast<size_t>(w) * 4);
                    }
                    ok = true;
                } else if (frm->format == AV_PIX_FMT_YUV420P || frm->format == AV_PIX_FMT_YUVA420P) {
                    for (int y = 0; y < h; ++y) {
                        const uint8_t* yr = frm->data[0] + y * frm->linesize[0];
                        const uint8_t* ur = frm->data[1] + (y / 2) * frm->linesize[1];
                        const uint8_t* vr = frm->data[2] + (y / 2) * frm->linesize[2];
                        uint8_t* dst = tmp.data() + static_cast<size_t>(y) * w * 4;
                        for (int x = 0; x < w; ++x) {
                            int Y = yr[x] - 16;
                            int U = ur[x / 2] - 128;
                            int V = vr[x / 2] - 128;
                            int r = (298 * Y + 409 * V + 128) >> 8;
                            int g = (298 * Y - 100 * U - 208 * V + 128) >> 8;
                            int b = (298 * Y + 516 * U + 128) >> 8;
                            dst[x * 4 + 0] = static_cast<uint8_t>(std::clamp(r, 0, 255));
                            dst[x * 4 + 1] = static_cast<uint8_t>(std::clamp(g, 0, 255));
                            dst[x * 4 + 2] = static_cast<uint8_t>(std::clamp(b, 0, 255));
                            dst[x * 4 + 3] = 255;
                        }
                    }
                    ok = true;
                }
                if (ok) downscale_rgba(tmp.data(), w, h, out_w, out_h, rgba);
            }
        }
    }
    if (pkt) av_packet_free(&pkt);
    if (frm) av_frame_free(&frm);
    avcodec_free_context(&ctx);
    return ok;
}

} // namespace

CoverCache::CoverCache(size_t max_textures) : max_textures_(max_textures) {}

CoverCache::~CoverCache() {
    stop();
}

void CoverCache::start() {
    if (!workers_.empty()) return;
    stop_.store(false);
    for (int i = 0; i < 2; ++i) {
        workers_.emplace_back(&CoverCache::worker_loop, this);
    }
}

void CoverCache::stop() {
    stop_.store(true);
    q_cv_.notify_all();
    for (auto& t : workers_) {
        if (t.joinable()) t.join();
    }
    workers_.clear();
}

bool CoverCache::decode_image(const std::vector<uint8_t>& raw, int& w, int& h, std::vector<uint8_t>& rgba) {
    if (raw.size() < 12) return false;
    int sw = 0, sh = 0, ch = 0;
    stbi_uc* pix = stbi_load_from_memory(raw.data(), static_cast<int>(raw.size()), &sw, &sh, &ch, 4);
    if (pix) {
        downscale_rgba(pix, sw, sh, w, h, rgba);
        stbi_image_free(pix);
        return true;
    }
    // Check RIFF....WEBP
    if (std::memcmp(raw.data(), "RIFF", 4) == 0 && std::memcmp(raw.data() + 8, "WEBP", 4) == 0) {
        return decode_webp_avcodec(raw, w, h, rgba);
    }
    return false;
}

void CoverCache::worker_loop() {
    while (!stop_.load()) {
        std::string url;
        {
            std::unique_lock<std::mutex> lk(q_mu_);
            q_cv_.wait(lk, [&]() { return stop_.load() || !pending_urls_.empty(); });
            if (stop_.load()) break;
            url = std::move(pending_urls_.front());
            pending_urls_.pop_front();
        }

        DecodedImage img;
        img.url = url;
        HttpRequest req;
        req.url = url;
        req.method = "GET";
        req.timeout_ms = 8000;
        req.max_redirects = 3;
        req.max_bytes = 4 * 1024 * 1024;
        req.cancel = &stop_;
        req.headers["User-Agent"] = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36";
        req.headers["Accept"] = "image/jpeg,image/png,image/webp;q=0.8,*/*;q=0.5";

        auto resp = http_perform(req);
        if (resp.ok && resp.status == 200 && !resp.body.empty()) {
            img.ok = decode_image(resp.body, img.w, img.h, img.rgba);
        }

        {
            std::lock_guard<std::mutex> lk(ready_mu_);
            ready_.push_back(std::move(img));
        }
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            inflight_.erase(url);
        }
    }
}

uint32_t CoverCache::get_or_request(const std::string& url) {
    if (url.empty()) return 0;
    auto it = textures_.find(url);
    if (it != textures_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second.lru_it);
        return it->second.tex_id;
    }

    std::lock_guard<std::mutex> lk(q_mu_);
    if (!inflight_.count(url) && pending_urls_.size() < 40) {
        inflight_[url] = true;
        pending_urls_.push_back(url);
        q_cv_.notify_one();
    }
    return 0;
}

void CoverCache::pump_gl() {
    std::deque<DecodedImage> batch;
    {
        std::lock_guard<std::mutex> lk(ready_mu_);
        batch.swap(ready_);
    }

    for (auto& img : batch) {
        if (textures_.count(img.url)) continue;

        TexEntry entry;
        if (img.ok && img.w > 0 && img.h > 0 && !img.rgba.empty()) {
            GLuint tex = 0;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, img.w, img.h, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, img.rgba.data());
            entry.tex_id = tex;
        } else {
            entry.failed = true;
        }

        lru_.push_front(img.url);
        entry.lru_it = lru_.begin();
        textures_[img.url] = entry;

        while (lru_.size() > max_textures_) {
            std::string old = lru_.back();
            lru_.pop_back();
            auto oit = textures_.find(old);
            if (oit != textures_.end()) {
                if (oit->second.tex_id) {
                    GLuint t = oit->second.tex_id;
                    glDeleteTextures(1, &t);
                }
                textures_.erase(oit);
            }
        }
    }
}

void CoverCache::clear_gl() {
    for (auto& kv : textures_) {
        if (kv.second.tex_id) {
            GLuint t = kv.second.tex_id;
            glDeleteTextures(1, &t);
        }
    }
    textures_.clear();
    lru_.clear();
}

} // namespace hg
