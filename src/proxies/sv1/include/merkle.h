#ifndef MERKLE_H_
#define MERKLE_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define SHA256_DIGEST_LENGTH 32

/* Double SHA-256: dsha256(data, len, output) */
void sha256d(const uint8_t *data, size_t len, uint8_t output[SHA256_DIGEST_LENGTH]);

/* Single SHA-256 */
void sha256(const uint8_t *data, size_t len, uint8_t output[SHA256_DIGEST_LENGTH]);

/* Build Merkle branches for index 0 (the coinbase transaction) given a list of txids.
 * txids is an array of 32-byte hashes (in internal little-endian byte order).
 * count is the total number of transactions including coinbase at index 0.
 * branches is an output array of up to max_branches (each 32 bytes).
 * branch_count receives the actual number of branches.
 * Returns true on success, false if max_branches exceeded.
 */
bool merkle_build_branches(const uint8_t (*txids)[32], size_t count,
                           uint8_t branches[][32], size_t max_branches,
                           uint8_t *branch_count);

/* Compute final Merkle root by folding coinbase_txid through the branch hashes */
void merkle_root_from_branches(const uint8_t coinbase_txid[32],
                               const uint8_t branches[][32], uint8_t branch_count,
                               uint8_t merkle_root[32]);

/* Compute Merkle root directly from full transaction list */
void merkle_root_from_txids(const uint8_t (*txids)[32], size_t count, uint8_t root[32]);

/* Encode BIP 34 block height into pre-serialized CScriptNum push format */
size_t encode_bip34_height(uint32_t block_height, uint8_t *out_bip34);

/* Encode uint64_t into 7-bit continuation varint (LEB128) */
size_t encode_varint7(uint64_t val, uint8_t *out);

/* Format SegWit coinbase suffix containing miner payout script / placeholder, witness commitment, and locktime */
size_t build_coinbase_suffix(const uint8_t *payout_script, size_t payout_script_len,
                             uint64_t payout_value,
                             const uint8_t witness_root[32],
                             uint32_t sequence, uint32_t lock_time,
                             uint8_t *out_suffix, size_t max_suffix_len);

/* Assemble complete legacy coinbase transaction (scaffolding + scriptSig + suffix) */
size_t assemble_legacy_coinbase(uint32_t coinbase_version,
                                const uint8_t *bip34_bytes, uint8_t bip34_len,
                                const uint8_t *assigned_prefix, uint8_t assigned_prefix_len,
                                const uint8_t *miner_tail, uint8_t miner_tail_len,
                                const uint8_t *suffix, size_t suffix_len,
                                uint8_t *out_coinbase, size_t max_coinbase_len);

/* Assemble BIP 141 SegWit witness-serialized coinbase transaction for submitblock */
size_t assemble_witness_coinbase(const uint8_t *legacy_cb, size_t legacy_cb_len,
                                 const uint8_t witness_reserved[32],
                                 uint8_t *out_witness_cb, size_t max_out_len);

/* Compute 80-byte header double-SHA256 and evaluate against compact nbits and share pool_diff */
bool evaluate_header_nonce(uint32_t version, const uint8_t prev_hash[32],
                           const uint8_t merkle_root[32], uint32_t ntime,
                           uint32_t nbits, uint32_t nonce,
                           double share_diff,
                           double *out_measured_diff, bool *out_block_found,
                           uint8_t out_hash[32]);

/* Hex conversion utilities */
void bin2hex(const uint8_t *bin, size_t len, char *hex, size_t hex_len);
bool hex2bin(const char *hex, uint8_t *bin, size_t bin_len);

/* Convert compact nbits to target / difficulty */
double nbits_to_difficulty(uint32_t nbits);
double hash_to_difficulty(const uint8_t hash[32]);
void difficulty_to_target(double diff, uint8_t target[32]);
double target_to_difficulty(const uint8_t target[32]);

/* Validate serialized coinbase transaction outputs and enforce Script {0} prohibition.
 * Returns true if valid, false if malformed, empty outputs, or contains script {0}.
 * If has_script0 is non-NULL, sets to true if rejection was specifically due to script {0}.
 */
bool validate_coinbase_outputs(const uint8_t *tx, size_t tx_len, uint64_t max_reward, bool *has_script0);

#endif /* MERKLE_H_ */
