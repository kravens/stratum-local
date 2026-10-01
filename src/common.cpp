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

std::vector<uint8_t> encode_bip34_height(uint32_t height) {
    // In Bitcoin script, numbers are serialized as minimally-encoded little-endian signed integers.
    // However, BIP 34 requires height serialized as a standard CScriptNum push.
    // For height 0: 0x00 (OP_0)
    // For height 1..16: could be OP_1..OP_16 or [0x01][0x01..0x10], standard BIP 34 uses pushdata.
    std::vector<uint8_t> height_bytes;
    uint32_t temp = height;
    while (temp > 0) {
        height_bytes.push_back(static_cast<uint8_t>(temp & 0xff));
        temp >>= 8;
    }

    if (height_bytes.empty()) {
        height_bytes.push_back(0x00);
    } else if (height_bytes.back() & 0x80) {
        // If highest bit is set, append 0x00 for sign bit in CScriptNum
        height_bytes.push_back(0x00);
    }

    std::vector<uint8_t> result;
    result.push_back(static_cast<uint8_t>(height_bytes.size()));
    result.insert(result.end(), height_bytes.begin(), height_bytes.end());
    return result;
}

bool check_target(const std::array<uint8_t, 32> &hash,
                  const std::array<uint8_t, 32> &target) {
    // Both hash and target are 256-bit little-endian integers in memory.
    // Index 31 is the most significant byte.
    for (int i = 31; i >= 0; --i) {
        size_t idx = static_cast<size_t>(i);
        if (hash[idx] < target[idx]) return true;
        if (hash[idx] > target[idx]) return false;
    }
    return true; // Exactly equal meets target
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
