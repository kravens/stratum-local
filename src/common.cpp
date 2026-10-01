#include "stratum-ws/common.h"

#include <openssl/sha.h>
#include <iomanip>
#include <sstream>
#include <algorithm>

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

std::array<uint8_t, 32> sha256d(std::span<const uint8_t> data) {
    std::array<uint8_t, 32> first_pass;
    std::array<uint8_t, 32> second_pass;

    SHA256(data.data(), data.size(), first_pass.data());
    SHA256(first_pass.data(), first_pass.size(), second_pass.data());

    return second_pass;
}

std::array<uint8_t, 32> sha256d_pair(const std::array<uint8_t, 32> &left,
                                     const std::array<uint8_t, 32> &right) {
    std::array<uint8_t, 64> combined;
    std::copy(left.begin(), left.end(), combined.begin());
    std::copy(right.begin(), right.end(), combined.begin() + 32);

    return sha256d(combined);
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

std::array<uint8_t, 32> fold_merkle_root(
    const std::array<uint8_t, 32>& cb_txid,
    const std::vector<std::array<uint8_t, 32>>& merkle_path) {
    std::array<uint8_t, 32> current = cb_txid;
    for (const auto& branch : merkle_path) {
        current = sha256d_pair(current, branch);
    }
    return current;
}

std::vector<uint8_t> assemble_legacy_coinbase(
    std::span<const uint8_t> script_sig_prefix,
    std::span<const uint8_t> extranonce_prefix,
    std::span<const uint8_t> extranonce,
    const std::vector<std::vector<uint8_t>>& payout_outputs,
    const std::vector<std::vector<uint8_t>>& required_outputs) {

    std::vector<uint8_t> tx;
    // 1. Version 2 (LE)
    uint32_t version = 2;
    tx.push_back(static_cast<uint8_t>(version & 0xff));
    tx.push_back(static_cast<uint8_t>((version >> 8) & 0xff));
    tx.push_back(static_cast<uint8_t>((version >> 16) & 0xff));
    tx.push_back(static_cast<uint8_t>((version >> 24) & 0xff));

    // 2. Vin count = 1
    write_compact_size(1, tx);

    // 3. Vin[0]: prevout hash (32 zero bytes)
    for (int i = 0; i < 32; ++i) tx.push_back(0x00);
    // Prevout index (0xFFFFFFFF)
    for (int i = 0; i < 4; ++i) tx.push_back(0xff);

    // ScriptSig
    std::vector<uint8_t> script_sig;
    script_sig.insert(script_sig.end(), script_sig_prefix.begin(), script_sig_prefix.end());
    script_sig.insert(script_sig.end(), extranonce_prefix.begin(), extranonce_prefix.end());
    script_sig.insert(script_sig.end(), extranonce.begin(), extranonce.end());

    write_compact_size(script_sig.size(), tx);
    tx.insert(tx.end(), script_sig.begin(), script_sig.end());

    // Sequence (0xFFFFFFFF)
    for (int i = 0; i < 4; ++i) tx.push_back(0xff);

    // 4. Vout count = payout_outputs.size() + required_outputs.size()
    write_compact_size(payout_outputs.size() + required_outputs.size(), tx);
    for (const auto& po : payout_outputs) {
        tx.insert(tx.end(), po.begin(), po.end());
    }
    for (const auto& ro : required_outputs) {
        tx.insert(tx.end(), ro.begin(), ro.end());
    }

    // 5. Locktime = 0
    for (int i = 0; i < 4; ++i) tx.push_back(0x00);

    return tx;
}

std::vector<uint8_t> assemble_extended_coinbase(
    std::span<const uint8_t> script_sig_prefix,
    std::span<const uint8_t> extranonce_prefix,
    std::span<const uint8_t> extranonce,
    const std::vector<std::vector<uint8_t>>& payout_outputs,
    const std::vector<std::vector<uint8_t>>& required_outputs,
    std::span<const uint8_t> witness_reserved) {

    std::vector<uint8_t> tx;
    // 1. Version 2 (LE)
    uint32_t version = 2;
    tx.push_back(static_cast<uint8_t>(version & 0xff));
    tx.push_back(static_cast<uint8_t>((version >> 8) & 0xff));
    tx.push_back(static_cast<uint8_t>((version >> 16) & 0xff));
    tx.push_back(static_cast<uint8_t>((version >> 24) & 0xff));

    // Extended format marker (0x00) and flag (0x01)
    tx.push_back(0x00);
    tx.push_back(0x01);

    // 2. Vin count = 1
    write_compact_size(1, tx);

    // 3. Vin[0]: prevout hash (32 zero bytes)
    for (int i = 0; i < 32; ++i) tx.push_back(0x00);
    // Prevout index (0xFFFFFFFF)
    for (int i = 0; i < 4; ++i) tx.push_back(0xff);

    // ScriptSig
    std::vector<uint8_t> script_sig;
    script_sig.insert(script_sig.end(), script_sig_prefix.begin(), script_sig_prefix.end());
    script_sig.insert(script_sig.end(), extranonce_prefix.begin(), extranonce_prefix.end());
    script_sig.insert(script_sig.end(), extranonce.begin(), extranonce.end());

    write_compact_size(script_sig.size(), tx);
    tx.insert(tx.end(), script_sig.begin(), script_sig.end());

    // Sequence (0xFFFFFFFF)
    for (int i = 0; i < 4; ++i) tx.push_back(0xff);

    // 4. Vout count = payout_outputs.size() + required_outputs.size()
    write_compact_size(payout_outputs.size() + required_outputs.size(), tx);
    for (const auto& po : payout_outputs) {
        tx.insert(tx.end(), po.begin(), po.end());
    }
    for (const auto& ro : required_outputs) {
        tx.insert(tx.end(), ro.begin(), ro.end());
    }

    // 5. Witness data for vin[0]:
    // 1 item in stack
    write_compact_size(1, tx);
    // item length
    write_compact_size(witness_reserved.size(), tx);
    tx.insert(tx.end(), witness_reserved.begin(), witness_reserved.end());

    // 6. Locktime = 0
    for (int i = 0; i < 4; ++i) tx.push_back(0x00);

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
        block.insert(block.end(), raw_template_block.begin() + vtx1_offset, raw_template_block.end());
    }
    return block;
}

std::array<uint8_t, 32> compute_validation_key(
    uint64_t job_id,
    uint32_t session_id,
    const std::vector<std::vector<uint8_t>>& payout_outputs) {

    std::vector<uint8_t> data;
    for (int i = 0; i < 8; ++i) {
        data.push_back(static_cast<uint8_t>((job_id >> (8 * i)) & 0xff));
    }
    for (int i = 0; i < 4; ++i) {
        data.push_back(static_cast<uint8_t>((session_id >> (8 * i)) & 0xff));
    }
    for (const auto& po : payout_outputs) {
        data.insert(data.end(), po.begin(), po.end());
    }

    std::array<uint8_t, 32> out{};
    SHA256(data.data(), data.size(), out.data());
    return out;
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

} // namespace stratum_local
