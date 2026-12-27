#include "tesla/tesla_dbus.h"
#include "common/log.h"

#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <netinet/in.h>
#include <openssl/rand.h>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

namespace hg {

namespace {
constexpr const char* kTag = "tesla";

bool query_lv(const char* key, std::string& out) {
    char cmd[128];
    std::snprintf(cmd, sizeof(cmd), "/usr/local/bin/lv %s 2>/dev/null", key);
    FILE* fp = ::popen(cmd, "r");
    if (!fp) return false;
    char buf[128] = {};
    bool ok = std::fgets(buf, sizeof(buf), fp) != nullptr;
    ::pclose(fp);
    if (!ok) return false;
    out = buf;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
    return !out.empty();
}

bool send_all(int fd, const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    while (len > 0) {
        ssize_t n = ::send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool ws_send_text(int fd, const std::string& text) {
    uint8_t mask[4];
    RAND_bytes(mask, 4);
    std::string frame;
    frame.reserve(text.size() + 14);
    frame.push_back(static_cast<char>(0x81));
    size_t len = text.size();
    if (len < 126) {
        frame.push_back(static_cast<char>(0x80 | len));
    } else {
        frame.push_back(static_cast<char>(0x80 | 126));
        frame.push_back(static_cast<char>((len >> 8) & 0xFF));
        frame.push_back(static_cast<char>(len & 0xFF));
    }
    frame.append(reinterpret_cast<const char*>(mask), 4);
    for (size_t i = 0; i < len; ++i) {
        frame.push_back(static_cast<char>(text[i] ^ mask[i & 3]));
    }
    return send_all(fd, frame.data(), frame.size());
}

} // namespace

TeslaIntegration::TeslaIntegration(std::string webapp_json_path)
    : webapp_json_path_(std::move(webapp_json_path)) {}

TeslaIntegration::~TeslaIntegration() {
    stop();
}

void TeslaIntegration::set_wheel_callback(WheelCb cb) {
    on_wheel_ = std::move(cb);
}

void TeslaIntegration::start() {
    if (state_thread_.joinable()) return;
    stop_.store(false);
    state_thread_ = std::thread(&TeslaIntegration::state_loop, this);
    ws_thread_ = std::thread(&TeslaIntegration::wheel_ws_loop, this);
}

void TeslaIntegration::stop() {
    stop_.store(true);
    if (state_thread_.joinable()) state_thread_.join();
    if (ws_thread_.joinable()) ws_thread_.join();
}

void TeslaIntegration::sync_webapp_json(bool maximized) {
    std::ifstream ifs(webapp_json_path_);
    if (!ifs) return;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string content = oss.str();
    ifs.close();

    const std::string key = "\"appWindowDefaultOpensToMaximized\"";
    size_t pos = content.find(key);
    if (pos == std::string::npos) return;
    size_t colon = content.find(':', pos + key.size());
    if (colon == std::string::npos) return;
    size_t end = content.find_first_of(",\n}", colon + 1);
    if (end == std::string::npos) return;
    std::string next = content.substr(0, colon + 1) + (maximized ? " true" : " false") + content.substr(end);
    if (next == content) return;

    std::ofstream ofs(webapp_json_path_, std::ios::trunc);
    if (ofs) ofs << next;
    // Also update live bind-mount copy if present
    std::ofstream live("/usr/tesla/UI/assets/web-apps/tesla.hongguo/webapp.json", std::ios::trunc);
    if (live) live << next;
}

bool TeslaIntegration::set_fullscreen(bool maximized) {
    sync_webapp_json(maximized);
    char cmd[512];
    std::snprintf(cmd, sizeof(cmd),
                  "timeout 3 /usr/bin/dbus-send --system --type=method_call --print-reply --reply-timeout=2000 "
                  "--dest=com.tesla.CenterDisplayDbus /CenterDisplayDbus "
                  "com.tesla.CenterDisplayDbus.maximizeAppWindow string:\"Hongguo\" boolean:%s >/dev/null 2>&1",
                  maximized ? "true" : "false");
    int rc = std::system(cmd);
    HG_LOGI(kTag, "maximizeAppWindow(Hongguo, %s) rc=%d", maximized ? "true" : "false", rc);
    return rc == 0;
}

void TeslaIntegration::set_media_playing(bool playing, const std::string& title, const std::string& subtitle) {
    {
        std::lock_guard<std::mutex> lk(meta_mu_);
        meta_title_ = title;
        meta_sub_ = subtitle;
    }
    media_playing_.store(playing);
}

void TeslaIntegration::state_loop() {
    if (::access("/usr/local/bin/lv", X_OK) != 0) return;
    while (!stop_.load()) {
        std::string v;
        if (query_lv("GUI_nightMode", v)) {
            night_mode_.store(v == "true" || v == "1");
        }
        if (query_lv("VAPI_gear", v)) {
            parked_.store(v.find("PARK") != std::string::npos || v == "1" || v == "0");
        }
        for (int i = 0; i < 20 && !stop_.load(); ++i) ::usleep(100000);
    }
}

void TeslaIntegration::wheel_ws_loop() {
    while (!stop_.load()) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { ::sleep(2); continue; }
        struct timeval tv{2, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        addr.sin_port = ::htons(9001);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            for (int i = 0; i < 30 && !stop_.load(); ++i) ::usleep(100000);
            continue;
        }
        const char* handshake =
            "GET / HTTP/1.1\r\n"
            "Host: 127.0.0.1:9001\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGVsZXN0YWhvbmdndW8xMjM=\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n";
        if (!send_all(fd, handshake, std::strlen(handshake))) { ::close(fd); continue; }
        char hbuf[1024] = {};
        ssize_t hn = ::recv(fd, hbuf, sizeof(hbuf) - 1, 0);
        if (hn <= 0 || std::strstr(hbuf, "101") == nullptr) {
            ::close(fd);
            for (int i = 0; i < 30 && !stop_.load(); ++i) ::usleep(100000);
            continue;
        }
        HG_LOGI(kTag, "Connected to ChromiumAdapter ws://127.0.0.1:9001 for steering-wheel controls");

        // Listen for MediaControl events while Hongguo is playing
        while (!stop_.load()) {
            struct pollfd p{fd, POLLIN, 0};
            int prc = ::poll(&p, 1, 500);
            if (prc < 0) break;
            if (prc == 0) continue;
            uint8_t hdr[2];
            if (::recv(fd, hdr, 2, MSG_WAITALL) != 2) break;
            uint8_t op = hdr[0] & 0x0F;
            uint64_t plen = hdr[1] & 0x7F;
            if (plen == 126) {
                uint8_t ext[2];
                if (::recv(fd, ext, 2, MSG_WAITALL) != 2) break;
                plen = (uint64_t(ext[0]) << 8) | ext[1];
            } else if (plen == 127) {
                uint8_t ext[8];
                if (::recv(fd, ext, 8, MSG_WAITALL) != 8) break;
                plen = 0;
                for (int i = 0; i < 8; ++i) plen = (plen << 8) | ext[i];
            }
            if (plen > 65536) break;
            std::string payload(static_cast<size_t>(plen), '\0');
            if (plen > 0 && ::recv(fd, payload.data(), static_cast<size_t>(plen), MSG_WAITALL) != static_cast<ssize_t>(plen)) break;
            if (op == 0x8) break;
            if (op == 0x9) {
                // Pong
                ws_send_text(fd, "");
                continue;
            }
            if (op == 0x1 && media_playing_.load() && on_wheel_) {
                if (payload.find("\"next\"") != std::string::npos || payload.find("NEXT") != std::string::npos) {
                    on_wheel_(WheelKey::Next);
                } else if (payload.find("\"previous\"") != std::string::npos || payload.find("PREV") != std::string::npos) {
                    on_wheel_(WheelKey::Prev);
                } else if (payload.find("\"play\"") != std::string::npos || payload.find("\"pause\"") != std::string::npos ||
                           payload.find("PLAY_PAUSE") != std::string::npos) {
                    on_wheel_(WheelKey::PlayPause);
                }
            }
        }
        ::close(fd);
    }
}

} // namespace hg
