#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hg {

struct ScreenRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

struct WindowState {
    bool visible = false;
    bool maximized = true;
    ScreenRect rect{};
    std::vector<ScreenRect> occlusions;
};

struct TouchEvent {
    float x = 0.0f;
    float y = 0.0f;
    bool down = false;
};

// Passive /dev/input/event1 touch reader (NO EVIOCGRAB), respects QtCar occlusions.
class TeslaTouch {
public:
    using StateProvider = std::function<WindowState()>;
    using TouchCb = std::function<void(const TouchEvent&)>;

    TeslaTouch(std::string evdev_path, StateProvider state_fn, TouchCb cb);
    ~TeslaTouch();

    bool start();
    void stop();

private:
    void run_loop();

    std::string evdev_path_;
    StateProvider state_fn_;
    TouchCb on_touch_;
    std::atomic<bool> stop_{false};
    std::thread worker_;
};

} // namespace hg
