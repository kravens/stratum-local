#include "stratum-local/stats_file.h"
#include "stratum-local/logging.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string_view>

namespace stratum_local {

namespace {

int64_t current_unix_seconds() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

bool extract_json_number(std::string_view json, std::string_view key, std::string& out_token) {
    std::string needle = "\"";
    needle.append(key);
    needle.append("\"");

    size_t pos = json.find(needle);
    if (pos == std::string_view::npos) {
        return false;
    }
    pos = json.find(':', pos + needle.size());
    if (pos == std::string_view::npos) {
        return false;
    }
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) {
        ++pos;
    }
    size_t start = pos;
    while (pos < json.size()) {
        char c = json[pos];
        if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E') {
            ++pos;
        } else {
            break;
        }
    }
    if (pos == start) {
        return false;
    }
    out_token.assign(json.substr(start, pos - start));
    return true;
}

template <typename T>
bool parse_uint_field(std::string_view json, std::string_view key, T& out) {
    std::string tok;
    if (!extract_json_number(json, key, tok)) {
        return false;
    }
    char* end = nullptr;
    unsigned long long val = std::strtoull(tok.c_str(), &end, 10);
    if (end == tok.c_str() || *end != '\0') {
        return false;
    }
    out = static_cast<T>(val);
    return true;
}

bool parse_int64_field(std::string_view json, std::string_view key, int64_t& out) {
    std::string tok;
    if (!extract_json_number(json, key, tok)) {
        return false;
    }
    char* end = nullptr;
    long long val = std::strtoll(tok.c_str(), &end, 10);
    if (end == tok.c_str() || *end != '\0') {
        return false;
    }
    out = static_cast<int64_t>(val);
    return true;
}

bool parse_double_field(std::string_view json, std::string_view key, double& out) {
    std::string tok;
    if (!extract_json_number(json, key, tok)) {
        return false;
    }
    char* end = nullptr;
    double val = std::strtod(tok.c_str(), &end);
    if (end == tok.c_str() || *end != '\0' || !std::isfinite(val) || val < 0.0) {
        return false;
    }
    out = val;
    return true;
}

} // namespace

bool write_stats_file(const std::string& path, const UpstreamTelemetrySnapshot& snap) {
    if (path.empty()) {
        return false;
    }

    const int64_t ts = snap.updated_at_unix > 0 ? snap.updated_at_unix : current_unix_seconds();
    const double hr = (std::isfinite(snap.estimated_hashrate_h_s) && snap.estimated_hashrate_h_s >= 0.0)
        ? snap.estimated_hashrate_h_s
        : 0.0;

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "{\n"
        << "  \"active_workers\": " << snap.active_workers << ",\n"
        << "  \"active_miners\": " << snap.active_miners << ",\n"
        << "  \"active_observers\": " << snap.active_observers << ",\n"
        << "  \"estimated_hashrate_h_s\": " << hr << ",\n"
        << "  \"shares_accepted\": " << snap.total_shares_accepted << ",\n"
        << "  \"shares_rejected\": " << snap.total_shares_rejected << ",\n"
        << "  \"tip_height\": " << snap.tip_height << ",\n"
        << "  \"updated_at\": " << ts << "\n"
        << "}\n";

    const std::string tmp_path = path + ".tmp";
    {
        std::ofstream out(tmp_path, std::ios::out | std::ios::trunc | std::ios::binary);
        if (!out) {
            return false;
        }
        const std::string body = oss.str();
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
        out.flush();
        if (!out) {
            return false;
        }
    }

    if (std::rename(tmp_path.c_str(), path.c_str()) != 0) {
        std::remove(tmp_path.c_str());
        return false;
    }
    return true;
}

std::optional<UpstreamTelemetrySnapshot> read_stats_file(
    const std::string& path,
    int64_t max_age_seconds) {
    if (path.empty()) {
        return std::nullopt;
    }

    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (!in) {
        return std::nullopt;
    }

    std::ostringstream buf;
    buf << in.rdbuf();
    const std::string content = buf.str();
    if (content.empty()) {
        return std::nullopt;
    }

    UpstreamTelemetrySnapshot snap;
    bool has_miners = parse_uint_field(content, "active_miners", snap.active_miners);
    bool has_ts = parse_int64_field(content, "updated_at", snap.updated_at_unix);
    if (!has_miners || !has_ts) {
        return std::nullopt;
    }

    parse_uint_field(content, "active_workers", snap.active_workers);
    parse_uint_field(content, "active_observers", snap.active_observers);
    parse_double_field(content, "estimated_hashrate_h_s", snap.estimated_hashrate_h_s);
    parse_uint_field(content, "shares_accepted", snap.total_shares_accepted);
    parse_uint_field(content, "shares_rejected", snap.total_shares_rejected);
    parse_uint_field(content, "tip_height", snap.tip_height);

    if (snap.active_workers < snap.active_miners) {
        snap.active_workers = snap.active_miners + snap.active_observers;
    }

    if (max_age_seconds > 0) {
        const int64_t now = current_unix_seconds();
        if (now - snap.updated_at_unix > max_age_seconds) {
            return std::nullopt;
        }
    }

    return snap;
}

void StatsFileWriter::maybeWrite(const UpstreamTelemetrySnapshot& snap) {
    if (m_path.empty()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (m_has_written && (now - m_last_write) < m_min_interval) {
        return;
    }
    forceWrite(snap);
}

void StatsFileWriter::forceWrite(const UpstreamTelemetrySnapshot& snap) {
    if (m_path.empty()) {
        return;
    }
    m_last_write = std::chrono::steady_clock::now();
    m_has_written = true;
    if (!write_stats_file(m_path, snap)) {
        SL_LOG_WARN("[STATS] Failed to write stats file: " << m_path);
    }
}

} // namespace stratum_local
