#include "stratum-local/vardiff.h"
#include "stratum-local/common.h"

#include <cassert>
#include <iostream>
#include <cmath>
#include <vector>

void test_difficulty_conversions() {
    std::cout << "[TEST] Running test_difficulty_conversions..." << std::endl;

    // 1. Difficulty 1.0
    auto target_diff1 = stratum_local::target_from_difficulty(1.0);
    assert(target_diff1[26] == 0xff);
    assert(target_diff1[27] == 0xff);
    assert(target_diff1[28] == 0x00);
    assert(target_diff1[31] == 0x00);

    double d1 = stratum_local::difficulty_from_target(target_diff1);
    assert(std::abs(d1 - 1.0) < 0.001);

    // 2. Difficulty 2.0 (target should be half of diff 1)
    auto target_diff2 = stratum_local::target_from_difficulty(2.0);
    assert(stratum_local::check_target(target_diff2, target_diff1)); // target_diff2 < target_diff1
    double d2 = stratum_local::difficulty_from_target(target_diff2);
    assert(std::abs(d2 - 2.0) < 0.01);

    // 3. Difficulty 1000.0
    auto target_diff1000 = stratum_local::target_from_difficulty(1000.0);
    double d1000 = stratum_local::difficulty_from_target(target_diff1000);
    assert(std::abs(d1000 - 1000.0) < 1.0);

    // 4. Bitaxe Ultra ~500 GH/s at 10s cadence
    double bitaxe_diff = stratum_local::difficulty_for_hashrate(500e9, 10.0);
    // 500e9 * 10 / 4294967296 = ~1164.15
    assert(bitaxe_diff > 1160.0 && bitaxe_diff < 1170.0);

    auto target_bitaxe = stratum_local::target_from_difficulty(bitaxe_diff);
    double d_bitaxe = stratum_local::difficulty_from_target(target_bitaxe);
    assert(std::abs(d_bitaxe - bitaxe_diff) < 2.0);

    std::cout << "  [✓] Diff 1.0, 2.0, 1000.0, 1164.15 roundtrip conversions passed" << std::endl;
}

void test_initial_session_target() {
    std::cout << "[TEST] Running test_initial_session_target..." << std::endl;

    stratum_local::VardiffEngine engine;
    std::array<uint8_t, 32> net_target = stratum_local::target_from_nbits(0x207fffff); // regtest target

    // Client with nominal hashrate = 500 GH/s
    auto session = engine.initSession(1, 500e9f, net_target);
    assert(session.session_id == 1);
    assert(session.current_difficulty > 1160.0);
    assert(!stratum_local::check_target(net_target, session.current_target)); // session target is harder than regtest

    // Client with nominal hashrate = 0 (defaults to 1.0 on mainnet, or net_target on regtest)
    auto mainnet_target = stratum_local::target_from_difficulty(100.0);
    auto session_mainnet = engine.initSession(2, 0.0f, mainnet_target);
    assert(session_mainnet.session_id == 2);
    assert(std::abs(session_mainnet.current_difficulty - 1.0) < 0.001);
    assert(stratum_local::check_target(mainnet_target, session_mainnet.current_target)); // diff 1.0 is easier than diff 100.0
    assert(session_mainnet.current_target != mainnet_target); // MUST NOT clamp to mainnet network target!

    auto session_regtest = engine.initSession(3, 0.0f, net_target);
    assert(session_regtest.session_id == 3);
    assert(session_regtest.current_difficulty < 0.001);

    std::cout << "  [✓] Initial session target calculation passed" << std::endl;
}

void test_vardiff_retarget_step_up() {
    std::cout << "[TEST] Running test_vardiff_retarget_step_up..." << std::endl;

    stratum_local::VardiffConfig config;
    config.target_share_interval_s = 10.0;
    config.min_shares_for_retarget = 4;
    config.low_threshold_factor = 0.70; // interval < 7.0s triggers step-up
    stratum_local::VardiffEngine engine(config);

    auto net_target = stratum_local::target_from_nbits(0x207fffff);
    auto session = engine.initSession(1, 0.0f, net_target); // start at diff 1.0
    double initial_diff = session.current_difficulty;

    auto t0 = std::chrono::steady_clock::now();
    session.window_start = t0;

    // Simulate 4 shares arriving rapidly (every 2.0 seconds -> 8.0s total for 4 shares -> avg 2.0s < 7.0s)
    std::optional<std::array<uint8_t, 32>> retarget;
    for (int i = 1; i <= 4; ++i) {
        auto share_time = t0 + std::chrono::seconds(i * 2);
        retarget = engine.recordShare(session, net_target, share_time);
    }

    assert(retarget.has_value());
    assert(session.current_difficulty > initial_diff); // Difficulty increased!
    // factor = 10.0 / 2.0 = 5.0 -> clamped to max_step_up (4.0)
    assert(std::abs(session.current_difficulty - (initial_diff * 4.0)) < 0.01);

    std::cout << "  [✓] Rapid shares triggered 4.0x difficulty step-up" << std::endl;
}

void test_vardiff_retarget_step_down() {
    std::cout << "[TEST] Running test_vardiff_retarget_step_down..." << std::endl;

    stratum_local::VardiffConfig config;
    config.target_share_interval_s = 10.0;
    config.min_shares_for_retarget = 4;
    config.high_threshold_factor = 1.35; // interval > 13.5s triggers step-down
    config.dampening_factor = 1.0;       // Raw undampened step-down verification
    config.max_step_down = 0.25;
    stratum_local::VardiffEngine engine(config);

    auto net_target = stratum_local::target_from_nbits(0x207fffff);
    auto session = engine.initSession(1, 0.0f, net_target);
    session.current_difficulty = 100.0;
    session.current_target = stratum_local::target_from_difficulty(100.0, net_target);

    auto t0 = std::chrono::steady_clock::now();
    session.window_start = t0;

    // Simulate 4 shares arriving very slowly (every 20.0 seconds -> 80s total -> avg 20.0s > 13.5s)
    std::optional<std::array<uint8_t, 32>> retarget;
    for (int i = 1; i <= 4; ++i) {
        auto share_time = t0 + std::chrono::seconds(i * 20);
        retarget = engine.recordShare(session, net_target, share_time);
    }

    assert(retarget.has_value());
    assert(session.current_difficulty < 100.0); // Difficulty decreased!
    // factor = 10.0 / 20.0 = 0.5 -> new diff = 50.0
    assert(std::abs(session.current_difficulty - 50.0) < 0.1);

    std::cout << "  [✓] Slow shares triggered 0.5x difficulty step-down (undampened)" << std::endl;
}

void test_vardiff_dampening_and_cooldown() {
    std::cout << "[TEST] Running test_vardiff_dampening_and_cooldown..." << std::endl;

    stratum_local::VardiffConfig config; // Uses default dampening 0.50, min cooldown 15s
    stratum_local::VardiffEngine engine(config);

    auto net_target = stratum_local::target_from_nbits(0x207fffff);
    auto session = engine.initSession(1, 0.0f, net_target);
    session.current_difficulty = 100.0;
    session.current_target = stratum_local::target_from_difficulty(100.0, net_target);

    auto t0 = std::chrono::steady_clock::now();
    session.window_start = t0;

    // 1. Moderate slow shares: 4 shares arriving every 20s (raw_factor = 10 / 20 = 0.50)
    // Dampened factor = 1.0 + 0.5 * (0.5 - 1.0) = 0.75 -> new diff = 75.0 (smooth, no overshoot)
    std::optional<std::array<uint8_t, 32>> retarget;
    for (int i = 1; i <= 4; ++i) {
        auto share_time = t0 + std::chrono::seconds(i * 20);
        retarget = engine.recordShare(session, net_target, share_time);
    }
    assert(retarget.has_value());
    assert(std::abs(session.current_difficulty - 75.0) < 0.1);
    std::cout << "  [✓] Verified 50% dampening on step-down: diff dropped smoothly to 75.0" << std::endl;

    // 2. Cooldown enforcement:
    // Shares arrive every 3.0s (avg 3.0s < 5.0s low threshold, so it requests step-up, but > 2.5s so non-emergency)
    // 4 shares in 12s: time_since_retarget is 12s < 15s cooldown -> blocked by steady-state cooldown!
    auto t_retarget = t0 + std::chrono::seconds(80);
    for (int i = 1; i <= 4; ++i) {
        auto share_time = t_retarget + std::chrono::seconds(i * 3); // 12s total < 15s cooldown
        retarget = engine.recordShare(session, net_target, share_time);
    }
    assert(!retarget.has_value()); // Must NOT retarget during cooldown!
    std::cout << "  [✓] Verified 15s retarget cooldown blocked target flapping" << std::endl;
}

void test_vardiff_deadband_stability() {
    std::cout << "[TEST] Running test_vardiff_deadband_stability..." << std::endl;

    stratum_local::VardiffConfig config; // default deadband: [0.50, 1.75] -> [5.0s, 17.5s]
    stratum_local::VardiffEngine engine(config);

    auto net_target = stratum_local::target_from_nbits(0x207fffff);
    auto session = engine.initSession(1, 0.0f, net_target);
    session.current_difficulty = 2000.0;
    session.current_target = stratum_local::target_from_difficulty(2000.0, net_target);

    auto t0 = std::chrono::steady_clock::now();
    session.window_start = t0;

    // Simulate Poisson variance: 4 shares in 28 seconds (avg 7.0s, which previously triggered step-up)
    // Under new deadband [5.0s, 17.5s], this must stay completely stable!
    std::optional<std::array<uint8_t, 32>> retarget;
    for (int i = 1; i <= 4; ++i) {
        auto share_time = t0 + std::chrono::seconds(i * 7);
        retarget = engine.recordShare(session, net_target, share_time);
    }
    assert(!retarget.has_value());
    assert(std::abs(session.current_difficulty - 2000.0) < 0.01);
    std::cout << "  [✓] Verified deadband stability: Poisson fluctuation at 7.0s did not trip vardiff" << std::endl;
}

void test_grace_period_bip_section_8() {
    std::cout << "[TEST] Running test_grace_period_bip_section_8..." << std::endl;

    stratum_local::VardiffConfig config;
    config.grace_period_s = 30; // 30s grace period
    stratum_local::VardiffEngine engine(config);

    auto net_target = stratum_local::target_from_nbits(0x207fffff);
    auto session = engine.initSession(1, 0.0f, net_target);

    // Initial diff 10.0
    session.current_difficulty = 10.0;
    session.current_target = stratum_local::target_from_difficulty(10.0);

    // Step up to diff 50.0
    auto now = std::chrono::steady_clock::now();
    session.previous_target = session.current_target; // old target (diff 10)
    session.previous_target_expiry = now + std::chrono::seconds(30);
    session.current_difficulty = 50.0;
    session.current_target = stratum_local::target_from_difficulty(50.0); // harder new target

    // Synthesize a hash that meets diff 10 (old target) but DOES NOT meet diff 50 (new target)
    // Between diff 10 and diff 50:
    // target(50) < hash <= target(10)
    std::array<uint8_t, 32> share_hash = session.previous_target;
    // slightly decrement to make it <= previous_target
    // share_hash == session.previous_target satisfies diff 10 exactly!

    // Case 1: Share submitted at T+10s (within 30s grace window)
    auto time_t10 = now + std::chrono::seconds(10);
    bool accepted_within_grace = engine.checkShareTarget(session, share_hash, net_target, time_t10);
    assert(accepted_within_grace); // MUST BE ACCEPTED

    // Case 2: Share submitted at T+35s (after 30s grace window expires)
    auto time_t35 = now + std::chrono::seconds(35);
    // Since net_target on regtest is easier, let's test against mainnet net_target (diff 100)
    auto mainnet_net_target = stratum_local::target_from_difficulty(100.0);
    bool accepted_after_grace = engine.checkShareTarget(session, share_hash, mainnet_net_target, time_t35);
    assert(!accepted_after_grace); // MUST BE REJECTED

    std::cout << "  [✓] BIP Section 8 30-second target grace period verified" << std::endl;
}

void test_format_difficulty() {
    std::cout << "[TEST] Running test_format_difficulty..." << std::endl;

    // Million+ difficulty (must be non-scientific notation)
    assert(stratum_local::format_difficulty(1.6816e6) == "1681600.00");
    assert(stratum_local::format_difficulty(1681600.45) == "1681600.45");
    assert(stratum_local::format_difficulty(4433.78) == "4433.78");
    assert(stratum_local::format_difficulty(1.0) == "1.00");
    assert(stratum_local::format_difficulty(0.00001) == "0.00001");
    assert(stratum_local::format_difficulty(0.00004) == "0.00004");
    assert(stratum_local::format_difficulty(0.0) == "0.00");

    std::cout << "  [✓] format_difficulty non-scientific formatting passed" << std::endl;
}

void test_format_hashrate() {
    std::cout << "[TEST] Running test_format_hashrate..." << std::endl;

    assert(stratum_local::format_hashrate(0.0) == "0.00 H/s");
    assert(stratum_local::format_hashrate(500.0) == "500.00 H/s");
    assert(stratum_local::format_hashrate(55e3) == "55.00 KH/s");
    assert(stratum_local::format_hashrate(12.5e6) == "12.50 MH/s");
    assert(stratum_local::format_hashrate(500e9) == "500.00 GH/s");
    assert(stratum_local::format_hashrate(1.25e12) == "1.25 TH/s");
    assert(stratum_local::format_hashrate(2.5e15) == "2.50 PH/s");
    assert(stratum_local::format_hashrate(1.1e18) == "1.10 EH/s");

    std::cout << "  [✓] format_hashrate metric formatting passed" << std::endl;
}

void test_luck_and_health_metrics() {
    std::cout << "[TEST] Running test_luck_and_health_metrics..." << std::endl;

    stratum_local::VardiffConfig config;
    config.target_share_interval_s = 10.0;
    stratum_local::VardiffEngine engine(config);

    auto net_target = stratum_local::target_from_nbits(0x207fffff);
    auto session = engine.initSession(1, 500e9f, net_target); // Bitaxe ~500 GH/s

    // 1. Initial State: Health is 100%, Luck is 100%
    assert(engine.getStabilityScore(session) == 100.0);
    assert(std::abs(engine.getBatchLuckPct(session) - 100.0) < 0.1);

    // 2. Submit 9 valid shares
    auto now = std::chrono::steady_clock::now();
    for (int i = 1; i <= 9; ++i) {
        engine.recordShare(session, net_target, now + std::chrono::seconds(i * 10));
    }
    assert(engine.getStabilityScore(session) == 100.0); // 9 accepted, 0 rejected -> 100%

    // 3. Record 1 rejected share
    engine.recordRejectedShare(session);
    // 9 accepted, 1 rejected -> 9 / 10 = 90.0%
    assert(std::abs(engine.getStabilityScore(session) - 90.0) < 0.01);

    // 4. Record another rejected share
    engine.recordRejectedShare(session);
    // 9 accepted, 2 rejected -> 9 / 11 ~ 81.8%
    assert(std::abs(engine.getStabilityScore(session) - (9.0 / 11.0 * 100.0)) < 0.01);

    std::cout << "  [✓] Verified clean work-rate luck and share acceptance health metrics" << std::endl;
}

void test_adaptive_ewma_statistics() {
    std::cout << "[TEST] Running test_adaptive_ewma_statistics..." << std::endl;

    stratum_local::VardiffConfig config;
    config.target_share_interval_s = 10.0;
    stratum_local::VardiffEngine engine(config);

    auto net_target = stratum_local::target_from_nbits(0x207fffff);
    auto session = engine.initSession(1, 500e9f, net_target); // Bitaxe ~500 GH/s

    // Estimated hashrate should match nominal ~500 GH/s
    double rate_h_s = engine.getEstimatedHashrate(session);
    assert(rate_h_s > 490e9 && rate_h_s < 510e9);

    // Initial confidence margin
    double margin = engine.getConfidenceMarginPct(session);
    assert(margin > 0.0);

    // Stability score starts at 100%
    double stability = engine.getStabilityScore(session);
    assert(stability == 100.0);

    // Drought probability decreases with elapsed silence
    auto now = std::chrono::steady_clock::now();
    double p_0s = engine.getDroughtProbability(session, now);
    assert(std::abs(p_0s - 1.0) < 0.001);

    // At 10s silence (lambda = 0.1 -> e^-1.0 ~ 0.368)
    double p_10s = engine.getDroughtProbability(session, now + std::chrono::seconds(10));
    assert(std::abs(p_10s - 0.3678) < 0.01);

    // At 30s silence (lambda = 0.1 -> e^-3.0 ~ 0.0498)
    double p_30s = engine.getDroughtProbability(session, now + std::chrono::seconds(30));
    assert(std::abs(p_30s - 0.0498) < 0.01);

    std::cout << "  [✓] Estimated hashrate, confidence margin, and drought probability verified" << std::endl;
}

void test_micro_miner_pool_vardiff() {
    std::cout << "[TEST] Running test_micro_miner_pool_vardiff..." << std::endl;

    stratum_local::VardiffConfig config;
    config.target_share_interval_s = 10.0;
    config.min_difficulty = 0.001;
    config.initial_difficulty = 0.005;
    stratum_local::VardiffEngine engine(config);

    auto net_target = stratum_local::target_from_nbits(0x1d00ffff); // mainnet diff 1.0 net target

    // 1. Worker with undeclared nominal hashrate starts at initial_difficulty = 0.005
    auto session = engine.initSession(1, 0, net_target);
    assert(session.session_id == 1);
    assert(std::abs(session.current_difficulty - 0.005) < 1e-6);

    // 2. Toy miner (e.g. 50 KH/s = 50,000 H/s)
    // 50,000 * 10 / 4294967296 = 0.000116 -> clamped to min_difficulty (0.001)
    auto session_toy = engine.initSession(2, 50000, net_target);
    assert(std::abs(session_toy.current_difficulty - 0.001) < 1e-6);

    // 3. Toy miner produces 4 shares at normal cadence (every 10s)
    // Must NOT trip is_flood and must remain stable at diff 0.001
    auto t0 = std::chrono::steady_clock::now();
    session_toy.window_start = t0;
    std::optional<std::array<uint8_t, 32>> retarget;
    for (int i = 1; i <= 4; ++i) {
        auto share_time = t0 + std::chrono::seconds(i * 10);
        retarget = engine.recordShare(session_toy, net_target, share_time);
    }
    assert(!retarget.has_value());
    assert(std::abs(session_toy.current_difficulty - 0.001) < 1e-6);

    std::cout << "  [✓] Micro-miner pool: sub-1.0 difficulty start and deadband stability verified" << std::endl;
}

void test_high_hashrate_pool_vardiff() {
    std::cout << "[TEST] Running test_high_hashrate_pool_vardiff..." << std::endl;

    stratum_local::VardiffConfig config;
    config.target_share_interval_s = 10.0;
    config.min_difficulty = 5000.0; // High minimum vardiff floor
    config.initial_difficulty = 5000.0;
    config.dampening_factor = 1.0;
    stratum_local::VardiffEngine engine(config);

    auto net_target = stratum_local::target_from_nbits(0x1d00ffff);

    // 1. Slow miner connecting with 1 GH/s
    // 1e9 * 10 / 4294967296 = ~2.32 -> must be clamped to min_difficulty = 5000.0
    auto session = engine.initSession(1, 1000000000ULL, net_target);
    assert(std::abs(session.current_difficulty - 5000.0) < 1e-3);

    // 2. Slow miner struggles, takes 30s per share (attempting to trigger step-down)
    auto t0 = std::chrono::steady_clock::now();
    session.window_start = t0;
    std::optional<std::array<uint8_t, 32>> retarget;
    for (int i = 1; i <= 4; ++i) {
        auto share_time = t0 + std::chrono::seconds(i * 30);
        retarget = engine.recordShare(session, net_target, share_time);
    }
    // Since difficulty cannot drop below min_difficulty (5000.0), new_diff is clamped to 5000.0
    // and no retarget is issued (remains at floor 5000.0)
    assert(std::abs(session.current_difficulty - 5000.0) < 1e-3);

    std::cout << "  [✓] High hashrate pool: minimum vardiff floor clamping verified" << std::endl;
}

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << " Running Stratum Local Vardiff Unit Tests" << std::endl;
    std::cout << "========================================" << std::endl;

    test_format_difficulty();
    test_format_hashrate();
    test_difficulty_conversions();
    test_initial_session_target();
    test_vardiff_retarget_step_up();
    test_vardiff_retarget_step_down();
    test_vardiff_dampening_and_cooldown();
    test_vardiff_deadband_stability();
    test_luck_and_health_metrics();
    test_adaptive_ewma_statistics();
    test_grace_period_bip_section_8();
    test_micro_miner_pool_vardiff();
    test_high_hashrate_pool_vardiff();

    std::cout << "========================================" << std::endl;
    std::cout << " 🎉 ALL VARDIFF UNIT TESTS PASSED!" << std::endl;
    std::cout << "========================================" << std::endl;
    return 0;
}
