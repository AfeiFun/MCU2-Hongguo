#include "net/qr_search_server.h"
#include "common/log.h"

#include <arpa/inet.h>
#include <cctype>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace hg {

namespace {
constexpr const char* kTag = "qrsearch";

std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') {
            out.push_back(' ');
        } else if (s[i] == '%' && i + 2 < s.size() &&
                   std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
                   std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                return c - 'A' + 10;
            };
            out.push_back(static_cast<char>((hex(s[i + 1]) << 4) | hex(s[i + 2])));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

const char* kHtmlPage = R"HTML(<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>红果短剧 · 车机搜剧</title>
<style>
  body{margin:0;background:#111318;color:#f2f4f8;font-family:-apple-system,BlinkMacSystemFont,"PingFang SC",sans-serif;display:flex;min-height:100vh;align-items:center;justify-content:center;padding:20px;box-sizing:border-box}
  .card{width:100%;max-width:420px;background:#1b1f29;border-radius:18px;padding:24px;box-shadow:0 12px 36px rgba(0,0,0,.45)}
  h1{margin:0 0 8px;font-size:22px;color:#ff5b57}
  p{margin:0 0 18px;color:#9aa3b2;font-size:14px}
  input{width:100%;box-sizing:border-box;padding:14px 16px;border-radius:12px;border:1px solid #31384a;background:#12151d;color:#fff;font-size:17px;outline:none}
  input:focus{border-color:#ff5b57}
  button{margin-top:14px;width:100%;padding:14px;border:none;border-radius:12px;background:#e53935;color:#fff;font-size:17px;font-weight:600;cursor:pointer}
  .chips{display:flex;flex-wrap:wrap;gap:8px;margin-top:16px}
  .chip{padding:7px 13px;border-radius:999px;background:#262c3b;color:#dce1ec;font-size:14px;cursor:pointer}
  #msg{margin-top:14px;font-size:14px;color:#52d681;min-height:20px}
</style>
</head>
<body>
<div class="card">
  <h1>红果短剧 · 车机推送搜索</h1>
  <p>输入剧名或演员，立即推送到特斯拉中控屏搜索</p>
  <form id="f">
    <input id="q" placeholder="例如：重生、逆袭、古装…" autocomplete="off" autofocus>
    <button type="submit">推送到车机搜索</button>
  </form>
  <div class="chips" id="chips"></div>
  <div id="msg"></div>
</div>
<script>
const tags=['重生','逆袭','甜宠','古装','悬疑','战神','末世','都市','漫剧'];
const chips=document.getElementById('chips'),q=document.getElementById('q'),msg=document.getElementById('msg');
async function send(kw){
  kw=(kw||'').trim(); if(!kw)return;
  msg.textContent='正在推送…';
  try{
    const r=await fetch('/search?q='+encodeURIComponent(kw),{method:'POST'});
    msg.textContent=r.ok?('已推送至车机：'+kw):'推送失败，请重试';
  }catch(e){msg.textContent='连接断开，请确认与车机在同一 Wi-Fi / 热点';}
}
tags.forEach(t=>{const s=document.createElement('span');s.className='chip';s.textContent=t;s.onclick=()=>{q.value=t;send(t);};chips.appendChild(s);});
document.getElementById('f').onsubmit=e=>{e.preventDefault();send(q.value);};
</script>
</body></html>)HTML";

} // namespace

QrSearchServer::QrSearchServer(uint16_t port) : port_(port) {}

QrSearchServer::~QrSearchServer() {
    stop();
}

void QrSearchServer::set_callback(QueryCb cb) {
    on_query_ = std::move(cb);
}

bool QrSearchServer::start() {
    if (thread_.joinable()) return true;
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) return false;
    int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = ::htonl(INADDR_ANY);
    addr.sin_port = ::htons(port_);
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_, 8) != 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    stop_.store(false);
    thread_ = std::thread(&QrSearchServer::loop, this);
    HG_LOGI(kTag, "QR Search HTTP server listening on %s", access_url().c_str());
    return true;
}

void QrSearchServer::stop() {
    stop_.store(true);
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (thread_.joinable()) thread_.join();
}

std::string QrSearchServer::access_url() const {
    struct ifaddrs* ifa = nullptr;
    std::string best_wlan, best_other;
    if (::getifaddrs(&ifa) == 0 && ifa) {
        for (struct ifaddrs* p = ifa; p; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
            if ((p->ifa_flags & IFF_UP) == 0 || (p->ifa_flags & IFF_LOOPBACK) != 0) continue;
            char ip[INET_ADDRSTRLEN] = {};
            auto* sin = reinterpret_cast<sockaddr_in*>(p->ifa_addr);
            ::inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
            std::string ip_s(ip);
            if (ip_s.rfind("169.254.", 0) == 0 || ip_s.rfind("192.168.90.", 0) == 0) continue;
            std::string name(p->ifa_name ? p->ifa_name : "");
            if (name.rfind("wlan", 0) == 0 || name.rfind("wl", 0) == 0 || name.rfind("en", 0) == 0) {
                best_wlan = ip_s;
            } else if (best_other.empty()) {
                best_other = ip_s;
            }
        }
        ::freeifaddrs(ifa);
    }
    std::string ip = !best_wlan.empty() ? best_wlan : (!best_other.empty() ? best_other : "127.0.0.1");
    return "http://" + ip + ":" + std::to_string(port_) + "/";
}

void QrSearchServer::loop() {
    while (!stop_.load() && listen_fd_ >= 0) {
        struct pollfd p{listen_fd_, POLLIN, 0};
        if (::poll(&p, 1, 250) <= 0) continue;
        int cfd = ::accept(listen_fd_, nullptr, nullptr);
        if (cfd >= 0) {
            handle_client(cfd);
            ::close(cfd);
        }
    }
}

void QrSearchServer::handle_client(int fd) {
    struct timeval tv{2, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char buf[2048] = {};
    ssize_t n = ::recv(fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) return;
    std::string req(buf, static_cast<size_t>(n));
    size_t sp1 = req.find(' ');
    if (sp1 == std::string::npos) return;
    size_t sp2 = req.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) return;
    std::string target = req.substr(sp1 + 1, sp2 - sp1 - 1);

    if (target.rfind("/search?", 0) == 0) {
        size_t qp = target.find("q=");
        std::string kw;
        if (qp != std::string::npos) {
            size_t end = target.find('&', qp + 2);
            kw = url_decode(target.substr(qp + 2, end == std::string::npos ? std::string::npos : end - qp - 2));
        }
        if (!kw.empty() && on_query_) {
            HG_LOGI(kTag, "Received phone search keyword: %s", kw.c_str());
            on_query_(kw);
        }
        const char* ok = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: 11\r\n\r\n{\"ok\":true}";
        ssize_t r = ::send(fd, ok, std::strlen(ok), MSG_NOSIGNAL);
        (void)r;
        return;
    }

    size_t len = std::strlen(kHtmlPage);
    std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\nContent-Length: "
                      + std::to_string(len) + "\r\n\r\n";
    ssize_t r1 = ::send(fd, hdr.data(), hdr.size(), MSG_NOSIGNAL);
    ssize_t r2 = ::send(fd, kHtmlPage, len, MSG_NOSIGNAL);
    (void)r1; (void)r2;
}

} // namespace hg
