#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace hg {

enum class WheelKey { PlayPause, Next, Prev };

// Tesla MCU2 helpers:
// - D-Bus maximizeAppWindow("Hongguo", fullscreen) + webapp.json sync
// - Day/Night & Park monitoring via /usr/local/bin/lv
// - Steering-wheel media control via ChromiumAdapter ws://127.0.0.1:9001
class TeslaIntegration {
public:
    using WheelCb = std::function<void(WheelKey)>;

    explicit TeslaIntegration(std::string webapp_json_path = "/home/thirdparty/hongguo/webapp/tesla.hongguo/webapp.json");
    ~TeslaIntegration();

    void set_wheel_callback(WheelCb cb);
    void start();
    void stop();

    bool set_fullscreen(bool maximized);
    bool is_night_mode() const { return night_mode_.load(); }
    bool is_parked() const { return parked_.load(); }

    void set_media_playing(bool playing, const std::string& title = "", const std::string& subtitle = "");

private:
    void state_loop();
    void wheel_ws_loop();
    void sync_webapp_json(bool maximized);

    std::string webapp_json_path_;
    WheelCb on_wheel_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> night_mode_{true};
    std::atomic<bool> parked_{true};
    std::atomic<bool> media_playing_{false};
    std::mutex meta_mu_;
    std::string meta_title_;
    std::string meta_sub_;
    std::thread state_thread_;
    std::thread ws_thread_;
};

} // namespace hg
