#pragma once

#include "media/player.h"
#include "net/qr_search_server.h"
#include "protocol/qjs_host.h"
#include "storage/user_store.h"
#include "tesla/tesla_dbus.h"
#include "tesla/touch_input.h"
#include "ui/cover_cache.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace hg {

struct VideoViewport {
    bool active = false;
    int x = 0;
    int y = 0; // top-down pixel coordinates in window
    int w = 0;
    int h = 0;
};

class AppUi {
public:
    AppUi(ProtocolHost& proto, PlayerEngine& player, UserStore& store,
          TeslaIntegration& tesla, QrSearchServer& qr_server);
    ~AppUi();

    void init_gl(const std::string& font_path);
    void shutdown_gl();

    void push_touch(const TouchEvent& ev);
    void on_wheel_key(WheelKey key);
    void on_phone_search(const std::string& keyword);
    void on_episode_ended();
    void on_window_hidden();

    // Render one ImGui frame; returns the video viewport rectangle if currently on player page.
    VideoViewport render_frame(int win_w, int win_h, bool maximized, bool has_video_frame);

private:
    enum class Tab { Hot, New, Real, Comic, Ai, Search, Favorites, History, Account, Player };

    struct AsyncTaskResult {
        int kind = 0; // 1=browse, 2=search, 3=detail, 10=account, 11=start QR, 12=poll QR, 13=logout, 14=cloud favorites, 15=cloud history
        uint64_t seq = 0;
        bool append = false;
        BrowseResult browse;
        DramaDetail detail;
        AccountProfile account;
        AccountQrResult account_qr;
        CloudHistoryResult cloud_history;
    };

    void request_browse(const std::string& category, int page, bool append);
    void request_search(const std::string& keyword, int page, bool append);
    void open_drama(const std::string& series_id, const std::string& fallback_title, const std::string& fallback_cover);
    void play_episode_index(int index_0based, double start_pos = 0.0);
    void step_episode(int delta);
    void save_current_progress();
    void request_account_status(bool verify);
    void start_account_qr();
    void poll_account_qr();
    void logout_account();
    void request_cloud_favorites();
    void request_cloud_history();

    void drain_async_results();
    void update_qr_texture_gl();
    void update_account_qr_texture_gl();
    void render_top_bar(float pad_x, float w, bool maximized);
    void render_grid(const std::vector<DramaItem>& items, bool show_load_more, bool is_search);
    void render_search_page(float w, float h);
    void render_account_page(float w, float h);
    void render_player_page(float top_y, float w, float h, bool maximized, VideoViewport& out_vp);
    void render_fullscreen_player(int win_w, int win_h, bool has_video_frame, VideoViewport& out_vp);
    const char* tr(const char* zh, const char* english) const { return english_ ? english : zh; }
    std::string episode_label_text(const std::string& raw) const;

    ProtocolHost& proto_;
    PlayerEngine& player_;
    UserStore& store_;
    TeslaIntegration& tesla_;
    QrSearchServer& qr_server_;
    CoverCache covers_;

    bool gl_ready_ = false;
    Tab tab_ = Tab::Hot;
    Tab prev_tab_ = Tab::Hot;
    std::string cur_category_ = "hot-drama";
    int cur_page_ = 1;
    bool cur_has_more_ = false;
    bool loading_ = false;
    std::string status_msg_;
    bool english_ = false;
    std::vector<DramaItem> list_items_;

    // Search state
    std::string search_keyword_;
    int search_page_ = 1;
    bool search_has_more_ = false;
    std::vector<DramaItem> search_items_;
    uint32_t qr_tex_ = 0;
    std::string qr_url_cached_;

    // Account state (cloud login is optional; local favorites/history still work signed out)
    AccountProfile account_;
    bool account_checked_ = false;
    bool account_op_busy_ = false;
    bool qr_poll_busy_ = false;
    std::string account_error_;
    std::string account_qr_status_;
    std::string account_qr_login_id_;
    std::string account_qr_image_;
    std::string account_qr_image_cached_;
    uint32_t account_qr_tex_ = 0;
    double account_qr_expires_at_ = 0.0;
    double account_qr_next_poll_ = 0.0;
    double account_qr_next_start_ = 0.0;
    bool favorites_cloud_view_ = false;
    bool history_cloud_view_ = false;
    bool cloud_favorites_loaded_ = false;
    bool cloud_history_loaded_ = false;
    std::string cloud_favorites_status_;
    std::string cloud_history_status_;
    std::vector<DramaItem> cloud_favorites_;
    std::vector<DramaItem> cloud_history_items_;
    std::unordered_map<std::string, CloudHistoryItem> cloud_resume_;

    // Player state
    DramaDetail cur_detail_;
    int cur_ep_idx_ = 0; // 0-based index into cur_detail_.episodes
    bool pure_video_mode_ = false;
    bool player_fullscreen_ = false;
    bool controls_visible_ = true;
    double last_touch_time_ = 0.0;
    double last_save_time_ = 0.0;
    bool is_seeking_ = false;
    float seek_slider_val_ = 0.0f;

    // Touch-to-ImGui & finger drag scroll state
    std::mutex input_mu_;
    std::deque<TouchEvent> touch_q_;
    bool pointer_down_ = false;
    float pointer_x_ = 0.0f;
    float pointer_y_ = 0.0f;
    bool drag_active_ = false;
    bool drag_moved_ = false;
    float drag_start_x_ = 0.0f;
    float drag_start_y_ = 0.0f;
    float drag_last_y_ = 0.0f;
    float pending_scroll_delta_ = 0.0f;

    // Async protocol worker
    std::atomic<uint64_t> task_seq_{0};
    std::mutex task_mu_;
    std::deque<AsyncTaskResult> task_results_;
    std::atomic<uint64_t> account_seq_{0};
    std::mutex account_mu_;
    std::deque<AsyncTaskResult> account_results_;
    std::mutex ext_mu_;
    std::string pending_phone_kw_;
    std::atomic<bool> pending_ep_ended_{false};
    std::deque<WheelKey> pending_wheel_;
};

} // namespace hg
