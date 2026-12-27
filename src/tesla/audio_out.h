#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>

namespace hg {

// ALSA media1 output for Tesla MCU2.
// Only opens PCM & claims AudiodService chromium1 while audio is actively playing,
// releasing cleanly on pause/idle so CarPlay / OEM media share the bus seamlessly.
class TeslaAudioOut {
public:
    // Pull `frames` of 48000Hz 2ch S16LE PCM; return true if active audio was provided.
    using PullCb = std::function<bool(int16_t* dst, size_t frames)>;
    using ReadyCb = std::function<bool()>;

    explicit TeslaAudioOut(PullCb pull_cb, ReadyCb ready_cb = {});
    ~TeslaAudioOut();

    bool start();
    void stop();

private:
    void loop();
    void set_tesla_route(bool enable);
    static bool is_media1bridge_running();

    PullCb pull_cb_;
    ReadyCb ready_cb_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> route_enabled_{false};
    std::thread thread_;
};

} // namespace hg
