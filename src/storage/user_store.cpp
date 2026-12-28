#include "storage/user_store.h"
#include "common/log.h"

#include <algorithm>
#include <ctime>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sys/stat.h>

namespace hg {

namespace {
constexpr const char* kTag = "store";
using json = nlohmann::json;
} // namespace

UserStore::UserStore(std::string state_dir)
    : state_dir_(std::move(state_dir)), file_path_(state_dir_ + "/user_state.json") {}

bool UserStore::load() {
    std::lock_guard<std::mutex> lk(mu_);
    std::ifstream ifs(file_path_);
    if (!ifs) return true; // first run
    try {
        json j = json::parse(ifs);
        favorites_.clear();
        if (j.contains("favorites") && j["favorites"].is_array()) {
            for (const auto& f : j["favorites"]) {
                FavoriteEntry e;
                e.series_id = f.value("series_id", "");
                e.title = f.value("title", "");
                e.cover = f.value("cover", "");
                e.total_episodes = f.value("total_episodes", 0);
                e.added_at = f.value("added_at", int64_t{0});
                if (!e.series_id.empty()) favorites_.push_back(std::move(e));
            }
        }
        history_.clear();
        if (j.contains("history") && j["history"].is_array()) {
            for (const auto& h : j["history"]) {
                HistoryEntry e;
                e.series_id = h.value("series_id", "");
                e.title = h.value("title", "");
                e.cover = h.value("cover", "");
                e.episode_index = h.value("episode_index", 1);
                e.total_episodes = h.value("total_episodes", 0);
                e.position_sec = h.value("position_sec", 0.0);
                e.updated_at = h.value("updated_at", int64_t{0});
                if (!e.series_id.empty()) history_.push_back(std::move(e));
            }
        }
        if (j.contains("settings") && j["settings"].is_object()) {
            const auto& s = j["settings"];
            settings_.fullscreen = s.value("fullscreen", true);
            settings_.playback_speed = s.value("playback_speed", 1.0f);
            settings_.quality = s.value("quality", "auto");
            settings_.prefer_codec = s.value("prefer_codec", "h264");
            const std::string lang = s.value("language", "zh");
            settings_.language = (lang == "en" || lang == "english") ? "en" : "zh";
        }
        return true;
    } catch (const std::exception& e) {
        HG_LOGW(kTag, "Failed to parse %s: %s", file_path_.c_str(), e.what());
        return false;
    }
}

bool UserStore::save() {
    std::lock_guard<std::mutex> lk(mu_);
    return save_locked();
}

bool UserStore::save_locked() {
    ::mkdir(state_dir_.c_str(), 0700);
    json j;
    j["favorites"] = json::array();
    for (const auto& f : favorites_) {
        j["favorites"].push_back({
            {"series_id", f.series_id},
            {"title", f.title},
            {"cover", f.cover},
            {"total_episodes", f.total_episodes},
            {"added_at", f.added_at},
        });
    }
    j["history"] = json::array();
    for (const auto& h : history_) {
        j["history"].push_back({
            {"series_id", h.series_id},
            {"title", h.title},
            {"cover", h.cover},
            {"episode_index", h.episode_index},
            {"total_episodes", h.total_episodes},
            {"position_sec", h.position_sec},
            {"updated_at", h.updated_at},
        });
    }
    j["settings"] = {
        {"fullscreen", settings_.fullscreen},
        {"playback_speed", settings_.playback_speed},
        {"quality", settings_.quality},
        {"prefer_codec", settings_.prefer_codec},
        {"language", settings_.language},
    };
    std::string tmp = file_path_ + ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::trunc);
        if (!ofs) return false;
        ofs << j.dump(2);
        ofs.flush();
        if (!ofs.good()) return false;
    }
    return ::rename(tmp.c_str(), file_path_.c_str()) == 0;
}

bool UserStore::is_favorite(const std::string& series_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    return std::any_of(favorites_.begin(), favorites_.end(),
                       [&](const FavoriteEntry& f) { return f.series_id == series_id; });
}

void UserStore::toggle_favorite(const FavoriteEntry& entry) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = std::find_if(favorites_.begin(), favorites_.end(),
                           [&](const FavoriteEntry& f) { return f.series_id == entry.series_id; });
    if (it != favorites_.end()) {
        favorites_.erase(it);
    } else {
        FavoriteEntry e = entry;
        if (e.added_at == 0) e.added_at = static_cast<int64_t>(std::time(nullptr));
        favorites_.insert(favorites_.begin(), std::move(e));
        if (favorites_.size() > 200) favorites_.resize(200);
    }
    save_locked();
}

std::vector<FavoriteEntry> UserStore::favorites() const {
    std::lock_guard<std::mutex> lk(mu_);
    return favorites_;
}

void UserStore::record_history(const HistoryEntry& entry) {
    std::lock_guard<std::mutex> lk(mu_);
    history_.erase(std::remove_if(history_.begin(), history_.end(),
                                  [&](const HistoryEntry& h) { return h.series_id == entry.series_id; }),
                   history_.end());
    HistoryEntry e = entry;
    if (e.updated_at == 0) e.updated_at = static_cast<int64_t>(std::time(nullptr));
    history_.insert(history_.begin(), std::move(e));
    if (history_.size() > 200) history_.resize(200);
    save_locked();
}

bool UserStore::find_history(const std::string& series_id, HistoryEntry& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& h : history_) {
        if (h.series_id == series_id) {
            out = h;
            return true;
        }
    }
    return false;
}

std::vector<HistoryEntry> UserStore::history() const {
    std::lock_guard<std::mutex> lk(mu_);
    return history_;
}

UserSettings UserStore::settings() const {
    std::lock_guard<std::mutex> lk(mu_);
    return settings_;
}

void UserStore::update_settings(const UserSettings& s) {
    std::lock_guard<std::mutex> lk(mu_);
    settings_ = s;
    save_locked();
}

} // namespace hg
