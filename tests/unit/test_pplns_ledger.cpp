#include "stratum-local/pool/pplns_ledger.h"
#include "stratum-local/common.h"
#include <iostream>
#include <cassert>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <sstream>

void test_pplns_address_parsing() {
    std::cout << "[RUN] test_pplns_address_parsing..." << std::endl;

    std::string addr;
    std::vector<uint8_t> script;

    // 1. Bech32 P2WPKH
    const std::string bech32_p2wpkh = "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4";
    assert(stratum_local::PplnsLedger::parseAddress(bech32_p2wpkh, addr, script));
    assert(addr == bech32_p2wpkh);
    assert(script.size() == 22);
    assert(script[0] == 0x00 && script[1] == 0x14); // OP_0 PUSH20

    // 2. Address with worker suffix
    assert(stratum_local::PplnsLedger::parseAddress(bech32_p2wpkh + ".miner_antminer", addr, script));
    assert(addr == bech32_p2wpkh);
    assert(script.size() == 22);

    assert(stratum_local::PplnsLedger::parseAddress(bech32_p2wpkh + "_bitaxe", addr, script));
    assert(addr == bech32_p2wpkh);

    // 3. Base58 P2PKH (Genesis Satoshi address)
    const std::string base58_p2pkh = "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa";
    assert(stratum_local::PplnsLedger::parseAddress(base58_p2pkh, addr, script));
    assert(addr == base58_p2pkh);
    assert(script.size() == 25);
    assert(script[0] == 0x76 && script[1] == 0xa9 && script[2] == 0x14); // OP_DUP OP_HASH160 PUSH20

    // 4. Invalid address
    assert(!stratum_local::PplnsLedger::parseAddress("invalid_garbage_address", addr, script));
    assert(!stratum_local::PplnsLedger::parseAddress("", addr, script));

    std::cout << "  [PASS] Address parsing tests passed!" << std::endl;
}

void test_pplns_share_accounting_and_trimming() {
    std::cout << "[RUN] test_pplns_share_accounting_and_trimming (FIFO mode)..." << std::endl;

    stratum_local::PplnsConfig cfg;
    cfg.mode = stratum_local::AccountingMode::FIFO_WINDOW;
    cfg.window_total_difficulty = 100.0;
    cfg.max_shares = 10;
    cfg.pool_fee_percent = 1.0;
    cfg.pool_fee_address = "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4";

    stratum_local::PplnsLedger ledger(cfg);

    const std::string alice = "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4.alice";
    const std::string bob   = "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa.bob";

    // Alice submits diff 25, Bob submits diff 75
    assert(ledger.recordShare(alice, 25.0));
    assert(ledger.recordShare(bob, 75.0));

    assert(ledger.shareCount() == 2);
    assert(std::abs(ledger.totalDifficulty() - 100.0) < 1e-6);
    assert(ledger.activeContributorCount() == 2);

    // Compute payouts for 100,000,000 sats (1 BTC)
    uint64_t total_sats = 100000000ULL;
    auto payouts = ledger.computePayouts(total_sats);

    // Payouts:
    // Pool fee (1%): 1,000,000 sats
    // Distributable: 99,000,000 sats
    // Alice (25%): 24,750,000 sats
    // Bob (75%): 74,250,000 sats
    bool alice_found = false, bob_found = false, fee_found = false;
    uint64_t sum_sats = 0;

    for (const auto& p : payouts) {
        sum_sats += p.amount_sats;
        if (p.address == "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4" && p.amount_sats == 24750000ULL) {
            alice_found = true;
        }
        if (p.address == "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa" && p.amount_sats == 74250000ULL) {
            bob_found = true;
        }
        if (p.address == cfg.pool_fee_address && p.amount_sats == 1000000ULL) {
            fee_found = true;
        }
    }

    assert(alice_found);
    assert(bob_found);
    assert(fee_found);
    assert(sum_sats == total_sats);
    // Verify deterministic ordering: Bob (74.25M) -> Alice (24.75M) -> Pool Fee (1.0M)
    assert(payouts.size() == 3);
    assert(payouts[0].address == "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa");
    assert(payouts[1].address == "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4");
    assert(payouts[2].address == cfg.pool_fee_address);
    std::cout << "  [PASS] PPLNS proportional reward calculation and deterministic ordering exact!" << std::endl;

    // Window trimming test:
    // Push 10 shares of diff 10 from Bob.
    // Window capacity total diff is 100, max shares is 10.
    // Alice's original share (diff 25) will be trimmed!
    for (int i = 0; i < 10; ++i) {
        ledger.recordShare(bob, 10.0);
    }

    // Now Alice should be completely trimmed from window
    assert(ledger.activeContributorCount() == 1);
    assert(ledger.contributorDifficulty("bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4") == 0.0);
    std::cout << "  [PASS] Window trimming successfully purged expired shares!" << std::endl;
}

void test_pplns_ema_accounting() {
    std::cout << "[RUN] test_pplns_ema_accounting..." << std::endl;

    // 1. Invariance under share splitting:
    // Submitting 1 share of diff 50 should produce essentially identical ratios as 50 shares of diff 1.
    {
        stratum_local::PplnsConfig cfg1;
        cfg1.mode = stratum_local::AccountingMode::WORK_DECAY_EMA;
        cfg1.window_multiplier = 100.0;
        stratum_local::PplnsLedger ledger1(cfg1);

        stratum_local::PplnsConfig cfg2;
        cfg2.mode = stratum_local::AccountingMode::WORK_DECAY_EMA;
        cfg2.window_multiplier = 100.0;
        stratum_local::PplnsLedger ledger2(cfg2);

        const std::string minerA = "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4.a";
        const std::string minerB = "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa.b";

        double active_pool_diff = 10.0; // N = 100 * 10 = 1000

        // In ledger 1: Miner A submits 1 share of diff 50, then Miner B submits 1 share of diff 50
        ledger1.recordShare(minerA, 50.0, active_pool_diff);
        ledger1.recordShare(minerB, 50.0, active_pool_diff);

        // In ledger 2: Miner A submits 50 shares of diff 1, then Miner B submits 50 shares of diff 1
        for (int i = 0; i < 50; ++i) {
            ledger2.recordShare(minerA, 1.0, active_pool_diff);
        }
        for (int i = 0; i < 50; ++i) {
            ledger2.recordShare(minerB, 1.0, active_pool_diff);
        }

        auto p1 = ledger1.computePayouts(100000000ULL);
        auto p2 = ledger2.computePayouts(100000000ULL);

        assert(p1.size() == 2);
        assert(p2.size() == 2);
        assert(p1[0].address == p2[0].address);
        assert(p1[1].address == p2[1].address);
        // Due to continuous exponential decay: sum(1 * exp(-k/N)) ~= integral
        // Difference between single lump and 50 increments should be minimal (< 0.15% of payout)
        assert(std::abs(static_cast<int64_t>(p1[0].amount_sats) - static_cast<int64_t>(p2[0].amount_sats)) < 150000);
        assert(std::abs(static_cast<int64_t>(p1[1].amount_sats) - static_cast<int64_t>(p2[1].amount_sats)) < 150000);

        // Verify total sats conservation: exact 100,000,000 sats
        assert(p1[0].amount_sats + p1[1].amount_sats == 100000000ULL);
        assert(p2[0].amount_sats + p2[1].amount_sats == 100000000ULL);
        std::cout << "  [PASS] EMA share splitting mathematical invariance verified!" << std::endl;
    }

    // 2. Continuous decay over time:
    {
        stratum_local::PplnsConfig cfg;
        cfg.mode = stratum_local::AccountingMode::WORK_DECAY_EMA;
        cfg.window_multiplier = 10.0; // Small N = 10 * 10 = 100 for rapid decay
        stratum_local::PplnsLedger ledger(cfg);

        const std::string early_miner = "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4.early";
        const std::string late_miner  = "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa.late";

        ledger.recordShare(early_miner, 10.0, 10.0);
        // Late miner submits 100 shares of diff 10 (1000 diff total = 10x window N)
        for (int i = 0; i < 100; ++i) {
            ledger.recordShare(late_miner, 10.0, 10.0);
        }

        // Early miner's weight should have decayed exponentially: exp(-10) ~= 4.5e-5
        auto payouts = ledger.computePayouts(100000000ULL);
        // Late miner should receive virtually 100% of payout (> 99,990,000 sats)
        assert(!payouts.empty());
        assert(payouts[0].address == "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa");
        assert(payouts[0].amount_sats >= 99990000ULL);
        std::cout << "  [PASS] EMA continuous asymptotic decay verified!" << std::endl;
    }
}

void test_pplns_proportional_accounting() {
    std::cout << "[RUN] test_pplns_proportional_accounting..." << std::endl;

    stratum_local::PplnsConfig cfg;
    cfg.mode = stratum_local::AccountingMode::PROPORTIONAL;
    cfg.pool_fee_percent = 2.0;
    cfg.pool_fee_address = "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4";
    stratum_local::PplnsLedger ledger(cfg);

    const std::string alice = "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa.alice";
    const std::string bob   = "bc1qrp33g0q5c5txsp9arysrx4k6zdkfs4nce4xj0gdcccefvpysxf3qccfmv3.bob";

    // Round 1
    ledger.recordShare(alice, 60.0);
    ledger.recordShare(bob, 40.0);

    assert(ledger.activeContributorCount() == 2);
    assert(std::abs(ledger.totalDifficulty() - 100.0) < 1e-6);

    // Available: 100,000,000 sats. Fee (2%): 2,000,000 sats. Distributable: 98,000,000 sats.
    // Alice (60%): 58,800,000 sats. Bob (40%): 39,200,000 sats.
    auto payouts = ledger.computePayouts(100000000ULL);
    assert(payouts.size() == 3);
    assert(payouts[0].address == "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa");
    assert(payouts[0].amount_sats == 58800000ULL);
    assert(payouts[1].address == "bc1qrp33g0q5c5txsp9arysrx4k6zdkfs4nce4xj0gdcccefvpysxf3qccfmv3");
    assert(payouts[1].amount_sats == 39200000ULL);
    assert(payouts[2].address == cfg.pool_fee_address);
    assert(payouts[2].amount_sats == 2000000ULL);

    // Block found event: resets round in PROPORTIONAL mode
    ledger.onBlockFound(850000, "0000000000000000000abcdef1234567890", alice, 100000000ULL, 2000000ULL);

    // After block found, round should be reset: activeContributorCount == 0, totalDifficulty == 0
    assert(ledger.activeContributorCount() == 0);
    assert(ledger.totalDifficulty() == 0.0);

    // Cumulative stats still retained!
    assert(ledger.totalSharesAccepted() == 2);
    assert(std::abs(ledger.totalDifficultyAccepted() - 100.0) < 1e-6);
    auto blocks = ledger.getBlocksFound();
    assert(blocks.size() == 1);
    assert(blocks[0].height == 850000);
    assert(blocks[0].total_reward_sats == 100000000ULL);

    // Round 2: Bob submits 100% of work
    ledger.recordShare(bob, 50.0);
    assert(ledger.activeContributorCount() == 1);
    auto round2_payouts = ledger.computePayouts(100000000ULL);
    assert(round2_payouts.size() == 2); // Bob + Pool fee
    assert(round2_payouts[0].address == "bc1qrp33g0q5c5txsp9arysrx4k6zdkfs4nce4xj0gdcccefvpysxf3qccfmv3");
    assert(round2_payouts[0].amount_sats == 98000000ULL);

    std::cout << "  [PASS] Proportional round-based accounting and block found reset verified!" << std::endl;
}

void test_pplns_state_persistence_all_modes() {
    std::cout << "[RUN] test_pplns_state_persistence_all_modes..." << std::endl;

    const std::string tmp_state_path = "/tmp/stratum_pool_test_state.json";

    // 1. Test WORK_DECAY_EMA state persistence
    {
        stratum_local::PplnsConfig cfg;
        cfg.mode = stratum_local::AccountingMode::WORK_DECAY_EMA;
        cfg.window_multiplier = 500.0;
        cfg.pool_fee_percent = 1.5;
        cfg.pool_fee_address = "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4";
        stratum_local::PplnsLedger ledger1(cfg);

        ledger1.recordShare("bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4.worker1", 10.0, 20.0);
        ledger1.recordShare("1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa.worker2", 20.0, 20.0);
        ledger1.onBlockFound(850001, "0000000000000000000123456789", "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4", 312500000, 4687500);

        auto p1 = ledger1.computePayouts(100000000ULL);

        assert(ledger1.saveState(tmp_state_path));

        // Restore into a fresh instance configured the same way
        stratum_local::PplnsLedger ledger2(cfg);
        assert(ledger2.loadState(tmp_state_path));

        assert(ledger2.config().mode == stratum_local::AccountingMode::WORK_DECAY_EMA);
        // The window setting comes from the config, which a real pool passes in.
        assert(std::abs(ledger2.config().window_multiplier - 500.0) < 1e-6);
        assert(ledger2.totalSharesAccepted() == 2);
        assert(std::abs(ledger2.totalDifficultyAccepted() - 30.0) < 1e-6);
        assert(ledger2.getBlocksFound().size() == 1);
        assert(ledger2.getBlocksFound()[0].height == 850001);

        auto p2 = ledger2.computePayouts(100000000ULL);
        assert(p1.size() == p2.size());
        for (size_t i = 0; i < p1.size(); ++i) {
            assert(p1[i].address == p2[i].address);
            assert(p1[i].amount_sats == p2[i].amount_sats);
        }
        std::cout << "  [PASS] WORK_DECAY_EMA state persistence exact match verified!" << std::endl;
        std::remove(tmp_state_path.c_str());
    }

    // 2. Test FIFO_WINDOW state persistence
    {
        stratum_local::PplnsConfig cfg;
        cfg.mode = stratum_local::AccountingMode::FIFO_WINDOW;
        cfg.window_total_difficulty = 50.0;
        cfg.max_shares = 100;
        stratum_local::PplnsLedger ledger1(cfg);

        ledger1.recordShare("bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4", 15.0);
        ledger1.recordShare("1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa", 25.0);
        auto p1 = ledger1.computePayouts(100000000ULL);

        assert(ledger1.saveState(tmp_state_path));

        stratum_local::PplnsLedger ledger2(cfg);
        assert(ledger2.loadState(tmp_state_path));

        assert(ledger2.config().mode == stratum_local::AccountingMode::FIFO_WINDOW);
        assert(ledger2.shareCount() == 2);
        assert(std::abs(ledger2.totalDifficulty() - 40.0) < 1e-6);

        auto p2 = ledger2.computePayouts(100000000ULL);
        assert(p1.size() == p2.size());
        for (size_t i = 0; i < p1.size(); ++i) {
            assert(p1[i].address == p2[i].address);
            assert(p1[i].amount_sats == p2[i].amount_sats);
        }
        std::cout << "  [PASS] FIFO_WINDOW state persistence exact match verified!" << std::endl;
        std::remove(tmp_state_path.c_str());
    }

    // 3. Test PROPORTIONAL state persistence
    {
        stratum_local::PplnsConfig cfg;
        cfg.mode = stratum_local::AccountingMode::PROPORTIONAL;
        stratum_local::PplnsLedger ledger1(cfg);

        ledger1.recordShare("bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4", 30.0);
        ledger1.recordShare("1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa", 70.0);
        auto p1 = ledger1.computePayouts(100000000ULL);

        assert(ledger1.saveState(tmp_state_path));

        stratum_local::PplnsLedger ledger2(cfg);
        assert(ledger2.loadState(tmp_state_path));

        assert(ledger2.config().mode == stratum_local::AccountingMode::PROPORTIONAL);
        assert(ledger2.activeContributorCount() == 2);
        assert(std::abs(ledger2.totalDifficulty() - 100.0) < 1e-6);

        auto p2 = ledger2.computePayouts(100000000ULL);
        assert(p1.size() == p2.size());
        for (size_t i = 0; i < p1.size(); ++i) {
            assert(p1[i].address == p2[i].address);
            assert(p1[i].amount_sats == p2[i].amount_sats);
        }
        std::cout << "  [PASS] PROPORTIONAL state persistence exact match verified!" << std::endl;
        std::remove(tmp_state_path.c_str());
    }
}

void test_pplns_state_format_and_inspection() {
    std::cout << "[RUN] test_pplns_state_format_and_inspection..." << std::endl;
    const std::string path = "/tmp/stratum_pool_test_state_format.json";
    std::remove(path.c_str());

    // Version 2 writes no nested config and only the active mode's block.
    {
        stratum_local::PplnsConfig cfg;
        cfg.mode = stratum_local::AccountingMode::WORK_DECAY_EMA;
        stratum_local::PplnsLedger ledger(cfg);
        ledger.recordShare("bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4", 5.0);
        assert(ledger.saveState(path));

        std::ifstream in(path);
        std::stringstream ss;
        ss << in.rdbuf();
        const std::string json = ss.str();
        assert(json.find("\"version\": 2") != std::string::npos);
        assert(json.find("\"config\"") == std::string::npos);
        assert(json.find("\"ema_state\"") != std::string::npos);
        assert(json.find("\"fifo_state\"") == std::string::npos);
        assert(json.find("\"prop_state\"") == std::string::npos);

        stratum_local::PoolStateHeader header;
        std::string err;
        assert(stratum_local::inspectStateFile(path, header, err) == stratum_local::StateCheck::OK);
        assert(header.mode == "ema");
    }
    std::remove(path.c_str());

    // Version 1 keeps its mode under "config" and is still understood.
    {
        std::ofstream out(path);
        out << "{\n  \"version\": 1,\n  \"config\": {\"mode\": \"fifo\"},\n"
               "  \"total_shares_accepted\": 3\n}\n";
        out.close();
        stratum_local::PoolStateHeader header;
        std::string err;
        assert(stratum_local::inspectStateFile(path, header, err) == stratum_local::StateCheck::OK);
        assert(header.mode == "fifo");

        stratum_local::PplnsLedger ledger;
        assert(ledger.loadState(path));
        assert(ledger.config().mode == stratum_local::AccountingMode::FIFO_WINDOW);
        assert(ledger.totalSharesAccepted() == 3);
    }
    std::remove(path.c_str());

    // A missing file, a foreign version, and an unknown mode are reported.
    {
        stratum_local::PoolStateHeader header;
        std::string err;
        assert(stratum_local::inspectStateFile(path, header, err) == stratum_local::StateCheck::MISSING);

        std::ofstream out(path);
        out << "{\n  \"version\": 9,\n  \"mode\": \"ema\"\n}\n";
        out.close();
        assert(stratum_local::inspectStateFile(path, header, err) == stratum_local::StateCheck::CORRUPT);

        out.open(path, std::ios::trunc);
        out << "{\n  \"version\": 2,\n  \"mode\": \"lottery\"\n}\n";
        out.close();
        assert(stratum_local::inspectStateFile(path, header, err) == stratum_local::StateCheck::CORRUPT);

        out.open(path, std::ios::trunc);
        out << "not json\n";
        out.close();
        assert(stratum_local::inspectStateFile(path, header, err) == stratum_local::StateCheck::CORRUPT);
    }
    std::remove(path.c_str());

    // A lowered FIFO bound trims the loaded window immediately.
    {
        const std::string wide = "/tmp/stratum_pool_test_state_wide.json";
        std::remove(wide.c_str());
        stratum_local::PplnsConfig cfg;
        cfg.mode = stratum_local::AccountingMode::FIFO_WINDOW;
        cfg.window_total_difficulty = 1000.0;
        stratum_local::PplnsLedger ledger(cfg);
        ledger.recordShare("bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4", 100.0);
        ledger.recordShare("1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa", 100.0);
        assert(ledger.saveState(wide));

        stratum_local::PplnsConfig narrow;
        narrow.mode = stratum_local::AccountingMode::FIFO_WINDOW;
        narrow.window_total_difficulty = 120.0;
        stratum_local::PplnsLedger reloaded(narrow);
        assert(reloaded.loadState(wide));
        assert(reloaded.shareCount() == 1);
        std::remove(wide.c_str());
    }

    std::cout << "  [PASS] state format, inspection and load trimming verified!" << std::endl;
}

void test_pplns_template_vout_synthesis() {
    std::cout << "[RUN] test_pplns_template_vout_synthesis..." << std::endl;

    stratum_local::PplnsConfig cfg;
    cfg.mode = stratum_local::AccountingMode::FIFO_WINDOW;
    cfg.window_total_difficulty = 1000.0;
    cfg.pool_fee_percent = 2.0;
    cfg.pool_fee_address = "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa"; // Pool treasury address

    stratum_local::PplnsLedger ledger(cfg);

    const std::string miner1 = "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4";
    ledger.recordShare(miner1, 50.0);

    // Synthetic base template containing a 0-value SegWit commitment
    // SegWit commitment script: 0x6a 0x24 0xaa 0x21 0xa9 0xed [32 bytes commitment]
    std::vector<uint8_t> segwit_script = {
        0x6a, 0x24, 0xaa, 0x21, 0xa9, 0xed
    };
    segwit_script.resize(38, 0xee);

    uint8_t base_txout[128];
    size_t base_len = build_coinbase_output(base_txout, sizeof(base_txout), 0, segwit_script.data(), segwit_script.size());
    std::vector<uint8_t> base_vouts(base_txout, base_txout + base_len);

    uint16_t out_vout_count = 0;
    uint64_t block_reward_sats = 312500000ULL; // 3.125 BTC

    auto synthetic_vouts = ledger.buildTemplateVouts(block_reward_sats, base_vouts, 1, out_vout_count);

    // Expected outputs:
    // 1. Miner payout (98% of 3.125 BTC = 306,250,000 sats)
    // 2. Pool fee (2% of 3.125 BTC = 6,250,000 sats)
    // 3. SegWit commitment (0 sats, placed last by convention)
    assert(out_vout_count == 3);
    assert(synthetic_vouts.size() >= base_len);

    // Verify SegWit commitment is preserved at end
    assert(std::memcmp(synthetic_vouts.data() + synthetic_vouts.size() - base_len, base_vouts.data(), base_len) == 0);

    std::cout << "  [PASS] Synthesized " << out_vout_count << " templateVouts with preserved SegWit commitment!" << std::endl;
}

void test_pplns_upstream_fee_and_zero_unallocated() {
    std::cout << "[RUN] test_pplns_upstream_fee_and_zero_unallocated..." << std::endl;

    // 1. 0% pool fee with 3 equal miners (1/3 each of 100,000,000 sats) -> remainder 1 sat goes to top contributor
    {
        stratum_local::PplnsConfig cfg;
        cfg.mode = stratum_local::AccountingMode::FIFO_WINDOW;
        cfg.pool_fee_percent = 0.0;
        stratum_local::PplnsLedger ledger(cfg);

        const std::string m1 = "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4.w1";
        const std::string m2 = "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa.w2";
        const std::string m3 = "bc1qrp33g0q5c5txsp9arysrx4k6zdkfs4nce4xj0gdcccefvpysxf3qccfmv3.w3";
        assert(ledger.recordShare(m1, 10.0));
        assert(ledger.recordShare(m2, 10.0));
        assert(ledger.recordShare(m3, 10.0));

        auto payouts = ledger.computePayouts(100000000ULL);
        assert(payouts.size() == 3);
        uint64_t sum = payouts[0].amount_sats + payouts[1].amount_sats + payouts[2].amount_sats;
        assert(sum == 100000000ULL);
        assert(payouts[0].amount_sats == 33333334ULL);
        assert(payouts[1].amount_sats == 33333333ULL);
        assert(payouts[2].amount_sats == 33333333ULL);
    }

    // 2. Upstream fee output in base_template_vouts + SegWit commitment
    // Total block reward = 312,500,000 sats
    // Upstream takes 1% (3,125,000 sats) in base_template_vouts -> available (unallocatedSats) = 309,375,000 sats
    {
        stratum_local::PplnsConfig cfg;
        cfg.mode = stratum_local::AccountingMode::FIFO_WINDOW;
        cfg.pool_fee_percent = 1.0;
        cfg.pool_fee_address = "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa";
        stratum_local::PplnsLedger ledger(cfg);
        assert(ledger.recordShare("bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4.rig1", 100.0));

        std::string up_addr;
        std::vector<uint8_t> up_script;
        assert(stratum_local::PplnsLedger::parseAddress("1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa", up_addr, up_script));

        std::vector<uint8_t> segwit_script = {0x6a, 0x24, 0xaa, 0x21, 0xa9, 0xed};
        segwit_script.resize(38, 0xcc);

        uint8_t buf1[128], buf2[128];
        uint64_t upstream_fee_sats = 3125000ULL;
        uint64_t unallocated_sats = 312500000ULL - upstream_fee_sats;
        size_t len1 = build_coinbase_output(buf1, sizeof(buf1), upstream_fee_sats, up_script.data(), up_script.size());
        size_t len2 = build_coinbase_output(buf2, sizeof(buf2), 0, segwit_script.data(), segwit_script.size());

        std::vector<uint8_t> base_vouts;
        base_vouts.insert(base_vouts.end(), buf1, buf1 + len1);
        base_vouts.insert(base_vouts.end(), buf2, buf2 + len2);

        uint16_t out_vout_count = 0;
        uint64_t out_unallocated_sats = 0;
        uint64_t full_wu = 0;
        auto synthetic_vouts = ledger.buildTemplateVouts(
            unallocated_sats, base_vouts, 2, UINT32_MAX, out_vout_count, out_unallocated_sats, full_wu);
        // Associative prefixing (V_pool || T_up):
        // [0] miner payout, [1] pool fee, [2] upstream fee, [3] SegWit commitment
        assert(out_vout_count == 4);
        assert(out_unallocated_sats == cfg.finder_reward_sats);
        // Last two outputs are base_vouts ([upstream fee, SegWit commitment]) verbatim
        assert(std::memcmp(
            synthetic_vouts.data() + (synthetic_vouts.size() - base_vouts.size()),
            base_vouts.data(),
            base_vouts.size()) == 0);

        // Verify sum of all 4 templateVouts + out_unallocated_sats == 312,500,000 sats (exact totalSats)
        uint64_t total_out_val = 0;
        size_t off = 0;
        for (uint16_t i = 0; i < out_vout_count; ++i) {
            uint64_t v = 0;
            std::memcpy(&v, synthetic_vouts.data() + off, 8);
            total_out_val += v;
            uint8_t slen = synthetic_vouts[off + 8];
            off += 9 + slen;
        }
        assert(off == synthetic_vouts.size());
        assert(total_out_val + out_unallocated_sats == 312500000ULL);
        std::cout << "  [PASS] Associative (V_pool || T_up) synthesis and finder unallocatedSats exact!" << std::endl;

        // 3. Accountless recordShareFromVouts (including 70/30 split minerVouts)
        stratum_local::PplnsLedger vout_ledger(cfg);
        std::string a1, a2;
        std::vector<uint8_t> spk1, spk2;
        assert(stratum_local::PplnsLedger::parseAddress("bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4", a1, spk1));
        assert(stratum_local::PplnsLedger::parseAddress("1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa", a2, spk2));

        uint8_t v1[64], v2[64];
        size_t l1 = build_coinbase_output(v1, sizeof(v1), 700, spk1.data(), spk1.size());
        size_t l2 = build_coinbase_output(v2, sizeof(v2), 300, spk2.data(), spk2.size());
        std::vector<uint8_t> split_miner_vouts;
        split_miner_vouts.insert(split_miner_vouts.end(), v1, v1 + l1);
        split_miner_vouts.insert(split_miner_vouts.end(), v2, v2 + l2);

        assert(vout_ledger.recordShareFromVouts(split_miner_vouts, 2, 100.0));
        assert(vout_ledger.activeContributorCount() == 2);
        assert(std::abs(vout_ledger.contributorDifficulty(spk1) - 70.0) < 1e-6);
        assert(std::abs(vout_ledger.contributorDifficulty(spk2) - 30.0) < 1e-6);
        std::cout << "  [PASS] Accountless recordShareFromVouts (with 70/30 multi-vout split) verified!" << std::endl;

        // 4. When unallocated_sats == 0 (all allocated upstream), buildTemplateVouts fails (returns empty)
        uint16_t zero_count = 99;
        auto empty_vouts = ledger.buildTemplateVouts(0, base_vouts, 2, zero_count);
        assert(empty_vouts.empty());
        assert(zero_count == 0);
        std::cout << "  [PASS] Zero unallocatedSats rejected cleanly!" << std::endl;
    }
}

void test_pplns_coinbase_budget_cutoff() {
    std::cout << "[RUN] test_pplns_coinbase_budget_cutoff..." << std::endl;

    stratum_local::PplnsConfig cfg;
    cfg.mode = stratum_local::AccountingMode::FIFO_WINDOW;
    cfg.window_total_difficulty = 1000.0;
    cfg.pool_fee_percent = 1.0;
    cfg.pool_fee_address = "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa";

    stratum_local::PplnsLedger ledger(cfg);
    const char* miners[] = {
        "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4",
        "bc1qrp33g0q5c5txsp9arysrx4k6zdkfs4nce4xj0gdcccefvpysxf3qccfmv3",
        "bc1p5cyxnuxmeuwuvkwfem96lqzszd02n6xdcjrs20cac6yqjjwudpxqkedrcr",
        "bc1p4qhjn9zdvkux4e44uhx8tc55attvtyu358kutcqkudyccelu0was9fqzwh"
    };
    for (const char* m : miners) {
        assert(ledger.recordShare(m, 10.0));
    }

    std::vector<uint8_t> segwit_script = {0x6a, 0x24, 0xaa, 0x21, 0xa9, 0xed};
    segwit_script.resize(38, 0xee);
    uint8_t base_txout[128];
    size_t base_len = build_coinbase_output(base_txout, sizeof(base_txout), 0, segwit_script.data(), segwit_script.size());
    std::vector<uint8_t> base_vouts(base_txout, base_txout + base_len);

    // The granted budget covers the full payout set plus the miner's own
    // additions, so a 400 WU grant is less than the full payout set.
    const uint64_t available = 100000546ULL;   // 100,000,000 distributable + 546 finder reserve
    uint16_t out_vout_count = 0;
    uint64_t unallocated = 0;
    uint64_t full_wu = 0;
    auto vouts = ledger.buildTemplateVouts(available, base_vouts, 1, 400, out_vout_count, unallocated, full_wu);

    assert(out_vout_count >= 2);
    assert(out_vout_count < 5);
    assert(unallocated == 546);

    uint64_t sum_sats = 0;
    uint64_t max_sats = 0;
    size_t pos = 0;
    size_t pool_bytes = vouts.size() - base_len;
    while (pos < pool_bytes) {
        uint64_t amount = 0;
        for (size_t b = 0; b < 8; ++b) amount |= static_cast<uint64_t>(vouts[pos + b]) << (8 * b);
        pos += 8;
        uint8_t script_len = vouts[pos++];
        pos += script_len;
        sum_sats += amount;
        if (amount > max_sats) max_sats = amount;
    }
    // All distributable sats stay allocated: the three omitted shares and the
    // fee are folded into the largest included contributor.
    assert(sum_sats == 100000000ULL);
    assert(max_sats > 24750000ULL); // omitted slices were folded, not dropped
    assert(pool_bytes * 4 <= 400);
    assert(std::memcmp(vouts.data() + vouts.size() - base_len, base_vouts.data(), base_len) == 0);

    // With a generous budget all four contributors and the fee fit.
    uint16_t full_count = 0;
    uint64_t full_unallocated = 0;
    uint64_t full_wu_all = 0;
    auto full_vouts = ledger.buildTemplateVouts(
        available, base_vouts, 1, UINT32_MAX, full_count, full_unallocated, full_wu_all);
    assert(full_count == 6);
    assert(full_unallocated == 546);
    assert(full_vouts.size() > vouts.size());

    // The reported full weight covers every payout, not only the ones that fit,
    // and is identical whether or not the budget cut anything.
    assert(full_wu > 400);
    assert(full_wu == full_wu_all);

    // A grant equal to the full payout weight fits every payout: the miner's own
    // additions are part of the reported need upstream, so the pool withholds
    // no separate miner reserve from the budget.
    uint16_t exact_count = 0;
    uint64_t exact_unallocated = 0;
    uint64_t exact_full_wu = 0;
    auto exact_vouts = ledger.buildTemplateVouts(
        available, base_vouts, 1, static_cast<uint32_t>(full_wu),
        exact_count, exact_unallocated, exact_full_wu);
    assert(exact_count == full_count);
    assert(exact_vouts.size() == full_vouts.size());
    assert(exact_unallocated == full_unallocated);
    assert(exact_full_wu == full_wu);

    // A zero budget must inject 0 pool outputs (never treated as unlimited),
    // leaving only base_vouts while still reporting the full desired weight.
    uint16_t zero_count = 0;
    uint64_t zero_unallocated = 0;
    uint64_t zero_full_wu = 0;
    auto zero_vouts = ledger.buildTemplateVouts(
        available, base_vouts, 1, 0, zero_count, zero_unallocated, zero_full_wu);
    assert(zero_count == 1);
    assert(zero_vouts == base_vouts);
    assert(zero_unallocated == available);
    assert(zero_full_wu == full_wu);

    std::cout << "  [PASS] budget cutoff omitted outputs, folded sats, kept the reserve!" << std::endl;
}

void test_pplns_compact_size_253_and_sigops_ceiling() {
    std::cout << "[RUN] test_pplns_compact_size_253_and_sigops_ceiling..." << std::endl;

    std::vector<uint8_t> segwit_script = {0x6a, 0x24, 0xaa, 0x21, 0xa9, 0xed};
    segwit_script.resize(38, 0xee);
    uint8_t base_txout[128];
    size_t base_len = build_coinbase_output(base_txout, sizeof(base_txout), 0, segwit_script.data(), segwit_script.size());
    std::vector<uint8_t> base_vouts(base_txout, base_txout + base_len);

    // 1. Verify CompactSize 253 boundary (+8 WU when base(1) + included(252) == 253)
    {
        stratum_local::PplnsConfig cfg;
        cfg.mode = stratum_local::AccountingMode::PROPORTIONAL;
        stratum_local::PplnsLedger ledger(cfg);

        // Add 252 distinct P2WPKH contributors (31B = 124 WU each)
        for (uint32_t i = 0; i < 252; ++i) {
            std::vector<uint8_t> spk(22, 0x00);
            spk[0] = 0x00;
            spk[1] = 0x14;
            spk[2] = static_cast<uint8_t>(i & 0xff);
            spk[3] = static_cast<uint8_t>((i >> 8) & 0xff);
            assert(ledger.recordShareScript(spk, 10.0));
        }

        // Exact weight of 252 P2WPKH outputs without the +8 WU varint step is 252 * 124 = 31,248 WU.
        // Because base(1) + 252 == 253 crosses 253, fitting all 252 requires 31,248 + 8 = 31,256 WU.
        const uint64_t available = 312500000ULL;
        uint16_t count_tight = 0;
        uint64_t unalloc_tight = 0;
        uint64_t full_wu = 0;
        auto vouts_tight = ledger.buildTemplateVouts(
            available, base_vouts, 1, 252 * 124, count_tight, unalloc_tight, full_wu);
        assert(count_tight == 252); // 251 pool + 1 base = 252 (< 253, 252nd folded due to +8 WU varint step!)

        uint16_t count_exact = 0;
        uint64_t unalloc_exact = 0;
        auto vouts_exact = ledger.buildTemplateVouts(
            available, base_vouts, 1, 252 * 124 + 8, count_exact, unalloc_exact, full_wu);
        assert(count_exact == 253); // All 252 pool + 1 base = 253 fit cleanly with +8 WU!
        (void)vouts_tight;
        (void)vouts_exact;
    }

    // 2. Verify P2PKH sigop cap (MAX_BLOCK_SIGOPS_COST - 4 = 79,996 -> max 19,999 P2PKH pool outputs)
    {
        stratum_local::PplnsConfig cfg;
        cfg.mode = stratum_local::AccountingMode::PROPORTIONAL;
        stratum_local::PplnsLedger ledger(cfg);

        for (uint32_t i = 0; i < 20050; ++i) {
            std::vector<uint8_t> spk(25, 0x00);
            spk[0] = 0x76; spk[1] = 0xa9; spk[2] = 0x14;
            spk[3] = static_cast<uint8_t>(i & 0xff);
            spk[4] = static_cast<uint8_t>((i >> 8) & 0xff);
            spk[23] = 0x88; spk[24] = 0xac;
            assert(ledger.recordShareScript(spk, 10.0));
        }

        uint16_t out_count = 0;
        uint64_t unalloc = 0;
        uint64_t full_wu = 0;
        auto vouts = ledger.buildTemplateVouts(
            312500000ULL, base_vouts, 1, 4000000, out_count, unalloc, full_wu);
        // 19,999 P2PKH pool outputs + 1 SegWit commitment = 20,000 outputs
        assert(out_count == 20000);
        assert(!vouts.empty());

        // 2b. Under a smaller budget (e.g. 20,000 WU -> reserve 20,332 WU -> 407 sigops cap -> 403 max pool sigops),
        //     P2PKH outputs must be capped by the coinbase sigop reserve (100 P2PKH outputs = 400 sigops),
        //     not MAX_BLOCK_SIGOPS_COST (79,996).
        uint16_t scaled_count = 0;
        uint64_t scaled_unalloc = 0;
        uint64_t scaled_full_wu = 0;
        auto scaled_vouts = ledger.buildTemplateVouts(
            312500000ULL, base_vouts, 1, 20000, scaled_count, scaled_unalloc, scaled_full_wu);
        const uint32_t expected_cap =
            stratum_local::derive_coinbase_sigops_reserve(20000 + stratum_local::kCoinbaseEnvelopeWeightWu);
        const uint16_t max_p2pkh = static_cast<uint16_t>((expected_cap - 4) / 4);
        assert(scaled_count <= max_p2pkh + 1);
        assert(!scaled_vouts.empty());
    }

    // 3. Verify 0-sat OP_RETURN alongside a spendable miner output is accepted (and non-zero OP_RETURN rejected)
    {
        stratum_local::PplnsConfig cfg;
        cfg.mode = stratum_local::AccountingMode::PROPORTIONAL;
        stratum_local::PplnsLedger ledger(cfg);

        // Build [P2WPKH(100000 sats), OP_RETURN(0 sats, "hi")]
        std::vector<uint8_t> spk(22, 0x00);
        spk[0] = 0x00; spk[1] = 0x14; spk[2] = 0xab;
        uint8_t out1[64];
        size_t len1 = build_coinbase_output(out1, sizeof(out1), 100000, spk.data(), spk.size());
        std::vector<uint8_t> opret_spk = {0x6a, 0x02, 'h', 'i'};
        uint8_t out2[32];
        size_t len2 = build_coinbase_output(out2, sizeof(out2), 0, opret_spk.data(), opret_spk.size());

        std::vector<uint8_t> combined(out1, out1 + len1);
        combined.insert(combined.end(), out2, out2 + len2);
        assert(ledger.recordShareFromVouts(combined, 2, 10.0));
        assert(ledger.activeContributorCount() == 1);

        // Non-zero value OP_RETURN must still be rejected
        uint8_t bad_out2[32];
        size_t bad_len2 = build_coinbase_output(bad_out2, sizeof(bad_out2), 500, opret_spk.data(), opret_spk.size());
        std::vector<uint8_t> bad_combined(out1, out1 + len1);
        bad_combined.insert(bad_combined.end(), bad_out2, bad_out2 + bad_len2);
        assert(!ledger.recordShareFromVouts(bad_combined, 2, 10.0));
    }

    std::cout << "  [PASS] 253-output CompactSize +8 WU step, coinbase sigop reserve, and 0-sat OP_RETURN verified!" << std::endl;
}

int main() {
    test_pplns_address_parsing();
    test_pplns_share_accounting_and_trimming();
    test_pplns_ema_accounting();
    test_pplns_proportional_accounting();
    test_pplns_state_persistence_all_modes();
    test_pplns_state_format_and_inspection();
    test_pplns_template_vout_synthesis();
    test_pplns_upstream_fee_and_zero_unallocated();
    test_pplns_coinbase_budget_cutoff();
    test_pplns_compact_size_253_and_sigops_ceiling();
    std::cout << "\n>>> ALL PPLNS LEDGER TESTS PASSED! <<<\n" << std::endl;
    return 0;
}
