#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace stratum_local {

struct UpstreamTelemetrySnapshot {
    size_t active_workers{0};
    size_t active_miners{0};
    size_t active_observers{0};
    double estimated_hashrate_h_s{0.0};
    uint64_t total_shares_accepted{0};
    uint64_t total_shares_rejected{0};
    uint32_t tip_height{0};
    int64_t updated_at_unix{0};
};

using UpstreamStatsProvider = std::function<std::optional<UpstreamTelemetrySnapshot>()>;

// Atomically writes a JSON telemetry snapshot to `path` via `<path>.tmp` + rename.
bool write_stats_file(const std::string& path, const UpstreamTelemetrySnapshot& snap);

// Reads a JSON telemetry snapshot written by `write_stats_file`.
// Returns std::nullopt if the file is missing, malformed, or older than `max_age_seconds`
// (pass `max_age_seconds <= 0` to disable staleness checks).
std::optional<UpstreamTelemetrySnapshot> read_stats_file(
    const std::string& path,
    int64_t max_age_seconds = 30);

// Rate-limited writer for periodic daemon tickers (default: every 2 seconds).
class StatsFileWriter {
public:
    explicit StatsFileWriter(
        std::string path = {},
        std::chrono::milliseconds min_interval = std::chrono::milliseconds(2000))
        : m_path(std::move(path)), m_min_interval(min_interval) {}

    bool enabled() const { return !m_path.empty(); }
    const std::string& path() const { return m_path; }

    void maybeWrite(const UpstreamTelemetrySnapshot& snap);
    void forceWrite(const UpstreamTelemetrySnapshot& snap);

private:
    std::string m_path;
    std::chrono::milliseconds m_min_interval;
    std::chrono::steady_clock::time_point m_last_write{};
    bool m_has_written{false};
};

} // namespace stratum_local
