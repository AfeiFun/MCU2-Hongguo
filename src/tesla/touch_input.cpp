#include "tesla/touch_input.h"
#include "common/log.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace hg {

namespace {
constexpr const char* kTag = "touch";
constexpr int kMaxSlots = 16;
constexpr int kDispW = 1920;
constexpr int kDispH = 1200;

struct Slot {
    int sx = 0;
    int sy = 0;
    bool active = false;
    bool captured = false;
    bool dirty = false;
    bool is_new = false;
    bool is_up = false;
};

int map_axis(int raw, int amin, int amax, int screen_max) {
    if (amax <= amin) return std::clamp(raw, 0, screen_max);
    long long num = static_cast<long long>(raw - amin) * screen_max;
    long long den = static_cast<long long>(amax - amin);
    return std::clamp(static_cast<int>(num / den), 0, screen_max);
}
} // namespace

TeslaTouch::TeslaTouch(std::string evdev_path, StateProvider state_fn, TouchCb cb)
    : evdev_path_(std::move(evdev_path)), state_fn_(std::move(state_fn)), on_touch_(std::move(cb)) {}

TeslaTouch::~TeslaTouch() {
    stop();
}

bool TeslaTouch::start() {
    if (worker_.joinable()) return true;
    stop_.store(false);
    worker_ = std::thread(&TeslaTouch::run_loop, this);
    return true;
}

void TeslaTouch::stop() {
    stop_.store(true);
    if (worker_.joinable()) worker_.join();
}

void TeslaTouch::run_loop() {
    int fd = ::open(evdev_path_.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        HG_LOGW(kTag, "Cannot open %s (%s); touch disabled", evdev_path_.c_str(), std::strerror(errno));
        return;
    }

    struct input_absinfo abs_x{}, abs_y{};
    ::ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x);
    ::ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y);
    HG_LOGI(kTag, "Opened passive touch %s (X=%d..%d Y=%d..%d)",
            evdev_path_.c_str(), abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum);

    Slot slots[kMaxSlots];
    int cur_slot = 0;
    int primary_slot = -1;
    bool was_visible = false;

    while (!stop_.load()) {
        WindowState ws = state_fn_ ? state_fn_() : WindowState{};
        if (was_visible && !ws.visible && primary_slot >= 0) {
            slots[primary_slot].captured = false;
            primary_slot = -1;
            if (on_touch_) on_touch_(TouchEvent{0.f, 0.f, false});
        }
        was_visible = ws.visible;

        struct pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, 50) <= 0) continue;

        struct input_event evs[64];
        for (;;) {
            ssize_t n = ::read(fd, evs, sizeof(evs));
            if (n <= 0) break;
            int cnt = static_cast<int>(n / static_cast<ssize_t>(sizeof(struct input_event)));
            for (int i = 0; i < cnt; ++i) {
                const auto& e = evs[i];
                if (e.type == EV_ABS) {
                    if (e.code == ABS_MT_SLOT) {
                        if (e.value >= 0 && e.value < kMaxSlots) cur_slot = e.value;
                    } else if (e.code == ABS_MT_TRACKING_ID) {
                        if (e.value >= 0) {
                            slots[cur_slot].active = true;
                            slots[cur_slot].captured = false;
                            slots[cur_slot].is_new = true;
                            slots[cur_slot].dirty = true;
                        } else {
                            if (slots[cur_slot].active) slots[cur_slot].is_up = true;
                            slots[cur_slot].active = false;
                            slots[cur_slot].dirty = true;
                        }
                    } else if (e.code == ABS_MT_POSITION_X) {
                        slots[cur_slot].sx = map_axis(e.value, abs_x.minimum, abs_x.maximum, kDispW - 1);
                        slots[cur_slot].dirty = true;
                    } else if (e.code == ABS_MT_POSITION_Y) {
                        slots[cur_slot].sy = map_axis(e.value, abs_y.minimum, abs_y.maximum, kDispH - 1);
                        slots[cur_slot].dirty = true;
                    }
                } else if (e.type == EV_SYN && e.code == SYN_REPORT) {
                    ws = state_fn_ ? state_fn_() : WindowState{};
                    const int cap_w = ws.maximized ? kDispW : ws.rect.w;
                    const int cap_h = ws.maximized ? kDispH : ws.rect.h;
                    for (int s = 0; s < kMaxSlots; ++s) {
                        if (!slots[s].dirty) continue;
                        if (slots[s].is_new && slots[s].active) {
                            bool in = ws.visible && ws.rect.w > 0 && ws.rect.h > 0 &&
                                      slots[s].sx >= ws.rect.x && slots[s].sx < ws.rect.x + cap_w &&
                                      slots[s].sy >= ws.rect.y && slots[s].sy < ws.rect.y + cap_h;
                            // In fullscreen mode, avoid stealing Tesla top/bottom system bars
                            if (in && ws.maximized && (slots[s].sy < 56 || slots[s].sy > 1096)) {
                                in = false;
                            }
                            if (in) {
                                for (const auto& occ : ws.occlusions) {
                                    if (slots[s].sx >= occ.x && slots[s].sx < occ.x + occ.w &&
                                        slots[s].sy >= occ.y && slots[s].sy < occ.y + occ.h) {
                                        in = false;
                                        break;
                                    }
                                }
                            }
                            slots[s].captured = in;
                            if (in && primary_slot < 0) primary_slot = s;
                        } else if (slots[s].is_up) {
                            if (s == primary_slot) {
                                float lx = static_cast<float>(slots[s].sx - ws.rect.x);
                                float ly = static_cast<float>(slots[s].sy - ws.rect.y);
                                if (on_touch_) on_touch_(TouchEvent{lx, ly, false});
                                primary_slot = -1;
                            }
                            slots[s].captured = false;
                        }
                        if (s == primary_slot && slots[s].active && slots[s].captured) {
                            float lx = static_cast<float>(slots[s].sx - ws.rect.x);
                            float ly = static_cast<float>(slots[s].sy - ws.rect.y);
                            if (on_touch_) on_touch_(TouchEvent{lx, ly, true});
                        }
                        slots[s].dirty = false;
                        slots[s].is_new = false;
                        slots[s].is_up = false;
                    }
                }
            }
        }
    }
    ::close(fd);
}

} // namespace hg
