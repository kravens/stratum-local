#include "stratum-local/vardiff.h"

#include <cmath>
#include <algorithm>
#include <cstring>
#include <iostream>

namespace stratum_local {

namespace {
// 2^32 = 4294967296 hashes per diff 1 share
constexpr double HASHRATE_DIFF1_FACTOR = 4294967296.0;
}

std::array<uint8_t, 32> target_from_difficulty(double difficulty, const std::array<uint8_t, 32>& max_target) {
    if (difficulty <= 0.0) {
        difficulty = 1.0;
    }
    // Base diff 1: target = (65535.0 / difficulty) * 2^208
    double val = 65535.0 / difficulty;
    int exp = 26; // offset for 2^(8*26) = 2^208

    while (val < 0x800000 && exp > 0) {
        val *= 256.0;
        exp -= 1;
    }
    while (val >= 0x80000000 && exp < 28) {
        val /= 256.0;
        exp += 1;
    }

    auto uval = static_cast<uint64_t>(std::round(val));
    std::array<uint8_t, 32> target{};
    for (int i = 0; i < 8; ++i) {
        if (exp + i < 32) {
            target[static_cast<size_t>(exp + i)] = static_cast<uint8_t>((uval >> (8 * i)) & 0xff);
        }
    }

    // Clamp to max_target if max_target is non-zero
    bool has_max = false;
    for (uint8_t b : max_target) {
        if (b != 0) { has_max = true; break; }
    }
    if (has_max) {
        double max_diff = difficulty_from_target(max_target);
        if (max_diff < 1.0 && !check_target(target, max_target)) {
            // Regtest: network target is easier than diff 1.0 -> clamp if target is easier than max_target
            target = max_target;
        } else if (max_diff >= 1.0 && check_target(target, max_target)) {
            // Mainnet: network target is harder than diff 1.0 -> clamp if target is harder than a block
            target = max_target;
        }
    }

    return target;
}

double difficulty_from_target(const std::array<uint8_t, 32>& target) {
    int highest = -1;
    for (int i = 31; i >= 0; --i) {
        if (target[static_cast<size_t>(i)] != 0) {
            highest = i;
            break;
        }
    }
    if (highest < 0) {
        return 1e18; // Infinitely hard
    }

    uint64_t val = 0;
    int count = std::min(8, highest + 1);
    for (int i = 0; i < count; ++i) {
        val = (val << 8) | target[static_cast<size_t>(highest - i)];
    }
    if (val == 0) return 1e18;

    double dval = static_cast<double>(val);
    int lowest_byte = highest - count + 1;
    double shift_bytes = 26.0 - static_cast<double>(lowest_byte);
    double diff = (65535.0 / dval) * std::pow(256.0, shift_bytes);
    return diff;
}

double difficulty_for_hashrate(double hashrate_h_s, double target_interval_s) {
    if (hashrate_h_s <= 0.0 || target_interval_s <= 0.0) {
        return 1.0;
    }
    return (hashrate_h_s * target_interval_s) / HASHRATE_DIFF1_FACTOR;
}

double hashrate_from_shares(double total_difficulty, double elapsed_s) {
    if (elapsed_s <= 0.0 || total_difficulty <= 0.0) {
        return 0.0;
    }
    return (total_difficulty * HASHRATE_DIFF1_FACTOR) / elapsed_s;
}

VardiffEngine::VardiffEngine(VardiffConfig config)
    : m_config(config) {}

VardiffSessionState VardiffEngine::initSession(
    uint32_t session_id,
    float nominal_hashrate,
    const std::array<uint8_t, 32>& max_target) {

    VardiffSessionState state;
    state.session_id = session_id;
    auto now = std::chrono::steady_clock::now();
    state.session_start = now;
    state.window_start = now;
    state.last_share_time = now;
    state.last_actual_share_time = now;
    state.last_retarget_time = std::chrono::steady_clock::time_point{};

    double net_diff = difficulty_from_target(max_target);
    if (nominal_hashrate > 0.0f) {
        double nominal_h_s = static_cast<double>(nominal_hashrate);
        state.current_difficulty = difficulty_for_hashrate(nominal_h_s, m_config.target_share_interval_s);
    } else {
        // Default initial difficulty: 1.0, but if network difficulty is lower (e.g. regtest), use net_diff
        state.current_difficulty = (net_diff < 1.0 && net_diff > 0.0) ? net_diff : 1.0;
    }

    // Clamp difficulty to configured limits
    if (state.current_difficulty < m_config.min_difficulty) {
        state.current_difficulty = m_config.min_difficulty;
    }
    if (state.current_difficulty > m_config.max_difficulty) {
        state.current_difficulty = m_config.max_difficulty;
    }

    state.current_target = target_from_difficulty(state.current_difficulty, max_target);
    state.previous_target = state.current_target;
    state.previous_target_expiry = now;

    state.shares_since_diff_change = 0;
    if (m_config.target_share_interval_s > 0.0) {
        state.est_rate = 1.0 / m_config.target_share_interval_s;
        state.dsps = state.current_difficulty / m_config.target_share_interval_s;
    } else {
        state.est_rate = 0.1;
        state.dsps = state.current_difficulty / 10.0;
    }
    state.n_eff = 0.0;
    state.last_rel_err = 0.0;
    state.last_alpha = m_config.alpha_min;
    state.last_luck = 100.0;
    state.last_stability = 100.0;

    return state;
}

bool VardiffEngine::checkShareTarget(
    const VardiffSessionState& state,
    const std::array<uint8_t, 32>& header_hash,
    const std::array<uint8_t, 32>& network_target,
    std::chrono::steady_clock::time_point now) const {

    // 1. Meets current target
    if (check_target(header_hash, state.current_target)) {
        return true;
    }

    // 2. Meets previous target (if within 30s grace period)
    if (now < state.previous_target_expiry && check_target(header_hash, state.previous_target)) {
        return true;
    }

    // 3. Meets global network target
    if (check_target(header_hash, network_target)) {
        return true;
    }

    return false;
}

std::optional<std::array<uint8_t, 32>> VardiffEngine::recordShare(
    VardiffSessionState& state,
    const std::array<uint8_t, 32>& max_target,
    std::chrono::steady_clock::time_point now) {

    state.total_shares_accepted++;
    state.total_difficulty_accepted += state.current_difficulty;
    state.window_shares++;
    state.shares_since_diff_change++;

    double dt = std::chrono::duration<double>(now - state.last_share_time).count();
    if (dt <= 0.0) dt = 0.001;
    state.last_share_time = now;
    state.last_actual_share_time = now;

    // ckpool-style continuous exponential decay of diff-shares per second (EMA window)
    double ema_win = (m_config.ema_window_s > 0.0) ? m_config.ema_window_s : 180.0;
    double dexp = dt / ema_win;
    if (dexp > 36.0) dexp = 36.0;
    double fprop = 1.0 - 1.0 / std::exp(dexp);
    double ftotal = 1.0 + fprop;
    state.dsps += (state.current_difficulty / dt * fprop);
    state.dsps /= ftotal;

    // Continuous sample size updates on every accepted share
    state.n_eff += 1.0;
    double target_interval = m_config.target_share_interval_s;
    double desired_rate = (target_interval > 0.0) ? (1.0 / target_interval) : 0.1;

    // Time-bias correction so warmup period reflects accurate hashrate
    double session_elapsed = std::chrono::duration<double>(now - state.session_start).count();
    double bias = 1.0 - std::exp(-std::min(session_elapsed / ema_win, 36.0));
    if (bias < 0.05) bias = 0.05;
    double live_work_rate = state.dsps / bias;

    // Live share arrival rate
    state.est_rate = (state.current_difficulty > 0.0) ? (live_work_rate / state.current_difficulty) : desired_rate;

    // Live share luck (smoothed over current and recent arrivals)
    double instant_luck = (target_interval / dt) * 100.0;
    instant_luck = std::max(10.0, std::min(instant_luck, 500.0));
    state.last_luck = 0.40 * instant_luck + 0.60 * state.last_luck;

    // Live stability/health score
    double rel_dt_err = std::abs(dt - target_interval) / target_interval;
    double instant_stability = std::max(0.0, 100.0 * (1.0 - std::min(rel_dt_err / 2.0, 1.0)));
    state.last_stability = 0.30 * instant_stability + 0.70 * state.last_stability;

    double elapsed_s = std::chrono::duration<double>(now - state.window_start).count();
    if (elapsed_s <= 0.0) {
        elapsed_s = 0.001;
    }

    double avg_interval = elapsed_s / static_cast<double>(state.window_shares);

    // Check if shares are arriving in an emergency flood (>4x faster than target)
    // Emergency requires at least 4 shares in the batch to avoid false Poisson spikes on 1-2 shares
    bool is_emergency = (state.window_shares >= 4 && avg_interval <= target_interval * m_config.emergency_threshold_factor);

    // If not emergency and batch size not met yet and not timed out, return
    if (!is_emergency && state.window_shares < m_config.min_shares_for_retarget && elapsed_s < m_config.batch_max_time_s) {
        return std::nullopt;
    }

    // Enforce retarget cooldown to prevent target flapping and socket buffer flooding
    if (state.last_retarget_time != std::chrono::steady_clock::time_point{}) {
        double time_since_retarget = std::chrono::duration<double>(now - state.last_retarget_time).count();
        double required_cooldown = is_emergency ? m_config.emergency_cooldown_s : m_config.min_retarget_interval_s;
        if (time_since_retarget < required_cooldown) {
            return std::nullopt;
        }
    }

    double raw_factor = target_interval / avg_interval;

    if (is_emergency) {
        // Fast-ramp emergency step up:
        // Allow up to 4.0x only for cold-start / sub-diff 1 miners (e.g. regtest or cold mainnet init)
        // or true severe floods (< 0.2s interval).
        // Steady-state miners at operational difficulty are clamped to max_step_up.
        bool is_flood = (state.current_difficulty < 1.0 || avg_interval < 0.2);
        double step_limit = is_flood ? std::max(m_config.max_step_up, 4.0) : m_config.max_step_up;
        double factor = std::min(raw_factor, step_limit);

        double new_diff = state.current_difficulty * factor;
        if (new_diff > m_config.max_difficulty) {
            new_diff = m_config.max_difficulty;
        }

        state.previous_target = state.current_target;
        state.previous_target_expiry = now + std::chrono::seconds(m_config.grace_period_s);
        // Rescale rate estimator to match the new difficulty so future batches aren't distorted
        state.est_rate *= (state.current_difficulty / new_diff);
        state.current_difficulty = new_diff;
        state.current_target = target_from_difficulty(new_diff, max_target);

        state.window_shares = 0;
        state.shares_since_diff_change = 0;
        state.window_start = now;
        state.last_retarget_time = now;
        return state.current_target;
    }

    // Steady-state adaptive EWMA evaluation
    double instant = static_cast<double>(state.window_shares) / elapsed_s;
    double clipped_instant = std::max(desired_rate / 4.0, std::min(instant, desired_rate * 4.0));
    double rel_err = std::abs(clipped_instant - state.est_rate) / std::max(state.est_rate, 1e-12);
    double k_conf = (m_config.k_confidence > 0.0) ? m_config.k_confidence : 2.0;

    state.last_rel_err = rel_err;

    // Statistical confidence deadband:
    // Bound effective sample size by the degrees of freedom in the EMA window (2 * tau * lambda)
    double max_window_shares = (target_interval > 0.0) ? (2.0 * ema_win / target_interval) : 36.0;
    double bounded_n_eff = std::min(state.n_eff, std::max(max_window_shares, 1.0));
    double rel_thresh = k_conf / std::sqrt(std::max(bounded_n_eff, 1.0));
    rel_thresh = std::max(0.15, std::min(rel_thresh, 0.45));

    double thresh_up = rel_thresh * 1.25;
    double thresh_down = rel_thresh * 0.75;

    double ratio = state.est_rate / desired_rate;
    double new_diff = state.current_difficulty;

    // Step-up condition:
    // 1. Smoothed EWMA is significantly above deadband (sustained hashrate increase)
    // 2. OR batch interval is fast (< low_threshold) AND confirmed by elevated EWMA (ratio > 1.05)
    bool step_up_by_ratio = (ratio > 1.0 + thresh_up);
    bool step_up_by_batch = (avg_interval < target_interval * m_config.low_threshold_factor && ratio > 1.05);

    // Step-down condition:
    // 1. Smoothed EWMA is significantly below deadband (sustained hashrate drop)
    // 2. OR batch interval is slow (> high_threshold) AND confirmed by depressed EWMA (ratio < 0.95),
    //    or cold-start batch where n_eff <= 4 (e.g. unit tests without warmup)
    bool step_down_by_ratio = (ratio < 1.0 - thresh_down);
    bool step_down_by_batch = (avg_interval > target_interval * m_config.high_threshold_factor && (ratio < 0.95 || state.n_eff <= 4.0));

    if (step_up_by_ratio || step_up_by_batch) {
        // Shares arriving faster than target -> step difficulty up
        double factor = raw_factor;
        if (m_config.dampening_factor > 0.0 && m_config.dampening_factor < 1.0) {
            factor = 1.0 + m_config.dampening_factor * (raw_factor - 1.0);
        }
        if (factor > m_config.max_step_up) {
            factor = m_config.max_step_up;
        }

        new_diff = state.current_difficulty * factor;
        if (new_diff > m_config.max_difficulty) {
            new_diff = m_config.max_difficulty;
        }

    } else if (step_down_by_ratio || step_down_by_batch) {
        // Shares arriving slower than target -> step difficulty down
        double factor = raw_factor;
        if (m_config.dampening_factor > 0.0 && m_config.dampening_factor < 1.0) {
            factor = 1.0 + m_config.dampening_factor * (raw_factor - 1.0);
        }
        if (factor < m_config.max_step_down) {
            factor = m_config.max_step_down;
        }

        new_diff = state.current_difficulty * factor;
        if (new_diff < m_config.min_difficulty) {
            new_diff = m_config.min_difficulty;
        }

    } else {
        // Inside deadband:
        // Do NOT reset window unless batch max time has elapsed.
        // Accumulating shares while within deadband reduces Poisson variance and prevents false triggers.
        if (elapsed_s >= m_config.batch_max_time_s) {
            state.window_shares = 0;
            state.window_start = now;
        }
        return std::nullopt;
    }

    // Ignore tiny moves below min_change_pct
    if (std::abs(new_diff - state.current_difficulty) / state.current_difficulty < m_config.min_change_pct) {
        if (elapsed_s >= m_config.batch_max_time_s) {
            state.window_shares = 0;
            state.window_start = now;
        }
        return std::nullopt;
    }

    state.previous_target = state.current_target;
    state.previous_target_expiry = now + std::chrono::seconds(m_config.grace_period_s);

    // Rescale rate estimator to match the new difficulty so future batches aren't distorted
    state.est_rate *= (state.current_difficulty / new_diff);
    state.current_difficulty = new_diff;
    state.current_target = target_from_difficulty(new_diff, max_target);

    state.window_shares = 0;
    state.shares_since_diff_change = 0;
    state.window_start = now;
    state.last_retarget_time = now;
    return state.current_target;
}

std::optional<std::array<uint8_t, 32>> VardiffEngine::checkIdleRetarget(
    VardiffSessionState& state,
    const std::array<uint8_t, 32>& max_target,
    std::chrono::steady_clock::time_point now) {

    double idle_time_s = std::chrono::duration<double>(now - state.last_share_time).count();
    double total_silence_s = (state.last_actual_share_time != std::chrono::steady_clock::time_point{})
        ? std::chrono::duration<double>(now - state.last_actual_share_time).count()
        : idle_time_s;

    // Expected interval for this worker at its current difficulty:
    // If est_rate is valid, expected interval is 1.0 / est_rate.
    // Otherwise fallback to target_share_interval_s.
    double expected_interval = (state.est_rate > 0.0)
        ? (1.0 / state.est_rate)
        : m_config.target_share_interval_s;

    double rescue_interval = std::max(
        expected_interval * m_config.idle_timeout_factor,
        m_config.target_share_interval_s * m_config.idle_timeout_factor
    );
    rescue_interval = std::max(rescue_interval, 60.0);

    // If a retarget (or previous ease) was performed recently, give the miner
    // at least rescue_interval to produce a share at the new target before easing again
    if (state.last_retarget_time != std::chrono::steady_clock::time_point{}) {
        double time_since_last_retarget = std::chrono::duration<double>(now - state.last_retarget_time).count();
        if (time_since_last_retarget < rescue_interval) {
            return std::nullopt;
        }
    }

    if (idle_time_s >= rescue_interval) {
        double new_diff;
        if (total_silence_s >= rescue_interval * 3.0) {
            // Severely stranded -> drop to minimum difficulty floor
            new_diff = m_config.min_difficulty;
        } else if (total_silence_s >= rescue_interval * 2.0) {
            // Aggressive rescue -> 50% drop
            new_diff = state.current_difficulty * 0.50;
        } else {
            // Gentle ease
            new_diff = state.current_difficulty * m_config.max_step_down;
        }

        if (new_diff < m_config.min_difficulty) {
            new_diff = m_config.min_difficulty;
        }

        if (new_diff != state.current_difficulty) {
            state.previous_target = state.current_target;
            state.previous_target_expiry = now + std::chrono::seconds(m_config.grace_period_s);
            state.current_difficulty = new_diff;
            state.current_target = target_from_difficulty(new_diff, max_target);

            // Re-acquisition state: reset rate estimator to neutral so recovered share doesn't re-spike
            double desired_rate = (m_config.target_share_interval_s > 0.0) ? (1.0 / m_config.target_share_interval_s) : 0.1;
            state.est_rate = desired_rate;
            state.n_eff = 1.0;
            state.window_shares = 0;
            state.window_start = now;
            // NOTE: Do NOT set state.last_share_time = now;
            // Preserving last_share_time allows accurate tracking of silence duration and proper Poisson telemetry.
            state.last_retarget_time = now;
            return state.current_target;
        }
    }
    return std::nullopt;
}

double VardiffEngine::getEstimatedHashrate(const VardiffSessionState& state) const {
    if (state.est_rate <= 0.0 || state.current_difficulty <= 0.0) {
        return 0.0;
    }
    return state.est_rate * state.current_difficulty * HASHRATE_DIFF1_FACTOR;
}

double VardiffEngine::getConfidenceMarginPct(const VardiffSessionState& state) const {
    double n = std::max(state.n_eff, 1.0);
    return (1.96 / std::sqrt(n)) * 100.0;
}

double VardiffEngine::getStabilityScore(const VardiffSessionState& state) const {
    return std::max(0.0, std::min(100.0, state.last_stability));
}

double VardiffEngine::getBatchLuckPct(const VardiffSessionState& state) const {
    return state.last_luck;
}

double VardiffEngine::getDroughtProbability(
    const VardiffSessionState& state,
    std::chrono::steady_clock::time_point now) const {
    double silence_s = std::chrono::duration<double>(now - state.last_share_time).count();
    if (silence_s <= 0.0) return 1.0;
    double lambda = state.est_rate;
    if (lambda <= 0.0) lambda = (m_config.target_share_interval_s > 0.0) ? (1.0 / m_config.target_share_interval_s) : 0.1;
    return std::exp(-lambda * silence_s);
}

double VardiffEngine::getSessionHashrate(
    const VardiffSessionState& state,
    std::chrono::steady_clock::time_point now) const {

    double elapsed_s = std::chrono::duration<double>(now - state.session_start).count();
    return hashrate_from_shares(state.total_difficulty_accepted, elapsed_s);
}

} // namespace stratum_local
