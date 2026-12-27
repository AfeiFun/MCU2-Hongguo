#pragma once

#include "media/vaapi_decoder.h"
#include "tesla/touch_input.h"
#include "ui/app_ui.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace hg {

// Direct Composite EGL 1.5 + GLES2 host for WebApp.tesla.hongguo.
// Composites zero-copy VAAPI DMA-BUF video beneath Dear ImGui car UI.
class EglAppHost {
public:
    EglAppHost(std::string geom_path, std::string shell_sock_path,
               std::string font_path, AppUi& ui);
    ~EglAppHost();

    bool start();
    void stop();

    void push_video_frame(std::shared_ptr<DecodedVideoFrame> frame);
    void clear_video();
    void wake();

    WindowState window_state() const;

private:
    void render_loop();

    std::string geom_path_;
    std::string shell_sock_path_;
    std::string font_path_;
    AppUi& ui_;

    std::atomic<bool> stop_{false};
    std::thread thread_;
    int wake_pipe_[2] = {-1, -1};

    mutable std::mutex frame_mu_;
    std::shared_ptr<DecodedVideoFrame> latest_frame_;
    uint64_t frame_gen_ = 0;

    mutable std::mutex state_mu_;
    WindowState state_;
};

} // namespace hg
