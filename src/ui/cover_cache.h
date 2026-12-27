#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace hg {

// Async cover image downloader + decoder (JPEG/PNG via stb_image, WebP fallback via libavcodec)
// with bounded LRU OpenGL texture cache (keeps GPU/RAM usage under ~15 MB on MCU2).
class CoverCache {
public:
    explicit CoverCache(size_t max_textures = 48);
    ~CoverCache();

    void start();
    void stop();

    // Must be called on the GL thread. Returns GLuint texture id (0 if still loading/failed).
    uint32_t get_or_request(const std::string& url);

    // Must be called on the GL thread each frame to upload ready images and evict old ones.
    void pump_gl();

    // Must be called on the GL thread before destroying EGL context.
    void clear_gl();

    // Decode PNG/JPEG/WebP bytes into bounded RGBA pixels (shared by QR login rendering).
    static bool decode_image(const std::vector<uint8_t>& raw, int& w, int& h, std::vector<uint8_t>& rgba);

private:
    struct DecodedImage {
        std::string url;
        int w = 0;
        int h = 0;
        std::vector<uint8_t> rgba;
        bool ok = false;
    };

    struct TexEntry {
        uint32_t tex_id = 0;
        bool failed = false;
        std::list<std::string>::iterator lru_it;
    };

    void worker_loop();

    size_t max_textures_;
    std::atomic<bool> stop_{false};
    std::vector<std::thread> workers_;

    std::mutex q_mu_;
    std::condition_variable q_cv_;
    std::deque<std::string> pending_urls_;
    std::unordered_map<std::string, bool> inflight_;

    std::mutex ready_mu_;
    std::deque<DecodedImage> ready_;

    // GL-thread-only LRU cache
    std::list<std::string> lru_;
    std::unordered_map<std::string, TexEntry> textures_;
};

} // namespace hg
