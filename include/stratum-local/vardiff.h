#pragma once

#include "stratum-local/common.h"

#include <cstdint>
#include <array>
#include <vector>
#include <deque>
#include <chrono>
#include <optional>
#include <string>

namespace stratum_local {

// ==============================================================================
// 1. Difficulty & Target Conversion Utilities
// ==============================================================================

/**
 * Converts a floating-point difficulty into a 32-byte difficulty target (LE).
 * Standard pool diff 1 target: 0x00000000ffff0000000000000000000000000000000000000000000000000000
 *
 * @param difficulty Floating-point difficulty (e.g. 1.0, 1164.15, 0.5).
 * @param max_target Optional maximum allowable target (e.g. network target from nbits). Clamped if non-empty.
 * @return 32-byte target in little-endian byte order.
 */
std::array<uint8_t, 32> target_from_difficulty(double difficulty, const std::array<uint8_t, 32>& max_target = {});

/**
 * Derives floating-point difficulty from a 32-byte target (LE).
 */
double difficulty_from_target(const std::array<uint8_t, 32>& target);

/**
 * Calculates required difficulty for a given nominal hashrate to achieve a target share interval.
 * D = (hashrate_h_s * target_interval_s) / 2^32
 */
double difficulty_for_hashrate(double hashrate_h_s, double target_interval_s = 10.0);

/**
 * Estimates hashrate in H/s from difficulty solved over an elapsed interval.
 * H = (difficulty * 2^32) / elapsed_s
 */
double hashrate_from_shares(double total_difficulty, double elapsed_s);

// ==============================================================================
// 2. Vardiff Configuration & Session Tracker
// ==============================================================================

struct VardiffConfig {
    double target_share_interval_s{10.0};   // Target interval between shares (nominal 10s)
    double min_difficulty{0.00001};         // Minimum allowed difficulty
    double max_difficulty{1e15};            // Maximum allowed difficulty
    double low_threshold_factor{0.70};      // Share interval < (target * 0.7) triggers step-up
    double high_threshold_factor{1.35};     // Share interval > (target * 1.35) triggers step-down
    size_t min_shares_for_retarget{4};      // Minimum shares in window before adjusting
    double max_step_up{4.0};                // Maximum multiplier increase per retarget
    double max_step_down{0.25};             // Maximum multiplier decrease per retarget
    uint32_t grace_period_s{30};            // Previous target grace period in seconds (BIP Section 8)
};

struct VardiffSessionState {
    uint32_t session_id{0};
    double current_difficulty{1.0};
    std::array<uint8_t, 32> current_target{};
    std::array<uint8_t, 32> previous_target{};
    std::chrono::steady_clock::time_point previous_target_expiry{};

    // Rolling share arrival statistics
    std::chrono::steady_clock::time_point window_start{};
    std::chrono::steady_clock::time_point last_share_time{};
    size_t window_shares{0};

    // Cumulative session telemetry
    uint64_t total_shares_accepted{0};
    double total_difficulty_accepted{0.0};
    std::chrono::steady_clock::time_point session_start{};
};

class VardiffEngine {
public:
    explicit VardiffEngine(VardiffConfig config = VardiffConfig{});

    // Initialize session state on worker registration
    VardiffSessionState initSession(
        uint32_t session_id,
        float nominal_hashrate,
        const std::array<uint8_t, 32>& max_target);

    // Verify share PoW against current target, previous target (if grace period active), or network target
    bool checkShareTarget(
        const VardiffSessionState& state,
        const std::array<uint8_t, 32>& header_hash,
        const std::array<uint8_t, 32>& network_target,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) const;

    // Record accepted share, update telemetry, and evaluate if retarget is needed
    // Returns new 32-byte target if retarget was triggered, otherwise std::nullopt
    std::optional<std::array<uint8_t, 32>> recordShare(
        VardiffSessionState& state,
        const std::array<uint8_t, 32>& max_target,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

    // Check if worker is idle (no shares for prolonged period) and evaluate if downward retarget is needed
    std::optional<std::array<uint8_t, 32>> checkIdleRetarget(
        VardiffSessionState& state,
        const std::array<uint8_t, 32>& max_target,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

    // Hashrate estimate over lifetime of session
    double getSessionHashrate(
        const VardiffSessionState& state,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) const;

    const VardiffConfig& getConfig() const { return m_config; }
    void setConfig(VardiffConfig cfg) { m_config = cfg; }

private:
    VardiffConfig m_config;
};

} // namespace stratum_local
