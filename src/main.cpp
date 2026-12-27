#include "common/log.h"
#include "media/player.h"
#include "net/qr_search_server.h"
#include "protocol/qjs_host.h"
#include "storage/user_store.h"
#include "tesla/audio_out.h"
#include "tesla/tesla_dbus.h"
#include "tesla/touch_input.h"
#include "ui/app_ui.h"
#include "video/egl_app_host.h"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

namespace {
std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop.store(true); }
} // namespace

int main(int argc, char** argv) {
    std::string protocol_js = "/home/thirdparty/hongguo/protocol.js";
    std::string state_dir   = "/home/thirdparty/hongguo/state";
    std::string geom_file   = "/opt/games/run/i2v/chromium.touch-WebApp.tesla.hongguo-cid.geometry";
    std::string shell_sock  = "/run/thirdparty/hongguo/shell.sock";
    std::string touch_dev   = "/dev/input/event1";
    std::string font_path   = "/usr/share/fonts/noto/NotoSansCJKsc-Regular.otf";
    std::string webapp_json = "/home/thirdparty/hongguo/webapp/tesla.hongguo/webapp.json";
    uint16_t qr_port        = 18788;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--protocol" && i + 1 < argc) protocol_js = argv[++i];
        else if (a == "--state-dir" && i + 1 < argc) state_dir = argv[++i];
        else if (a == "--geom-file" && i + 1 < argc) geom_file = argv[++i];
        else if (a == "--shell-sock" && i + 1 < argc) shell_sock = argv[++i];
        else if (a == "--touch-dev" && i + 1 < argc) touch_dev = argv[++i];
        else if (a == "--font" && i + 1 < argc) font_path = argv[++i];
        else if (a == "--webapp-json" && i + 1 < argc) webapp_json = argv[++i];
        else if (a == "--qr-port" && i + 1 < argc) qr_port = static_cast<uint16_t>(std::atoi(argv[++i]));
        else if (a == "--debug") hg::log_set_level(hg::LogLevel::Debug);
    }

    ::signal(SIGPIPE, SIG_IGN);
    ::signal(SIGINT, on_signal);
    ::signal(SIGTERM, on_signal);

    HG_LOGI("main", "hongguod 0.1.0 starting (protocol=%s, state=%s)",
            protocol_js.c_str(), state_dir.c_str());

    hg::UserStore store(state_dir);
    store.load();

    hg::ProtocolHost proto;
    proto.set_state_dir(state_dir);
    std::string err;
    if (!proto.init_from_file(protocol_js, err)) {
        HG_LOGE("main", "Protocol init failed: %s", err.c_str());
        return 1;
    }

    hg::PlayerEngine player(proto);
    hg::TeslaIntegration tesla(webapp_json);
    hg::QrSearchServer qr_server(qr_port);
    hg::AppUi ui(proto, player, store, tesla, qr_server);
    hg::EglAppHost egl(geom_file, shell_sock, font_path, ui);

    player.set_callbacks(
        [&](std::shared_ptr<hg::DecodedVideoFrame> frame) {
            egl.push_video_frame(std::move(frame));
        },
        [&]() {
            ui.on_episode_ended();
            egl.wake();
        });

    hg::TeslaAudioOut audio(
        [&](int16_t* dst, size_t frames) -> bool {
            return player.pull_pcm(dst, frames);
        },
        [&]() -> bool {
            return player.has_active_audio();
        });

    tesla.set_wheel_callback([&](hg::WheelKey k) {
        ui.on_wheel_key(k);
        egl.wake();
    });

    qr_server.set_callback([&](const std::string& kw) {
        ui.on_phone_search(kw);
        egl.wake();
    });

    hg::TeslaTouch touch(
        touch_dev,
        [&]() { return egl.window_state(); },
        [&](const hg::TouchEvent& ev) {
            ui.push_touch(ev);
            egl.wake();
        });

    tesla.start();
    qr_server.start();
    audio.start();
    egl.start();
    touch.start();

    HG_LOGI("main", "hongguod ready (Direct Composite native daemon)");
    while (!g_stop.load()) {
        ::usleep(100000);
    }

    HG_LOGI("main", "hongguod shutting down...");
    touch.stop();
    player.stop();
    audio.stop();
    egl.stop();
    qr_server.stop();
    tesla.stop();
    store.save();
    return 0;
}
