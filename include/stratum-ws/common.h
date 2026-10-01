#pragma once

#include <cstdint>
#include <cstddef>
#include <span>
#include <array>
#include <vector>
#include <string>
#include <string_view>
#include <optional>

namespace stratum_local {

// ==============================================================================
// 1. LEB128 (7-Bit Continuation Varint) Encoding & Decoding
// ==============================================================================

/**
 * Encodes a 64-bit unsigned integer into 7-bit continuation varint format (LEB128).
 * Consumes 1 byte for values 0..127, 2 bytes for 128..16383, etc.
 *
 * @param val The value to encode.
 * @param out Buffer with capacity of at least 10 bytes.
 * @return Number of bytes written.
 */
size_t encode_varint7(uint64_t val, uint8_t *out);

/**
 * Decodes a 7-bit continuation varint (LEB128) from a byte span.
 *
 * @param in Input byte slice.
 * @param val Output decoded value.
 * @param consumed Output number of bytes consumed from input.
 * @return True on successful decode, false on truncated buffer or integer overflow.
 */
bool decode_varint7(std::span<const uint8_t> in, uint64_t &val, size_t &consumed);

// ==============================================================================
// 2. Cryptographic Hashing (Double SHA-256)
// ==============================================================================

/**
 * Computes double SHA-256 hash: SHA256(SHA256(data)).
 */
std::array<uint8_t, 32> sha256d(std::span<const uint8_t> data);

/**
 * Computes SHA256d over two concatenated 32-byte hashes (for Merkle trees).
 */
std::array<uint8_t, 32> sha256d_pair(const std::array<uint8_t, 32> &left,
                                     const std::array<uint8_t, 32> &right);

// ==============================================================================
// 3. Consensus Serialization Helpers
// ==============================================================================

/**
 * Serializes a block height according to BIP 34 standard script format:
 * [op_push length] [little-endian height bytes]
 * (e.g. height 1 -> 0x01 0x01; height 500000 -> 0x03 0x20 0xa1 0x07)
 */
std::vector<uint8_t> encode_bip34_height(uint32_t height);

/**
 * Verifies that a calculated 32-byte header hash meets the target boundary:
 * (hash <= target, both evaluated as 256-bit little-endian integers).
 */
bool check_target(const std::array<uint8_t, 32> &hash,
                  const std::array<uint8_t, 32> &target);

// ==============================================================================
// 4. Hexadecimal Utility Helpers
// ==============================================================================

std::string to_hex(std::span<const uint8_t> bytes);
std::vector<uint8_t> from_hex(std::string_view hex);

} // namespace stratum_local

namespace stratum_ws {
    using namespace stratum_local;
}
