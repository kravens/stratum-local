#pragma once

#include <string>
#include <string_view>
#include <atomic>
#include <sstream>
#include <iostream>
#include <mutex>
#include <chrono>
#include <iomanip>

namespace stratum_local {

enum class LogLevel {
    TRACE = 0,
    DEBUG = 1,
    INFO  = 2,
    WARN  = 3,
    ERROR = 4,
    OFF   = 5
};

LogLevel parse_log_level(std::string_view str, LogLevel default_level = LogLevel::INFO);
std::string_view log_level_to_string(LogLevel level);

void set_log_level(LogLevel level);
LogLevel get_log_level();

inline std::atomic<LogLevel>& global_log_level() {
    static std::atomic<LogLevel> s_level{LogLevel::INFO};
    return s_level;
}

inline bool should_log(LogLevel level) {
    return level >= global_log_level().load(std::memory_order_relaxed);
}

// Thread-safe log writer with timestamp formatting and stdout/stderr routing
void log_message(LogLevel level, std::string_view msg);

// Escapes control characters and truncates a peer-supplied value so it cannot
// inject extra journal lines or terminal escapes.
std::string sanitize_log_field(std::string_view value, size_t max_chars = 128);

} // namespace stratum_local

#define SL_LOG_TRACE(expr) do { \
    if (stratum_local::should_log(stratum_local::LogLevel::TRACE)) { \
        std::ostringstream _sl_oss; _sl_oss << expr; \
        stratum_local::log_message(stratum_local::LogLevel::TRACE, _sl_oss.str()); \
    } \
} while (0)

#define SL_LOG_DEBUG(expr) do { \
    if (stratum_local::should_log(stratum_local::LogLevel::DEBUG)) { \
        std::ostringstream _sl_oss; _sl_oss << expr; \
        stratum_local::log_message(stratum_local::LogLevel::DEBUG, _sl_oss.str()); \
    } \
} while (0)

#define SL_LOG_INFO(expr) do { \
    if (stratum_local::should_log(stratum_local::LogLevel::INFO)) { \
        std::ostringstream _sl_oss; _sl_oss << expr; \
        stratum_local::log_message(stratum_local::LogLevel::INFO, _sl_oss.str()); \
    } \
} while (0)

#define SL_LOG_WARN(expr) do { \
    if (stratum_local::should_log(stratum_local::LogLevel::WARN)) { \
        std::ostringstream _sl_oss; _sl_oss << expr; \
        stratum_local::log_message(stratum_local::LogLevel::WARN, _sl_oss.str()); \
    } \
} while (0)

#define SL_LOG_ERROR(expr) do { \
    if (stratum_local::should_log(stratum_local::LogLevel::ERROR)) { \
        std::ostringstream _sl_oss; _sl_oss << expr; \
        stratum_local::log_message(stratum_local::LogLevel::ERROR, _sl_oss.str()); \
    } \
} while (0)

// Startup banners share one tag so every component looks the same in the journal.
#define SL_LOG_STARTUP(expr) do { \
    if (stratum_local::should_log(stratum_local::LogLevel::INFO)) { \
        std::ostringstream _sl_oss; _sl_oss << "[STARTUP] " << expr; \
        stratum_local::log_message(stratum_local::LogLevel::INFO, _sl_oss.str()); \
    } \
} while (0)
