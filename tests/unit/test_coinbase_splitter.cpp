#include "stratum-local/sv1/coinbase_splitter.h"
#include "stratum-local/common.h"
#include "stratum-local/vardiff.h"
#include <cassert>
#include <iostream>
#include <cmath>

using namespace stratum_local;

static void test_split_and_assemble_mode_a() {
    MiningJobData job;
    job.coinbase_version = 2;
    job.coinbase_sequence = 0xFFFFFFFE;
    job.coinbase_lock_time = 840000;
    job.script_sig_head = encode_bip34_height(840001);
    job.script_sig_head.push_back(0x42); // pool marker
    job.script_sig_tail = {0xAA, 0xBB};

    // Construct 2 dummy template outputs
    // Output 0: 50 BTC P2PKH
    job.template_vouts.insert(job.template_vouts.end(), {
        0x00, 0xF2, 0x05, 0x2A, 0x01, 0x00, 0x00, 0x00, // 5,000,000,000 sats (8B LE)
        0x19, // script len = 25
        0x76, 0xa9, 0x14, // OP_DUP OP_HASH160 OP_PUSH20
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a,
        0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14,
        0x88, 0xac // OP_EQUALVERIFY OP_CHECKSIG
    });
    // Output 1: OP_RETURN SegWit commitment (38 bytes)
    job.template_vouts.insert(job.template_vouts.end(), {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // 0 sats
        0x26, // script len = 38
        0x6a, 0x24, 0xaa, 0x21, 0xa9, 0xed // OP_RETURN OP_PUSH36 0xaa21a9ed...
    });
    job.template_vouts.insert(job.template_vouts.end(), 32, 0x77);
    job.template_vout_count = 2;

    Sv1CoinbaseSplit split;
    bool ok = CoinbaseSplitter::split_job_to_coinb(job, 2, 2, split);
    assert(ok);
    assert(!split.coinb1.empty());
    assert(!split.coinb2.empty());

    // 2-byte extranonce1 + 2-byte extranonce2 = 4-byte extranonce
    const uint8_t extranonce1[2] = {0x12, 0x34};
    const uint8_t en2[2] = {0x56, 0x78};
    uint8_t full_en[4] = {0x12, 0x34, 0x56, 0x78};

    // Assembled via SV1 split
    auto sv1_cb = CoinbaseSplitter::assemble_coinbase_from_coinb(
        split.coinb1, extranonce1, en2, split.coinb2);

    // Assembled via standard Stratum Local consensus assembler
    auto local_cb = assemble_legacy_coinbase(
        job.coinbase_version,
        job.script_sig_head,
        job.script_sig_tail,
        full_en,
        job.template_graffiti,
        {}, // empty graffiti
        {}, 0, // no miner vouts
        job.template_vouts,
        job.template_vout_count,
        job.coinbase_sequence,
        job.coinbase_lock_time);

    assert(sv1_cb.size() == local_cb.size());
    assert(sv1_cb == local_cb);

    // Verify txid calculation
    auto txid1 = CoinbaseSplitter::compute_cb_txid(split.coinb1, extranonce1, en2, split.coinb2);
    auto txid2 = sha256d(local_cb);
    assert(txid1 == txid2);
}

static void test_parse_mode_b() {
    // Simulate an upstream SV1 pool with coinb1 and coinb2
    MiningJobData original;
    original.coinbase_version = 2;
    original.coinbase_sequence = 0xFFFFFFFE;
    original.coinbase_lock_time = 750000;
    original.script_sig_head = {0x03, 0x70, 0x71, 0x0b}; // BIP 34 height
    original.script_sig_tail = {0x99, 0x88};
    original.template_vouts = {
        0x00, 0xe1, 0xf5, 0x05, 0x00, 0x00, 0x00, 0x00, // 100,000,000 sats
        0x01, 0x51 // OP_1
    };
    original.template_vout_count = 1;

    // Upstream pool has 4-byte extranonce1 and 4-byte extranonce2
    const uint8_t pool_extranonce1[4] = {0xAA, 0xBB, 0xCC, 0xDD};
    const uint8_t miner_en2[4] = {0x11, 0x22, 0x33, 0x44};

    Sv1CoinbaseSplit split;
    assert(CoinbaseSplitter::split_job_to_coinb(original, 4, 4, split));

    // Parse pool's template into Stratum Local MiningJobData
    MiningJobData parsed_job;
    bool ok = CoinbaseSplitter::parse_coinb_to_job(split.coinb1, split.coinb2, pool_extranonce1, 4, parsed_job);
    assert(ok);
    assert(parsed_job.coinbase_version == 2);
    assert(parsed_job.coinbase_sequence == 0xFFFFFFFE);
    assert(parsed_job.coinbase_lock_time == 750000);
    assert(parsed_job.template_vout_count == 1);
    assert(parsed_job.template_vouts == original.template_vouts);
    assert(parsed_job.total_sats == 100000000ULL);
    assert(parsed_job.script_sig_tail == original.script_sig_tail);

    // Verify script_sig_head = original bip34 + pool_extranonce1
    std::vector<uint8_t> expected_head = original.script_sig_head;
    expected_head.insert(expected_head.end(), pool_extranonce1, pool_extranonce1 + 4);
    assert(parsed_job.script_sig_head == expected_head);

    // Now assemble from Stratum Local with extranonce1 + miner_en2
    auto local_cb = assemble_legacy_coinbase(
        parsed_job.coinbase_version,
        parsed_job.script_sig_head,
        parsed_job.script_sig_tail,
        miner_en2,
        parsed_job.template_graffiti,
        {},
        {}, 0,
        parsed_job.template_vouts,
        parsed_job.template_vout_count,
        parsed_job.coinbase_sequence,
        parsed_job.coinbase_lock_time);

    // Assemble via pool's SV1 concatenation
    auto pool_cb = CoinbaseSplitter::assemble_coinbase_from_coinb(
        split.coinb1, pool_extranonce1, miner_en2, split.coinb2);

    assert(local_cb == pool_cb);
}

static void test_diff_target_conversions() {
    // 1. Difficulty 1.0 target (0x00000000ffff0000... -> LE: bytes 26, 27 are 0xff)
    auto t1 = target_from_difficulty(1.0);
    assert(t1[26] == 0xFF && t1[27] == 0xFF);
    for (size_t i = 0; i < 26; ++i) assert(t1[i] == 0x00);
    for (size_t i = 28; i < 32; ++i) assert(t1[i] == 0x00);

    double d1 = difficulty_from_target(t1);
    assert(std::abs(d1 - 1.0) < 1e-4);

    // 2. Difficulty 16.0
    auto t16 = target_from_difficulty(16.0);
    double d16 = difficulty_from_target(t16);
    assert(std::abs(d16 - 16.0) < 1e-4);

    // 3. Difficulty 1000.0
    auto t1000 = target_from_difficulty(1000.0);
    double d1000 = difficulty_from_target(t1000);
    assert(std::abs(d1000 - 1000.0) < 1e-2);
}

static void test_prevhash_endian_swap() {
    std::array<uint8_t, 32> wire{};
    for (size_t i = 0; i < 32; ++i) wire[i] = static_cast<uint8_t>(i);

    std::array<uint8_t, 32> sv1{};
    wire_prevhash_to_sv1(wire, sv1);

    // Check first 4-byte chunk is reversed
    assert(sv1[0] == wire[3]);
    assert(sv1[1] == wire[2]);
    assert(sv1[2] == wire[1]);
    assert(sv1[3] == wire[0]);

    // Invert back to wire
    std::array<uint8_t, 32> wire_back{};
    sv1_prevhash_to_wire(sv1, wire_back);
    assert(wire == wire_back);
}

static void test_split_and_assemble_with_miner_graffiti() {
    MiningJobData job;
    job.coinbase_version = 2;
    job.coinbase_sequence = 0xFFFFFFFE;
    job.coinbase_lock_time = 840000;
    job.script_sig_head = encode_bip34_height(840001);
    job.script_sig_head.push_back(0x42);
    job.template_graffiti = {'/', 'P', 'o', 'o', 'l', '/'};
    job.script_sig_tail = {0xAA, 0xBB};

    std::vector<uint8_t> miner_graffiti = {'/', 'B', 'i', 't', 'a', 'x', 'e', '/'};

    Sv1CoinbaseSplit split;
    bool ok = CoinbaseSplitter::split_job_to_coinb(job, 2, 2, split, {}, 0, miner_graffiti);
    assert(ok);

    const uint8_t extranonce1[2] = {0x12, 0x34};
    const uint8_t en2[2] = {0x56, 0x78};
    uint8_t full_en[4] = {0x12, 0x34, 0x56, 0x78};

    auto sv1_cb = CoinbaseSplitter::assemble_coinbase_from_coinb(
        split.coinb1, extranonce1, en2, split.coinb2);

    auto local_cb = assemble_legacy_coinbase(
        job.coinbase_version,
        job.script_sig_head,
        job.script_sig_tail,
        full_en,
        job.template_graffiti,
        miner_graffiti,
        {}, 0,
        job.template_vouts,
        job.template_vout_count,
        job.coinbase_sequence,
        job.coinbase_lock_time);

    assert(sv1_cb.size() == local_cb.size());
    assert(sv1_cb == local_cb);

    auto txid1 = CoinbaseSplitter::compute_cb_txid(split.coinb1, extranonce1, en2, split.coinb2);
    auto txid2 = sha256d(local_cb);
    assert(txid1 == txid2);
}

static void test_split_with_duplicate_miner_output() {
    MiningJobData job;
    job.coinbase_version = 2;
    job.coinbase_sequence = 0xFFFFFFFE;
    job.coinbase_lock_time = 840000;
    job.script_sig_head = encode_bip34_height(840001);

    // Template already pays the miner's script.
    std::vector<uint8_t> spk = {0x00, 0x14};
    spk.insert(spk.end(), 20, 0x42);
    auto payout = [&](uint64_t sats) {
        std::vector<uint8_t> out;
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((sats >> (8 * i)) & 0xff));
        write_compact_size(spk.size(), out);
        out.insert(out.end(), spk.begin(), spk.end());
        return out;
    };
    job.template_vouts = payout(100000);
    job.template_vout_count = 1;

    auto miner_vouts = payout(546);

    Sv1CoinbaseSplit split;
    assert(CoinbaseSplitter::split_job_to_coinb(job, 2, 2, split, miner_vouts, 1));

    const uint8_t extranonce1[2] = {0x12, 0x34};
    const uint8_t en2[2] = {0x56, 0x78};
    const uint8_t full_en[4] = {0x12, 0x34, 0x56, 0x78};

    auto sv1_cb = CoinbaseSplitter::assemble_coinbase_from_coinb(split.coinb1, extranonce1, en2, split.coinb2);
    auto local_cb = assemble_legacy_coinbase(
        job.coinbase_version,
        job.script_sig_head,
        job.script_sig_tail,
        full_en,
        job.template_graffiti,
        {},
        miner_vouts, 1,
        job.template_vouts,
        job.template_vout_count,
        job.coinbase_sequence,
        job.coinbase_lock_time);

    // coinb2 and the consensus assembler agree on the folded single output.
    assert(sv1_cb == local_cb);
    size_t vout_count_offset = 4 + 1 + 32 + 4 + 1 + job.script_sig_head.size() + sizeof(full_en) + 4;
    assert(local_cb[vout_count_offset] == 1);
    uint64_t folded_sats = 0;
    for (size_t b = 0; b < 8; ++b) {
        folded_sats |= static_cast<uint64_t>(local_cb[vout_count_offset + 1 + b]) << (8 * b);
    }
    assert(folded_sats == 100546);

    auto txid1 = CoinbaseSplitter::compute_cb_txid(split.coinb1, extranonce1, en2, split.coinb2);
    assert(txid1 == sha256d(local_cb));
}

int main() {
    std::cout << "Running CoinbaseSplitter and SV1 translation tests..." << std::endl;
    test_split_and_assemble_mode_a();
    test_split_and_assemble_with_miner_graffiti();
    test_split_with_duplicate_miner_output();
    test_parse_mode_b();
    test_diff_target_conversions();
    test_prevhash_endian_swap();
    std::cout << "All CoinbaseSplitter tests passed successfully!" << std::endl;
    return 0;
}
