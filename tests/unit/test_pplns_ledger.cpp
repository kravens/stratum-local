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
    std::cout << "  [PASS] PPLNS proportional reward calculation exact!" << std::endl;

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

int main() {
    test_pplns_address_parsing();
    test_pplns_share_accounting_and_trimming();
    test_pplns_template_vout_synthesis();
    std::cout << "\n>>> ALL PPLNS LEDGER TESTS PASSED! <<<\n" << std::endl;
    return 0;
}
