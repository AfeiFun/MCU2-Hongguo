#pragma once

#include <cstdio>

namespace hg {

enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };

void log_set_level(LogLevel lvl);
void log_write(LogLevel lvl, const char* tag, const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

#define HG_LOGD(tag, ...) ::hg::log_write(::hg::LogLevel::Debug, tag, __VA_ARGS__)
#define HG_LOGI(tag, ...) ::hg::log_write(::hg::LogLevel::Info,  tag, __VA_ARGS__)
#define HG_LOGW(tag, ...) ::hg::log_write(::hg::LogLevel::Warn,  tag, __VA_ARGS__)
#define HG_LOGE(tag, ...) ::hg::log_write(::hg::LogLevel::Error, tag, __VA_ARGS__)

} // namespace hg
