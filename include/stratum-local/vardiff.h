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
    double low_threshold_factor{0.50};      // Share interval < (target * low_factor) triggers step-up
    double high_threshold_factor{1.75};     // Share interval > (target * high_factor) triggers step-down
    size_t min_shares_for_retarget{4};      // Minimum shares in batch before evaluating retarget
    double max_step_up{1.30};               // Maximum multiplier increase per retarget (steady-state: +30%)
    double max_step_down{0.75};             // Maximum multiplier decrease per retarget (steady-state: -25%)
    uint32_t grace_period_s{30};            // Previous target grace period in seconds (BIP Section 8)
    double dampening_factor{0.50};          // Dampening coefficient (0.0 to 1.0) to smooth adjustments
    double min_retarget_interval_s{60.0};   // Minimum time in seconds between steady-state retargets (60s prevents fast flapping)
    double emergency_threshold_factor{0.25};// Share interval < (target * 0.25) triggers emergency step-up
    double emergency_cooldown_s{15.0};      // Minimum time in seconds between emergency retargets
    double idle_timeout_factor{6.0};        // Silence > (target * 6.0) triggers idle rescue ease
    double k_confidence{2.0};               // Statistical confidence factor (~95% rough interval)
    double alpha_min{0.05};                 // Min EWMA adaptation rate
    double alpha_max{0.25};                 // Max EWMA adaptation rate
    double batch_max_time_s{180.0};         // Maximum batch duration before evaluation
    double min_change_pct{0.04};            // Minimum difficulty change (4%) to emit Stratum update
    double ema_window_s{180.0};             // Continuous EMA smoothing window (default 180s = 3 min)
};

struct VardiffSessionState {
    uint32_t session_id{0};
    double current_difficulty{1.0};
    std::array<uint8_t, 32> current_target{};
    std::array<uint8_t, 32> previous_target{};
    std::chrono::steady_clock::time_point previous_target_expiry{};

    // Rolling share arrival statistics & batch state
    std::chrono::steady_clock::time_point window_start{};
    std::chrono::steady_clock::time_point last_share_time{};
    std::chrono::steady_clock::time_point last_actual_share_time{};
    std::chrono::steady_clock::time_point last_retarget_time{};
    size_t window_shares{0};
    size_t shares_since_diff_change{0}; // ckpool ssdc: shares since last retarget

    // Adaptive EWMA state (rate & effective sample size)
    double est_rate{0.1}; // shares per second (initially 1 / target_interval)
    double n_eff{0.0};    // effective sample size
    double dsps{0.0};     // ckpool dsps: diff-shares per second (EMA)

    // Cumulative session telemetry
    uint64_t total_shares_accepted{0};
    double total_difficulty_accepted{0.0};
    std::chrono::steady_clock::time_point session_start{};

    // Diagnostic telemetry for monitoring and logging
    double last_rel_err{0.0};
    double last_alpha{0.05};
    double last_luck{100.0};
    double last_stability{100.0}; // 0.0% to 100.0%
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

    // Real-time estimated hashrate in H/s from smoothed rate and difficulty
    double getEstimatedHashrate(const VardiffSessionState& state) const;

    // 95% Confidence margin of error as a percentage (e.g. 24.5 means +/- 24.5%)
    double getConfidenceMarginPct(const VardiffSessionState& state) const;

    // Hardware and network stability score (0.0% to 100.0%)
    double getStabilityScore(const VardiffSessionState& state) const;

    // Current batch luck percentage (e.g. 115.0 means 115% luck)
    double getBatchLuckPct(const VardiffSessionState& state) const;

    // Probability that silence since last share is a random Poisson drought (0.0 to 1.0)
    double getDroughtProbability(
        const VardiffSessionState& state,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) const;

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
