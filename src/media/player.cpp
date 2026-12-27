#include "media/player.h"
#include "common/log.h"
#include "net/http_client.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <sys/prctl.h>

namespace hg {

namespace {
constexpr const char* kTag = "player";

double steady_sec() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// Simple time-scale PCM resampling when speed != 1.0x (linear interpolation)
void speed_resample_stereo(const std::vector<int16_t>& in, float speed, std::vector<int16_t>& out) {
    if (std::fabs(speed - 1.0f) < 0.02f || in.size() < 4) {
        out = in;
        return;
    }
    size_t in_frames = in.size() / 2;
    size_t out_frames = std::max<size_t>(1, static_cast<size_t>(in_frames / speed));
    out.resize(out_frames * 2);
    for (size_t i = 0; i < out_frames; ++i) {
        double src_pos = static_cast<double>(i) * speed;
        size_t i0 = std::min(in_frames - 1, static_cast<size_t>(src_pos));
        size_t i1 = std::min(in_frames - 1, i0 + 1);
        double frac = src_pos - static_cast<double>(i0);
        for (int ch = 0; ch < 2; ++ch) {
            double s0 = in[i0 * 2 + ch];
            double s1 = in[i1 * 2 + ch];
            out[i * 2 + ch] = static_cast<int16_t>(s0 + (s1 - s0) * frac);
        }
    }
}
} // namespace

PlayerEngine::PlayerEngine(ProtocolHost& proto) : proto_(proto) {}

PlayerEngine::~PlayerEngine() {
    stop();
}

void PlayerEngine::set_callbacks(FrameCb on_frame, EndedCb on_ended) {
    on_frame_ = std::move(on_frame);
    on_ended_ = std::move(on_ended);
}

void PlayerEngine::stop() {
    gen_.fetch_add(1);
    cancel_.store(true);
    prefetch_cancel_.store(true);
    if (worker_.joinable()) worker_.join();
    if (prefetch_worker_.joinable()) prefetch_worker_.join();
    {
        std::lock_guard<std::mutex> lk(pcm_mu_);
        pcm_ring_.clear();
    }
    audio_active_.store(false);
    {
        std::lock_guard<std::mutex> lk(status_mu_);
        status_.state = PlayState::Idle;
        status_.download_progress = 0.0f;
    }
}

void PlayerEngine::set_paused(bool paused) {
    paused_.store(paused);
    std::lock_guard<std::mutex> lk(status_mu_);
    if (status_.state == PlayState::Playing && paused) status_.state = PlayState::Paused;
    else if (status_.state == PlayState::Paused && !paused) status_.state = PlayState::Playing;
}

void PlayerEngine::toggle_pause() {
    set_paused(!paused_.load());
}

void PlayerEngine::seek(double target_sec) {
    seek_req_.store(std::max(0.0, target_sec));
}

void PlayerEngine::set_speed(float speed) {
    speed_.store(std::clamp(speed, 0.5f, 2.5f));
    std::lock_guard<std::mutex> lk(status_mu_);
    status_.speed = speed_.load();
}

void PlayerEngine::set_muted(bool muted) {
    muted_.store(muted);
    std::lock_guard<std::mutex> lk(status_mu_);
    status_.muted = muted;
}

PlayerStatus PlayerEngine::status() const {
    std::lock_guard<std::mutex> lk(status_mu_);
    return status_;
}

bool PlayerEngine::pull_pcm(int16_t* dst, size_t frames) {
    const size_t need = frames * 2;
    if (paused_.load() || !audio_active_.load()) {
        std::memset(dst, 0, need * sizeof(int16_t));
        return false;
    }
    std::lock_guard<std::mutex> lk(pcm_mu_);
    if (pcm_ring_.empty()) {
        audio_underrun_count_.fetch_add(1, std::memory_order_relaxed);
        std::memset(dst, 0, need * sizeof(int16_t));
        return false;
    }
    const size_t take = std::min(need, pcm_ring_.size());
    if (take < need) audio_underrun_count_.fetch_add(1, std::memory_order_relaxed);
    const bool muted = muted_.load();
    for (size_t i = 0; i < take; ++i) {
        int16_t s = pcm_ring_.front();
        pcm_ring_.pop_front();
        dst[i] = muted ? 0 : s;
    }
    if (take < need) std::memset(dst + take, 0, (need - take) * sizeof(int16_t));
    double dt = (static_cast<double>(take / 2) / AudioDecoder::kOutRate) * speed_.load();
    audio_clock_sec_.store(audio_clock_sec_.load() + dt);
    audio_last_progress_sec_.store(steady_sec(), std::memory_order_relaxed);
    return true;
}

void PlayerEngine::play_episode(const std::string& series_id, const std::string& vid,
                                const std::string& quality, const std::string& prefer_codec,
                                double start_pos_sec) {
    uint64_t g = gen_.fetch_add(1) + 1;
    cancel_.store(true);
    if (worker_.joinable()) worker_.join();
    cancel_.store(false);
    paused_.store(false);
    seek_req_.store(-1.0);
    {
        std::lock_guard<std::mutex> lk(pcm_mu_);
        pcm_ring_.clear();
    }
    audio_clock_sec_.store(start_pos_sec);
    audio_last_progress_sec_.store(0.0);
    audio_underrun_count_.store(0);
    audio_active_.store(false);
    {
        std::lock_guard<std::mutex> lk(status_mu_);
        status_.state = PlayState::Loading;
        status_.position_sec = start_pos_sec;
        status_.duration_sec = 0.0;
        status_.download_progress = 0.0f;
        status_.error.clear();
        status_.speed = speed_.load();
        status_.muted = muted_.load();
    }
    worker_ = std::thread(&PlayerEngine::playback_worker, this, g,
                          series_id, vid, quality, prefer_codec, start_pos_sec);
}

void PlayerEngine::prefetch_episode(const std::string& series_id, const std::string& vid,
                                    const std::string& quality, const std::string& prefer_codec) {
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (prefetch_cache_ && prefetch_cache_->vid == vid) return;
    }
    prefetch_cancel_.store(true);
    if (prefetch_worker_.joinable()) prefetch_worker_.join();
    prefetch_cancel_.store(false);

    prefetch_worker_ = std::thread([this, series_id, vid, quality, prefer_codec]() {
        ::prctl(PR_SET_NAME, "hg-prefetch", 0, 0, 0);
        auto ep = std::make_shared<CachedEpisode>();
        std::string err;
        if (download_episode(series_id, vid, quality, prefer_codec, prefetch_cancel_, false, *ep, err)) {
            std::lock_guard<std::mutex> lk(cache_mu_);
            prefetch_cache_ = std::move(ep);
            HG_LOGI(kTag, "Prefetched next episode vid=%s (%.2f MB)",
                    vid.c_str(), prefetch_cache_->mp4_bytes.size() / (1024.0 * 1024.0));
        }
    });
}

bool PlayerEngine::download_episode(const std::string& series_id, const std::string& vid,
                                    const std::string& quality, const std::string& prefer_codec,
                                    const std::atomic<bool>& cancel, bool report_progress,
                                    CachedEpisode& out, std::string& err) {
    auto res = proto_.play_url(series_id, vid, quality, prefer_codec, &cancel);
    if (cancel.load()) { err = "已取消"; return false; }
    if (!res.success || res.variants.empty()) {
        err = res.error.empty() ? "获取播放地址失败" : res.error;
        return false;
    }

    for (size_t vi = 0; vi < res.variants.size() && vi < 3; ++vi) {
        if (cancel.load()) { err = "已取消"; return false; }
        const auto& v = res.variants[vi];
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (cancel.load()) { err = "已取消"; return false; }
            HttpRequest req;
            req.url = v.url;
            req.method = "GET";
            req.max_redirects = 4;
            req.timeout_ms = 20000;
            req.max_bytes = 96 * 1024 * 1024;
            req.cancel = &cancel;
            req.headers["User-Agent"] = v.user_agent.empty() ? "Mozilla/5.0" : v.user_agent;
            req.headers["Accept-Encoding"] = "identity";
            std::string ref = v.referer;
            if (attempt == 1) {
                ref = ref.empty() ? "https://novelquickapp.com/" : "";
            }
            if (!ref.empty()) req.headers["Referer"] = ref;

            std::vector<uint8_t> buf;
            size_t received = 0;
            req.on_chunk = [&](const uint8_t* data, size_t len, int64_t total) -> bool {
                if (cancel.load()) return false;
                if (total > 0 && buf.capacity() < static_cast<size_t>(total)) {
                    buf.reserve(std::min<size_t>(static_cast<size_t>(total), req.max_bytes));
                }
                buf.insert(buf.end(), data, data + len);
                received += len;
                if (report_progress && total > 0) {
                    std::lock_guard<std::mutex> lk(status_mu_);
                    status_.download_progress = std::clamp(static_cast<float>(received) / static_cast<float>(total), 0.0f, 1.0f);
                }
                return true;
            };

            auto resp = http_perform(req);
            if (resp.ok && (resp.status == 200 || resp.status == 206) && buf.size() > 1024) {
                out.vid = vid;
                out.key_hex = v.content_key;
                out.codec = v.codec;
                out.quality = v.quality;
                out.mp4_bytes = std::move(buf);
                return true;
            }
            err = resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error;
            if (resp.status != 403) break;
        }
    }
    return false;
}

void PlayerEngine::playback_worker(uint64_t gen, std::string series_id, std::string vid,
                                   std::string quality, std::string prefer_codec, double start_pos) {
    ::prctl(PR_SET_NAME, "hg-playback", 0, 0, 0);
    std::shared_ptr<CachedEpisode> ep;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (prefetch_cache_ && prefetch_cache_->vid == vid) {
            ep = std::move(prefetch_cache_);
            HG_LOGI(kTag, "Using prefetched episode vid=%s", vid.c_str());
        }
    }

    std::string err;
    if (!ep) {
        ep = std::make_shared<CachedEpisode>();
        if (!download_episode(series_id, vid, quality, prefer_codec, cancel_, true, *ep, err)) {
            if (!cancel_.load() && gen == gen_.load()) {
                HG_LOGE(kTag, "Episode download failed: %s", err.c_str());
                std::lock_guard<std::mutex> lk(status_mu_);
                status_.state = PlayState::Error;
                status_.error = err;
            }
            return;
        }
    }

    if (cancel_.load() || gen != gen_.load()) return;

    Mp4Demuxer demux;
    if (!demux.parse(ep->mp4_bytes.data(), ep->mp4_bytes.size(), ep->key_hex, err)) {
        HG_LOGE(kTag, "MP4 parse failed: %s", err.c_str());
        std::lock_guard<std::mutex> lk(status_mu_);
        status_.state = PlayState::Error;
        status_.error = err;
        return;
    }

    VideoDecoder vdec;
    if (!vdec.open(demux.video().video_codec, demux.video().extradata)) {
        std::lock_guard<std::mutex> lk(status_mu_);
        status_.state = PlayState::Error;
        status_.error = "视频解码器初始化失败";
        return;
    }

    AudioDecoder adec;
    bool has_audio = demux.audio().present &&
                     adec.open(demux.audio().extradata, demux.audio().sample_rate, demux.audio().channels);

    {
        std::lock_guard<std::mutex> lk(status_mu_);
        status_.state = PlayState::Playing;
        status_.duration_sec = demux.duration_sec();
        status_.position_sec = start_pos;
        status_.download_progress = 1.0f;
        status_.codec = (demux.video().video_codec == VideoCodec::H265) ? "HEVC" : "H264";
        status_.quality = ep->quality;
        status_.width = demux.video().width;
        status_.height = demux.video().height;
    }

    size_t v_idx = (start_pos > 0.5) ? demux.find_video_keyframe(start_pos) : 0;
    size_t a_idx = (has_audio && start_pos > 0.5) ? demux.find_audio_sample(start_pos) : 0;
    double seek_skip_until = (start_pos > 0.5) ? start_pos : 0.0;

    double wall_base = steady_sec();
    double media_base = start_pos;
    audio_clock_sec_.store(start_pos);
    audio_last_progress_sec_.store(has_audio ? wall_base : 0.0);
    audio_active_.store(has_audio);
    uint64_t frames_shown = 0;
    uint64_t frames_dropped = 0;
    uint64_t audio_resyncs = 0;
    uint64_t last_reported_underruns = audio_underrun_count_.load();
    double last_frame_wall = wall_base;
    double last_stall_log = 0.0;
    double last_audio_log = 0.0;

    std::vector<uint8_t> pkt_buf;
    std::vector<int16_t> pcm_raw, pcm_spd;
    std::deque<std::shared_ptr<DecodedVideoFrame>> decoded_q;

    const auto& vt = demux.video();
    const auto& at = demux.audio();
    constexpr size_t kAudioTargetSamples = 48000 * 2 * 8 / 10; // 0.8 s cushion against scheduler/ALSA jitter
    auto resync_audio_forward = [&](double target_sec, double now) {
        if (!has_audio || target_sec <= start_pos + 0.2 || target_sec + 0.5 >= demux.duration_sec()) return;
        size_t new_a = demux.find_audio_sample(target_sec);
        if (new_a <= a_idx) return;
        HG_LOGI(kTag, "Skipping lagging audio from sample %zu to %zu (target %.2fs)",
                a_idx, new_a, target_sec);
        a_idx = new_a;
        adec.flush();
        {
            std::lock_guard<std::mutex> lk(pcm_mu_);
            pcm_ring_.clear();
        }
        audio_clock_sec_.store(target_sec);
        audio_last_progress_sec_.store(now);
        ++audio_resyncs;
    };

    while (!cancel_.load() && gen == gen_.load()) {
        // Handle seek requests
        double sreq = seek_req_.exchange(-1.0);
        if (sreq >= 0.0) {
            sreq = std::clamp(sreq, 0.0, std::max(0.0, demux.duration_sec() - 0.5));
            v_idx = demux.find_video_keyframe(sreq);
            a_idx = has_audio ? demux.find_audio_sample(sreq) : 0;
            seek_skip_until = sreq;
            vdec.flush();
            if (has_audio) adec.flush();
            decoded_q.clear();
            {
                std::lock_guard<std::mutex> lk(pcm_mu_);
                pcm_ring_.clear();
            }
            audio_clock_sec_.store(sreq);
            audio_last_progress_sec_.store(steady_sec());
            media_base = sreq;
            wall_base = steady_sec();
            audio_active_.store(has_audio);
            std::lock_guard<std::mutex> lk(status_mu_);
            status_.position_sec = sreq;
        }

        if (paused_.load()) {
            double cur = has_audio ? audio_clock_sec_.load() : media_base;
            media_base = cur;
            wall_base = steady_sec();
            audio_last_progress_sec_.store(wall_base);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            continue;
        }

        // Keep audio PCM ring fed with a generous cushion so ALSA/scheduler hiccups
        // do not starve the sound device or freeze the master clock.
        if (has_audio && a_idx < at.samples.size()) {
            size_t ring_sz = 0;
            {
                std::lock_guard<std::mutex> lk(pcm_mu_);
                ring_sz = pcm_ring_.size();
            }
            while (a_idx < at.samples.size() && ring_sz < kAudioTargetSamples) {
                if (demux.read_sample(at, a_idx, pkt_buf) && adec.decode(pkt_buf.data(), pkt_buf.size(), pcm_raw)) {
                    speed_resample_stereo(pcm_raw, speed_.load(), pcm_spd);
                    std::lock_guard<std::mutex> lk(pcm_mu_);
                    if (pcm_ring_.size() + pcm_spd.size() <= kMaxPcmSamples) {
                        pcm_ring_.insert(pcm_ring_.end(), pcm_spd.begin(), pcm_spd.end());
                    }
                    ring_sz = pcm_ring_.size();
                }
                ++a_idx;
            }
        }
        if (has_audio && a_idx >= at.samples.size()) {
            bool drained = false;
            {
                std::lock_guard<std::mutex> lk(pcm_mu_);
                drained = pcm_ring_.empty();
            }
            if (drained) {
                has_audio = false;
                audio_active_.store(false);
                HG_LOGI(kTag, "Audio track drained; video continues on wall clock");
            }
        }

        // Decode a few video frames ahead into decoded_q (ordered by PTS via FFmpeg)
        while (decoded_q.size() < 4 && v_idx < vt.samples.size()) {
            double pts = Mp4Demuxer::sample_pts_sec(vt, v_idx);
            if (demux.read_sample(vt, v_idx, pkt_buf)) {
                std::vector<std::shared_ptr<DecodedVideoFrame>> batch;
                vdec.decode(pkt_buf.data(), pkt_buf.size(), pts, batch);
                for (auto& f : batch) {
                    if (f->pts_sec + 0.04 < seek_skip_until) continue;
                    decoded_q.push_back(std::move(f));
                }
            }
            ++v_idx;
        }
        if (v_idx >= vt.samples.size() && decoded_q.empty()) {
            std::vector<std::shared_ptr<DecodedVideoFrame>> tail;
            vdec.drain(tail);
            for (auto& f : tail) decoded_q.push_back(std::move(f));
        }

        if (decoded_q.empty()) {
            // End of episode
            break;
        }

        // Master clock: wall clock is always authoritative for forward progress.
        // Audio is only a gentle reference while it is actively advancing; if ALSA
        // stalls or the audio track ends, video must never freeze waiting on it.
        double now = steady_sec();
        double spd = static_cast<double>(speed_.load());
        double clock_sec = media_base + (now - wall_base) * spd;
        if (has_audio && audio_active_.load()) {
            double aclk = audio_clock_sec_.load();
            double audio_age = now - audio_last_progress_sec_.load(std::memory_order_relaxed);
            double drift = aclk - clock_sec;
            if (audio_age > 0.35) {
                if (now - last_audio_log > 2.0) {
                    HG_LOGW(kTag, "Audio clock stalled/behind (age=%.2fs drift=%.2fs); keeping video on wall clock",
                            audio_age, drift);
                    last_audio_log = now;
                }
            } else if (drift > 0.12 && drift < 0.60) {
                // Audio is running and slightly ahead: advance video to match it.
                media_base = aclk;
                wall_base = now;
                clock_sec = aclk;
            } else if (drift < -0.20) {
                // Never rewind video to a lagging audio clock. Skip behind audio
                // forward once it has resumed so playback stays continuous.
                last_audio_log = now;
                resync_audio_forward(clock_sec, now);
            }
        }

        auto next_frame = decoded_q.front();
        double diff = next_frame->pts_sec - clock_sec;
        if (now - last_frame_wall > 0.75 && now - last_stall_log > 2.0) {
            size_t ring_sz = 0;
            {
                std::lock_guard<std::mutex> lk(pcm_mu_);
                ring_sz = pcm_ring_.size();
            }
            uint64_t underruns = audio_underrun_count_.load(std::memory_order_relaxed);
            HG_LOGW(kTag,
                    "Playback stall %.2fs: pos=%.2f next_pts=%.3f q=%zu v_idx=%zu/%zu a_idx=%zu/%zu ring=%zu underruns=%llu(+%llu)",
                    now - last_frame_wall, clock_sec, next_frame->pts_sec, decoded_q.size(),
                    v_idx, vt.samples.size(), a_idx, at.samples.size(), ring_sz,
                    static_cast<unsigned long long>(underruns),
                    static_cast<unsigned long long>(underruns - last_reported_underruns));
            last_stall_log = now;
            last_reported_underruns = underruns;
        }
        if (diff > 0.005) {
            int sleep_ms = std::min<int>(20, static_cast<int>(diff * 1000.0));
            std::this_thread::sleep_for(std::chrono::milliseconds(std::max(1, sleep_ms)));
            continue;
        }

        decoded_q.pop_front();
        // Drop overly late frames only if more are queued
        if (diff < -0.15 && !decoded_q.empty()) {
            ++frames_dropped;
            continue;
        }

        if (on_frame_) on_frame_(next_frame);
        ++frames_shown;
        last_frame_wall = steady_sec();
        {
            std::lock_guard<std::mutex> lk(status_mu_);
            status_.position_sec = next_frame->pts_sec;
        }
    }

    audio_active_.store(false);
    if (!cancel_.load() && gen == gen_.load()) {
        HG_LOGI(kTag, "Episode finished vid=%s (frames=%llu dropped=%llu audio_resyncs=%llu underruns=%llu)",
                vid.c_str(),
                static_cast<unsigned long long>(frames_shown),
                static_cast<unsigned long long>(frames_dropped),
                static_cast<unsigned long long>(audio_resyncs),
                static_cast<unsigned long long>(audio_underrun_count_.load(std::memory_order_relaxed)));
        {
            std::lock_guard<std::mutex> lk(status_mu_);
            status_.state = PlayState::Ended;
            status_.position_sec = status_.duration_sec;
        }
        if (on_ended_) on_ended_();
    }
}

} // namespace hg
