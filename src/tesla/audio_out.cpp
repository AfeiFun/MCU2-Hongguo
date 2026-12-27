#include "tesla/audio_out.h"
#include "common/log.h"

#include <alsa/asoundlib.h>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>
#include <vector>

namespace hg {

namespace {
constexpr const char* kTag = "audio";
constexpr size_t kPeriodFrames = 960; // 20ms @ 48kHz
constexpr uint64_t kPeriodNs = 20'000'000ULL;

uint64_t mono_ms() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

uint64_t mono_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

void sleep_until_ns(uint64_t target_ns) {
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(target_ns / 1'000'000'000ULL);
    ts.tv_nsec = static_cast<long>(target_ns % 1'000'000'000ULL);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
}

bool run_audiod_stream(const char* scope, const char* cmd) {
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "timeout 2 /usr/bin/dbus-send --system --print-reply --type=method_call "
                  "--dest=com.tesla.AudiodService /AudiodService "
                  "com.tesla.AudiodService.stream string:\"%s\" string:\"%s\" >/dev/null 2>&1",
                  scope, cmd);
    int rc = std::system(buf);
    if (rc != 0) HG_LOGW(kTag, "AudiodService.stream(%s, %s) failed rc=%d", scope, cmd, rc);
    return rc == 0;
}
} // namespace

TeslaAudioOut::TeslaAudioOut(PullCb pull_cb, ReadyCb ready_cb)
    : pull_cb_(std::move(pull_cb)), ready_cb_(std::move(ready_cb)) {}

TeslaAudioOut::~TeslaAudioOut() {
    stop();
}

bool TeslaAudioOut::start() {
    if (thread_.joinable()) return true;
    stop_.store(false);
    thread_ = std::thread(&TeslaAudioOut::loop, this);
    return true;
}

void TeslaAudioOut::stop() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    set_tesla_route(false);
}

bool TeslaAudioOut::is_media1bridge_running() {
    std::ifstream f("/service/media1bridge/supervise/stat");
    if (!f) return false;
    std::string st;
    std::getline(f, st);
    return st.find("run") == 0;
}

void TeslaAudioOut::set_tesla_route(bool enable) {
    if (enable) {
        bool was = route_enabled_.exchange(true);
        HG_LOGI(kTag, was ? "Refreshing AudiodService chromium1 cabin" : "Enabling AudiodService chromium1 cabin");
        run_audiod_stream("audio-manager", "enable chromium1 cabin");
    } else {
        if (!route_enabled_.exchange(false)) return;
        HG_LOGI(kTag, "Disabling AudiodService chromium1");
        run_audiod_stream("audio-manager", "disable chromium1");
    }
}

void TeslaAudioOut::loop() {
    ::prctl(PR_SET_NAME, "hg-audio", 0, 0, 0);
    ::setpriority(PRIO_PROCESS, 0, -10);
    snd_pcm_t* pcm = nullptr;
    std::string active_dev;
    std::vector<int16_t> buf(kPeriodFrames * 2);
    uint64_t last_active_ms = 0;
    uint64_t idle_since_ms = 0;
    uint64_t last_bridge_check_ms = 0;
    uint64_t next_wake_ns = 0;
    bool needs_prefill = true;
    bool bridge_up = is_media1bridge_running();

    auto desired_device = [&]() -> std::string {
        return bridge_up ? "app_out_media1" : "media1_out_loop";
    };

    auto close_pcm = [&]() {
        if (pcm) {
            HG_LOGI(kTag, "Closing ALSA device %s", active_dev.c_str());
            snd_pcm_drop(pcm);
            snd_pcm_close(pcm);
            pcm = nullptr;
            active_dev.clear();
        }
        needs_prefill = true;
    };

    auto open_pcm = [&](const std::string& dev) -> bool {
        if (pcm && active_dev == dev) return true;
        close_pcm();
        int rc = snd_pcm_open(&pcm, dev.c_str(), SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
        if (rc < 0) {
            HG_LOGW(kTag, "snd_pcm_open(%s, nonblock) failed: %s", dev.c_str(), snd_strerror(rc));
            // Fallback to default ALSA device on desktop/non-Tesla Linux
            rc = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
            if (rc < 0) {
                pcm = nullptr;
                return false;
            }
            active_dev = "default";
        } else {
            active_dev = dev;
        }
        snd_pcm_nonblock(pcm, 1);
        rc = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                                2, 48000, 1, 160000);
        if (rc < 0) {
            HG_LOGW(kTag, "snd_pcm_set_params(%s) failed: %s", active_dev.c_str(), snd_strerror(rc));
            close_pcm();
            return false;
        }
        snd_pcm_sw_params_t* sw = nullptr;
        snd_pcm_sw_params_alloca(&sw);
        if (snd_pcm_sw_params_current(pcm, sw) == 0) {
            snd_pcm_sw_params_set_start_threshold(pcm, sw, kPeriodFrames * 2);
            snd_pcm_sw_params(pcm, sw);
        }
        needs_prefill = true;
        HG_LOGI(kTag, "Opened ALSA device %s (48000Hz 2ch S16_LE, nonblock=1, bridge=%d)",
                active_dev.c_str(), bridge_up ? 1 : 0);
        return true;
    };

    auto reopen_pcm = [&]() -> bool {
        const std::string want = desired_device();
        close_pcm();
        if (!bridge_up) set_tesla_route(false);
        if (!bridge_up) set_tesla_route(true);
        else if (route_enabled_.load()) set_tesla_route(false);
        if (!open_pcm(want)) return false;
        next_wake_ns = mono_ns();
        return true;
    };

    // Non-blocking write with bounded retry. Tesla's tplug ALSA plugin can enter an
    // indefinite poll() on /dev/shm/tplug-media1 after a route/stream transition;
    // never let the audio writer hang or lose the pending PCM period.
    auto write_period = [&](const int16_t* samples, size_t frames) -> bool {
        size_t sent = 0;
        int reopen_attempts = 0;
        uint64_t wait_since_ms = mono_ms();
        while (!stop_.load() && sent < frames) {
            if (!pcm) return false;
            snd_pcm_sframes_t written = snd_pcm_writei(pcm, samples + sent * 2, frames - sent);
            if (written > 0) {
                sent += static_cast<size_t>(written);
                wait_since_ms = mono_ms();
                continue;
            }
            const int err = static_cast<int>(written);
            if (err == -EAGAIN || err == -EBUSY) {
                if (mono_ms() - wait_since_ms >= 300) {
                    if (reopen_attempts >= 1) {
                        HG_LOGW(kTag, "ALSA write still blocked on %s; dropping one period",
                                active_dev.c_str());
                        return false;
                    }
                    ++reopen_attempts;
                    HG_LOGW(kTag, "ALSA write blocked on %s; reopening device", active_dev.c_str());
                    if (!reopen_pcm()) {
                        ::usleep(20000);
                        return false;
                    }
                    wait_since_ms = mono_ms();
                }
                ::usleep(5000);
                continue;
            }
            if (err == -EPIPE || err == -ESTRPIPE || err == -EIO) {
                int rec = snd_pcm_recover(pcm, err, 1);
                if (rec < 0) {
                    if (!reopen_pcm()) {
                        ::usleep(20000);
                        return false;
                    }
                }
                wait_since_ms = mono_ms();
                continue;
            }
            HG_LOGW(kTag, "ALSA write error on %s: %s", active_dev.c_str(), snd_strerror(err));
            if (!reopen_pcm()) {
                ::usleep(20000);
                return false;
            }
            wait_since_ms = mono_ms();
        }
        return sent == frames;
    };

    while (!stop_.load()) {
        const uint64_t now_m = mono_ms();

        // Track /service/media1bridge transitions while active or idle.
        if (now_m - last_bridge_check_ms >= 100) {
            last_bridge_check_ms = now_m;
            bool now_up = is_media1bridge_running();
            if (now_up != bridge_up) {
                bridge_up = now_up;
                HG_LOGI(kTag, "media1bridge state -> %s, switching ALSA target to %s",
                        bridge_up ? "UP" : "DOWN", desired_device().c_str());
                if (pcm) close_pcm();
                if (!bridge_up) {
                    ::usleep(80000);
                    route_enabled_.store(false);
                } else if (route_enabled_.load()) {
                    set_tesla_route(false);
                }
            }
        }

        const bool active = ready_cb_ ? ready_cb_() : true;
        if (!active) {
            if (idle_since_ms == 0) idle_since_ms = now_m;
            // Drop & prepare the tplug PCM quickly on episode pauses/switches; leaving
            // a stale tplug stream open can make its next write poll forever.
            if (pcm && !needs_prefill && now_m - idle_since_ms >= 80) {
                snd_pcm_drop(pcm);
                snd_pcm_prepare(pcm);
                needs_prefill = true;
                HG_LOGI(kTag, "Audio idle gap -> reset ALSA (%s)", active_dev.c_str());
            }
            if (pcm && now_m - last_active_ms > 3000) {
                close_pcm();
                if (!bridge_up) set_tesla_route(false);
                else route_enabled_.store(false);
            }
            ::usleep(10000);
            continue;
        }
        idle_since_ms = 0;

        const std::string want_dev = desired_device();
        if (!pcm || (active_dev != want_dev && active_dev != "default")) {
            if (!bridge_up) set_tesla_route(true);
            else if (route_enabled_.load()) set_tesla_route(false);
            if (!open_pcm(want_dev)) {
                ::usleep(100000);
                continue;
            }
            next_wake_ns = mono_ns();
        }

        if (needs_prefill) {
            // Prime 40ms into ALSA from the already-buffered PCM ring before entering
            // steady 20ms cadence; this avoids tplug/dmix draining and underrunning.
            bool ok = true;
            for (int i = 0; i < 2 && !stop_.load(); ++i) {
                if (!pull_cb_ || !pull_cb_(buf.data(), kPeriodFrames)) {
                    ok = false;
                    break;
                }
                last_active_ms = mono_ms();
                if (!write_period(buf.data(), kPeriodFrames)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) {
                ::usleep(5000);
                continue;
            }
            needs_prefill = false;
            next_wake_ns = mono_ns() + kPeriodNs;
            continue;
        }

        const uint64_t t_now = mono_ns();
        if (next_wake_ns > t_now) {
            sleep_until_ns(next_wake_ns);
        } else if (t_now - next_wake_ns > 60'000'000ULL) {
            next_wake_ns = t_now;
        }

        if (!pull_cb_ || !pull_cb_(buf.data(), kPeriodFrames)) {
            ::usleep(5000);
            next_wake_ns = mono_ns();
            continue;
        }
        last_active_ms = mono_ms();
        if (!write_period(buf.data(), kPeriodFrames)) {
            next_wake_ns = mono_ns();
            continue;
        }
        next_wake_ns += kPeriodNs;
    }

    close_pcm();
    if (!bridge_up) set_tesla_route(false);
    else route_enabled_.store(false);
}

} // namespace hg
