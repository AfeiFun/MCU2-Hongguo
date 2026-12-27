#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct JSRuntime;
struct JSContext;

namespace hg {

struct DramaItem {
    std::string series_id;
    std::string title;
    std::string cover;
    int episode_count = 0;
    std::string episode_label;
    std::vector<std::string> tags;
};

struct GenreItem {
    std::string slug;
    std::string label;
};

struct BrowseResult {
    bool success = false;
    std::string error;
    std::string channel;
    int page = 1;
    bool has_more = false;
    std::vector<DramaItem> results;
    std::vector<GenreItem> genres;
};

struct EpisodeItem {
    std::string vid;
    int index = 0;
    std::string title;
};

struct DramaDetail {
    bool success = false;
    std::string error;
    std::string series_id;
    std::string title;
    std::string cover;
    std::string description;
    int total = 0;
    std::vector<EpisodeItem> episodes;
};

struct PlayVariant {
    std::string url;
    std::string content_key; // 32-char hex or empty
    std::string codec;       // h264 / hevc
    std::string quality;
    std::string referer;
    std::string user_agent;
    std::string source;
};

struct PlayUrlResult {
    bool success = false;
    std::string error;
    std::vector<PlayVariant> variants;
};

struct AccountProfile {
    bool signed_in = false;
    std::string id;
    std::string nickname;
    std::string avatar;
    std::string error;
};

struct AccountQrResult {
    bool success = false;
    bool signed_in = false;
    std::string login_id;
    std::string image; // data:image/png;base64,...
    std::string status; // pending | expired | signed-in | cancelled
    std::string error;
    int expires_in = 0;
    AccountProfile account;
};

struct CloudHistoryItem {
    std::string series_id;
    std::string title;
    std::string cover;
    std::string episode_id;
    int episode_index = 1;
    int total_episodes = 0;
    double position_sec = 0.0;
    double duration_sec = 0.0;
};

struct CloudHistoryResult {
    bool success = false;
    bool signed_in = false;
    std::string error;
    std::vector<CloudHistoryItem> items;
};

class ProtocolHost {
public:
    ProtocolHost();
    ~ProtocolHost();

    // Directory used for persisted account login state (0600 file).
    void set_state_dir(std::string state_dir);

    // Load protocol.js from file path or raw JS buffer.
    bool init_from_file(const std::string& js_path, std::string& err);
    bool init_from_source(const std::string& js_code, const std::string& filename, std::string& err);
    void shutdown();

    BrowseResult browse(const std::string& category, const std::string& genre, int page,
                        const std::atomic<bool>* cancel = nullptr);
    BrowseResult search(const std::string& keyword, int page,
                        const std::atomic<bool>* cancel = nullptr);
    DramaDetail detail(const std::string& series_id,
                       const std::atomic<bool>* cancel = nullptr);
    PlayUrlResult play_url(const std::string& series_id, const std::string& vid,
                           const std::string& quality = "auto",
                           const std::string& prefer_codec = "h264",
                           const std::atomic<bool>* cancel = nullptr);
    AccountProfile account_status(bool verify = false);
    AccountQrResult account_start_qr();
    AccountQrResult account_poll_qr(const std::string& login_id);
    AccountProfile account_logout();
    BrowseResult account_favorites();
    CloudHistoryResult account_history();
    void reset_device();

private:
    bool invoke_json(const std::string& method, const std::string& args_json,
                     std::string& out_json, std::string& err,
                     const std::atomic<bool>* cancel);

    std::mutex mu_;
    std::string state_dir_;
    JSRuntime* rt_ = nullptr;
    JSContext* ctx_ = nullptr;
    const std::atomic<bool>* active_cancel_ = nullptr;
};

} // namespace hg
