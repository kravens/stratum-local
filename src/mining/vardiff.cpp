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
    state.last_share_time = now;

    // Only retarget after accumulating minimum sample size (dampening Poisson variance)
    if (state.window_shares < m_config.min_shares_for_retarget) {
        return std::nullopt;
    }

    double elapsed_s = std::chrono::duration<double>(now - state.window_start).count();
    if (elapsed_s <= 0.0) {
        elapsed_s = 0.001;
    }

    double avg_interval = elapsed_s / static_cast<double>(state.window_shares);
    double target_interval = m_config.target_share_interval_s;

    double factor = target_interval / avg_interval;

    if (avg_interval < target_interval * m_config.low_threshold_factor) {
        // Shares arriving too fast -> step difficulty up
        if (factor > m_config.max_step_up) {
            factor = m_config.max_step_up;
        }
        double new_diff = state.current_difficulty * factor;
        if (new_diff > m_config.max_difficulty) {
            new_diff = m_config.max_difficulty;
        }

        state.previous_target = state.current_target;
        state.previous_target_expiry = now + std::chrono::seconds(m_config.grace_period_s);
        state.current_difficulty = new_diff;
        state.current_target = target_from_difficulty(new_diff, max_target);

        state.window_shares = 0;
        state.window_start = now;
        return state.current_target;

    } else if (avg_interval > target_interval * m_config.high_threshold_factor) {
        // Shares arriving too slow -> step difficulty down
        if (factor < m_config.max_step_down) {
            factor = m_config.max_step_down;
        }
        double new_diff = state.current_difficulty * factor;
        if (new_diff < m_config.min_difficulty) {
            new_diff = m_config.min_difficulty;
        }

        state.previous_target = state.current_target;
        state.previous_target_expiry = now + std::chrono::seconds(m_config.grace_period_s);
        state.current_difficulty = new_diff;
        state.current_target = target_from_difficulty(new_diff, max_target);

        state.window_shares = 0;
        state.window_start = now;
        return state.current_target;

    } else {
        // In acceptable tolerance deadband. Slide window forward if large.
        if (state.window_shares >= 16) {
            state.window_shares = 0;
            state.window_start = now;
        }
        return std::nullopt;
    }
}

std::optional<std::array<uint8_t, 32>> VardiffEngine::checkIdleRetarget(
    VardiffSessionState& state,
    const std::array<uint8_t, 32>& max_target,
    std::chrono::steady_clock::time_point now) {

    double idle_time_s = std::chrono::duration<double>(now - state.last_share_time).count();
    if (idle_time_s > (m_config.target_share_interval_s * 3.0)) {
        // Worker struggling, drop difficulty by 50%
        double new_diff = state.current_difficulty * 0.5;
        if (new_diff < m_config.min_difficulty) {
            new_diff = m_config.min_difficulty;
        }
        if (new_diff != state.current_difficulty) {
            state.previous_target = state.current_target;
            state.previous_target_expiry = now + std::chrono::seconds(m_config.grace_period_s);
            state.current_difficulty = new_diff;
            state.current_target = target_from_difficulty(new_diff, max_target);
            state.window_shares = 0;
            state.window_start = now;
            state.last_share_time = now;
            return state.current_target;
        }
    }
    return std::nullopt;
}

double VardiffEngine::getSessionHashrate(
    const VardiffSessionState& state,
    std::chrono::steady_clock::time_point now) const {

    double elapsed_s = std::chrono::duration<double>(now - state.session_start).count();
    return hashrate_from_shares(state.total_difficulty_accepted, elapsed_s);
}

} // namespace stratum_local
