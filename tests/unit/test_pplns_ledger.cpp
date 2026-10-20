#include "stratum-local/pplns_ledger.h"
#include <iostream>
#include <cassert>
#include <cmath>
#include <cstring>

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
    std::cout << "[RUN] test_pplns_share_accounting_and_trimming..." << std::endl;

    stratum_local::PplnsConfig cfg;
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

void test_pplns_template_vout_synthesis() {
    std::cout << "[RUN] test_pplns_template_vout_synthesis..." << std::endl;

    stratum_local::PplnsConfig cfg;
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
        auto synthetic_vouts = ledger.buildTemplateVouts(
            unallocated_sats, base_vouts, 2, out_vout_count, out_unallocated_sats);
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

int main() {
    test_pplns_address_parsing();
    test_pplns_share_accounting_and_trimming();
    test_pplns_template_vout_synthesis();
    test_pplns_upstream_fee_and_zero_unallocated();
    std::cout << "\n>>> ALL PPLNS LEDGER TESTS PASSED! <<<\n" << std::endl;
    return 0;
}
