#include "net/http_client.h"
#include "common/log.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <zlib.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace hg {

namespace {

struct ParsedUrl {
    bool https = true;
    std::string host;
    int port = 443;
    std::string target = "/";
    bool valid = false;
};

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
    return s.substr(a, b - a);
}

ParsedUrl parse_url(const std::string& url) {
    ParsedUrl p;
    size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return p;
    std::string scheme = to_lower(url.substr(0, scheme_end));
    if (scheme == "https") {
        p.https = true;
        p.port = 443;
    } else if (scheme == "http") {
        p.https = false;
        p.port = 80;
    } else {
        return p;
    }
    size_t host_start = scheme_end + 3;
    size_t path_start = url.find('/', host_start);
    size_t query_start = url.find('?', host_start);
    size_t authority_end = std::min(path_start, query_start);
    std::string authority = (authority_end == std::string::npos)
        ? url.substr(host_start)
        : url.substr(host_start, authority_end - host_start);
    if (authority.empty()) return p;

    if (authority_end == std::string::npos) {
        p.target = "/";
    } else if (url[authority_end] == '?') {
        p.target = "/" + url.substr(authority_end);
    } else {
        p.target = url.substr(authority_end);
    }
    size_t hash = p.target.find('#');
    if (hash != std::string::npos) p.target.resize(hash);

    size_t colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(']') == std::string::npos) {
        p.host = authority.substr(0, colon);
        p.port = std::atoi(authority.substr(colon + 1).c_str());
    } else {
        p.host = authority;
    }
    if (p.host.empty() || p.port <= 0 || p.port > 65535) return p;
    p.valid = true;
    return p;
}

std::string resolve_redirect(const std::string& base_url, const std::string& location) {
    if (location.find("://") != std::string::npos) return location;
    ParsedUrl b = parse_url(base_url);
    if (!b.valid) return location;
    std::string scheme = b.https ? "https://" : "http://";
    if (location.size() >= 2 && location[0] == '/' && location[1] == '/') {
        return (b.https ? "https:" : "http:") + location;
    }
    std::string hostport = b.host;
    if ((b.https && b.port != 443) || (!b.https && b.port != 80)) {
        hostport += ":" + std::to_string(b.port);
    }
    if (!location.empty() && location[0] == '/') {
        return scheme + hostport + location;
    }
    size_t slash = b.target.rfind('/');
    std::string dir = (slash == std::string::npos) ? "/" : b.target.substr(0, slash + 1);
    return scheme + hostport + dir + location;
}

int connect_with_timeout(const std::string& host, int port, int timeout_ms,
                         const std::atomic<bool>* cancel, std::string& err, std::string& err_code) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    std::string port_str = std::to_string(port);
    int rc = ::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
    if (rc != 0 || !res) {
        err = std::string("DNS lookup failed: ") + gai_strerror(rc);
        err_code = "ENOTFOUND";
        return -1;
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    int sock = -1;
    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
        if (cancel && cancel->load(std::memory_order_acquire)) {
            err = "canceled";
            err_code = "ERR_CANCELED";
            break;
        }
        int fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        int c = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (c == 0) {
            sock = fd;
            break;
        }
        if (errno == EINPROGRESS) {
            while (true) {
                if (cancel && cancel->load(std::memory_order_acquire)) {
                    err = "canceled";
                    err_code = "ERR_CANCELED";
                    ::close(fd);
                    fd = -1;
                    break;
                }
                auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now()).count();
                if (rem <= 0) {
                    err = "connect timeout";
                    err_code = "ETIMEDOUT";
                    ::close(fd);
                    fd = -1;
                    break;
                }
                struct pollfd pfd{fd, POLLOUT, 0};
                int prc = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 200)));
                if (prc > 0) {
                    int so_err = 0;
                    socklen_t slen = sizeof(so_err);
                    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                        sock = fd;
                        break;
                    }
                    err = std::strerror(so_err ? so_err : ECONNREFUSED);
                    err_code = "ECONNREFUSED";
                    ::close(fd);
                    fd = -1;
                    break;
                } else if (prc < 0 && errno != EINTR) {
                    err = std::strerror(errno);
                    err_code = "ERR_NETWORK";
                    ::close(fd);
                    fd = -1;
                    break;
                }
            }
            if (sock >= 0 || err_code == "ERR_CANCELED") break;
        } else {
            err = std::strerror(errno);
            err_code = "ECONNREFUSED";
            ::close(fd);
        }
    }
    ::freeaddrinfo(res);
    return sock;
}

class Conn {
public:
    Conn(int fd, bool use_tls) : fd_(fd), use_tls_(use_tls) {}
    ~Conn() { close(); }

    bool handshake(const std::string& host, std::chrono::steady_clock::time_point deadline,
                   const std::atomic<bool>* cancel, std::string& err, std::string& err_code) {
        if (!use_tls_) return true;
        ctx_ = SSL_CTX_new(TLS_client_method());
        if (!ctx_) {
            err = "SSL_CTX_new failed";
            err_code = "ERR_TLS";
            return false;
        }
        SSL_CTX_set_default_verify_paths(ctx_);
        // Tesla MCU2 / minimal Linux systems may keep CA bundles in standard paths
        SSL_CTX_load_verify_locations(ctx_, "/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/certs");
        SSL_CTX_set_verify(ctx_, SSL_VERIFY_NONE, nullptr);

        ssl_ = SSL_new(ctx_);
        if (!ssl_) {
            err = "SSL_new failed";
            err_code = "ERR_TLS";
            return false;
        }
        SSL_set_tlsext_host_name(ssl_, host.c_str());
        SSL_set_fd(ssl_, fd_);

        while (true) {
            if (cancel && cancel->load(std::memory_order_acquire)) {
                err = "canceled";
                err_code = "ERR_CANCELED";
                return false;
            }
            int r = SSL_connect(ssl_);
            if (r == 1) return true;
            int e = SSL_get_error(ssl_, r);
            if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
                if (!wait_io(e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, deadline, cancel, err, err_code)) {
                    return false;
                }
                continue;
            }
            unsigned long oerr = ERR_get_error();
            char buf[256] = {};
            ERR_error_string_n(oerr, buf, sizeof(buf));
            err = std::string("TLS handshake failed: ") + buf;
            err_code = "ERR_TLS";
            return false;
        }
    }

    bool write_all(const uint8_t* data, size_t len, std::chrono::steady_clock::time_point deadline,
                   const std::atomic<bool>* cancel, std::string& err, std::string& err_code) {
        size_t sent = 0;
        while (sent < len) {
            if (cancel && cancel->load(std::memory_order_acquire)) {
                err = "canceled";
                err_code = "ERR_CANCELED";
                return false;
            }
            ssize_t n = 0;
            if (use_tls_) {
                n = SSL_write(ssl_, data + sent, static_cast<int>(std::min<size_t>(len - sent, 16384)));
                if (n <= 0) {
                    int e = SSL_get_error(ssl_, static_cast<int>(n));
                    if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
                        if (!wait_io(e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, deadline, cancel, err, err_code)) return false;
                        continue;
                    }
                    err = "SSL_write failed";
                    err_code = "ECONNRESET";
                    return false;
                }
            } else {
                n = ::send(fd_, data + sent, len - sent, MSG_NOSIGNAL);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        if (!wait_io(POLLOUT, deadline, cancel, err, err_code)) return false;
                        continue;
                    }
                    err = std::strerror(errno);
                    err_code = "ECONNRESET";
                    return false;
                }
            }
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    // Returns >0 bytes read, 0 on clean EOF, -1 on error
    ssize_t read_some(uint8_t* buf, size_t cap, std::chrono::steady_clock::time_point deadline,
                      const std::atomic<bool>* cancel, std::string& err, std::string& err_code) {
        while (true) {
            if (cancel && cancel->load(std::memory_order_acquire)) {
                err = "canceled";
                err_code = "ERR_CANCELED";
                return -1;
            }
            if (use_tls_) {
                int n = SSL_read(ssl_, buf, static_cast<int>(cap));
                if (n > 0) return n;
                int e = SSL_get_error(ssl_, n);
                if (e == SSL_ERROR_ZERO_RETURN) return 0;
                if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
                    if (!wait_io(e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, deadline, cancel, err, err_code)) return -1;
                    continue;
                }
                if (e == SSL_ERROR_SYSCALL && n == 0 && errno == 0) return 0;
                err = "SSL_read failed";
                err_code = "ECONNRESET";
                return -1;
            } else {
                ssize_t n = ::recv(fd_, buf, cap, 0);
                if (n > 0) return n;
                if (n == 0) return 0;
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    if (!wait_io(POLLIN, deadline, cancel, err, err_code)) return -1;
                    continue;
                }
                err = std::strerror(errno);
                err_code = "ECONNRESET";
                return -1;
            }
        }
    }

    void close() {
        if (ssl_) { SSL_shutdown(ssl_); SSL_free(ssl_); ssl_ = nullptr; }
        if (ctx_) { SSL_CTX_free(ctx_); ctx_ = nullptr; }
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    }

private:
    bool wait_io(short events, std::chrono::steady_clock::time_point deadline,
                 const std::atomic<bool>* cancel, std::string& err, std::string& err_code) {
        while (true) {
            if (cancel && cancel->load(std::memory_order_acquire)) {
                err = "canceled";
                err_code = "ERR_CANCELED";
                return false;
            }
            auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (rem <= 0) {
                err = "I/O timeout";
                err_code = "ETIMEDOUT";
                return false;
            }
            struct pollfd pfd{fd_, events, 0};
            int rc = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 200)));
            if (rc > 0) return true;
            if (rc < 0 && errno != EINTR) {
                err = std::strerror(errno);
                err_code = "ERR_NETWORK";
                return false;
            }
        }
    }

    int fd_ = -1;
    bool use_tls_ = false;
    SSL_CTX* ctx_ = nullptr;
    SSL* ssl_ = nullptr;
};

bool decode_chunked(const std::vector<uint8_t>& raw, std::vector<uint8_t>& out) {
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t line_end = pos;
        while (line_end + 1 < raw.size() && !(raw[line_end] == '\r' && raw[line_end + 1] == '\n')) line_end++;
        if (line_end + 1 >= raw.size()) return false;
        std::string sz_str(reinterpret_cast<const char*>(raw.data() + pos), line_end - pos);
        size_t semi = sz_str.find(';');
        if (semi != std::string::npos) sz_str.resize(semi);
        sz_str = trim(sz_str);
        size_t chunk_sz = 0;
        try { chunk_sz = std::stoull(sz_str, nullptr, 16); } catch (...) { return false; }
        pos = line_end + 2;
        if (chunk_sz == 0) return true;
        if (pos + chunk_sz > raw.size()) return false;
        out.insert(out.end(), raw.begin() + static_cast<ptrdiff_t>(pos),
                   raw.begin() + static_cast<ptrdiff_t>(pos + chunk_sz));
        pos += chunk_sz;
        if (pos + 2 <= raw.size() && raw[pos] == '\r' && raw[pos + 1] == '\n') pos += 2;
    }
    return true;
}

HttpResponse perform_once(const HttpRequest& req, const std::string& url) {
    HttpResponse resp;
    ParsedUrl u = parse_url(url);
    if (!u.valid) {
        resp.error = "Invalid URL: " + url;
        resp.error_code = "ERR_INVALID_URL";
        return resp;
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(500, req.timeout_ms));
    int fd = connect_with_timeout(u.host, u.port, std::max(500, req.timeout_ms), req.cancel, resp.error, resp.error_code);
    if (fd < 0) return resp;

    Conn conn(fd, u.https);
    if (!conn.handshake(u.host, deadline, req.cancel, resp.error, resp.error_code)) return resp;

    std::ostringstream oss;
    oss << req.method << " " << u.target << " HTTP/1.1\r\n";
    bool has_host = false, has_conn = false, has_cl = false, has_ae = false;
    for (const auto& kv : req.headers) {
        std::string lk = to_lower(kv.first);
        if (lk == "host") has_host = true;
        if (lk == "connection") has_conn = true;
        if (lk == "content-length") has_cl = true;
        if (lk == "accept-encoding") has_ae = true;
        oss << kv.first << ": " << kv.second << "\r\n";
    }
    if (!has_host) {
        oss << "Host: " << u.host;
        if ((u.https && u.port != 443) || (!u.https && u.port != 80)) oss << ":" << u.port;
        oss << "\r\n";
    }
    if (!has_ae && !req.on_chunk) oss << "Accept-Encoding: gzip\r\n";
    if (!has_conn) oss << "Connection: close\r\n";
    if (!has_cl && !req.body.empty()) oss << "Content-Length: " << req.body.size() << "\r\n";
    oss << "\r\n";

    std::string hdr = oss.str();
    if (!conn.write_all(reinterpret_cast<const uint8_t*>(hdr.data()), hdr.size(), deadline, req.cancel, resp.error, resp.error_code)) {
        return resp;
    }
    if (!req.body.empty()) {
        if (!conn.write_all(req.body.data(), req.body.size(), deadline, req.cancel, resp.error, resp.error_code)) {
            return resp;
        }
    }

    // Read headers
    std::vector<uint8_t> raw;
    raw.reserve(16384);
    uint8_t buf[16384];
    size_t hdr_end = std::string::npos;
    while (hdr_end == std::string::npos) {
        ssize_t n = conn.read_some(buf, sizeof(buf), deadline, req.cancel, resp.error, resp.error_code);
        if (n < 0) return resp;
        if (n == 0) {
            resp.error = "EOF before HTTP headers complete";
            resp.error_code = "ECONNRESET";
            return resp;
        }
        raw.insert(raw.end(), buf, buf + n);
        if (raw.size() > 256 * 1024) {
            resp.error = "HTTP headers too large";
            resp.error_code = "ERR_BAD_RESPONSE";
            return resp;
        }
        for (size_t i = 0; i + 3 < raw.size(); ++i) {
            if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
                hdr_end = i + 4;
                break;
            }
        }
    }

    std::string header_text(reinterpret_cast<const char*>(raw.data()), hdr_end);
    std::istringstream hss(header_text);
    std::string status_line;
    std::getline(hss, status_line);
    if (!status_line.empty() && status_line.back() == '\r') status_line.pop_back();
    {
        std::istringstream sls(status_line);
        std::string proto;
        sls >> proto >> resp.status;
        std::getline(sls, resp.status_text);
        resp.status_text = trim(resp.status_text);
    }

    std::string line;
    while (std::getline(hss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string k = to_lower(trim(line.substr(0, colon)));
        std::string v = trim(line.substr(colon + 1));
        if (resp.headers.count(k) && k == "set-cookie") {
            resp.headers[k] += "\n" + v;
        } else {
            resp.headers[k] = v;
        }
    }

    int64_t content_length = -1;
    if (auto it = resp.headers.find("content-length"); it != resp.headers.end()) {
        try { content_length = std::stoll(it->second); } catch (...) {}
    }
    bool is_chunked = false;
    if (auto it = resp.headers.find("transfer-encoding"); it != resp.headers.end()) {
        if (to_lower(it->second).find("chunked") != std::string::npos) is_chunked = true;
    }

    if (req.method == "HEAD") {
        resp.ok = true;
        return resp;
    }

    // Stream mode (used for direct MP4 downloads)
    if (req.on_chunk && !is_chunked) {
        size_t received = 0;
        if (hdr_end < raw.size()) {
            size_t extra = raw.size() - hdr_end;
            received += extra;
            if (!req.on_chunk(raw.data() + hdr_end, extra, content_length)) {
                resp.error = "aborted by consumer";
                resp.error_code = "ERR_CANCELED";
                return resp;
            }
        }
        int idle_ms = std::max(5000, req.timeout_ms);
        while (content_length < 0 || static_cast<int64_t>(received) < content_length) {
            auto read_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(idle_ms);
            ssize_t n = conn.read_some(buf, sizeof(buf), read_deadline, req.cancel, resp.error, resp.error_code);
            if (n < 0) return resp;
            if (n == 0) break;
            received += static_cast<size_t>(n);
            if (received > req.max_bytes) {
                resp.error = "response exceeds max_bytes";
                resp.error_code = "ERR_TOO_LARGE";
                return resp;
            }
            if (!req.on_chunk(buf, static_cast<size_t>(n), content_length)) {
                resp.error = "aborted by consumer";
                resp.error_code = "ERR_CANCELED";
                return resp;
            }
        }
        resp.ok = true;
        return resp;
    }

    // Buffered mode: reset idle deadline whenever progress is made so large MP4 downloads don't time out mid-stream
    std::vector<uint8_t> body(raw.begin() + static_cast<ptrdiff_t>(hdr_end), raw.end());
    if (content_length > 0 && static_cast<size_t>(content_length) <= req.max_bytes) {
        body.reserve(static_cast<size_t>(content_length));
    }
    int idle_ms = std::max(5000, req.timeout_ms);
    while (content_length < 0 || static_cast<int64_t>(body.size()) < content_length) {
        auto read_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(idle_ms);
        ssize_t n = conn.read_some(buf, sizeof(buf), read_deadline, req.cancel, resp.error, resp.error_code);
        if (n < 0) return resp;
        if (n == 0) break;
        if (body.size() + static_cast<size_t>(n) > req.max_bytes) {
            resp.error = "response exceeds max_bytes";
            resp.error_code = "ERR_TOO_LARGE";
            return resp;
        }
        body.insert(body.end(), buf, buf + n);
    }

    if (is_chunked) {
        std::vector<uint8_t> decoded;
        if (!decode_chunked(body, decoded)) {
            resp.error = "invalid chunked encoding";
            resp.error_code = "ERR_BAD_RESPONSE";
            return resp;
        }
        body = std::move(decoded);
    }

    auto ce = resp.headers.find("content-encoding");
    if (ce != resp.headers.end() && to_lower(ce->second).find("gzip") != std::string::npos && !body.empty()) {
        std::vector<uint8_t> plain;
        if (gzip_decompress(body.data(), body.size(), plain, req.max_bytes)) {
            body = std::move(plain);
        }
    }

    if (req.on_chunk) {
        if (!req.on_chunk(body.data(), body.size(), static_cast<int64_t>(body.size()))) {
            resp.error = "aborted by consumer";
            resp.error_code = "ERR_CANCELED";
            return resp;
        }
    } else {
        resp.body = std::move(body);
    }
    resp.ok = true;
    return resp;
}

} // namespace

bool gzip_compress(const uint8_t* data, size_t len, std::vector<uint8_t>& out) {
    z_stream zs{};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return false;
    }
    zs.next_in = const_cast<Bytef*>(data);
    zs.avail_in = static_cast<uInt>(len);
    out.clear();
    uint8_t tmp[16384];
    int rc = Z_OK;
    while (rc == Z_OK) {
        zs.next_out = tmp;
        zs.avail_out = sizeof(tmp);
        rc = deflate(&zs, Z_FINISH);
        size_t produced = sizeof(tmp) - zs.avail_out;
        if (produced > 0) out.insert(out.end(), tmp, tmp + produced);
    }
    deflateEnd(&zs);
    return rc == Z_STREAM_END;
}

bool gzip_decompress(const uint8_t* data, size_t len, std::vector<uint8_t>& out, size_t max_out) {
    z_stream zs{};
    if (inflateInit2(&zs, 15 + 32) != Z_OK) return false;
    zs.next_in = const_cast<Bytef*>(data);
    zs.avail_in = static_cast<uInt>(len);
    out.clear();
    uint8_t tmp[16384];
    int rc = Z_OK;
    while (rc == Z_OK) {
        zs.next_out = tmp;
        zs.avail_out = sizeof(tmp);
        rc = inflate(&zs, Z_NO_FLUSH);
        size_t produced = sizeof(tmp) - zs.avail_out;
        if (out.size() + produced > max_out) {
            inflateEnd(&zs);
            return false;
        }
        if (produced > 0) out.insert(out.end(), tmp, tmp + produced);
    }
    inflateEnd(&zs);
    return rc == Z_STREAM_END;
}

HttpResponse http_perform(const HttpRequest& req) {
    std::string cur_url = req.url;
    for (int hop = 0; hop <= std::max(0, req.max_redirects); ++hop) {
        HttpResponse r = perform_once(req, cur_url);
        if (!r.ok) return r;
        if ((r.status == 301 || r.status == 302 || r.status == 303 || r.status == 307 || r.status == 308) &&
            hop < req.max_redirects) {
            auto it = r.headers.find("location");
            if (it != r.headers.end() && !it->second.empty()) {
                cur_url = resolve_redirect(cur_url, it->second);
                continue;
            }
        }
        return r;
    }
    HttpResponse fail;
    fail.error = "too many redirects";
    fail.error_code = "ERR_TOO_MANY_REDIRECTS";
    return fail;
}

} // namespace hg
