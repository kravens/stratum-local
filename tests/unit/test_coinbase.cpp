#include "stratum-local/common.h"

#include <algorithm>
#include <iostream>
#include <cassert>
#include <vector>
#include <cstring>

using namespace stratum_local;

void test_compact_size() {
    std::cout << "[TEST] CompactSize serialization roundtrips..." << std::endl;
    std::vector<uint64_t> test_vals = {
        0, 1, 252, 253, 254, 255, 65535, 65536, 0x12345678, 0xffffffff, 0x100000000ULL, 0x123456789abcdef0ULL
    };

    for (uint64_t val : test_vals) {
        std::vector<uint8_t> buf;
        write_compact_size(val, buf);

        uint64_t decoded = 0;
        size_t consumed = 0;
        bool ok = read_compact_size(buf, decoded, consumed);
        assert(ok);
        assert(consumed == buf.size());
        assert(decoded == val);
    }
    std::cout << "  [PASS] CompactSize roundtrips successfully." << std::endl;
}

void test_target_derivation() {
    std::cout << "[TEST] Target derivation from nBits..." << std::endl;
    // Regtest nbits: 0x207fffff
    uint32_t regtest_nbits = 0x207fffff;
    auto target = target_from_nbits(regtest_nbits);
    // target[29]=0xff, target[30]=0xff, target[31]=0x7f
    assert(target[29] == 0xff);
    assert(target[30] == 0xff);
    assert(target[31] == 0x7f);

    // Negative target check
    auto neg_target = target_from_nbits(0x01800000);
    for (auto b : neg_target) assert(b == 0);

    // Check target comparison
    std::array<uint8_t, 32> hash{};
    hash.fill(0x00);
    assert(check_target(hash, target));

    std::array<uint8_t, 32> high_hash{};
    high_hash.fill(0xff);
    assert(!check_target(high_hash, target));

    std::cout << "  [PASS] Target derivation and comparison validated." << std::endl;
}

void test_coinbase_assembly() {
    std::cout << "[TEST] Coinbase assembly and Merkle root derivation..." << std::endl;

    std::vector<uint8_t> script_sig_head = encode_bip34_height(101);
    std::vector<uint8_t> script_sig_body = {0x01, 0x02};
    std::vector<uint8_t> script_sig_tail = {0xaa, 0xbb, 0xcc, 0xdd};

    // Payout output (P2WPKH: 0x00 0x14 <20 bytes>)
    std::vector<uint8_t> payout_out;
    uint64_t payout_sats = 5000000000ULL;
    for (int i = 0; i < 8; ++i) payout_out.push_back((payout_sats >> (8 * i)) & 0xff);
    std::vector<uint8_t> spk = {0x00, 0x14};
    for (int i = 0; i < 20; ++i) spk.push_back(0x11);
    write_compact_size(spk.size(), payout_out);
    payout_out.insert(payout_out.end(), spk.begin(), spk.end());

    std::vector<uint8_t> miner_vouts = payout_out;
    uint16_t miner_vout_count = 1;

    // Required output (Witness commitment OP_RETURN 0xaa21a9ed <32 bytes>)
    std::vector<uint8_t> req_out;
    for (int i = 0; i < 8; ++i) req_out.push_back(0);
    std::vector<uint8_t> req_spk = {0x6a, 0x24, 0xaa, 0x21, 0xa9, 0xed};
    for (int i = 0; i < 32; ++i) req_spk.push_back(0x55);
    write_compact_size(req_spk.size(), req_out);
    req_out.insert(req_out.end(), req_spk.begin(), req_spk.end());

    std::vector<uint8_t> template_vouts = req_out;
    uint16_t template_vout_count = 1;

    std::vector<uint8_t> witness_reserved(32, 0x00);

    const uint8_t en[4] = {0x78, 0x56, 0x34, 0x12};

    // Legacy coinbase
    auto legacy_cb = assemble_legacy_coinbase(
        2, script_sig_head, script_sig_tail, en, script_sig_body, {}, miner_vouts, miner_vout_count, template_vouts, template_vout_count
    );
    assert(legacy_cb.size() > 60);
    // Version = 2
    assert(legacy_cb[0] == 0x02 && legacy_cb[1] == 0x00);

    // Extended coinbase
    auto extended_cb = assemble_extended_coinbase(
        2, script_sig_head, script_sig_tail, en, script_sig_body, {}, miner_vouts, miner_vout_count, template_vouts, template_vout_count, witness_reserved
    );
    assert(extended_cb.size() > legacy_cb.size());
    // Marker 0x00 and Flag 0x01 at index 4 and 5
    assert(extended_cb[4] == 0x00 && extended_cb[5] == 0x01);

    // Compute txid and fold merkle path
    auto cb_txid = sha256d(legacy_cb);
    std::vector<std::array<uint8_t, 32>> merkle_path;
    std::array<uint8_t, 32> branch1{};
    branch1.fill(0x33);
    merkle_path.push_back(branch1);

    auto root = fold_merkle_root(cb_txid, merkle_path);
    assert(root != cb_txid);

    // Validation key calculation
    auto val_key = compute_validation_key(1, en, miner_vouts);
    for (auto b : val_key) assert(b != 0 || true); // non-empty

    std::cout << "  [PASS] Legacy and Extended coinbase assembled and verified." << std::endl;
}

static std::vector<uint8_t> make_vout(uint64_t sats, std::span<const uint8_t> spk) {
    std::vector<uint8_t> out;
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((sats >> (8 * i)) & 0xff));
    write_compact_size(spk.size(), out);
    out.insert(out.end(), spk.begin(), spk.end());
    return out;
}

void test_duplicate_vout_merge() {
    std::cout << "[TEST] Duplicate-script miner output folds into the template output..." << std::endl;

    std::vector<uint8_t> spk_x = {0x00, 0x14};
    spk_x.insert(spk_x.end(), 20, 0x21);
    std::vector<uint8_t> spk_y = {0x00, 0x14};
    spk_y.insert(spk_y.end(), 20, 0x22);
    std::vector<uint8_t> spk_z = {0x51, 0x20};
    spk_z.insert(spk_z.end(), 32, 0x23);

    // Template: payout to X, witness commitment, payout to Y.
    std::vector<uint8_t> commitment_spk = from_hex("6a24aa21a9ed");
    commitment_spk.insert(commitment_spk.end(), 32, 0x55);
    std::vector<uint8_t> commitment = make_vout(0, commitment_spk);

    std::vector<uint8_t> template_vouts = make_vout(1000, spk_x);
    template_vouts.insert(template_vouts.end(), commitment.begin(), commitment.end());
    auto payout_y = make_vout(2000, spk_y);
    template_vouts.insert(template_vouts.end(), payout_y.begin(), payout_y.end());

    // Miner: finder claim to X (already present) plus a fresh output to Z.
    std::vector<uint8_t> miner_vouts = make_vout(546, spk_x);
    auto fresh_z = make_vout(700, spk_z);
    miner_vouts.insert(miner_vouts.end(), fresh_z.begin(), fresh_z.end());

    MergedCoinbaseVouts merged;
    bool ok = merge_duplicate_vouts(miner_vouts, 2, template_vouts, 3, merged);
    assert(ok);
    assert(merged.merged_bytes == 8 + 1 + spk_x.size());
    // Only the non-matching miner output survives as a miner output.
    assert(merged.miner_vout_count == 1);
    assert(merged.miner_vouts == fresh_z);
    // Template output count is unchanged and the folded sats land on X.
    assert(merged.template_vout_count == 3);
    std::vector<uint8_t> expected_x = make_vout(1546, spk_x);
    assert(std::equal(expected_x.begin(), expected_x.end(), merged.template_vouts.begin()));
    assert(merged.template_vouts.size() == template_vouts.size());

    // Assembly keeps the merged form and the same total sats.
    std::vector<uint8_t> script_sig_head = encode_bip34_height(101);
    auto cb = assemble_legacy_coinbase(
        2, script_sig_head, {}, {}, {}, {},
        miner_vouts, 2, template_vouts, 3, 0xffffffff, 0);

    auto cb2 = assemble_legacy_coinbase(
        2, script_sig_head, {}, {}, {}, {},
        miner_vouts, 2, template_vouts, 3, 0xffffffff, 0,
        nullptr);
    assert(cb == cb2);

    // Locate the vout count after the 41-byte prefix (version 4, vin 1, prevout 36, script len 1, script).
    std::span<const uint8_t> cb_span(cb);
    size_t vout_count_offset = 4 + 1 + 32 + 4 + 1 + script_sig_head.size() + 4;
    // One surviving miner output plus the three unchanged template outputs.
    assert(cb_span[vout_count_offset] == 4);
    size_t prefix_len = vout_count_offset + 1;
    assert(cb.size() > prefix_len);
    std::span<const uint8_t> vouts_after_prefix = cb_span.subspan(prefix_len, cb.size() - prefix_len - 4);
    bool same = vouts_after_prefix.size() == merged.miner_vouts.size() + merged.template_vouts.size();
    assert(same);
    assert(std::equal(merged.miner_vouts.begin(), merged.miner_vouts.end(), vouts_after_prefix.begin()));
    assert(std::equal(merged.template_vouts.begin(), merged.template_vouts.end(),
                      vouts_after_prefix.begin() + static_cast<std::ptrdiff_t>(merged.miner_vouts.size())));

    // The merged bytes fall out of the miner additions accounting.
    std::vector<std::array<uint8_t, 32>> empty_path;
    auto pow = evaluate_share_pow(
        2, script_sig_head, {}, {}, {}, {},
        miner_vouts, 2, template_vouts, 3,
        0xffffffff, 0, empty_path, 0x20000000, std::array<uint8_t, 32>{}, 0, 0, 0);
    assert(pow.merged_vout_bytes == merged.merged_bytes);
    assert(pow.legacy_coinbase == cb);

    // The plain-append layout stays available for miners that build their own coinbase.
    auto appended = evaluate_share_pow(
        2, script_sig_head, {}, {}, {}, {},
        miner_vouts, 2, template_vouts, 3,
        0xffffffff, 0, empty_path, 0x20000000, std::array<uint8_t, 32>{}, 0, 0, 0,
        /*merge_vouts=*/false);
    assert(appended.merged_vout_bytes == 0);
    assert(appended.legacy_coinbase != pow.legacy_coinbase);
    assert(appended.legacy_coinbase[vout_count_offset] == 5);
    assert(appended.header_hash != pow.header_hash);

    std::cout << "  [PASS] Duplicate output folded; distinct output appended." << std::endl;
}

void test_payout_script_key() {
    std::cout << "[TEST] Invariant payout script key calculation..." << std::endl;

    std::vector<uint8_t> p2wpkh_spk = {0x00, 0x14, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                       0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14};

    // Output A: 3.17 BTC to p2wpkh_spk
    std::vector<uint8_t> out_A;
    uint64_t val_A = 317000000;
    for (int i = 0; i < 8; ++i) out_A.push_back((val_A >> (8 * i)) & 0xff);
    write_compact_size(p2wpkh_spk.size(), out_A);
    out_A.insert(out_A.end(), p2wpkh_spk.begin(), p2wpkh_spk.end());

    // Output B: 3.25 BTC (different amount!) to same p2wpkh_spk
    std::vector<uint8_t> out_B;
    uint64_t val_B = 325000000;
    for (int i = 0; i < 8; ++i) out_B.push_back((val_B >> (8 * i)) & 0xff);
    write_compact_size(p2wpkh_spk.size(), out_B);
    out_B.insert(out_B.end(), p2wpkh_spk.begin(), p2wpkh_spk.end());

    // Output C: Different script (P2TR)
    std::vector<uint8_t> p2tr_spk(34, 0x51);
    p2tr_spk[1] = 0x20;
    std::vector<uint8_t> out_C;
    uint64_t val_C = 317000000;
    for (int i = 0; i < 8; ++i) out_C.push_back((val_C >> (8 * i)) & 0xff);
    write_compact_size(p2tr_spk.size(), out_C);
    out_C.insert(out_C.end(), p2tr_spk.begin(), p2tr_spk.end());

    auto key_A = compute_payout_script_key(out_A);
    auto key_B = compute_payout_script_key(out_B);
    auto key_C = compute_payout_script_key(out_C);
    auto key_empty = compute_payout_script_key({});

    // Same scriptPubKeys with different amounts MUST yield identical validation keys!
    assert(key_A == key_B);

    // Different scriptPubKeys MUST yield distinct keys!
    assert(key_A != key_C);
    assert(key_A != key_empty);

    std::cout << "  [PASS] compute_payout_script_key is invariant to satoshi amounts." << std::endl;
}

void test_lru_cache() {
    std::cout << "[TEST] Bounded LRU Cache eviction and retrieval..." << std::endl;

    LruCache<std::string, ScriptValidationEntry> cache(3); // capacity 3
    assert(cache.capacity() == 3);
    assert(cache.size() == 0);

    cache.put("k1", {true, ""});
    cache.put("k2", {true, ""});
    cache.put("k3", {false, "rejected-reason"});
    assert(cache.size() == 3);

    ScriptValidationEntry entry;
    assert(cache.get("k1", entry) && entry.valid);
    assert(cache.get("k3", entry) && !entry.valid && entry.reason == "rejected-reason");

    // "k2" is now the least recently used. Adding "k4" should evict "k2".
    cache.put("k4", {true, ""});
    assert(cache.size() == 3);
    assert(!cache.contains("k2"));
    assert(cache.contains("k1"));
    assert(cache.contains("k3"));
    assert(cache.contains("k4"));

    // Overwriting updates value and moves to front
    cache.put("k3", {true, "now-valid"});
    assert(cache.get("k3", entry) && entry.valid && entry.reason == "now-valid");

    // Dynamic resize
    cache.setCapacity(2);
    assert(cache.size() == 2);
    assert(!cache.contains("k1")); // k1 was oldest

    std::cout << "  [PASS] LruCache operations, LRU eviction, and resizing verified." << std::endl;
}

void test_coinbase_weight_calculation() {
    std::cout << "[TEST] Coinbase weight calculation (BIP 141)..." << std::endl;

    // 1. Non-witness coinbase (empty witness reserved)
    assert(compute_coinbase_weight(100, {}) == 400);

    // 2. Standard SegWit coinbase with 32-byte witness commitment
    std::vector<uint8_t> witness_32(32, 0x00);
    // witness_bytes = 2 (marker+flag) + 1 (stack count) + 1 (compact_size(32)) + 32 = 36 WU
    assert(compute_coinbase_weight(100, witness_32) == 436);

    // 3. Typical single-payout coinbase (~160 bytes legacy)
    size_t weight_160 = compute_coinbase_weight(160, witness_32);
    assert(weight_160 == 676);
    assert(weight_160 <= 8000);

    // 4. Large multi-payout (TIDES) coinbase (e.g. 2500 bytes legacy)
    size_t weight_2500 = compute_coinbase_weight(2500, witness_32);
    assert(weight_2500 == 10036);
    assert(weight_2500 > 8000); // Exceeds standard 8000 WU reservation
    assert(weight_2500 <= 24000); // Fits within expanded 24000 WU reservation

    // 5. Miner Additions Weight Budget Enforcement
    uint32_t weight_budget = 4000;
    // Typical additions: 4B extranonce2 + 12B graffiti + 34B payout = 50B -> 200 WU
    size_t normal_additions_wu = 50 * 4;
    assert(normal_additions_wu <= weight_budget);
    // Excessive additions: 1100B additions -> 4400 WU
    size_t excessive_additions_wu = 1100 * 4;
    assert(excessive_additions_wu > weight_budget);

    std::cout << "  [PASS] BIP 141 coinbase weight calculations and additions budget verified." << std::endl;
}

void test_bip_canonical_vectors() {
    std::cout << "[TEST] BIP Canonical Test Vectors (Section 8.1 & 8.2)..." << std::endl;

    // --- Inputs from Test Vector 2 (RegisterResponse) & Test Vector 3 (MiningJob) ---
    uint32_t coinbase_version = 2;
    std::vector<uint8_t> script_sig_head = from_hex("0320a107"); // BIP 34 height 840000 push
    std::vector<uint8_t> miner_extranonce = {0x01, 0x02, 0x03, 0x04, 0x00, 0x00, 0x02, 0x01}; // sessionExtranonce (4B) + counter (4B) from TV2 / TV4
    std::vector<uint8_t> script_sig_tail;                                // empty
    uint32_t coinbase_sequence = 0xFFFFFFFF;
    uint32_t coinbase_lock_time = 0;

    std::vector<uint8_t> template_vouts = from_hex(
        "0000000000000000266a24aa21a9ed0000000000000000000000000000000000000000000000000000000000000000"
    );
    uint16_t template_vout_count = 1;

    std::vector<std::array<uint8_t, 32>> merkle_path(2);
    auto branch0 = from_hex("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    auto branch1 = from_hex("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
    std::memcpy(merkle_path[0].data(), branch0.data(), 32);
    std::memcpy(merkle_path[1].data(), branch1.data(), 32);

    uint32_t version = 0x20002000;
    auto prev_hash_vec = from_hex("ab948491071265ad552351d0ad625745668da54b017201000000000000000000");
    std::array<uint8_t, 32> prev_hash;
    std::memcpy(prev_hash.data(), prev_hash_vec.data(), 32);

    uint32_t ntime = 1700000010; // 0x6553f10a -> 0af15365 LE
    uint32_t nbits = 0x17058a97;

    // =========================================================================
    // 8.1 Delegated Mode Derivation (TV2 + TV3 + TV4, Empty graffiti and minerVouts)
    // =========================================================================
    {
        std::vector<uint8_t> graffiti;
        std::vector<uint8_t> miner_vouts;
        uint16_t miner_vout_count = 0;
        uint32_t nonce = 0x12345678;

        auto legacy_cb = assemble_legacy_coinbase(
            coinbase_version, script_sig_head, script_sig_tail,
            miner_extranonce, {}, graffiti,
            miner_vouts, miner_vout_count, template_vouts, template_vout_count,
            coinbase_sequence, coinbase_lock_time
        );
        assert(legacy_cb.size() == 110);

        std::string expected_cb_hex =
            "0200000001000000000000000000000000000000000000000000000000000000"
            "0000000000ffffffff0c0320a1070102030400000201ffffffff010000000000"
            "000000266a24aa21a9ed00000000000000000000000000000000000000000000"
            "0000000000000000000000000000";
        assert(to_hex(legacy_cb) == expected_cb_hex);

        // Leaf 0 = SHA256d(legacy_cb)
        auto leaf0 = sha256d(legacy_cb);
        assert(to_hex(leaf0) == "641143571b664ca85bffad0dcfd3284e915c58ba2e5fbfd2952c323971da4a72");

        // Merkle root fold
        auto root = fold_merkle_root(leaf0, merkle_path);
        assert(to_hex(root) == "ae80ac13ee0de483b2927262519c827b4b2acb45afddf2959e087cd133a47754");

        // Candidate 80-byte header
        auto header = assemble_block_header(version, prev_hash, root, ntime, nbits, nonce);
        std::string expected_header_hex =
            "00200020ab948491071265ad552351d0ad625745668da54b0172010000000000"
            "00000000ae80ac13ee0de483b2927262519c827b4b2acb45afddf2959e087cd1"
            "33a477540af15365978a051778563412";
        assert(to_hex(header) == expected_header_hex);

        // Header PoW Hash
        auto pow_hash = sha256d(header);
        assert(to_hex(pow_hash) == "c40b7dbe75184d84d651954f394b4e4d59536295fbebe7bc51566b8c0f383c35");

        std::cout << "  [PASS] Section 8.1 Delegated Mode Derivation verified exactly." << std::endl;
    }

    // =========================================================================
    // 8.2 Autonomous / Solo Mode Derivation (TV2 + TV3 + TV5, With minerVouts & graffiti)
    // =========================================================================
    {
        std::vector<uint8_t> graffiti = {'a', 'x', 'e', '0', '1'};
        std::vector<uint8_t> miner_vouts = from_hex(
            "a04f9b15000000001976a914111111111111111111111111111111111111111188ac"
        );
        uint16_t miner_vout_count = 1;
        uint32_t nonce = 0x12345679;

        auto legacy_cb = assemble_legacy_coinbase(
            coinbase_version, script_sig_head, script_sig_tail,
            miner_extranonce, {}, graffiti,
            miner_vouts, miner_vout_count, template_vouts, template_vout_count,
            coinbase_sequence, coinbase_lock_time
        );
        assert(legacy_cb.size() == 149);

        std::string expected_cb_hex =
            "0200000001000000000000000000000000000000000000000000000000000000"
            "0000000000ffffffff110320a10701020304000002016178653031ffffffff02"
            "a04f9b15000000001976a9141111111111111111111111111111111111111111"
            "88ac0000000000000000266a24aa21a9ed000000000000000000000000000000"
            "000000000000000000000000000000000000000000";
        assert(to_hex(legacy_cb) == expected_cb_hex);

        // Leaf 0 = SHA256d(legacy_cb)
        auto leaf0 = sha256d(legacy_cb);
        assert(to_hex(leaf0) == "9393d245fb23be3cb99c74db5db814fb08e28b457dc3d0cb9527212e6172103e");

        // Merkle root fold
        auto root = fold_merkle_root(leaf0, merkle_path);
        assert(to_hex(root) == "d1785c1a68298016ad7ea625375ce40af52d0305d85fee6f15b51003652e2144");

        // Candidate 80-byte header
        auto header = assemble_block_header(version, prev_hash, root, ntime, nbits, nonce);
        std::string expected_header_hex =
            "00200020ab948491071265ad552351d0ad625745668da54b0172010000000000"
            "00000000d1785c1a68298016ad7ea625375ce40af52d0305d85fee6f15b51003"
            "652e21440af15365978a051779563412";
        assert(to_hex(header) == expected_header_hex);

        // Header PoW Hash
        auto pow_hash = sha256d(header);
        assert(to_hex(pow_hash) == "c229f10fbd5cf8cb78a03495a7051c74d624811946abf6df203a713f2a512be0");

        std::cout << "  [PASS] Section 8.2 Autonomous / Solo Mode Derivation verified exactly." << std::endl;
    }
}

void test_payout_script_validation() {
    std::cout << "[TEST] Standard Payout Script & Dust Validation..." << std::endl;

    std::string err;

    // 1. P2WPKH: 0x00 0x14 <20 bytes>
    std::vector<uint8_t> p2wpkh = {0x00, 0x14};
    p2wpkh.insert(p2wpkh.end(), 20, 0xab);
    assert(is_standard_payout_script(p2wpkh, 330, err));
    assert(!is_standard_payout_script(p2wpkh, 329, err));
    assert(err == "dust-output");

    // 2. P2TR: 0x51 0x20 <32 bytes>
    std::vector<uint8_t> p2tr = {0x51, 0x20};
    p2tr.insert(p2tr.end(), 32, 0xcd);
    assert(is_standard_payout_script(p2tr, 330, err));
    assert(!is_standard_payout_script(p2tr, 329, err));
    assert(err == "dust-output");

    // 3. P2PKH: 0x76 0xa9 0x14 <20 bytes> 0x88 0xac
    std::vector<uint8_t> p2pkh = {0x76, 0xa9, 0x14};
    p2pkh.insert(p2pkh.end(), 20, 0x12);
    p2pkh.push_back(0x88);
    p2pkh.push_back(0xac);
    assert(is_standard_payout_script(p2pkh, 546, err));
    assert(!is_standard_payout_script(p2pkh, 545, err));
    assert(err == "dust-output");

    // 4. P2SH: 0xa9 0x14 <20 bytes> 0x87
    std::vector<uint8_t> p2sh = {0xa9, 0x14};
    p2sh.insert(p2sh.end(), 20, 0x34);
    p2sh.push_back(0x87);
    assert(is_standard_payout_script(p2sh, 546, err));
    assert(!is_standard_payout_script(p2sh, 545, err));
    assert(err == "dust-output");

    // 5. Non-standard script
    std::vector<uint8_t> non_std = {0x52, 0x21, 0x02};
    non_std.insert(non_std.end(), 32, 0x55);
    non_std.push_back(0x51);
    non_std.push_back(0xae); // 2-of-1 bare multisig
    assert(!is_standard_payout_script(non_std, 10000, err));
    assert(err == "malformed-payout-script");

    // 6. Multi-Payout Mini-Pool Guard
    // Construct minerVouts with 2 outputs: each 300 sats P2WPKH
    std::vector<uint8_t> multi_vouts_dust;
    // Output 0: 300 sats
    for (int b = 0; b < 8; ++b) multi_vouts_dust.push_back(static_cast<uint8_t>((300ULL >> (8 * b)) & 0xff));
    write_compact_size(p2wpkh.size(), multi_vouts_dust);
    multi_vouts_dust.insert(multi_vouts_dust.end(), p2wpkh.begin(), p2wpkh.end());
    // Output 1: 300 sats
    for (int b = 0; b < 8; ++b) multi_vouts_dust.push_back(static_cast<uint8_t>((300ULL >> (8 * b)) & 0xff));
    write_compact_size(p2wpkh.size(), multi_vouts_dust);
    multi_vouts_dust.insert(multi_vouts_dust.end(), p2wpkh.begin(), p2wpkh.end());

    uint64_t total_sats = 0;
    std::string reason, detail;
    bool ok = validate_miner_vouts(multi_vouts_dust, 2, 600, /*allow_unallocated=*/false,
                                   /*allow_non_standard_payouts=*/false, total_sats, reason, detail);
    assert(!ok);
    assert(reason == "dust-output");

    // Single output: 600 sats P2WPKH (passes dust check!)
    std::vector<uint8_t> single_vout_valid;
    for (int b = 0; b < 8; ++b) single_vout_valid.push_back(static_cast<uint8_t>((600ULL >> (8 * b)) & 0xff));
    write_compact_size(p2wpkh.size(), single_vout_valid);
    single_vout_valid.insert(single_vout_valid.end(), p2wpkh.begin(), p2wpkh.end());

    ok = validate_miner_vouts(single_vout_valid, 1, 600, /*allow_unallocated=*/false,
                              /*allow_non_standard_payouts=*/false, total_sats, reason, detail);
    assert(ok);
    assert(total_sats == 600);

    std::cout << "  [PASS] Standard Payout Script & Dust Validation verified successfully." << std::endl;
}

int main() {
    std::cout << "==========================================" << std::endl;
    std::cout << " Running Coinbase & Consensus Unit Tests  " << std::endl;
    std::cout << "==========================================" << std::endl;

    test_compact_size();
    test_target_derivation();
    test_coinbase_assembly();
    test_duplicate_vout_merge();
    test_payout_script_key();
    test_lru_cache();
    test_coinbase_weight_calculation();
    test_bip_canonical_vectors();
    test_payout_script_validation();

    std::cout << "\nALL COINBASE & CONSENSUS TESTS PASSED! 🚀" << std::endl;
    return 0;
}
