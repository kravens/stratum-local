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
 * Encodes a 64-bit integer into Bitcoin CompactSize format.
 */
void write_compact_size(uint64_t val, std::vector<uint8_t>& out);

/**
 * Decodes a Bitcoin CompactSize from a byte span.
 */
bool read_compact_size(std::span<const uint8_t> in, uint64_t& val, size_t& consumed);

/**
 * Converts compact nbits to 32-byte difficulty target (LE).
 */
std::array<uint8_t, 32> target_from_nbits(uint32_t nbits);

/**
 * Computes Merkle root by folding coinbase txid through intermediate Merkle branches.
 */
std::array<uint8_t, 32> fold_merkle_root(
    const std::array<uint8_t, 32>& cb_txid,
    const std::vector<std::array<uint8_t, 32>>& merkle_path);

/**
 * Serializes candidate legacy coinbase transaction (BIP Section 3.1).
 */
std::vector<uint8_t> assemble_legacy_coinbase(
    std::span<const uint8_t> script_sig_prefix,
    std::span<const uint8_t> extranonce_prefix,
    std::span<const uint8_t> extranonce,
    const std::vector<std::vector<uint8_t>>& payout_outputs,
    const std::vector<std::vector<uint8_t>>& required_outputs);

/**
 * Serializes extended BIP 141 witness coinbase transaction (BIP Section 3.2).
 */
std::vector<uint8_t> assemble_extended_coinbase(
    std::span<const uint8_t> script_sig_prefix,
    std::span<const uint8_t> extranonce_prefix,
    std::span<const uint8_t> extranonce,
    const std::vector<std::vector<uint8_t>>& payout_outputs,
    const std::vector<std::vector<uint8_t>>& required_outputs,
    std::span<const uint8_t> witness_reserved);

/**
 * Assembles 80-byte candidate block header (BIP Section 3.4).
 */
std::array<uint8_t, 80> assemble_block_header(
    uint32_t version,
    const std::array<uint8_t, 32>& prev_hash,
    const std::array<uint8_t, 32>& merkle_root,
    uint32_t ntime,
    uint32_t nbits,
    uint32_t nonce);

/**
 * Assembles candidate serialized CBlock for consensus pre-validation.
 */
std::vector<uint8_t> assemble_raw_block(
    const std::array<uint8_t, 80>& header,
    uint64_t total_tx_count,
    const std::vector<uint8_t>& extended_coinbase,
    std::span<const uint8_t> raw_template_block,
    size_t vtx1_offset);

/**
 * Computes validation caching key: SHA256(jobId || sessionId || payoutOutputs) (BIP Section 5.1).
 */
std::array<uint8_t, 32> compute_validation_key(
    uint64_t job_id,
    uint32_t session_id,
    const std::vector<std::vector<uint8_t>>& payout_outputs);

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

