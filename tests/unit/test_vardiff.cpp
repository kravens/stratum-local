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

    std::cout << "  [✓] Slow shares triggered 0.5x difficulty step-down" << std::endl;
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

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << " Running Stratum Local Vardiff Unit Tests" << std::endl;
    std::cout << "========================================" << std::endl;

    test_difficulty_conversions();
    test_initial_session_target();
    test_vardiff_retarget_step_up();
    test_vardiff_retarget_step_down();
    test_grace_period_bip_section_8();

    std::cout << "========================================" << std::endl;
    std::cout << " 🎉 ALL VARDIFF UNIT TESTS PASSED!" << std::endl;
    std::cout << "========================================" << std::endl;
    return 0;
}
