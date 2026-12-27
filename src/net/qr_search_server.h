#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

namespace hg {

// Minimal LAN HTTP server for phone-scan Chinese keyword search (solves lack of OEM IME in pure EGL).
class QrSearchServer {
public:
    using QueryCb = std::function<void(const std::string& keyword)>;

    explicit QrSearchServer(uint16_t port = 18788);
    ~QrSearchServer();

    void set_callback(QueryCb cb);
    bool start();
    void stop();

    // Returns e.g. "http://192.168.x.x:18788/" (best LAN/hotspot IPv4 of Tesla MCU2)
    std::string access_url() const;
    uint16_t port() const { return port_; }

private:
    void loop();
    void handle_client(int fd);

    uint16_t port_;
    QueryCb on_query_;
    int listen_fd_ = -1;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

} // namespace hg
