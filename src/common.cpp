#include "stratum-local/common.h"
#include "crypto/sha256.h"

#include <iomanip>
#include <sstream>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <cmath>
#include <cstring>
#include <cctype>
#include <charconv>
#include <system_error>

namespace stratum_local {

// ==============================================================================
// 1. LEB128 (7-Bit Continuation Varint)
// ==============================================================================

size_t encode_varint7(uint64_t val, uint8_t *out) {
    size_t len = 0;
    while (val >= 0x80) {
        out[len++] = static_cast<uint8_t>((val & 0x7f) | 0x80);
        val >>= 7;
    }
    out[len++] = static_cast<uint8_t>(val & 0x7f);
    return len;
}

bool decode_varint7(std::span<const uint8_t> in, uint64_t &val, size_t &consumed) {
    val = 0;
    size_t shift = 0;
    for (size_t i = 0; i < in.size(); ++i) {
        uint8_t b = in[i];
        val |= (static_cast<uint64_t>(b & 0x7f)) << shift;
        if (!(b & 0x80)) {
            consumed = i + 1;
            return true;
        }
        shift += 7;
        if (shift >= 64) {
            consumed = 0;
            return false; // Integer overflow (> 64 bits)
        }
    }
    consumed = 0;
    return false; // Truncated buffer
}

// ==============================================================================
// 2. Cryptographic Hashing
// ==============================================================================

std::string init_crypto() {
    return SHA256AutoDetect();
}

std::array<uint8_t, 32> sha256(std::span<const uint8_t> data) {
    std::array<uint8_t, 32> out{};
    CSHA256().Write(data.data(), data.size()).Finalize(out.data());
    return out;
}

std::array<uint8_t, 32> sha256d(std::span<const uint8_t> data) {
    std::array<uint8_t, 32> first_pass;
    std::array<uint8_t, 32> second_pass;

    CSHA256().Write(data.data(), data.size()).Finalize(first_pass.data());
    CSHA256().Write(first_pass.data(), first_pass.size()).Finalize(second_pass.data());

    return second_pass;
}

std::array<uint8_t, 32> sha256d_pair(const std::array<uint8_t, 32> &left,
                                     const std::array<uint8_t, 32> &right) {
    alignas(16) uint8_t combined[64];
    std::memcpy(combined, left.data(), 32);
    std::memcpy(combined + 32, right.data(), 32);

    std::array<uint8_t, 32> out;
    SHA256D64(out.data(), combined, 1);
    return out;
}

// ==============================================================================
// 3. Consensus Serialization Helpers
// ==============================================================================

void write_compact_size(uint64_t val, std::vector<uint8_t>& out) {
    if (val < 253) {
        out.push_back(static_cast<uint8_t>(val));
    } else if (val <= 0xffff) {
        out.push_back(253);
        out.push_back(static_cast<uint8_t>(val & 0xff));
        out.push_back(static_cast<uint8_t>((val >> 8) & 0xff));
    } else if (val <= 0xffffffff) {
        out.push_back(254);
        out.push_back(static_cast<uint8_t>(val & 0xff));
        out.push_back(static_cast<uint8_t>((val >> 8) & 0xff));
        out.push_back(static_cast<uint8_t>((val >> 16) & 0xff));
        out.push_back(static_cast<uint8_t>((val >> 24) & 0xff));
    } else {
        out.push_back(255);
        for (int i = 0; i < 8; ++i) {
            out.push_back(static_cast<uint8_t>((val >> (8 * i)) & 0xff));
        }
    }
}

bool read_compact_size(std::span<const uint8_t> in, uint64_t& val, size_t& consumed) {
    if (in.empty()) return false;
    uint8_t first = in[0];
    if (first < 253) {
        val = first;
        consumed = 1;
        return true;
    } else if (first == 253) {
        if (in.size() < 3) return false;
        val = static_cast<uint64_t>(in[1]) | (static_cast<uint64_t>(in[2]) << 8);
        consumed = 3;
        return true;
    } else if (first == 254) {
        if (in.size() < 5) return false;
        val = static_cast<uint64_t>(in[1]) |
              (static_cast<uint64_t>(in[2]) << 8) |
              (static_cast<uint64_t>(in[3]) << 16) |
              (static_cast<uint64_t>(in[4]) << 24);
        consumed = 5;
        return true;
    } else {
        if (in.size() < 9) return false;
        val = 0;
        for (size_t i = 0; i < 8; ++i) {
            val |= static_cast<uint64_t>(in[1 + i]) << (8 * i);
        }
        consumed = 9;
        return true;
    }
}

std::array<uint8_t, 32> target_from_nbits(uint32_t nbits) {
    std::array<uint8_t, 32> target{};
    uint32_t exp = (nbits >> 24) & 0xff;
    uint32_t mantissa = nbits & 0x7fffff;
    if (nbits & 0x800000) {
        return target;
    }
    if (exp <= 3) {
        mantissa >>= (8 * (3 - exp));
        target[0] = static_cast<uint8_t>(mantissa & 0xff);
        target[1] = static_cast<uint8_t>((mantissa >> 8) & 0xff);
        target[2] = static_cast<uint8_t>((mantissa >> 16) & 0xff);
    } else {
        size_t offset = exp - 3;
        if (offset < 30) {
            target[offset] = static_cast<uint8_t>(mantissa & 0xff);
            target[offset + 1] = static_cast<uint8_t>((mantissa >> 8) & 0xff);
            target[offset + 2] = static_cast<uint8_t>((mantissa >> 16) & 0xff);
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

void sv1_prevhash_to_wire(std::span<const uint8_t, 32> sv1_in, std::span<uint8_t, 32> wire_out) {
    for (size_t i = 0; i < 8; ++i) {
        wire_out[i * 4 + 0] = sv1_in[i * 4 + 3];
        wire_out[i * 4 + 1] = sv1_in[i * 4 + 2];
        wire_out[i * 4 + 2] = sv1_in[i * 4 + 1];
        wire_out[i * 4 + 3] = sv1_in[i * 4 + 0];
    }
}

void wire_prevhash_to_sv1(std::span<const uint8_t, 32> wire_in, std::span<uint8_t, 32> sv1_out) {
    for (size_t i = 0; i < 8; ++i) {
        sv1_out[i * 4 + 0] = wire_in[i * 4 + 3];
        sv1_out[i * 4 + 1] = wire_in[i * 4 + 2];
        sv1_out[i * 4 + 2] = wire_in[i * 4 + 1];
        sv1_out[i * 4 + 3] = wire_in[i * 4 + 0];
    }
}

std::array<uint8_t, 32> fold_merkle_root(
    const std::array<uint8_t, 32>& cb_txid,
    const std::vector<std::array<uint8_t, 32>>& merkle_path) {
    alignas(16) uint8_t combined[64];
    alignas(16) uint8_t out[32];
    std::memcpy(combined, cb_txid.data(), 32);
    for (const auto& branch : merkle_path) {
        std::memcpy(combined + 32, branch.data(), 32);
        SHA256D64(out, combined, 1);
        std::memcpy(combined, out, 32);
    }
    std::array<uint8_t, 32> root;
    std::memcpy(root.data(), combined, 32);
    return root;
}

std::vector<uint8_t> assemble_legacy_coinbase(
    uint32_t coinbase_version,
    std::span<const uint8_t> script_sig_head,
    std::span<const uint8_t> script_sig_tail,
    std::span<const uint8_t> miner_extranonce,
    std::span<const uint8_t> template_graffiti,
    std::span<const uint8_t> miner_graffiti,
    std::span<const uint8_t> miner_vouts,
    uint16_t miner_vout_count,
    std::span<const uint8_t> template_vouts,
    uint16_t template_vout_count,
    uint32_t coinbase_sequence,
    uint32_t coinbase_lock_time) {

    std::vector<uint8_t> tx;
    // 1. Version (LE)
    tx.push_back(static_cast<uint8_t>(coinbase_version & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_version >> 8) & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_version >> 16) & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_version >> 24) & 0xff));

    // 2. Vin count = 1
    write_compact_size(1, tx);

    // 3. Vin[0]: prevout hash (32 zero bytes)
    for (int i = 0; i < 32; ++i) tx.push_back(0x00);
    // Prevout index (0xFFFFFFFF)
    for (int i = 0; i < 4; ++i) tx.push_back(0xff);

    // ScriptSig: scriptSigHead || minerExtranonce || templateGraffiti || minerGraffiti || scriptSigTail
    std::vector<uint8_t> script_sig;
    script_sig.insert(script_sig.end(), script_sig_head.begin(), script_sig_head.end());
    script_sig.insert(script_sig.end(), miner_extranonce.begin(), miner_extranonce.end());
    script_sig.insert(script_sig.end(), template_graffiti.begin(), template_graffiti.end());
    script_sig.insert(script_sig.end(), miner_graffiti.begin(), miner_graffiti.end());
    script_sig.insert(script_sig.end(), script_sig_tail.begin(), script_sig_tail.end());

    write_compact_size(script_sig.size(), tx);
    tx.insert(tx.end(), script_sig.begin(), script_sig.end());

    // Sequence (LE)
    tx.push_back(static_cast<uint8_t>(coinbase_sequence & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_sequence >> 8) & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_sequence >> 16) & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_sequence >> 24) & 0xff));

    // 4. Vout count = miner_vout_count + template_vout_count
    write_compact_size(static_cast<uint64_t>(miner_vout_count) + template_vout_count, tx);
    tx.insert(tx.end(), miner_vouts.begin(), miner_vouts.end());
    tx.insert(tx.end(), template_vouts.begin(), template_vouts.end());

    // 5. Locktime (LE)
    tx.push_back(static_cast<uint8_t>(coinbase_lock_time & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_lock_time >> 8) & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_lock_time >> 16) & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_lock_time >> 24) & 0xff));

    return tx;
}

std::vector<uint8_t> reconstruct_miner_extranonce(
    std::span<const uint8_t> miner_en,
    std::span<const uint8_t> session_extranonce) {
    std::vector<uint8_t> full_en;
    if (!session_extranonce.empty()) {
        if (miner_en.size() < session_extranonce.size() ||
            std::memcmp(miner_en.data(), session_extranonce.data(), session_extranonce.size()) != 0) {
            full_en.insert(full_en.end(), session_extranonce.begin(), session_extranonce.end());
            full_en.insert(full_en.end(), miner_en.begin(), miner_en.end());
            return full_en;
        }
    }
    full_en.assign(miner_en.begin(), miner_en.end());
    return full_en;
}

std::vector<uint8_t> assemble_extended_coinbase(
    uint32_t coinbase_version,
    std::span<const uint8_t> script_sig_head,
    std::span<const uint8_t> script_sig_tail,
    std::span<const uint8_t> miner_extranonce,
    std::span<const uint8_t> template_graffiti,
    std::span<const uint8_t> miner_graffiti,
    std::span<const uint8_t> miner_vouts,
    uint16_t miner_vout_count,
    std::span<const uint8_t> template_vouts,
    uint16_t template_vout_count,
    std::span<const uint8_t> witness_reserved,
    uint32_t coinbase_sequence,
    uint32_t coinbase_lock_time) {

    std::vector<uint8_t> tx;
    // 1. Version (LE)
    tx.push_back(static_cast<uint8_t>(coinbase_version & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_version >> 8) & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_version >> 16) & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_version >> 24) & 0xff));

    // Extended format marker (0x00) and flag (0x01)
    tx.push_back(0x00);
    tx.push_back(0x01);

    // 2. Vin count = 1
    write_compact_size(1, tx);

    // 3. Vin[0]: prevout hash (32 zero bytes)
    for (int i = 0; i < 32; ++i) tx.push_back(0x00);
    // Prevout index (0xFFFFFFFF)
    for (int i = 0; i < 4; ++i) tx.push_back(0xff);

    // ScriptSig: scriptSigHead || minerExtranonce || templateGraffiti || minerGraffiti || scriptSigTail
    std::vector<uint8_t> script_sig;
    script_sig.insert(script_sig.end(), script_sig_head.begin(), script_sig_head.end());
    script_sig.insert(script_sig.end(), miner_extranonce.begin(), miner_extranonce.end());
    script_sig.insert(script_sig.end(), template_graffiti.begin(), template_graffiti.end());
    script_sig.insert(script_sig.end(), miner_graffiti.begin(), miner_graffiti.end());
    script_sig.insert(script_sig.end(), script_sig_tail.begin(), script_sig_tail.end());

    write_compact_size(script_sig.size(), tx);
    tx.insert(tx.end(), script_sig.begin(), script_sig.end());

    // Sequence (LE)
    tx.push_back(static_cast<uint8_t>(coinbase_sequence & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_sequence >> 8) & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_sequence >> 16) & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_sequence >> 24) & 0xff));

    // 4. Vout count = miner_vout_count + template_vout_count
    write_compact_size(static_cast<uint64_t>(miner_vout_count) + template_vout_count, tx);
    tx.insert(tx.end(), miner_vouts.begin(), miner_vouts.end());
    tx.insert(tx.end(), template_vouts.begin(), template_vouts.end());

    // 5. Witness data for vin[0]:
    // 1 item in stack
    write_compact_size(1, tx);
    // item length
    write_compact_size(witness_reserved.size(), tx);
    tx.insert(tx.end(), witness_reserved.begin(), witness_reserved.end());

    // 6. Locktime (LE)
    tx.push_back(static_cast<uint8_t>(coinbase_lock_time & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_lock_time >> 8) & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_lock_time >> 16) & 0xff));
    tx.push_back(static_cast<uint8_t>((coinbase_lock_time >> 24) & 0xff));

    return tx;
}

std::array<uint8_t, 80> assemble_block_header(
    uint32_t version,
    const std::array<uint8_t, 32>& prev_hash,
    const std::array<uint8_t, 32>& merkle_root,
    uint32_t ntime,
    uint32_t nbits,
    uint32_t nonce) {

    std::array<uint8_t, 80> hdr{};
    hdr[0] = static_cast<uint8_t>(version & 0xff);
    hdr[1] = static_cast<uint8_t>((version >> 8) & 0xff);
    hdr[2] = static_cast<uint8_t>((version >> 16) & 0xff);
    hdr[3] = static_cast<uint8_t>((version >> 24) & 0xff);

    std::copy(prev_hash.begin(), prev_hash.end(), hdr.begin() + 4);
    std::copy(merkle_root.begin(), merkle_root.end(), hdr.begin() + 36);

    hdr[68] = static_cast<uint8_t>(ntime & 0xff);
    hdr[69] = static_cast<uint8_t>((ntime >> 8) & 0xff);
    hdr[70] = static_cast<uint8_t>((ntime >> 16) & 0xff);
    hdr[71] = static_cast<uint8_t>((ntime >> 24) & 0xff);

    hdr[72] = static_cast<uint8_t>(nbits & 0xff);
    hdr[73] = static_cast<uint8_t>((nbits >> 8) & 0xff);
    hdr[74] = static_cast<uint8_t>((nbits >> 16) & 0xff);
    hdr[75] = static_cast<uint8_t>((nbits >> 24) & 0xff);

    hdr[76] = static_cast<uint8_t>(nonce & 0xff);
    hdr[77] = static_cast<uint8_t>((nonce >> 8) & 0xff);
    hdr[78] = static_cast<uint8_t>((nonce >> 16) & 0xff);
    hdr[79] = static_cast<uint8_t>((nonce >> 24) & 0xff);

    return hdr;
}

std::vector<std::array<uint8_t, 32>> parse_merkle_branches(std::span<const uint8_t> merkle_path_bytes) {
    std::vector<std::array<uint8_t, 32>> branches;
    branches.reserve(merkle_path_bytes.size() / 32);
    for (size_t off = 0; off + 32 <= merkle_path_bytes.size(); off += 32) {
        std::array<uint8_t, 32> h{};
        std::memcpy(h.data(), merkle_path_bytes.data() + off, 32);
        branches.push_back(h);
    }
    return branches;
}

ValidatedSharePoW evaluate_share_pow(
    uint32_t coinbase_version,
    std::span<const uint8_t> script_sig_head,
    std::span<const uint8_t> script_sig_tail,
    std::span<const uint8_t> miner_extranonce,
    std::span<const uint8_t> template_graffiti,
    std::span<const uint8_t> miner_graffiti,
    std::span<const uint8_t> miner_vouts,
    uint16_t miner_vout_count,
    std::span<const uint8_t> template_vouts,
    uint16_t template_vout_count,
    uint32_t coinbase_sequence,
    uint32_t coinbase_lock_time,
    const std::vector<std::array<uint8_t, 32>>& merkle_path,
    uint32_t version,
    const std::array<uint8_t, 32>& prev_hash,
    uint32_t ntime,
    uint32_t nbits,
    uint32_t nonce) {

    ValidatedSharePoW out;
    out.legacy_coinbase = assemble_legacy_coinbase(
        coinbase_version,
        script_sig_head,
        script_sig_tail,
        miner_extranonce,
        template_graffiti,
        miner_graffiti,
        miner_vouts,
        miner_vout_count,
        template_vouts,
        template_vout_count,
        coinbase_sequence,
        coinbase_lock_time);
    out.coinbase_txid = sha256d(out.legacy_coinbase);
    out.merkle_root = fold_merkle_root(out.coinbase_txid, merkle_path);
    out.header = assemble_block_header(version, prev_hash, out.merkle_root, ntime, nbits, nonce);
    out.header_hash = sha256d(out.header);
    out.net_target = target_from_nbits(nbits);
    out.block_found = check_target(out.header_hash, out.net_target);
    out.share_diff = difficulty_from_target(out.header_hash);
    return out;
}

ValidatedSharePoW evaluate_share_pow(
    uint32_t coinbase_version,
    std::span<const uint8_t> script_sig_head,
    std::span<const uint8_t> script_sig_tail,
    std::span<const uint8_t> miner_extranonce,
    std::span<const uint8_t> template_graffiti,
    std::span<const uint8_t> miner_graffiti,
    std::span<const uint8_t> miner_vouts,
    uint16_t miner_vout_count,
    std::span<const uint8_t> template_vouts,
    uint16_t template_vout_count,
    uint32_t coinbase_sequence,
    uint32_t coinbase_lock_time,
    std::span<const uint8_t> merkle_path_bytes,
    uint32_t version,
    const std::array<uint8_t, 32>& prev_hash,
    uint32_t ntime,
    uint32_t nbits,
    uint32_t nonce) {

    auto branches = parse_merkle_branches(merkle_path_bytes);
    return evaluate_share_pow(
        coinbase_version,
        script_sig_head,
        script_sig_tail,
        miner_extranonce,
        template_graffiti,
        miner_graffiti,
        miner_vouts,
        miner_vout_count,
        template_vouts,
        template_vout_count,
        coinbase_sequence,
        coinbase_lock_time,
        branches,
        version,
        prev_hash,
        ntime,
        nbits,
        nonce);
}

std::vector<uint8_t> assemble_raw_block(
    const std::array<uint8_t, 80>& header,
    uint64_t total_tx_count,
    const std::vector<uint8_t>& extended_coinbase,
    std::span<const uint8_t> raw_template_block,
    size_t vtx1_offset) {

    std::vector<uint8_t> block;
    block.insert(block.end(), header.begin(), header.end());
    write_compact_size(total_tx_count, block);
    block.insert(block.end(), extended_coinbase.begin(), extended_coinbase.end());
    if (vtx1_offset < raw_template_block.size()) {
        block.insert(block.end(), raw_template_block.begin() + static_cast<std::ptrdiff_t>(vtx1_offset), raw_template_block.end());
    }
    return block;
}

std::array<uint8_t, 32> compute_validation_key(
    uint64_t job_id,
    std::span<const uint8_t> session_extranonce,
    std::span<const uint8_t> miner_vouts) {

    std::vector<uint8_t> data;
    for (int i = 0; i < 8; ++i) {
        data.push_back(static_cast<uint8_t>((job_id >> (8 * i)) & 0xff));
    }
    data.insert(data.end(), session_extranonce.begin(), session_extranonce.end());
    data.insert(data.end(), miner_vouts.begin(), miner_vouts.end());

    std::array<uint8_t, 32> out{};
    CSHA256().Write(data.data(), data.size()).Finalize(out.data());
    return out;
}

std::array<uint8_t, 32> compute_payout_script_key(
    std::span<const uint8_t> miner_vouts) {

    std::vector<uint8_t> scripts_data;
    size_t offset = 0;
    while (offset + 8 < miner_vouts.size()) {
        offset += 8; // skip nValue
        uint64_t spk_len = 0;
        size_t cs_len = 0;
        if (!read_compact_size(miner_vouts.subspan(offset), spk_len, cs_len)) {
            break;
        }
        offset += cs_len;
        if (offset + spk_len > miner_vouts.size()) {
            break;
        }
        scripts_data.insert(scripts_data.end(),
                            miner_vouts.begin() + static_cast<std::ptrdiff_t>(offset),
                            miner_vouts.begin() + static_cast<std::ptrdiff_t>(offset + spk_len));
        offset += static_cast<size_t>(spk_len);
    }

    std::array<uint8_t, 32> out{};
    CSHA256().Write(scripts_data.data(), scripts_data.size()).Finalize(out.data());
    return out;
}

bool is_standard_payout_script(
    std::span<const uint8_t> script,
    uint64_t sats_amount,
    std::string& reject_reason) {

    if (script.empty()) {
        reject_reason = "script0-prohibited";
        return false;
    }

    uint64_t dust_limit = 0;
    bool is_standard = false;

    // 1. P2WPKH: 0x00 0x14 <20-byte hash> (22 bytes)
    if (script.size() == 22 && script[0] == 0x00 && script[1] == 0x14) {
        dust_limit = 330;
        is_standard = true;
    }
    // 2. P2WSH: 0x00 0x20 <32-byte hash> (34 bytes)
    else if (script.size() == 34 && script[0] == 0x00 && script[1] == 0x20) {
        dust_limit = 330;
        is_standard = true;
    }
    // 3. P2TR: 0x51 0x20 <32-byte x-only pubkey> (34 bytes)
    else if (script.size() == 34 && script[0] == 0x51 && script[1] == 0x20) {
        dust_limit = 330;
        is_standard = true;
    }
    // 4. P2PKH: 0x76 0xa9 0x14 <20-byte hash> 0x88 0xac (25 bytes)
    else if (script.size() == 25 &&
             script[0] == 0x76 && script[1] == 0xa9 && script[2] == 0x14 &&
             script[23] == 0x88 && script[24] == 0xac) {
        dust_limit = 546;
        is_standard = true;
    }
    // 5. P2SH: 0xa9 0x14 <20-byte hash> 0x87 (23 bytes)
    else if (script.size() == 23 &&
             script[0] == 0xa9 && script[1] == 0x14 &&
             script[22] == 0x87) {
        dust_limit = 546;
        is_standard = true;
    }
    // 6. OP_RETURN: 0x6a ... <= 83 bytes, 0 sats
    else if (script[0] == 0x6a && script.size() <= 83) {
        if (sats_amount != 0) {
            reject_reason = "dust-output";
            return false;
        }
        return true;
    }

    if (!is_standard) {
        reject_reason = "malformed-payout-script";
        return false;
    }

    if (sats_amount < dust_limit) {
        reject_reason = "dust-output";
        return false;
    }

    return true;
}

bool validate_miner_vouts(
    std::span<const uint8_t> miner_vouts,
    uint16_t miner_vout_count,
    uint64_t unallocated_sats,
    bool allow_unallocated,
    bool allow_non_standard_payouts,
    uint64_t& out_total_sats,
    std::string& out_reason,
    std::string& out_detail) {

    out_total_sats = 0;
    out_reason.clear();
    out_detail.clear();

    if (miner_vout_count == 0) {
        if (!miner_vouts.empty()) {
            out_reason = "unexpected-miner-vouts";
            out_detail = "minerVoutCount is 0 but minerVouts is non-empty";
            return false;
        }
        if (!allow_unallocated && unallocated_sats > 0) {
            out_reason = "unallocated-funds-prohibited";
            out_detail = "claimed=0 available=" + std::to_string(unallocated_sats) + " sats";
            return false;
        }
        return true;
    }

    if (miner_vouts.empty()) {
        out_reason = "unexpected-miner-vouts";
        out_detail = "minerVoutCount > 0 but minerVouts is empty";
        return false;
    }

    size_t offset = 0;
    for (uint16_t i = 0; i < miner_vout_count; ++i) {
        if (offset + 9 > miner_vouts.size()) {
            out_reason = "malformed-payout-output";
            out_detail = "offset=" + std::to_string(offset) + " >= size=" + std::to_string(miner_vouts.size());
            return false;
        }

        uint64_t n_val = 0;
        for (size_t b = 0; b < 8; ++b) {
            n_val |= static_cast<uint64_t>(miner_vouts[offset + b]) << (8 * b);
        }
        out_total_sats += n_val;
        offset += 8;

        uint64_t spk_len = 0;
        size_t cs_len = 0;
        if (!read_compact_size(miner_vouts.subspan(offset), spk_len, cs_len)) {
            out_reason = "malformed-payout-script";
            out_detail = "invalid compact size for scriptPubKey length";
            return false;
        }
        offset += cs_len;

        if (spk_len == 0) {
            out_reason = "script0-prohibited";
            out_detail = "zero-length scriptPubKey";
            return false;
        }

        if (offset + spk_len > miner_vouts.size()) {
            out_reason = "payout-output-size-mismatch";
            out_detail = "scriptPubKey length extends beyond buffer";
            return false;
        }

        auto spk = miner_vouts.subspan(offset, spk_len);
        if (!allow_non_standard_payouts) {
            std::string reason;
            if (!is_standard_payout_script(spk, n_val, reason)) {
                out_reason = (reason == "dust-output") ? "dust-output" : "malformed-payout-script";
                out_detail = "output #" + std::to_string(i) + " (" + std::to_string(n_val) + " sats): " + reason;
                return false;
            }
        } else {
            // Even if non-standard payouts are allowed, check script size limit (10,000 bytes)
            if (spk_len > 10000) {
                out_reason = "malformed-payout-script";
                out_detail = "scriptPubKey exceeds MAX_SCRIPT_SIZE";
                return false;
            }
        }

        offset += spk_len;
    }

    if (offset != miner_vouts.size()) {
        out_reason = "payout-output-size-mismatch";
        out_detail = "consumed=" + std::to_string(offset) + " total=" + std::to_string(miner_vouts.size());
        return false;
    }

    if (out_total_sats > unallocated_sats) {
        out_reason = "reward-overclaim";
        out_detail = "claimed=" + std::to_string(out_total_sats) + " available=" + std::to_string(unallocated_sats) + " sats";
        return false;
    }

    if (!allow_unallocated && out_total_sats < unallocated_sats) {
        out_reason = "unallocated-funds-prohibited";
        out_detail = "claimed=" + std::to_string(out_total_sats) + " available=" + std::to_string(unallocated_sats) + " sats";
        return false;
    }

    return true;
}

std::vector<uint8_t> encode_bip34_height(uint32_t height) {
    std::vector<uint8_t> height_bytes;
    uint32_t temp = height;
    while (temp > 0) {
        height_bytes.push_back(static_cast<uint8_t>(temp & 0xff));
        temp >>= 8;
    }

    if (height_bytes.empty()) {
        height_bytes.push_back(0x00);
    } else if (height_bytes.back() & 0x80) {
        height_bytes.push_back(0x00);
    }

    std::vector<uint8_t> result;
    result.push_back(static_cast<uint8_t>(height_bytes.size()));
    result.insert(result.end(), height_bytes.begin(), height_bytes.end());
    return result;
}

bool check_target(const std::array<uint8_t, 32> &hash,
                  const std::array<uint8_t, 32> &target) {
    for (int i = 31; i >= 0; --i) {
        size_t idx = static_cast<size_t>(i);
        if (hash[idx] < target[idx]) return true;
        if (hash[idx] > target[idx]) return false;
    }
    return true;
}

// ==============================================================================
// 4. Hexadecimal Utility Helpers
// ==============================================================================

std::string to_hex(std::span<const uint8_t> bytes) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (uint8_t b : bytes) {
        oss << std::setw(2) << static_cast<int>(b);
    }
    return oss.str();
}

std::vector<uint8_t> from_hex(std::string_view hex) {
    std::vector<uint8_t> bytes;
    if (hex.length() % 2 != 0) return bytes;
    bytes.reserve(hex.length() / 2);

    for (size_t i = 0; i < hex.length(); i += 2) {
        std::string byte_str(hex.substr(i, 2));
        auto byte_val = static_cast<uint8_t>(std::stoul(byte_str, nullptr, 16));
        bytes.push_back(byte_val);
    }
    return bytes;
}

std::optional<uint32_t> parse_uint32(std::string_view str, bool allow_decimal) {
    while (!str.empty() && std::isspace(static_cast<unsigned char>(str.front()))) {
        str.remove_prefix(1);
    }
    while (!str.empty() && std::isspace(static_cast<unsigned char>(str.back()))) {
        str.remove_suffix(1);
    }
    if (str.empty()) return std::nullopt;

    int base = allow_decimal ? 10 : 16;
    if (str.size() >= 2 && str[0] == '0' && (str[1] == 'x' || str[1] == 'X')) {
        str.remove_prefix(2);
        base = 16;
    }
    if (str.empty()) return std::nullopt;

    uint32_t value = 0;
    const char* end = str.data() + str.size();
    auto [ptr, ec] = std::from_chars(str.data(), end, value, base);
    if (ec != std::errc{} || ptr != end) return std::nullopt;
    return value;
}

// ==============================================================================
// 5. Bitcoin Core Style Logging Helpers
// ==============================================================================

std::string log_timestamp() {
    auto now = std::chrono::system_clock::now();
    auto time_t_now = std::chrono::system_clock::to_time_t(now);
    std::tm tm_buf;
    gmtime_r(&time_t_now, &tm_buf);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_buf);
    return std::string(buf);
}

std::string format_difficulty(double diff) {
    if (std::isnan(diff) || std::isinf(diff) || diff <= 0.0) {
        return "0.00";
    }
    std::ostringstream ss;
    if (diff >= 1.0) {
        ss << std::fixed << std::setprecision(2) << diff;
    } else if (diff >= 0.00000001) {
        ss << std::fixed << std::setprecision(8) << diff;
        std::string s = ss.str();
        while (s.size() > 4 && s.back() == '0' && s[s.size() - 2] != '.') {
            s.pop_back();
        }
        return s;
    } else {
        ss << std::defaultfloat << diff;
    }
    return ss.str();
}

std::string format_hashrate(double hashrate_h_s) {
    if (std::isnan(hashrate_h_s) || std::isinf(hashrate_h_s) || hashrate_h_s <= 0.0) {
        return "0.00 H/s";
    }
    const char* units[] = {"H/s", "KH/s", "MH/s", "GH/s", "TH/s", "PH/s", "EH/s"};
    int unit_idx = 0;
    double val = hashrate_h_s;
    while (val >= 1000.0 && unit_idx < 6) {
        val /= 1000.0;
        unit_idx++;
    }
    std::ostringstream ss;
    ss << std::fixed << std::setprecision(2) << val << " " << units[unit_idx];
    return ss.str();
}

bool parse_hashrate(std::string_view str, uint64_t& out_h_s, std::string& err_msg) {
    while (!str.empty() && std::isspace(static_cast<unsigned char>(str.front()))) {
        str.remove_prefix(1);
    }
    while (!str.empty() && std::isspace(static_cast<unsigned char>(str.back()))) {
        str.remove_suffix(1);
    }
    if (str.empty()) {
        err_msg = "empty hashrate string";
        return false;
    }

    std::string s(str);
    std::string lower_s;
    lower_s.reserve(s.size());
    for (char c : s) {
        lower_s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }

    // Strip optional "/s" or "ps" (e.g. "5th/s" -> "5th")
    if (lower_s.ends_with("/s")) {
        lower_s = lower_s.substr(0, lower_s.size() - 2);
    } else if (lower_s.ends_with("ps")) {
        lower_s = lower_s.substr(0, lower_s.size() - 2);
    }

    double multiplier = 1.0;
    std::string num_part = lower_s;

    if (lower_s.ends_with("eh")) {
        multiplier = 1e18;
        num_part = lower_s.substr(0, lower_s.size() - 2);
    } else if (lower_s.ends_with("ph")) {
        multiplier = 1e15;
        num_part = lower_s.substr(0, lower_s.size() - 2);
    } else if (lower_s.ends_with("th")) {
        multiplier = 1e12;
        num_part = lower_s.substr(0, lower_s.size() - 2);
    } else if (lower_s.ends_with("gh")) {
        multiplier = 1e9;
        num_part = lower_s.substr(0, lower_s.size() - 2);
    } else if (lower_s.ends_with("mh")) {
        multiplier = 1e6;
        num_part = lower_s.substr(0, lower_s.size() - 2);
    } else if (lower_s.ends_with("kh")) {
        multiplier = 1e3;
        num_part = lower_s.substr(0, lower_s.size() - 2);
    } else if (lower_s.ends_with("k")) {
        multiplier = 1e3;
        num_part = lower_s.substr(0, lower_s.size() - 1);
    } else if (lower_s.ends_with("m")) {
        multiplier = 1e6;
        num_part = lower_s.substr(0, lower_s.size() - 1);
    } else if (lower_s.ends_with("g")) {
        multiplier = 1e9;
        num_part = lower_s.substr(0, lower_s.size() - 1);
    } else if (lower_s.ends_with("t")) {
        multiplier = 1e12;
        num_part = lower_s.substr(0, lower_s.size() - 1);
    } else if (lower_s.ends_with("p")) {
        multiplier = 1e15;
        num_part = lower_s.substr(0, lower_s.size() - 1);
    } else if (lower_s.ends_with("e")) {
        multiplier = 1e18;
        num_part = lower_s.substr(0, lower_s.size() - 1);
    } else if (lower_s.ends_with("h")) {
        multiplier = 1.0;
        num_part = lower_s.substr(0, lower_s.size() - 1);
    }

    if (num_part.empty()) {
        err_msg = "missing numeric value before suffix";
        return false;
    }

    bool has_dot = false;
    for (char c : num_part) {
        if (c == '.') {
            if (has_dot) {
                err_msg = "multiple decimal points in hashrate: " + std::string(str);
                return false;
            }
            has_dot = true;
        } else if (!std::isdigit(static_cast<unsigned char>(c))) {
            err_msg = "invalid character in hashrate: " + std::string(str);
            return false;
        }
    }

    try {
        double val = std::stod(num_part);
        if (val < 0.0) {
            err_msg = "hashrate cannot be negative";
            return false;
        }
        double total_h_s = val * multiplier;
        out_h_s = static_cast<uint64_t>(std::round(total_h_s));
        return true;
    } catch (...) {
        err_msg = "invalid hashrate value: " + std::string(str);
        return false;
    }
}

std::string format_mining_ticker(
    size_t active_miners,
    size_t active_observers,
    double total_hashrate_h_s,
    double shares_per_sec,
    double reject_pct,
    uint32_t tip_height,
    std::string_view prefix) {

    std::ostringstream oss;
    oss << "[" << prefix << "] " << active_miners << (active_miners == 1 ? " miner" : " miners");
    if (active_observers > 0) {
        oss << " (" << active_observers << (active_observers == 1 ? " observer" : " observers") << ")";
    }
    oss << " online | "
        << format_hashrate(total_hashrate_h_s) << " | "
        << std::fixed << std::setprecision(1) << shares_per_sec << " shares/s ("
        << std::setprecision(2) << reject_pct << "% rejects)";
    if (tip_height > 0) {
        oss << " | tip=" << tip_height;
    }
    return oss.str();
}

// ==============================================================================
// 7. Lightweight Zero-Alloc JSON Utility Helpers
// ==============================================================================

std::string_view trim_whitespace(std::string_view str) {
    while (!str.empty() && std::isspace(static_cast<unsigned char>(str.front()))) {
        str.remove_prefix(1);
    }
    while (!str.empty() && std::isspace(static_cast<unsigned char>(str.back()))) {
        str.remove_suffix(1);
    }
    return str;
}

std::string escape_json(std::string_view str) {
    std::string out;
    out.reserve(str.size());
    for (char c : str) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\b') out += "\\b";
        else if (c == '\f') out += "\\f";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (static_cast<unsigned char>(c) < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
            out += buf;
        } else {
            out += c;
        }
    }
    return out;
}

std::string unescape_json(std::string_view str) {
    if (str.find('\\') == std::string_view::npos) {
        return std::string(str);
    }
    std::string out;
    out.reserve(str.size());
    for (size_t i = 0; i < str.size(); ++i) {
        if (str[i] == '\\' && i + 1 < str.size()) {
            i++;
            switch (str[i]) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                default: out += str[i]; break;
            }
        } else {
            out += str[i];
        }
    }
    return out;
}

size_t find_json_value(std::string_view json, std::string_view key, std::string_view& out_val) {
    std::string needle = "\"" + std::string(key) + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string_view::npos) return std::string_view::npos;

    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':')) {
        pos++;
    }
    if (pos >= json.size()) return std::string_view::npos;

    size_t start = pos;
    if (json[pos] == '"') {
        start = ++pos;
        while (pos < json.size() && json[pos] != '"') {
            if (json[pos] == '\\' && pos + 1 < json.size()) pos++;
            pos++;
        }
        out_val = json.substr(start, pos - start);
        if (pos < json.size()) pos++; // skip closing quote
    } else if (json[pos] == '[' || json[pos] == '{') {
        char open_char = json[pos];
        char close_char = (open_char == '[') ? ']' : '}';
        int depth = 1;
        pos++;
        while (pos < json.size() && depth > 0) {
            if (json[pos] == open_char) depth++;
            else if (json[pos] == close_char) depth--;
            pos++;
        }
        out_val = json.substr(start, pos - start);
    } else {
        while (pos < json.size() && json[pos] != ',' && json[pos] != '}' && !std::isspace(static_cast<unsigned char>(json[pos]))) {
            pos++;
        }
        out_val = json.substr(start, pos - start);
    }
    return pos;
}

std::vector<std::string_view> split_json_array(std::string_view arr) {
    std::vector<std::string_view> elems;
    arr = trim_whitespace(arr);
    if (arr.size() < 2 || arr.front() != '[' || arr.back() != ']') return elems;
    std::string_view inner = arr.substr(1, arr.size() - 2);

    size_t p = 0;
    while (p < inner.size()) {
        while (p < inner.size() && (std::isspace(static_cast<unsigned char>(inner[p])) || inner[p] == ',')) {
            p++;
        }
        if (p >= inner.size()) break;

        size_t start = p;
        if (inner[p] == '"') {
            start = ++p;
            while (p < inner.size() && inner[p] != '"') {
                if (inner[p] == '\\' && p + 1 < inner.size()) p++;
                p++;
            }
            elems.push_back(inner.substr(start, p - start));
            if (p < inner.size()) p++;
        } else if (inner[p] == '[' || inner[p] == '{') {
            char op = inner[p];
            char cl = (op == '[') ? ']' : '}';
            int depth = 1;
            p++;
            while (p < inner.size() && depth > 0) {
                if (inner[p] == op) depth++;
                else if (inner[p] == cl) depth--;
                p++;
            }
            elems.push_back(inner.substr(start, p - start));
        } else {
            while (p < inner.size() && inner[p] != ',' && !std::isspace(static_cast<unsigned char>(inner[p]))) {
                p++;
            }
            elems.push_back(inner.substr(start, p - start));
        }
    }
    return elems;
}

std::vector<std::pair<std::string_view, std::string_view>> split_json_object(std::string_view obj) {
    std::vector<std::pair<std::string_view, std::string_view>> entries;
    obj = trim_whitespace(obj);
    if (obj.size() < 2 || obj.front() != '{' || obj.back() != '}') return entries;
    std::string_view inner = obj.substr(1, obj.size() - 2);

    size_t p = 0;
    while (p < inner.size()) {
        while (p < inner.size() && (std::isspace(static_cast<unsigned char>(inner[p])) || inner[p] == ',')) {
            p++;
        }
        if (p >= inner.size()) break;
        if (inner[p] != '"') break;

        // Parse key
        size_t k_start = ++p;
        while (p < inner.size() && inner[p] != '"') {
            if (inner[p] == '\\' && p + 1 < inner.size()) p++;
            p++;
        }
        if (p >= inner.size()) break;
        std::string_view key = inner.substr(k_start, p - k_start);
        p++; // skip closing quote

        while (p < inner.size() && (std::isspace(static_cast<unsigned char>(inner[p])) || inner[p] == ':')) {
            p++;
        }
        if (p >= inner.size()) break;

        size_t v_start = p;
        if (inner[p] == '"') {
            v_start = ++p;
            while (p < inner.size() && inner[p] != '"') {
                if (inner[p] == '\\' && p + 1 < inner.size()) p++;
                p++;
            }
            std::string_view val = inner.substr(v_start, p - v_start);
            if (p < inner.size()) p++;
            entries.emplace_back(key, val);
        } else if (inner[p] == '[' || inner[p] == '{') {
            char op = inner[p];
            char cl = (op == '[') ? ']' : '}';
            int depth = 1;
            p++;
            while (p < inner.size() && depth > 0) {
                if (inner[p] == op) depth++;
                else if (inner[p] == cl) depth--;
                p++;
            }
            entries.emplace_back(key, inner.substr(v_start, p - v_start));
        } else {
            while (p < inner.size() && inner[p] != ',' && inner[p] != '}' && !std::isspace(static_cast<unsigned char>(inner[p]))) {
                p++;
            }
            entries.emplace_back(key, inner.substr(v_start, p - v_start));
        }
    }
    return entries;
}

} // namespace stratum_local

