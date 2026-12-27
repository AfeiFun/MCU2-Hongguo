#include "common/log.h"

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <ctime>
#include <mutex>

namespace hg {

namespace {
std::atomic<int> g_level{static_cast<int>(LogLevel::Info)};
std::mutex g_log_mu;
const auto g_start = std::chrono::steady_clock::now();
} // namespace

void log_set_level(LogLevel lvl) {
    g_level.store(static_cast<int>(lvl), std::memory_order_relaxed);
}

void log_write(LogLevel lvl, const char* tag, const char* fmt, ...) {
    if (static_cast<int>(lvl) < g_level.load(std::memory_order_relaxed)) return;

    auto now = std::chrono::steady_clock::now();
    double sec = std::chrono::duration<double>(now - g_start).count();

    char level_ch = 'I';
    switch (lvl) {
        case LogLevel::Debug: level_ch = 'D'; break;
        case LogLevel::Info:  level_ch = 'I'; break;
        case LogLevel::Warn:  level_ch = 'W'; break;
        case LogLevel::Error: level_ch = 'E'; break;
    }

    std::lock_guard<std::mutex> lk(g_log_mu);
    std::fprintf(stderr, "[%8.3f] %c/%-10s ", sec, level_ch, tag ? tag : "hg");
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

} // namespace hg
