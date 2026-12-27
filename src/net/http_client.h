#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace hg {

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::map<std::string, std::string> headers;
    std::vector<uint8_t> body;
    int timeout_ms = 15000;
    int max_redirects = 0; // protocol.js handles redirects; direct media downloads can set >0
    size_t max_bytes = 64 * 1024 * 1024;
    const std::atomic<bool>* cancel = nullptr;
    // Optional streaming callback; return false to abort.
    std::function<bool(const uint8_t* data, size_t len, int64_t total_expected)> on_chunk;
};

struct HttpResponse {
    bool ok = false;
    int status = 0;
    std::string status_text;
    std::map<std::string, std::string> headers; // lower-cased header keys
    std::vector<uint8_t> body;
    std::string error;
    std::string error_code;
};

HttpResponse http_perform(const HttpRequest& req);

// Convenience: gzip compress / gunzip decompress
bool gzip_compress(const uint8_t* data, size_t len, std::vector<uint8_t>& out);
bool gzip_decompress(const uint8_t* data, size_t len, std::vector<uint8_t>& out, size_t max_out);

} // namespace hg
