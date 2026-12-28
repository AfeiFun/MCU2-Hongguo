#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace hg {

struct HistoryEntry {
    std::string series_id;
    std::string title;
    std::string cover;
    int episode_index = 1; // 1-based
    int total_episodes = 0;
    double position_sec = 0.0;
    int64_t updated_at = 0;
};

struct FavoriteEntry {
    std::string series_id;
    std::string title;
    std::string cover;
    int total_episodes = 0;
    int64_t added_at = 0;
};

struct UserSettings {
    bool fullscreen = true;
    float playback_speed = 1.0f;
    std::string quality = "auto";      // auto | 1080p | 720p | 540p
    std::string prefer_codec = "h264"; // h264 | hevc
    std::string language = "zh";        // zh | en
};

class UserStore {
public:
    explicit UserStore(std::string state_dir);

    bool load();
    bool save();

    bool is_favorite(const std::string& series_id) const;
    void toggle_favorite(const FavoriteEntry& entry);
    std::vector<FavoriteEntry> favorites() const;

    void record_history(const HistoryEntry& entry);
    bool find_history(const std::string& series_id, HistoryEntry& out) const;
    std::vector<HistoryEntry> history() const;

    UserSettings settings() const;
    void update_settings(const UserSettings& s);

private:
    bool save_locked();

    std::string state_dir_;
    std::string file_path_;
    mutable std::mutex mu_;
    std::vector<FavoriteEntry> favorites_;
    std::vector<HistoryEntry> history_;
    UserSettings settings_;
};

} // namespace hg
