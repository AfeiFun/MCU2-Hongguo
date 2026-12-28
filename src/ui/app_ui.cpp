#include "ui/app_ui.h"
#include "common/base64.h"
#include "common/log.h"

#include <GLES2/gl2.h>
#include <imgui/imgui.h>
#include <imgui/backends/imgui_impl_opengl3.h>
#include <imgui/misc/freetype/imgui_freetype.h>
#include <qrcodegen/qrcodegen.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

namespace hg {

namespace {
constexpr const char* kTag = "ui";

double mono_sec() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void format_time(double sec, char* buf, size_t sz) {
    if (sec < 0 || !std::isfinite(sec)) sec = 0;
    int s = static_cast<int>(sec);
    std::snprintf(buf, sz, "%02d:%02d", s / 60, s % 60);
}

struct HotKeyword {
    const char* query;
    const char* zh;
    const char* en;
};
const HotKeyword kHotKeywords[] = {
    {"重生", "重生", "Rebirth"}, {"逆袭", "逆袭", "Comeback"}, {"甜宠", "甜宠", "Romance"},
    {"古装", "古装", "Costume"}, {"战神", "战神", "War God"}, {"末世", "末世", "Apocalypse"},
    {"都市", "都市", "Urban"}, {"悬疑", "悬疑", "Mystery"}, {"漫剧", "漫剧", "Animated"},
    {"神医", "神医", "Healer"}, {"穿越", "穿越", "Time Travel"}, {"萌宝", "萌宝", "Cute Baby"}
};

} // namespace

AppUi::AppUi(ProtocolHost& proto, PlayerEngine& player, UserStore& store,
             TeslaIntegration& tesla, QrSearchServer& qr_server)
    : proto_(proto), player_(player), store_(store), tesla_(tesla), qr_server_(qr_server), covers_(48) {
    english_ = store_.settings().language == "en";
    account_qr_status_ = tr("请用手机红果短剧 App 扫码登录", "Scan with the Hongguo Drama app to sign in");
}

AppUi::~AppUi() {
    covers_.stop();
}

void AppUi::init_gl(const std::string& font_path) {
    if (gl_ready_) return;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;

    // Warm dark cinema theme with Hongguo crimson accents
    ImGui::StyleColorsDark();
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 0.0f;
    st.FrameRounding = 12.0f;
    st.ChildRounding = 14.0f;
    st.GrabRounding = 10.0f;
    st.ScrollbarRounding = 8.0f;
    st.ScrollbarSize = 14.0f;
    st.FramePadding = ImVec2(14, 10);
    st.ItemSpacing = ImVec2(14, 14);
    st.WindowBorderSize = 0.0f;
    st.ChildBorderSize = 1.0f;

    ImVec4* c = st.Colors;
    c[ImGuiCol_WindowBg]        = ImVec4(0.06f, 0.07f, 0.09f, 1.00f);
    c[ImGuiCol_ChildBg]         = ImVec4(0.10f, 0.11f, 0.15f, 1.00f);
    c[ImGuiCol_Border]          = ImVec4(0.20f, 0.22f, 0.28f, 0.60f);
    c[ImGuiCol_Button]          = ImVec4(0.16f, 0.18f, 0.24f, 1.00f);
    c[ImGuiCol_ButtonHovered]   = ImVec4(0.24f, 0.27f, 0.35f, 1.00f);
    c[ImGuiCol_ButtonActive]    = ImVec4(0.86f, 0.22f, 0.21f, 1.00f);
    c[ImGuiCol_SliderGrab]      = ImVec4(0.92f, 0.26f, 0.24f, 1.00f);
    c[ImGuiCol_SliderGrabActive]= ImVec4(1.00f, 0.36f, 0.34f, 1.00f);
    c[ImGuiCol_FrameBg]         = ImVec4(0.14f, 0.16f, 0.22f, 1.00f);
    c[ImGuiCol_Text]            = ImVec4(0.95f, 0.96f, 0.98f, 1.00f);
    c[ImGuiCol_TextDisabled]    = ImVec4(0.58f, 0.62f, 0.70f, 1.00f);

    // Load NotoSansCJKsc via FreeType (simplified Chinese full range)
    io.Fonts->FontBuilderIO = ImGuiFreeType::GetBuilderForFreeType();
    ImFontConfig cfg;
    cfg.OversampleH = 1;
    cfg.OversampleV = 1;
    if (!font_path.empty() && ::access(font_path.c_str(), R_OK) == 0) {
        io.Fonts->AddFontFromFileTTF(font_path.c_str(), 26.0f, &cfg, io.Fonts->GetGlyphRangesChineseFull());
        HG_LOGI(kTag, "Loaded CJK font: %s", font_path.c_str());
    } else {
        io.Fonts->AddFontDefault();
        HG_LOGW(kTag, "CJK font missing (%s), using default font", font_path.c_str());
    }

    ImGui_ImplOpenGL3_Init("#version 100");
    covers_.start();
    gl_ready_ = true;
    account_ = proto_.account_status(false);
    account_checked_ = true;

    // Initial load: hot-drama ranking
    request_browse("hot-drama", 1, false);
}

void AppUi::shutdown_gl() {
    if (!gl_ready_) return;
    covers_.stop();
    covers_.clear_gl();
    if (qr_tex_) {
        glDeleteTextures(1, &qr_tex_);
        qr_tex_ = 0;
    }
    if (account_qr_tex_) {
        glDeleteTextures(1, &account_qr_tex_);
        account_qr_tex_ = 0;
    }
    ImGui_ImplOpenGL3_Shutdown();
    ImGui::DestroyContext();
    gl_ready_ = false;
}

void AppUi::push_touch(const TouchEvent& ev) {
    std::lock_guard<std::mutex> lk(input_mu_);
    touch_q_.push_back(ev);
}

void AppUi::on_wheel_key(WheelKey key) {
    std::lock_guard<std::mutex> lk(ext_mu_);
    pending_wheel_.push_back(key);
}

void AppUi::on_phone_search(const std::string& keyword) {
    std::lock_guard<std::mutex> lk(ext_mu_);
    pending_phone_kw_ = keyword;
}

void AppUi::on_episode_ended() {
    pending_ep_ended_.store(true);
}

void AppUi::on_window_hidden() {
    save_current_progress();
    player_fullscreen_ = false;
    if (tab_ == Tab::Player) {
        player_.set_paused(true);
        tesla_.set_media_playing(false);
    }
}

std::string AppUi::episode_label_text(const std::string& raw) const {
    static const std::string kPrefix = "@watched:";
    if (raw.rfind(kPrefix, 0) != 0) return raw;
    const int ep = std::max(1, std::atoi(raw.c_str() + kPrefix.size()));
    if (english_) return "Watched ep. " + std::to_string(ep);
    return "看到第 " + std::to_string(ep) + " 集";
}

void AppUi::request_browse(const std::string& category, int page, bool append) {
    uint64_t seq = ++task_seq_;
    cur_category_ = category;
    loading_ = true;
    status_msg_ = tr("正在加载短剧列表…", "Loading dramas…");
    if (!append) list_items_.clear();

    std::thread([this, seq, category, page, append]() {
        AsyncTaskResult r;
        r.kind = 1;
        r.seq = seq;
        r.append = append;
        r.browse = proto_.browse(category, "", page);
        std::lock_guard<std::mutex> lk(task_mu_);
        task_results_.push_back(std::move(r));
    }).detach();
}

void AppUi::request_search(const std::string& keyword, int page, bool append) {
    if (keyword.empty()) return;
    uint64_t seq = ++task_seq_;
    search_keyword_ = keyword;
    loading_ = true;
    status_msg_ = std::string(tr("正在搜索「", "Searching “")) + keyword + tr("」…", "…”");
    if (!append) search_items_.clear();

    std::thread([this, seq, keyword, page, append]() {
        AsyncTaskResult r;
        r.kind = 2;
        r.seq = seq;
        r.append = append;
        r.browse = proto_.search(keyword, page);
        std::lock_guard<std::mutex> lk(task_mu_);
        task_results_.push_back(std::move(r));
    }).detach();
}

void AppUi::open_drama(const std::string& series_id, const std::string& fallback_title, const std::string& fallback_cover) {
    if (tab_ != Tab::Player) prev_tab_ = tab_;
    tab_ = Tab::Player;
    pure_video_mode_ = false;
    player_fullscreen_ = false;
    controls_visible_ = true;
    last_touch_time_ = mono_sec();
    cur_detail_ = DramaDetail{};
    cur_detail_.series_id = series_id;
    cur_detail_.title = fallback_title;
    cur_detail_.cover = fallback_cover;
    cur_ep_idx_ = 0;
    loading_ = true;
    status_msg_ = tr("正在加载剧集目录…", "Loading episodes…");
    player_.stop();

    uint64_t seq = ++task_seq_;
    std::thread([this, seq, series_id]() {
        AsyncTaskResult r;
        r.kind = 3;
        r.seq = seq;
        r.detail = proto_.detail(series_id);
        std::lock_guard<std::mutex> lk(task_mu_);
        task_results_.push_back(std::move(r));
    }).detach();
}

void AppUi::play_episode_index(int idx, double start_pos) {
    if (cur_detail_.episodes.empty()) return;
    idx = std::clamp(idx, 0, static_cast<int>(cur_detail_.episodes.size()) - 1);
    cur_ep_idx_ = idx;
    const auto& ep = cur_detail_.episodes[static_cast<size_t>(idx)];
    auto st = store_.settings();
    player_.set_speed(st.playback_speed);
    player_.play_episode(cur_detail_.series_id, ep.vid, st.quality, st.prefer_codec, start_pos);
    tesla_.set_media_playing(true, cur_detail_.title, ep.title);

    // Prefetch next episode in background
    if (idx + 1 < static_cast<int>(cur_detail_.episodes.size())) {
        const auto& next_ep = cur_detail_.episodes[static_cast<size_t>(idx + 1)];
        player_.prefetch_episode(cur_detail_.series_id, next_ep.vid, st.quality, st.prefer_codec);
    }
    save_current_progress();
}

void AppUi::step_episode(int delta) {
    if (cur_detail_.episodes.empty()) return;
    int next = cur_ep_idx_ + delta;
    if (next >= 0 && next < static_cast<int>(cur_detail_.episodes.size())) {
        play_episode_index(next, 0.0);
    }
}

void AppUi::save_current_progress() {
    if (cur_detail_.series_id.empty() || cur_detail_.episodes.empty()) return;
    auto ps = player_.status();
    HistoryEntry h;
    h.series_id = cur_detail_.series_id;
    h.title = cur_detail_.title;
    h.cover = cur_detail_.cover;
    h.episode_index = cur_ep_idx_ + 1;
    h.total_episodes = static_cast<int>(cur_detail_.episodes.size());
    h.position_sec = ps.position_sec;
    store_.record_history(h);
    last_save_time_ = mono_sec();
}

void AppUi::request_account_status(bool verify) {
    if (account_op_busy_) return;
    account_op_busy_ = true;
    std::thread([this, verify]() {
        AsyncTaskResult r;
        r.kind = 10;
        r.account = proto_.account_status(verify);
        std::lock_guard<std::mutex> lk(account_mu_);
        account_results_.push_back(std::move(r));
    }).detach();
}

void AppUi::start_account_qr() {
    if (account_op_busy_ || qr_poll_busy_) return;
    account_op_busy_ = true;
    account_error_.clear();
    account_qr_status_ = tr("正在获取红果登录二维码…", "Loading Hongguo sign-in QR…");
    std::thread([this]() {
        AsyncTaskResult r;
        r.kind = 11;
        r.account_qr = proto_.account_start_qr();
        std::lock_guard<std::mutex> lk(account_mu_);
        account_results_.push_back(std::move(r));
    }).detach();
}

void AppUi::poll_account_qr() {
    if (qr_poll_busy_ || account_qr_login_id_.empty()) return;
    qr_poll_busy_ = true;
    const std::string login_id = account_qr_login_id_;
    std::thread([this, login_id]() {
        AsyncTaskResult r;
        r.kind = 12;
        r.account_qr = proto_.account_poll_qr(login_id);
        std::lock_guard<std::mutex> lk(account_mu_);
        account_results_.push_back(std::move(r));
    }).detach();
}

void AppUi::logout_account() {
    if (account_op_busy_) return;
    account_op_busy_ = true;
    std::thread([this]() {
        AsyncTaskResult r;
        r.kind = 13;
        r.account = proto_.account_logout();
        std::lock_guard<std::mutex> lk(account_mu_);
        account_results_.push_back(std::move(r));
    }).detach();
}

void AppUi::request_cloud_favorites() {
    if (account_op_busy_ || !account_.signed_in) return;
    account_op_busy_ = true;
    cloud_favorites_status_ = tr("正在读取红果云端收藏…", "Loading cloud favorites…");
    std::thread([this]() {
        AsyncTaskResult r;
        r.kind = 14;
        r.browse = proto_.account_favorites();
        std::lock_guard<std::mutex> lk(account_mu_);
        account_results_.push_back(std::move(r));
    }).detach();
}

void AppUi::request_cloud_history() {
    if (account_op_busy_ || !account_.signed_in) return;
    account_op_busy_ = true;
    cloud_history_status_ = tr("正在读取红果云端观看记录…", "Loading cloud history…");
    std::thread([this]() {
        AsyncTaskResult r;
        r.kind = 15;
        r.cloud_history = proto_.account_history();
        std::lock_guard<std::mutex> lk(account_mu_);
        account_results_.push_back(std::move(r));
    }).detach();
}

void AppUi::drain_async_results() {
    // Handle phone search push
    std::string phone_kw;
    std::deque<WheelKey> wheels;
    {
        std::lock_guard<std::mutex> lk(ext_mu_);
        if (!pending_phone_kw_.empty()) {
            phone_kw = std::move(pending_phone_kw_);
            pending_phone_kw_.clear();
        }
        wheels.swap(pending_wheel_);
    }
    if (!phone_kw.empty()) {
        tab_ = Tab::Search;
        request_search(phone_kw, 1, false);
    }
    for (WheelKey k : wheels) {
        if (tab_ != Tab::Player) continue;
        if (k == WheelKey::PlayPause) player_.toggle_pause();
        else if (k == WheelKey::Next) step_episode(+1);
        else if (k == WheelKey::Prev) step_episode(-1);
    }
    if (pending_ep_ended_.exchange(false) && tab_ == Tab::Player) {
        if (cur_ep_idx_ + 1 < static_cast<int>(cur_detail_.episodes.size())) {
            step_episode(+1);
        }
    }

    std::deque<AsyncTaskResult> batch;
    {
        std::lock_guard<std::mutex> lk(task_mu_);
        batch.swap(task_results_);
    }
    for (auto& r : batch) {
        if (r.seq != task_seq_.load()) continue; // stale
        loading_ = false;
        if (r.kind == 1) {
            if (r.browse.success) {
                if (r.append) list_items_.insert(list_items_.end(), r.browse.results.begin(), r.browse.results.end());
                else list_items_ = std::move(r.browse.results);
                cur_page_ = r.browse.page;
                cur_has_more_ = r.browse.has_more;
                status_msg_.clear();
            } else {
                status_msg_ = r.browse.error.empty() ? tr("加载失败，请点击重试", "Failed to load. Tap to retry.") : r.browse.error;
            }
        } else if (r.kind == 2) {
            if (r.browse.success) {
                if (r.append) search_items_.insert(search_items_.end(), r.browse.results.begin(), r.browse.results.end());
                else search_items_ = std::move(r.browse.results);
                search_page_ = r.browse.page;
                search_has_more_ = r.browse.has_more;
                status_msg_ = search_items_.empty() ? tr("没有找到相关短剧", "No matching dramas found") : "";
            } else {
                status_msg_ = r.browse.error.empty() ? tr("搜索失败", "Search failed") : r.browse.error;
            }
        } else if (r.kind == 3) {
            if (r.detail.success && !r.detail.episodes.empty()) {
                if (r.detail.title.empty()) r.detail.title = cur_detail_.title;
                if (r.detail.cover.empty()) r.detail.cover = cur_detail_.cover;
                cur_detail_ = std::move(r.detail);
                status_msg_.clear();
                HistoryEntry hist;
                int start_ep = 0;
                double start_sec = 0.0;
                if (store_.find_history(cur_detail_.series_id, hist)) {
                    start_ep = std::clamp(hist.episode_index - 1, 0, static_cast<int>(cur_detail_.episodes.size()) - 1);
                    start_sec = hist.position_sec;
                } else {
                    auto cit = cloud_resume_.find(cur_detail_.series_id);
                    if (cit != cloud_resume_.end()) {
                        start_ep = std::clamp(cit->second.episode_index - 1, 0,
                                              static_cast<int>(cur_detail_.episodes.size()) - 1);
                        start_sec = std::max(0.0, cit->second.position_sec);
                    }
                }
                play_episode_index(start_ep, start_sec);
            } else {
                status_msg_ = r.detail.error.empty() ? tr("获取分集失败", "Failed to load episodes") : r.detail.error;
            }
        }
    }

    std::deque<AsyncTaskResult> account_batch;
    {
        std::lock_guard<std::mutex> lk(account_mu_);
        account_batch.swap(account_results_);
    }
    for (auto& r : account_batch) {
        if (r.kind == 10) {
            account_op_busy_ = false;
            account_checked_ = true;
            account_ = r.account;
            account_error_ = r.account.error;
            if (account_.signed_in) {
                account_qr_login_id_.clear();
                account_qr_status_.clear();
            }
        } else if (r.kind == 11) {
            account_op_busy_ = false;
            if (r.account_qr.success && !r.account_qr.login_id.empty() && !r.account_qr.image.empty()) {
                account_qr_login_id_ = r.account_qr.login_id;
                account_qr_image_ = r.account_qr.image;
                account_qr_expires_at_ = mono_sec() + std::max(30, r.account_qr.expires_in);
                account_qr_next_poll_ = mono_sec() + 1.0;
                account_qr_status_ = tr("请打开红果短剧 App，扫一扫登录（等待扫码）",
                                        "Open Hongguo Drama and scan to sign in (waiting)");
                account_error_.clear();
                HG_LOGI(kTag, "Account QR ready (%d s)", r.account_qr.expires_in);
            } else {
                account_qr_login_id_.clear();
                account_qr_next_start_ = mono_sec() + 2.0;
                account_error_ = r.account_qr.error.empty() ? tr("获取二维码失败，请稍后重试", "Failed to get QR code. Try again later.") : r.account_qr.error;
                account_qr_status_ = tr("二维码获取失败", "QR code failed");
                HG_LOGW(kTag, "Account QR start failed: %s", account_error_.c_str());
            }
        } else if (r.kind == 12) {
            qr_poll_busy_ = false;
            if (r.account_qr.signed_in) {
                account_ = r.account_qr.account;
                account_checked_ = true;
                account_qr_login_id_.clear();
                account_qr_image_.clear();
                account_qr_image_cached_.clear();
                account_qr_status_.clear();
                account_error_.clear();
                cloud_favorites_loaded_ = false;
                cloud_history_loaded_ = false;
                if (account_qr_tex_) {
                    glDeleteTextures(1, &account_qr_tex_);
                    account_qr_tex_ = 0;
                }
                HG_LOGI(kTag, "Hongguo account signed in: %s",
                        account_.nickname.empty() ? account_.id.c_str() : account_.nickname.c_str());
            } else if (r.account_qr.status == "expired") {
                const bool stale_after_refresh = account_qr_login_id_.empty();
                account_qr_login_id_.clear();
                account_qr_status_ = tr("二维码已过期，请点击刷新", "QR code expired. Tap refresh.");
                account_error_.clear();
                // If the user explicitly pressed refresh while a poll was in flight,
                // immediately fetch the replacement QR instead of waiting for a tap.
                account_qr_next_start_ = stale_after_refresh ? 0.0 : mono_sec() + 300.0;
            } else if (!r.account_qr.success) {
                account_error_ = r.account_qr.error.empty() ? tr("扫码状态查询失败", "QR status check failed") : r.account_qr.error;
                account_qr_next_poll_ = mono_sec() + 2.5;
                HG_LOGW(kTag, "Account QR poll failed: %s", account_error_.c_str());
            } else {
                account_qr_status_ = tr("二维码已显示，等待手机扫码确认…", "QR shown. Waiting for phone confirmation…");
                account_error_.clear();
                account_qr_next_poll_ = mono_sec() + 1.5;
            }
        } else if (r.kind == 13) {
            account_op_busy_ = false;
            account_ = r.account;
            account_checked_ = true;
            account_error_ = r.account.error;
            account_qr_login_id_.clear();
            account_qr_image_.clear();
            account_qr_image_cached_.clear();
            cloud_favorites_.clear();
            cloud_history_items_.clear();
            cloud_resume_.clear();
            favorites_cloud_view_ = false;
            history_cloud_view_ = false;
            cloud_favorites_loaded_ = false;
            cloud_history_loaded_ = false;
            cloud_favorites_status_.clear();
            cloud_history_status_.clear();
            account_qr_status_ = tr("请用手机红果短剧 App 扫码登录", "Scan with the Hongguo Drama app to sign in");
            account_qr_next_start_ = mono_sec();
            if (account_qr_tex_) {
                glDeleteTextures(1, &account_qr_tex_);
                account_qr_tex_ = 0;
            }
        } else if (r.kind == 14) {
            account_op_busy_ = false;
            if (r.browse.success) {
                cloud_favorites_ = std::move(r.browse.results);
                cloud_favorites_loaded_ = true;
                cloud_favorites_status_.clear();
            } else {
                cloud_favorites_status_ = r.browse.error.empty() ? tr("读取红果云端收藏失败", "Failed to load cloud favorites") : r.browse.error;
                if (!r.browse.error.empty() && r.browse.error.find("登录") != std::string::npos) {
                    account_.signed_in = false;
                }
            }
        } else if (r.kind == 15) {
            account_op_busy_ = false;
            if (r.cloud_history.success) {
                cloud_history_items_.clear();
                cloud_resume_.clear();
                for (const auto& h : r.cloud_history.items) {
                    DramaItem d;
                    d.series_id = h.series_id;
                    d.title = h.title;
                    d.cover = h.cover;
                    d.episode_count = h.total_episodes;
                    d.episode_label = "@watched:" + std::to_string(std::max(1, h.episode_index));
                    cloud_history_items_.push_back(std::move(d));
                    cloud_resume_[h.series_id] = h;
                }
                cloud_history_loaded_ = true;
                cloud_history_status_.clear();
            } else {
                cloud_history_status_ = r.cloud_history.error.empty() ? tr("读取红果云端历史失败", "Failed to load cloud history") : r.cloud_history.error;
                if (!r.cloud_history.error.empty() && r.cloud_history.error.find("登录") != std::string::npos) {
                    account_.signed_in = false;
                }
            }
        }
    }
}

void AppUi::update_qr_texture_gl() {
    std::string url = qr_server_.access_url();
    if (qr_tex_ && url == qr_url_cached_) return;
    qr_url_cached_ = url;

    uint8_t qr[qrcodegen_BUFFER_LEN_MAX];
    uint8_t temp[qrcodegen_BUFFER_LEN_MAX];
    if (!qrcodegen_encodeText(url.c_str(), temp, qr, qrcodegen_Ecc_MEDIUM,
                              qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                              qrcodegen_Mask_AUTO, true)) {
        return;
    }
    int sz = qrcodegen_getSize(qr);
    int border = 3;
    int dim = sz + border * 2;
    std::vector<uint8_t> rgba(static_cast<size_t>(dim) * dim * 4, 255);
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            if (qrcodegen_getModule(qr, x, y)) {
                size_t idx = (static_cast<size_t>(y + border) * dim + (x + border)) * 4;
                rgba[idx + 0] = 16;
                rgba[idx + 1] = 18;
                rgba[idx + 2] = 24;
                rgba[idx + 3] = 255;
            }
        }
    }
    if (!qr_tex_) glGenTextures(1, &qr_tex_);
    glBindTexture(GL_TEXTURE_2D, qr_tex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, dim, dim, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
}

void AppUi::update_account_qr_texture_gl() {
    if (account_qr_image_.empty()) return;
    if (account_qr_tex_ && account_qr_image_ == account_qr_image_cached_) return;
    size_t comma = account_qr_image_.find(',');
    if (comma == std::string::npos) return;
    std::vector<uint8_t> raw = base64_decode(account_qr_image_.substr(comma + 1));
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
    if (!CoverCache::decode_image(raw, w, h, rgba) || w <= 0 || h <= 0) {
        account_error_ = tr("红果登录二维码图片解码失败，请点击刷新", "Failed to decode the sign-in QR code. Tap refresh.");
        return;
    }
    if (!account_qr_tex_) glGenTextures(1, &account_qr_tex_);
    glBindTexture(GL_TEXTURE_2D, account_qr_tex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    account_qr_image_cached_ = account_qr_image_;
}

void AppUi::render_top_bar(float pad_x, float w, bool maximized) {
    const bool compact = english_ && !maximized;
    if (compact) ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 10.0f));
    const float title_gap = compact ? 12.0f : 20.0f;
    const float nav_gap = compact ? 6.0f : 10.0f;

    ImGui::SetCursorPosX(pad_x);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.96f, 0.30f, 0.28f, 1.0f));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(english_ ? (maximized ? "Hongguo Drama" : "Hongguo") : "红果短剧");
    ImGui::PopStyleColor();
    ImGui::SameLine(0, title_gap);

    auto nav_btn = [&](const char* label, Tab t, const char* cat) {
        bool active = (tab_ == t);
        if (active) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.86f, 0.22f, 0.21f, 1.0f));
        if (ImGui::Button(label, ImVec2(0, 48))) {
            if (tab_ == Tab::Player) {
                save_current_progress();
                player_.stop();
                tesla_.set_media_playing(false);
            }
            player_fullscreen_ = false;
            tab_ = t;
            if (cat && cat[0]) request_browse(cat, 1, false);
        }
        if (active) ImGui::PopStyleColor();
        ImGui::SameLine(0, nav_gap);
    };

    nav_btn(tr("热播榜", "Hot"), Tab::Hot, "hot-drama");
    nav_btn(tr("新剧榜", "New"), Tab::New, "new-drama");
    nav_btn(tr("真人剧", "Live"), Tab::Real, "real-drama");
    nav_btn(tr("漫剧", "Comic"), Tab::Comic, "comic-drama");
    nav_btn(tr("AI剧", "AI"), Tab::Ai, "ai-drama");
    nav_btn(tr("搜剧", "Search"), Tab::Search, nullptr);
    nav_btn(tr("收藏", "Saved"), Tab::Favorites, nullptr);
    nav_btn(tr("历史", "History"), Tab::History, nullptr);

    // Right-aligned account entry + language toggle + Fullscreen / Card mode toggle
    const float btn_w = maximized ? 112.0f : 96.0f;
    const float lang_w = maximized ? 68.0f : 58.0f;
    const float acc_w = maximized ? (account_.signed_in ? 296.0f : 142.0f)
                                  : (account_.signed_in ? 108.0f : 92.0f);
    const float right_gap = maximized ? 12.0f : 8.0f;
    const float right_block = acc_w + right_gap + lang_w + right_gap + btn_w;
    ImGui::SameLine(std::max(ImGui::GetCursorPosX() + right_gap, w - pad_x - right_block));
    if (tab_ == Tab::Account) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.86f, 0.22f, 0.21f, 1.0f));
    std::string acc_label = english_ ? "Sign in" : (maximized ? "登录红果" : "登录");
    if (account_.signed_in) {
        if (maximized) {
            std::string nick = account_.nickname.empty() ? tr("我的账号", "My account") : account_.nickname;
            const size_t max_bytes = english_ ? 18 : 21;
            if (nick.size() > max_bytes) {
                size_t cut = max_bytes;
                while (cut > 0 && (static_cast<unsigned char>(nick[cut]) & 0xC0) == 0x80) --cut;
                nick.resize(cut);
                nick += "…";
            }
            acc_label = std::string(tr("账号：", "Account: ")) + nick;
        } else {
            acc_label = tr("账号", "Account");
        }
    }
    if (ImGui::Button(acc_label.c_str(), ImVec2(acc_w, 48))) {
        if (tab_ == Tab::Player) {
            save_current_progress();
            player_.stop();
            tesla_.set_media_playing(false);
        }
        player_fullscreen_ = false;
        tab_ = Tab::Account;
        if (!account_checked_) request_account_status(true);
    }
    if (tab_ == Tab::Account) ImGui::PopStyleColor();

    ImGui::SameLine(0, right_gap);
    if (ImGui::Button(english_ ? "中" : "EN", ImVec2(lang_w, 48))) {
        english_ = !english_;
        auto st = store_.settings();
        st.language = english_ ? "en" : "zh";
        store_.update_settings(st);
        if (!account_.signed_in && account_qr_login_id_.empty() && !account_op_busy_) {
            account_qr_status_ = tr("请用手机红果短剧 App 扫码登录", "Scan with the Hongguo Drama app to sign in");
        }
    }

    ImGui::SameLine(std::max(ImGui::GetCursorPosX() + right_gap, w - pad_x - btn_w));
    if (ImGui::Button(maximized ? tr("切卡片", "Card") : tr("切全屏", "Full"), ImVec2(btn_w, 48))) {
        auto s = store_.settings();
        s.fullscreen = !maximized;
        store_.update_settings(s);
        tesla_.set_fullscreen(s.fullscreen);
    }
    if (compact) ImGui::PopStyleVar();
}

void AppUi::render_grid(const std::vector<DramaItem>& items, bool show_load_more, bool is_search) {
    ImGui::BeginChild("drama_grid", ImVec2(0, 0), false);
    if (std::fabs(pending_scroll_delta_) > 0.1f) {
        ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() - pending_scroll_delta_, 0.0f, ImGui::GetScrollMaxY()));
        pending_scroll_delta_ = 0.0f;
    }

    if (!status_msg_.empty()) {
        ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.30f, 1.0f), "%s", status_msg_.c_str());
        if (!loading_ && !is_search) {
            ImGui::SameLine(0, 16);
            if (ImGui::Button(tr("重试", "Retry"), ImVec2(96, 44))) request_browse(cur_category_, 1, false);
        }
        ImGui::Spacing();
    }

    float avail_w = ImGui::GetContentRegionAvail().x;
    int cols = (avail_w >= 1400.0f) ? 5 : (avail_w >= 980.0f) ? 4 : 3;
    float gap = 18.0f;
    float card_w = (avail_w - gap * (cols - 1) - 16.0f) / cols;
    float poster_h = card_w * 1.32f;
    float card_h = poster_h + 78.0f;

    for (size_t i = 0; i < items.size(); ++i) {
        if (i % cols != 0) ImGui::SameLine(0, gap);
        const auto& d = items[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::BeginChild("card", ImVec2(card_w, card_h), true,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        ImVec2 p0 = ImGui::GetCursorScreenPos();
        uint32_t tex = covers_.get_or_request(d.cover);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 p1(p0.x + card_w - 16.0f, p0.y + poster_h - 8.0f);
        if (tex) {
            dl->AddImageRounded(static_cast<ImTextureID>(static_cast<uintptr_t>(tex)),
                                p0, p1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 10.0f);
        } else {
            dl->AddRectFilled(p0, p1, IM_COL32(34, 38, 50, 255), 10.0f);
            dl->AddText(ImVec2(p0.x + 14, p0.y + poster_h * 0.45f), IM_COL32(140, 150, 170, 255),
                        tr("加载封面…", "Loading cover…"));
        }

        // Invisible clickable hit area over entire card
        ImGui::SetCursorScreenPos(p0);
        if (ImGui::InvisibleButton("hit", ImVec2(card_w - 16.0f, card_h - 16.0f))) {
            open_drama(d.series_id, d.title, d.cover);
        }

        ImGui::SetCursorScreenPos(ImVec2(p0.x + 2, p1.y + 8));
        ImGui::PushTextWrapPos(p0.x + card_w - 18.0f);
        ImGui::TextUnformatted(d.title.c_str());
        ImGui::PopTextWrapPos();

        std::string ep_text = episode_label_text(d.episode_label);
        if (ep_text.empty() && d.episode_count > 0) {
            ep_text = english_ ? (std::to_string(d.episode_count) + (d.episode_count == 1 ? " episode" : " episodes"))
                               : ("共 " + std::to_string(d.episode_count) + " 集");
        }
        if (!ep_text.empty()) {
            ImGui::SetCursorScreenPos(ImVec2(p0.x + 2, p1.y + 42));
            ImGui::TextDisabled("%s", ep_text.c_str());
        }

        ImGui::EndChild();
        ImGui::PopID();
    }

    if (show_load_more && !loading_) {
        ImGui::Spacing();
        if (ImGui::Button(tr("加载下一页", "Load more"), ImVec2(240, 56))) {
            if (is_search) request_search(search_keyword_, search_page_ + 1, true);
            else request_browse(cur_category_, cur_page_ + 1, true);
        }
    }
    ImGui::EndChild();
}

void AppUi::render_search_page(float w, float h) {
    (void)h;
    update_qr_texture_gl();

    ImGui::BeginChild("search_top", ImVec2(0, 240), true);
    // Left: QR code
    ImGui::BeginGroup();
    if (qr_tex_) {
        ImGui::Image(static_cast<ImTextureID>(static_cast<uintptr_t>(qr_tex_)), ImVec2(196, 196));
    }
    ImGui::EndGroup();

    ImGui::SameLine(0, 24);
    ImGui::BeginGroup();
    ImGui::TextUnformatted(tr("手机扫码搜剧（同 Wi-Fi / 热点）", "Scan to search (same Wi-Fi / hotspot)"));
    ImGui::TextDisabled("%s", qr_url_cached_.c_str());
    if (!search_keyword_.empty()) {
        ImGui::TextColored(ImVec4(0.98f, 0.40f, 0.35f, 1.0f),
                           english_ ? "Current search: %s" : "当前搜索：%s", search_keyword_.c_str());
    }
    ImGui::Spacing();
    ImGui::TextDisabled("%s", tr("快捷热词（车屏一键点选）：", "Quick searches:"));
    float start_x = ImGui::GetCursorPosX();
    const int per_row = english_ ? 5 : 6;
    const float kw_w = english_ ? 172.0f : 106.0f;
    for (size_t i = 0; i < sizeof(kHotKeywords) / sizeof(kHotKeywords[0]); ++i) {
        if (i > 0 && i % per_row != 0) ImGui::SameLine(0, 10);
        else if (i > 0) ImGui::SetCursorPosX(start_x);
        if (ImGui::Button(english_ ? kHotKeywords[i].en : kHotKeywords[i].zh, ImVec2(kw_w, 44))) {
            request_search(kHotKeywords[i].query, 1, false);
        }
    }
    ImGui::EndGroup();
    ImGui::EndChild();

    ImGui::Spacing();
    (void)w;
    render_grid(search_items_, search_has_more_, true);
}

void AppUi::render_account_page(float w, float h) {
    (void)w;
    (void)h;
    update_account_qr_texture_gl();

    if (!account_.signed_in) {
        const double now = mono_sec();
        if (!account_qr_login_id_.empty() && now >= account_qr_expires_at_) {
            account_qr_login_id_.clear();
            account_qr_status_ = tr("二维码已过期，请点击刷新", "QR code expired. Tap refresh.");
            account_qr_next_start_ = now + 300.0;
        }
        if (account_qr_login_id_.empty() && !account_op_busy_ && now >= account_qr_next_start_) {
            start_account_qr();
        }
        if (!account_qr_login_id_.empty() && !qr_poll_busy_ && !account_op_busy_ &&
            now >= account_qr_next_poll_ && now < account_qr_expires_at_) {
            poll_account_qr();
        }
    }

    ImGui::BeginChild("account_box", ImVec2(0, 0), true);
    ImGui::TextColored(ImVec4(0.96f, 0.30f, 0.28f, 1.0f), "%s", tr("红果账号", "Hongguo Account"));
    ImGui::Separator();

    if (account_.signed_in) {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.55f, 1.0f), "%s", tr("已登录红果账号", "Signed in to Hongguo"));
        ImGui::Text(english_ ? "Name: %s" : "昵称：%s",
                    account_.nickname.empty() ? tr("红果用户", "Hongguo user") : account_.nickname.c_str());
        ImGui::TextDisabled(english_ ? "Account ID: %s" : "账号 ID：%s", account_.id.c_str());
        if (!account_error_.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.76f, 0.35f, 1.0f), "%s", account_error_.c_str());
        }
        ImGui::Spacing();
        const auto btn_w = [](const char* label, float min_w) {
            return std::max(min_w, ImGui::CalcTextSize(label).x + 36.0f);
        };
        const char* verify_label = tr("重新验证登录态", "Verify sign-in");
        const char* fav_label = tr("查看红果云端收藏", "Cloud favorites");
        const char* hist_label = tr("查看红果云端历史", "Cloud history");
        const char* out_label = tr("退出登录", "Sign out");
        if (ImGui::Button(verify_label, ImVec2(btn_w(verify_label, 190), 56))) request_account_status(true);
        ImGui::SameLine(0, 14);
        if (ImGui::Button(fav_label, ImVec2(btn_w(fav_label, 210), 56))) {
            favorites_cloud_view_ = true;
            tab_ = Tab::Favorites;
            if (!cloud_favorites_loaded_) request_cloud_favorites();
        }
        ImGui::SameLine(0, 14);
        if (ImGui::Button(hist_label, ImVec2(btn_w(hist_label, 210), 56))) {
            history_cloud_view_ = true;
            tab_ = Tab::History;
            if (!cloud_history_loaded_) request_cloud_history();
        }
        ImGui::SameLine(0, 14);
        if (ImGui::Button(out_label, ImVec2(btn_w(out_label, 140), 56))) logout_account();

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::TextDisabled("%s", tr("登录态仅保存在车机本地 /home/thirdparty/hongguo/state/account_session.json（权限 0600）。",
                                     "Sign-in state is stored only on the car at /home/thirdparty/hongguo/state/account_session.json (mode 0600)."));
        ImGui::TextDisabled("%s", tr("在顶部「收藏」「历史」页可切换查看本机数据或红果云端数据。",
                                     "Use Saved / History to switch between local and Hongguo cloud data."));
    } else {
        ImGui::Spacing();
        ImGui::TextUnformatted(tr("手机扫码登录红果账号", "Scan to sign in to Hongguo"));
        ImGui::TextDisabled("%s", tr("登录后可查看红果云端收藏、云端观看历史，并自动续播上次进度。",
                                      "Sign in to view cloud favorites and history, and resume your last episode."));
        ImGui::Spacing();

        ImGui::BeginGroup();
        if (account_qr_tex_) {
            ImGui::Image(static_cast<ImTextureID>(static_cast<uintptr_t>(account_qr_tex_)), ImVec2(320, 320));
        } else {
            ImGui::Dummy(ImVec2(320, 320));
            ImVec2 p = ImGui::GetItemRectMin();
            ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + 320, p.y + 320), IM_COL32(24, 28, 38, 255), 12.0f);
            ImGui::GetWindowDrawList()->AddText(ImVec2(p.x + 70, p.y + 146), IM_COL32(160, 170, 190, 255),
                                                account_op_busy_ ? tr("正在获取二维码…", "Loading QR code…")
                                                                 : tr("等待二维码", "Waiting for QR code"));
        }
        ImGui::EndGroup();

        ImGui::SameLine(0, 40);
        ImGui::BeginGroup();
        ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.40f, 1.0f), "%s",
                           account_op_busy_ ? tr("正在连接红果登录服务…", "Connecting to Hongguo sign-in…") : account_qr_status_.c_str());
        if (!account_error_.empty()) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 720.0f);
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", account_error_.c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::Spacing();
        ImGui::TextUnformatted(tr("1. 打开手机上的「红果短剧」App", "1. Open the Hongguo Drama app on your phone"));
        ImGui::TextUnformatted(tr("2. 点右上角「扫一扫」，扫描左侧二维码", "2. Tap Scan in the top-right and scan the QR code"));
        ImGui::TextUnformatted(tr("3. 在手机上确认登录，车机将自动刷新为已登录状态",
                                  "3. Confirm sign-in on your phone; the car will update automatically"));
        ImGui::Spacing();
        ImGui::TextDisabled("%s", tr("二维码约 1 分钟有效；若提示过期，点下方按钮重新生成。",
                                      "QR codes expire in about 1 minute. Tap refresh if expired."));
        ImGui::Spacing();
        const auto btn_w = [](const char* label, float min_w) {
            return std::max(min_w, ImGui::CalcTextSize(label).x + 36.0f);
        };
        const char* refresh_label = tr("刷新二维码", "Refresh QR");
        if (ImGui::Button(refresh_label, ImVec2(btn_w(refresh_label, 170), 56))) {
            account_qr_login_id_.clear();
            account_qr_next_start_ = 0.0;
            account_error_.clear();
            if (!account_op_busy_) start_account_qr();
        }
        ImGui::SameLine(0, 14);
        const char* verify_saved = tr("验证已保存登录态", "Verify saved sign-in");
        if (ImGui::Button(verify_saved, ImVec2(btn_w(verify_saved, 210), 56))) request_account_status(true);
        ImGui::EndGroup();
    }
    ImGui::EndChild();
}

void AppUi::render_player_page(float top_y, float w, float h, bool maximized, VideoViewport& out_vp) {
    auto ps = player_.status();
    if (ps.state == PlayState::Playing && mono_sec() - last_save_time_ > 10.0) {
        save_current_progress();
    }

    float pad_x = maximized ? 24.0f : 14.0f;
    float side_w = pure_video_mode_ ? 0.0f : std::clamp(w * 0.36f, 380.0f, 560.0f);
    float video_w = w - pad_x * 2.0f - (side_w > 0.0f ? (side_w + 18.0f) : 0.0f);
    float video_h = h;

    // Report exact viewport to underlying VAAPI GL renderer
    out_vp.active = true;
    out_vp.x = static_cast<int>(pad_x);
    out_vp.y = static_cast<int>(top_y);
    out_vp.w = static_cast<int>(video_w);
    out_vp.h = static_cast<int>(video_h);

    // Transparent overlay child over the video canvas for tap-to-toggle & bottom playback bar
    ImGui::SetCursorPos(ImVec2(pad_x, top_y));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("video_overlay", ImVec2(video_w, video_h), false,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    // Center tap area toggles pause or controls
    float bar_h = 146.0f;
    if (ImGui::InvisibleButton("video_tap", ImVec2(video_w, std::max(60.0f, video_h - bar_h)))) {
        player_.toggle_pause();
        controls_visible_ = true;
        last_touch_time_ = mono_sec();
    }

    // Loading / Error banner centered on video
    if (ps.state == PlayState::Loading || loading_) {
        char msg[128];
        if (ps.download_progress > 0.01f) {
            std::snprintf(msg, sizeof(msg), tr("正在缓冲 %.0f%%…", "Buffering %.0f%%…"), ps.download_progress * 100.0f);
        } else {
            std::snprintf(msg, sizeof(msg), "%s", status_msg_.empty() ? tr("正在解析片源…", "Resolving video source…") : status_msg_.c_str());
        }
        ImVec2 tsz = ImGui::CalcTextSize(msg);
        ImGui::SetCursorPos(ImVec2((video_w - tsz.x) * 0.5f, video_h * 0.45f));
        ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.40f, 1.0f), "%s", msg);
    } else if (ps.state == PlayState::Error) {
        ImGui::SetCursorPos(ImVec2(32.0f, video_h * 0.42f));
        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), tr("播放失败：%s", "Playback failed: %s"), ps.error.c_str());
        ImGui::SetCursorPos(ImVec2(32.0f, video_h * 0.50f));
        if (ImGui::Button(tr("重试当前集", "Retry"), ImVec2(170, 52))) play_episode_index(cur_ep_idx_, 0.0);
        ImGui::SameLine(0, 14);
        if (ImGui::Button(tr("切下一集", "Next ep."), ImVec2(150, 52))) step_episode(+1);
    }

    // Bottom translucent playback control bar
    ImGui::SetCursorPos(ImVec2(8.0f, video_h - bar_h));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.05f, 0.06f, 0.08f, 0.78f));
    ImGui::BeginChild("play_bar", ImVec2(video_w - 16.0f, bar_h - 8.0f), true,
                      ImGuiWindowFlags_NoScrollbar);

    char t_cur[16], t_dur[16];
    format_time(ps.position_sec, t_cur, sizeof(t_cur));
    format_time(ps.duration_sec, t_dur, sizeof(t_dur));

    float pos_val = is_seeking_ ? seek_slider_val_ : static_cast<float>(ps.position_sec);
    float max_val = std::max(1.0f, static_cast<float>(ps.duration_sec));
    ImGui::SetNextItemWidth(video_w - 220.0f);
    if (ImGui::SliderFloat("##seek", &pos_val, 0.0f, max_val, "")) {
        is_seeking_ = true;
        seek_slider_val_ = pos_val;
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        player_.seek(seek_slider_val_);
        is_seeking_ = false;
    }
    ImGui::SameLine(0, 12);
    ImGui::Text("%s / %s · %.2gx", t_cur, t_dur, ps.speed);
    ImGui::NewLine();

    // Control buttons row
    bool is_paused = (ps.state == PlayState::Paused);
    const float gap = 8.0f;
    const float bw = std::clamp((ImGui::GetContentRegionAvail().x - gap * 6.0f) / 7.0f, 68.0f, 110.0f);
    if (english_) ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, ImGui::GetStyle().FramePadding.y));
    if (ImGui::Button(is_paused ? tr("播放", "Play") : tr("暂停", "Pause"), ImVec2(bw, 46))) player_.toggle_pause();
    ImGui::SameLine(0, gap);
    if (ImGui::Button(tr("上集", "Prev"), ImVec2(bw, 46))) step_episode(-1);
    ImGui::SameLine(0, gap);
    if (ImGui::Button(tr("下集", "Next"), ImVec2(bw, 46))) step_episode(+1);
    ImGui::SameLine(0, gap);

    // Speed cycle: 1.0 -> 1.25 -> 1.5 -> 2.0
    if (ImGui::Button(tr("倍速", "Speed"), ImVec2(bw, 46))) {
        float next_spd = (ps.speed < 1.15f) ? 1.25f : (ps.speed < 1.4f) ? 1.5f : (ps.speed < 1.8f) ? 2.0f : 1.0f;
        player_.set_speed(next_spd);
        auto st = store_.settings();
        st.playback_speed = next_spd;
        store_.update_settings(st);
    }
    ImGui::SameLine(0, gap);
    if (ImGui::Button(ps.muted ? tr("静音", "Muted") : tr("声音", "Audio"), ImVec2(bw, 46))) {
        player_.set_muted(!ps.muted);
    }
    ImGui::SameLine(0, gap);
    if (ImGui::Button(pure_video_mode_ ? tr("选集", "List") : tr("纯享", "Video"), ImVec2(bw, 46))) {
        pure_video_mode_ = !pure_video_mode_;
    }
    ImGui::SameLine(0, gap);
    if (ImGui::Button(tr("全屏", "Full"), ImVec2(bw, 46))) {
        player_fullscreen_ = true;
        controls_visible_ = true;
        last_touch_time_ = mono_sec();
        if (!maximized) {
            auto st = store_.settings();
            st.fullscreen = true;
            store_.update_settings(st);
            tesla_.set_fullscreen(true);
        }
    }
    if (english_) ImGui::PopStyleVar();

    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::EndChild();
    ImGui::PopStyleColor();

    // Right side panel: title, favorite, episode grid
    if (!pure_video_mode_ && side_w > 0.0f) {
        ImGui::SetCursorPos(ImVec2(pad_x + video_w + 18.0f, top_y));
        ImGui::BeginChild("ep_panel", ImVec2(side_w, video_h), true);

        if (ImGui::Button(tr("< 返回列表", "< Back"), ImVec2(140, 48))) {
            save_current_progress();
            player_.stop();
            tesla_.set_media_playing(false);
            tab_ = prev_tab_;
        }
        ImGui::SameLine(0, 12);
        bool fav = store_.is_favorite(cur_detail_.series_id);
        if (fav) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.86f, 0.22f, 0.21f, 1.0f));
        if (ImGui::Button(fav ? tr("已收藏", "Saved") : tr("+ 收藏", "+ Save"), ImVec2(118, 48))) {
            FavoriteEntry fe;
            fe.series_id = cur_detail_.series_id;
            fe.title = cur_detail_.title;
            fe.cover = cur_detail_.cover;
            fe.total_episodes = static_cast<int>(cur_detail_.episodes.size());
            store_.toggle_favorite(fe);
        }
        if (fav) ImGui::PopStyleColor();

        ImGui::Spacing();
        ImGui::PushTextWrapPos(side_w - 28.0f);
        ImGui::TextUnformatted(cur_detail_.title.c_str());
        ImGui::PopTextWrapPos();

        if (english_) {
            ImGui::TextDisabled("Ep. %d / %zu · %s %s",
                                cur_ep_idx_ + 1, cur_detail_.episodes.size(),
                                ps.codec.c_str(), ps.quality.c_str());
        } else {
            ImGui::TextDisabled("第 %d / %zu 集 · %s %s",
                                cur_ep_idx_ + 1, cur_detail_.episodes.size(),
                                ps.codec.c_str(), ps.quality.c_str());
        }
        ImGui::Separator();

        // Scrollable episode grid
        ImGui::BeginChild("ep_grid", ImVec2(0, 0), false);
        if (std::fabs(pending_scroll_delta_) > 0.1f && pointer_x_ > pad_x + video_w) {
            ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() - pending_scroll_delta_, 0.0f, ImGui::GetScrollMaxY()));
            pending_scroll_delta_ = 0.0f;
        }
        int ecols = (side_w >= 460.0f) ? 5 : 4;
        float egap = 10.0f;
        float eb_w = (ImGui::GetContentRegionAvail().x - egap * (ecols - 1) - 10.0f) / ecols;
        for (size_t i = 0; i < cur_detail_.episodes.size(); ++i) {
            if (i % ecols != 0) ImGui::SameLine(0, egap);
            bool cur = (static_cast<int>(i) == cur_ep_idx_);
            if (cur) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.86f, 0.22f, 0.21f, 1.0f));
            char num[32];
            std::snprintf(num, sizeof(num), "%zu", i + 1);
            if (ImGui::Button(num, ImVec2(eb_w, 54))) {
                play_episode_index(static_cast<int>(i), 0.0);
            }
            if (cur) ImGui::PopStyleColor();
        }
        ImGui::EndChild();
        ImGui::EndChild();
    }
}

void AppUi::render_fullscreen_player(int win_w, int win_h, bool has_video_frame, VideoViewport& out_vp) {
    auto ps = player_.status();
    if (ps.state == PlayState::Playing && mono_sec() - last_save_time_ > 10.0) {
        save_current_progress();
    }

    // The maximized Tesla window is a 1920x1200 canvas; fullscreen playback uses
    // the whole canvas behind the top status bar and bottom dock, while controls
    // stay inside the tappable safe area.
    out_vp.active = true;
    out_vp.x = 0;
    out_vp.y = 0;
    out_vp.w = win_w;
    out_vp.h = win_h;

    const double now = mono_sec();
    if (controls_visible_ && ps.state == PlayState::Playing && now - last_touch_time_ > 4.5) {
        controls_visible_ = false;
    }

    // When controls are hidden, a tap anywhere reveals them.
    if (!controls_visible_) {
        ImGui::SetCursorPos(ImVec2(0, 0));
        if (ImGui::InvisibleButton("fs_reveal_controls", ImVec2(static_cast<float>(win_w), static_cast<float>(win_h)))) {
            controls_visible_ = true;
            last_touch_time_ = mono_sec();
        }
    }

    // Loading / Error banner
    if (ps.state == PlayState::Loading || loading_) {
        char msg[128];
        if (ps.download_progress > 0.01f) {
            std::snprintf(msg, sizeof(msg), tr("正在缓冲 %.0f%%…", "Buffering %.0f%%…"), ps.download_progress * 100.0f);
        } else {
            std::snprintf(msg, sizeof(msg), "%s", status_msg_.empty() ? tr("正在解析片源…", "Resolving video source…") : status_msg_.c_str());
        }
        ImVec2 tsz = ImGui::CalcTextSize(msg);
        ImGui::SetCursorPos(ImVec2((win_w - tsz.x) * 0.5f, win_h * 0.46f));
        ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.40f, 1.0f), "%s", msg);
    } else if (ps.state == PlayState::Error) {
        char line[256];
        std::snprintf(line, sizeof(line), tr("播放失败：%s", "Playback failed: %s"), ps.error.c_str());
        ImVec2 tsz = ImGui::CalcTextSize(line);
        ImGui::SetCursorPos(ImVec2((win_w - tsz.x) * 0.5f, win_h * 0.42f));
        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", line);
        ImGui::SetCursorPos(ImVec2(win_w * 0.5f - 180.0f, win_h * 0.50f));
        if (ImGui::Button(tr("重试当前集", "Retry"), ImVec2(170, 54))) play_episode_index(cur_ep_idx_, 0.0);
        ImGui::SameLine(0, 14);
        if (ImGui::Button(tr("切下一集", "Next ep."), ImVec2(170, 54))) step_episode(+1);
    }

    if (!controls_visible_) return;

    const bool tesla_bars = (win_w >= 1800 && win_h >= 1160);
    const float safe_bottom = tesla_bars ? 112.0f : 20.0f;
    const float safe_top = tesla_bars ? 68.0f : 16.0f;

    // Top-left title + top-right exit pill, kept below Tesla's 60 px status bar.
    ImGui::SetCursorPos(ImVec2(54.0f, safe_top));
    ImGui::TextColored(ImVec4(0.95f, 0.96f, 0.98f, 0.92f), "%s", cur_detail_.title.c_str());
    if (!cur_detail_.episodes.empty()) {
        ImGui::SameLine(0, 16);
        ImGui::TextColored(ImVec4(0.72f, 0.76f, 0.84f, 0.92f), english_ ? "Ep. %d / %zu" : "第 %d / %zu 集",
                           cur_ep_idx_ + 1, cur_detail_.episodes.size());
    }
    ImGui::SetCursorPos(ImVec2(win_w - 194.0f, safe_top - 6.0f));
    if (ImGui::Button(tr("退出全屏", "Exit full"), ImVec2(148, 54))) {
        player_fullscreen_ = false;
        controls_visible_ = true;
        last_touch_time_ = mono_sec();
        return;
    }

    // Bottom floating control bar, placed above Tesla's 100 px dock.
    const float bar_w = std::min(1500.0f, static_cast<float>(win_w) - 160.0f);
    const float bar_h = 142.0f;
    const float bar_x = (static_cast<float>(win_w) - bar_w) * 0.5f;
    const float bar_y = static_cast<float>(win_h) - safe_bottom - bar_h;
    ImGui::SetCursorPos(ImVec2(bar_x, bar_y));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.04f, 0.05f, 0.08f, 0.82f));
    ImGui::BeginChild("fs_play_bar", ImVec2(bar_w, bar_h), true,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    char t_cur[16], t_dur[16];
    format_time(ps.position_sec, t_cur, sizeof(t_cur));
    format_time(ps.duration_sec, t_dur, sizeof(t_dur));
    float pos_val = is_seeking_ ? seek_slider_val_ : static_cast<float>(ps.position_sec);
    float max_val = std::max(1.0f, static_cast<float>(ps.duration_sec));
    ImGui::SetNextItemWidth(bar_w - 230.0f);
    if (ImGui::SliderFloat("##fs_seek", &pos_val, 0.0f, max_val, "")) {
        is_seeking_ = true;
        seek_slider_val_ = pos_val;
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        player_.seek(seek_slider_val_);
        is_seeking_ = false;
    }
    ImGui::SameLine(0, 14);
    ImGui::Text("%s / %s · %.2gx", t_cur, t_dur, ps.speed);
    ImGui::NewLine();

    const float gap = 10.0f;
    const float bw = std::clamp((bar_w - 48.0f - gap * 6.0f) / 7.0f, 120.0f, 196.0f);
    bool is_paused = (ps.state == PlayState::Paused);
    if (ImGui::Button(is_paused ? tr("播放", "Play") : tr("暂停", "Pause"), ImVec2(bw, 48))) player_.toggle_pause();
    ImGui::SameLine(0, gap);
    if (ImGui::Button(tr("上一集", "Prev"), ImVec2(bw, 48))) step_episode(-1);
    ImGui::SameLine(0, gap);
    if (ImGui::Button(tr("下一集", "Next"), ImVec2(bw, 48))) step_episode(+1);
    ImGui::SameLine(0, gap);
    if (ImGui::Button(tr("切换倍速", "Speed"), ImVec2(bw, 48))) {
        float next_spd = (ps.speed < 1.15f) ? 1.25f : (ps.speed < 1.4f) ? 1.5f : (ps.speed < 1.8f) ? 2.0f : 1.0f;
        player_.set_speed(next_spd);
        auto st = store_.settings();
        st.playback_speed = next_spd;
        store_.update_settings(st);
    }
    ImGui::SameLine(0, gap);
    if (ImGui::Button(ps.muted ? tr("取消静音", "Unmute") : tr("静音", "Mute"), ImVec2(bw, 48))) player_.set_muted(!ps.muted);
    ImGui::SameLine(0, gap);
    if (ImGui::Button(tr("选集", "Episodes"), ImVec2(bw, 48))) {
        player_fullscreen_ = false;
        pure_video_mode_ = false;
        controls_visible_ = true;
        last_touch_time_ = mono_sec();
    }
    ImGui::SameLine(0, gap);
    if (ImGui::Button(tr("退出全屏", "Exit full"), ImVec2(bw, 48))) {
        player_fullscreen_ = false;
        controls_visible_ = true;
        last_touch_time_ = mono_sec();
    }

    ImGui::EndChild();
    ImGui::PopStyleColor();
}

VideoViewport AppUi::render_frame(int win_w, int win_h, bool maximized, bool has_video_frame) {
    VideoViewport vp;
    if (!gl_ready_) return vp;

    drain_async_results();
    covers_.pump_gl();

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(static_cast<float>(win_w), static_cast<float>(win_h));
    io.DeltaTime = 1.0f / 60.0f;

    // Drain passive evdev touch events into ImGui pointer + drag-scroll
    {
        std::lock_guard<std::mutex> lk(input_mu_);
        while (!touch_q_.empty()) {
            TouchEvent ev = touch_q_.front();
            touch_q_.pop_front();
            if (ev.down) {
                if (!pointer_down_) {
                    drag_active_ = true;
                    drag_moved_ = false;
                    drag_start_x_ = ev.x;
                    drag_start_y_ = ev.y;
                    drag_last_y_ = ev.y;
                } else if (drag_active_) {
                    float dy = ev.y - drag_last_y_;
                    if (std::fabs(ev.y - drag_start_y_) > 16.0f &&
                        std::fabs(ev.y - drag_start_y_) > std::fabs(ev.x - drag_start_x_)) {
                        drag_moved_ = true;
                    }
                    if (drag_moved_) {
                        pending_scroll_delta_ += dy;
                    }
                    drag_last_y_ = ev.y;
                }
                pointer_x_ = ev.x;
                pointer_y_ = ev.y;
                pointer_down_ = true;
                last_touch_time_ = mono_sec();
            } else {
                // If user was dragging to scroll, move pointer off-screen before releasing so cards aren't accidentally clicked
                if (drag_moved_) {
                    pointer_x_ = -1000.0f;
                    pointer_y_ = -1000.0f;
                }
                pointer_down_ = false;
                drag_active_ = false;
                drag_moved_ = false;
            }
        }
    }
    io.AddMousePosEvent(pointer_x_, pointer_y_);
    io.AddMouseButtonEvent(0, pointer_down_);

    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();

    // Respect Tesla top status bar (62px) and bottom dock (106px) in fullscreen mode
    float safe_top = maximized ? 64.0f : 12.0f;
    float safe_bot = maximized ? 108.0f : 12.0f;
    float pad_x = maximized ? 24.0f : 14.0f;
    float usable_h = std::max(200.0f, static_cast<float>(win_h) - safe_top - safe_bot);

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(static_cast<float>(win_w), static_cast<float>(win_h)));
    // Keep window background transparent on player page so VAAPI GL texture shows through!
    ImGui::PushStyleColor(ImGuiCol_WindowBg,
                          (tab_ == Tab::Player && has_video_frame)
                              ? ImVec4(0.0f, 0.0f, 0.0f, 0.0f)
                              : ImVec4(0.06f, 0.07f, 0.09f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));

    ImGui::Begin("##root", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoSavedSettings);

    if (tab_ == Tab::Player && player_fullscreen_) {
        render_fullscreen_player(win_w, win_h, has_video_frame, vp);
    } else {
        ImGui::SetCursorPosY(safe_top);
        render_top_bar(pad_x, static_cast<float>(win_w), maximized);

        float content_y = safe_top + 62.0f;
        float content_h = std::max(160.0f, usable_h - 62.0f);

        if (tab_ == Tab::Player) {
            render_player_page(content_y, static_cast<float>(win_w), content_h, maximized, vp);
        } else {
            ImGui::SetCursorPos(ImVec2(pad_x, content_y));
            ImGui::BeginChild("body", ImVec2(static_cast<float>(win_w) - pad_x * 2.0f, content_h), false);
            if (tab_ == Tab::Search) {
                render_search_page(static_cast<float>(win_w) - pad_x * 2.0f, content_h);
            } else if (tab_ == Tab::Favorites) {
                if (account_.signed_in) {
                    const bool cloud_view = favorites_cloud_view_;
                    if (cloud_view)
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.86f, 0.22f, 0.21f, 1.0f));
                    if (ImGui::Button(tr("本机收藏", "Local"), ImVec2(128, 46))) {
                        favorites_cloud_view_ = false;
                    }
                    if (cloud_view)
                        ImGui::PopStyleColor();
                    ImGui::SameLine(0, 10);
                    if (!cloud_view)
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.86f, 0.22f, 0.21f, 1.0f));
                    if (ImGui::Button(tr("红果云端收藏", "Cloud"), ImVec2(164, 46))) {
                        favorites_cloud_view_ = true;
                        if (!cloud_favorites_loaded_ && !account_op_busy_) request_cloud_favorites();
                    }
                    if (!cloud_view)
                        ImGui::PopStyleColor();
                    ImGui::SameLine(0, 14);
                    if (account_op_busy_) ImGui::TextDisabled("%s", tr("正在加载红果云端收藏…", "Loading cloud favorites…"));
                    else if (!cloud_favorites_status_.empty()) {
                        ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.30f, 1.0f), "%s", cloud_favorites_status_.c_str());
                        ImGui::SameLine(0, 12);
                        if (ImGui::Button(tr("重试", "Retry"), ImVec2(english_ ? 96 : 82, 44))) request_cloud_favorites();
                    }
                }
                if (favorites_cloud_view_) {
                    if (!cloud_favorites_loaded_ && !account_op_busy_ && cloud_favorites_status_.empty()) {
                        request_cloud_favorites();
                    }
                    if (cloud_favorites_.empty()) ImGui::TextDisabled("%s", tr("红果云端收藏为空。", "No cloud favorites yet."));
                    else render_grid(cloud_favorites_, false, false);
                } else {
                    auto favs = store_.favorites();
                    std::vector<DramaItem> items;
                    for (const auto& f : favs) {
                        DramaItem d;
                        d.series_id = f.series_id;
                        d.title = f.title;
                        d.cover = f.cover;
                        d.episode_count = f.total_episodes;
                        items.push_back(std::move(d));
                    }
                    if (items.empty()) ImGui::TextDisabled("%s", tr("还没有本机收藏，在播放页点「+ 收藏」即可加入。",
                                                                    "No local favorites yet. Tap “+ Save” on the player page."));
                    else render_grid(items, false, false);
                }
            } else if (tab_ == Tab::History) {
                if (account_.signed_in) {
                    const bool cloud_view = history_cloud_view_;
                    if (cloud_view)
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.86f, 0.22f, 0.21f, 1.0f));
                    if (ImGui::Button(tr("本机历史", "Local"), ImVec2(128, 46))) {
                        history_cloud_view_ = false;
                    }
                    if (cloud_view)
                        ImGui::PopStyleColor();
                    ImGui::SameLine(0, 10);
                    if (!cloud_view)
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.86f, 0.22f, 0.21f, 1.0f));
                    if (ImGui::Button(tr("红果云端历史", "Cloud"), ImVec2(164, 46))) {
                        history_cloud_view_ = true;
                        if (!cloud_history_loaded_ && !account_op_busy_) request_cloud_history();
                    }
                    if (!cloud_view)
                        ImGui::PopStyleColor();
                    ImGui::SameLine(0, 14);
                    if (account_op_busy_) ImGui::TextDisabled("%s", tr("正在加载红果云端历史…", "Loading cloud history…"));
                    else if (!cloud_history_status_.empty()) {
                        ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.30f, 1.0f), "%s", cloud_history_status_.c_str());
                        ImGui::SameLine(0, 12);
                        if (ImGui::Button(tr("重试", "Retry"), ImVec2(english_ ? 96 : 82, 44))) request_cloud_history();
                    }
                }
                if (history_cloud_view_) {
                    if (!cloud_history_loaded_ && !account_op_busy_ && cloud_history_status_.empty()) {
                        request_cloud_history();
                    }
                    if (cloud_history_items_.empty()) ImGui::TextDisabled("%s", tr("红果云端观看记录为空。", "No cloud watch history yet."));
                    else render_grid(cloud_history_items_, false, false);
                } else {
                    auto hist = store_.history();
                    std::vector<DramaItem> items;
                    for (const auto& h : hist) {
                        DramaItem d;
                        d.series_id = h.series_id;
                        d.title = h.title;
                        d.cover = h.cover;
                        d.episode_label = "@watched:" + std::to_string(std::max(1, h.episode_index));
                        items.push_back(std::move(d));
                    }
                    if (items.empty()) ImGui::TextDisabled("%s", tr("还没有本机观看记录。", "No local watch history yet."));
                    else render_grid(items, false, false);
                }
            } else if (tab_ == Tab::Account) {
                render_account_page(static_cast<float>(win_w) - pad_x * 2.0f, content_h);
            } else {
                render_grid(list_items_, cur_has_more_, false);
            }
            ImGui::EndChild();
        }
    }

    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();

    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    return vp;
}

} // namespace hg
