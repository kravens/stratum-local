#include "stratum-local/logging.h"
#include "stratum-local/common.h"

#include <algorithm>
#include <cctype>

namespace stratum_local {

LogLevel parse_log_level(std::string_view str, LogLevel default_level) {
    std::string lower;
    lower.reserve(str.size());
    for (char c : str) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }

    if (lower == "trace") return LogLevel::TRACE;
    if (lower == "debug" || lower == "dbg") return LogLevel::DEBUG;
    if (lower == "info") return LogLevel::INFO;
    if (lower == "warn" || lower == "warning") return LogLevel::WARN;
    if (lower == "error" || lower == "err") return LogLevel::ERROR;
    if (lower == "off" || lower == "none" || lower == "quiet") return LogLevel::OFF;

    return default_level;
}

std::string_view log_level_to_string(LogLevel level) {
    switch (level) {
        case LogLevel::TRACE: return "TRACE";
        case LogLevel::DEBUG: return "DEBUG";
        case LogLevel::INFO:  return "INFO";
        case LogLevel::WARN:  return "WARN";
        case LogLevel::ERROR: return "ERROR";
        case LogLevel::OFF:   return "OFF";
    }
    return "INFO";
}

void set_log_level(LogLevel level) {
    global_log_level().store(level, std::memory_order_relaxed);
}

LogLevel get_log_level() {
    return global_log_level().load(std::memory_order_relaxed);
}

void log_message(LogLevel level, std::string_view msg) {
    if (!should_log(level)) {
        return;
    }

    static std::mutex s_log_mutex;
    std::lock_guard<std::mutex> lock(s_log_mutex);

    std::ostream& os = (level >= LogLevel::WARN) ? std::cerr : std::cout;

    if (!msg.empty() && msg.front() == '\n') {
        os << '\n';
        msg.remove_prefix(1);
    }

    os << log_timestamp() << " " << msg << std::endl;
}

} // namespace stratum_local
