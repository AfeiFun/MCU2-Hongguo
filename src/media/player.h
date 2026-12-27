#pragma once

#include "media/audio_decoder.h"
#include "media/mp4_demuxer.h"
#include "media/vaapi_decoder.h"
#include "protocol/qjs_host.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hg {

enum class PlayState {
    Idle,
    Loading,
    Playing,
    Paused,
    Ended,
    Error,
};

struct PlayerStatus {
    PlayState state = PlayState::Idle;
    double position_sec = 0.0;
    double duration_sec = 0.0;
    float download_progress = 0.0f; // 0..1
    float speed = 1.0f;
    bool muted = false;
    std::string codec;
    std::string quality;
    std::string error;
    int width = 0;
    int height = 0;
};

class PlayerEngine {
public:
    using FrameCb = std::function<void(std::shared_ptr<DecodedVideoFrame>)>;
    using EndedCb = std::function<void()>;

    PlayerEngine(ProtocolHost& proto);
    ~PlayerEngine();

    void set_callbacks(FrameCb on_frame, EndedCb on_ended);

    // Load & play a specific episode (non-blocking; cancels any previous episode).
    void play_episode(const std::string& series_id, const std::string& vid,
                      const std::string& quality, const std::string& prefer_codec,
                      double start_pos_sec = 0.0);

    // Optional: prefetch next episode MP4 in background so episode switching is instant.
    void prefetch_episode(const std::string& series_id, const std::string& vid,
                          const std::string& quality, const std::string& prefer_codec);

    void stop();
    void set_paused(bool paused);
    void toggle_pause();
    void seek(double target_sec);
    void set_speed(float speed);
    void set_muted(bool muted);

    PlayerStatus status() const;

    // Called by ALSA audio output thread at 48kHz stereo S16LE.
    // Returns true if audio samples were rendered (false = silence).
    bool pull_pcm(int16_t* dst, size_t frames);
    bool has_active_audio() const {
        return audio_active_.load(std::memory_order_relaxed) && !paused_.load(std::memory_order_relaxed);
    }

private:
    struct CachedEpisode {
        std::string vid;
        std::string key_hex;
        std::string codec;
        std::string quality;
        std::vector<uint8_t> mp4_bytes;
    };

    void playback_worker(uint64_t gen, std::string series_id, std::string vid,
                         std::string quality, std::string prefer_codec, double start_pos);
    bool download_episode(const std::string& series_id, const std::string& vid,
                          const std::string& quality, const std::string& prefer_codec,
                          const std::atomic<bool>& cancel, bool report_progress,
                          CachedEpisode& out, std::string& err);

    ProtocolHost& proto_;
    FrameCb on_frame_;
    EndedCb on_ended_;

    std::atomic<uint64_t> gen_{0};
    std::atomic<bool> cancel_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> muted_{false};
    std::atomic<float> speed_{1.0f};
    std::atomic<double> seek_req_{-1.0};

    std::thread worker_;
    std::thread prefetch_worker_;
    std::atomic<bool> prefetch_cancel_{false};

    mutable std::mutex cache_mu_;
    std::shared_ptr<CachedEpisode> prefetch_cache_;

    mutable std::mutex status_mu_;
    PlayerStatus status_;

    // PCM ring buffer (48kHz stereo S16LE) shared between decode thread & ALSA thread
    std::mutex pcm_mu_;
    std::deque<int16_t> pcm_ring_;
    static constexpr size_t kMaxPcmSamples = 48000 * 2 * 3; // 3 seconds headroom
    std::atomic<double> audio_clock_sec_{0.0};
    std::atomic<double> audio_last_progress_sec_{0.0};
    std::atomic<uint64_t> audio_underrun_count_{0};
    std::atomic<bool> audio_active_{false};
};

} // namespace hg
