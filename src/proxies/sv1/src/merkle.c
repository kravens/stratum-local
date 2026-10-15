#include "merkle.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <openssl/sha.h>
#include <math.h>

void sha256(const uint8_t *data, size_t len, uint8_t output[SHA256_DIGEST_LENGTH])
{
    SHA256(data, len, output);
}

void sha256d(const uint8_t *data, size_t len, uint8_t output[SHA256_DIGEST_LENGTH])
{
    uint8_t h1[SHA256_DIGEST_LENGTH];
    SHA256(data, len, h1);
    SHA256(h1, SHA256_DIGEST_LENGTH, output);
}

bool merkle_build_branches(const uint8_t (*txids)[32], size_t count,
                           uint8_t branches[][32], size_t max_branches,
                           uint8_t *branch_count)
{
    if (!txids || count == 0 || !branches || !branch_count) {
        return false;
    }

    *branch_count = 0;
    if (count == 1) {
        return true; // Only coinbase, 0 branches
    }

    // Allocate working tree array
    uint8_t (*tree)[32] = malloc(count * 32);
    if (!tree) return false;
    memcpy(tree, txids, count * 32);

    size_t current_count = count;
    size_t b_idx = 0;

    while (current_count > 1) {
        if (b_idx >= max_branches) {
            free(tree);
            return false;
        }

        // Branch for index 0 is at index 1
        memcpy(branches[b_idx], tree[1], 32);
        b_idx++;

        size_t next_count = (current_count + 1) / 2;
        for (size_t i = 0; i < next_count; i++) {
            size_t left = i * 2;
            size_t right = (left + 1 < current_count) ? left + 1 : left;

            uint8_t combined[64];
            memcpy(combined, tree[left], 32);
            memcpy(combined + 32, tree[right], 32);
            sha256d(combined, 64, tree[i]);
        }
        current_count = next_count;
    }

    *branch_count = (uint8_t)b_idx;
    free(tree);
    return true;
}

void merkle_root_from_branches(const uint8_t coinbase_txid[32],
                               const uint8_t branches[][32], uint8_t branch_count,
                               uint8_t merkle_root[32])
{
    uint8_t combined[64];
    memcpy(combined, coinbase_txid, 32);

    for (uint8_t i = 0; i < branch_count; i++) {
        memcpy(combined + 32, branches[i], 32);
        sha256d(combined, 64, combined);
    }
    memcpy(merkle_root, combined, 32);
}

void merkle_root_from_txids(const uint8_t (*txids)[32], size_t count, uint8_t root[32])
{
    if (count == 0) {
        memset(root, 0, 32);
        return;
    }
    if (count == 1) {
        memcpy(root, txids[0], 32);
        return;
    }

    uint8_t (*tree)[32] = malloc(count * 32);
    if (!tree) {
        memset(root, 0, 32);
        return;
    }
    memcpy(tree, txids, count * 32);

    size_t current_count = count;
    while (current_count > 1) {
        size_t next_count = (current_count + 1) / 2;
        for (size_t i = 0; i < next_count; i++) {
            size_t left = i * 2;
            size_t right = (left + 1 < current_count) ? left + 1 : left;

            uint8_t combined[64];
            memcpy(combined, tree[left], 32);
            memcpy(combined + 32, tree[right], 32);
            sha256d(combined, 64, tree[i]);
        }
        current_count = next_count;
    }
    memcpy(root, tree[0], 32);
    free(tree);
}

size_t encode_bip34_height(uint32_t block_height, uint8_t *out_bip34)
{
    if (!out_bip34) return 0;
    if (block_height == 0) {
        out_bip34[0] = 0x00;
        return 1;
    }
    if (block_height <= 16) {
        out_bip34[0] = (uint8_t)(0x50 + block_height);
        return 1;
    }
    uint8_t buf[8];
    size_t len = 0;
    uint32_t val = block_height;
    while (val > 0) {
        buf[len++] = (uint8_t)(val & 0xff);
        val >>= 8;
    }
    if (buf[len - 1] & 0x80) {
        buf[len++] = 0x00;
    }
    out_bip34[0] = (uint8_t)len;
    memcpy(out_bip34 + 1, buf, len);
    return len + 1;
}

size_t encode_varint7(uint64_t val, uint8_t *out)
{
    if (!out) return 0;
    size_t len = 0;
    while (val >= 0x80) {
        out[len++] = (uint8_t)((val & 0x7f) | 0x80);
        val >>= 7;
    }
    out[len++] = (uint8_t)(val & 0x7f);
    return len;
}

size_t build_coinbase_suffix(const uint8_t *payout_script, size_t payout_script_len,
                             uint64_t payout_value,
                             const uint8_t witness_root[32],
                             uint32_t sequence, uint32_t lock_time,
                             uint8_t *out_suffix, size_t max_suffix_len)
{
    if (!out_suffix || max_suffix_len < 128) {
        return 0;
    }

    size_t ofs = 0;

    // 1. Input Sequence: 4 bytes (little-endian, e.g. 0xfffffffe per BIP 54 / bitcoind)
    for (int i = 0; i < 4; i++) {
        out_suffix[ofs++] = (uint8_t)((sequence >> (i * 8)) & 0xff);
    }

    // 2. Output Count: 2 outputs (Output 0 = Payout / Placeholder, Output 1 = Witness Commitment)
    out_suffix[ofs++] = (witness_root != NULL) ? 0x02 : 0x01;

    // 3. Output 0: Payout or Unkeyed Placeholder
    // 3a. Value: 8 bytes (little-endian satoshis carrying unallocated reward)
    for (int i = 0; i < 8; i++) {
        out_suffix[ofs++] = (uint8_t)((payout_value >> (i * 8)) & 0xff);
    }
    // 3b. Script length and ScriptPubKey
    if (payout_script && payout_script_len > 0) {
        out_suffix[ofs++] = (uint8_t)payout_script_len;
        memcpy(out_suffix + ofs, payout_script, payout_script_len);
        ofs += payout_script_len;
    } else {
        // Open Template Mode: unkeyed placeholder (scriptPubKey_len == 0x00)
        out_suffix[ofs++] = 0x00;
    }

    // 4. Output 1: BIP 141 Witness Commitment (if provided)
    if (witness_root != NULL) {
        // 4a. Value: 0 satoshis (8 bytes)
        memset(out_suffix + ofs, 0, 8);
        ofs += 8;

        // 4b. Script length: 38 bytes (0x26)
        out_suffix[ofs++] = 0x26;

        // 4c. OP_RETURN (0x6a) OP_PUSHBYTES_36 (0x24) 0xaa 0x21 0xa9 0xed
        out_suffix[ofs++] = 0x6a;
        out_suffix[ofs++] = 0x24;
        out_suffix[ofs++] = 0xaa;
        out_suffix[ofs++] = 0x21;
        out_suffix[ofs++] = 0xa9;
        out_suffix[ofs++] = 0xed;

        // 4d. 32-byte witness commitment hash
        memcpy(out_suffix + ofs, witness_root, 32);
        ofs += 32;
    }

    // 5. Locktime: 4 bytes (little-endian, e.g. height - 1 per BIP 54 / bitcoind)
    for (int i = 0; i < 4; i++) {
        out_suffix[ofs++] = (uint8_t)((lock_time >> (i * 8)) & 0xff);
    }

    return ofs;
}

size_t assemble_legacy_coinbase(uint32_t coinbase_version,
                                const uint8_t *bip34_bytes, uint8_t bip34_len,
                                const uint8_t *assigned_prefix, uint8_t assigned_prefix_len,
                                const uint8_t *miner_tail, uint8_t miner_tail_len,
                                const uint8_t *suffix, size_t suffix_len,
                                uint8_t *out_coinbase, size_t max_coinbase_len)
{
    size_t script_sig_len = (size_t)bip34_len + assigned_prefix_len + miner_tail_len;
    if (script_sig_len > 100) return 0;

    size_t total_len = 41 + 1 + script_sig_len + suffix_len;
    if (!out_coinbase || max_coinbase_len < total_len) {
        return 0;
    }

    size_t ofs = 0;

    // 1. Transaction Version (4 bytes, little-endian)
    for (int i = 0; i < 4; i++) {
        out_coinbase[ofs++] = (uint8_t)((coinbase_version >> (i * 8)) & 0xff);
    }

    // 2. Input Count: 1
    out_coinbase[ofs++] = 0x01;

    // 3. Prevout Hash: 32 zero bytes
    memset(out_coinbase + ofs, 0, 32);
    ofs += 32;

    // 4. Prevout Index: 0xffffffff
    out_coinbase[ofs++] = 0xff;
    out_coinbase[ofs++] = 0xff;
    out_coinbase[ofs++] = 0xff;
    out_coinbase[ofs++] = 0xff;

    // 5. ScriptSig Length VarInt (single byte since <= 100)
    out_coinbase[ofs++] = (uint8_t)script_sig_len;

    // 6. ScriptSig: bip34_bytes || assigned_prefix || miner_tail
    if (bip34_bytes && bip34_len > 0) {
        memcpy(out_coinbase + ofs, bip34_bytes, bip34_len);
        ofs += bip34_len;
    }
    if (assigned_prefix && assigned_prefix_len > 0) {
        memcpy(out_coinbase + ofs, assigned_prefix, assigned_prefix_len);
        ofs += assigned_prefix_len;
    }
    if (miner_tail && miner_tail_len > 0) {
        memcpy(out_coinbase + ofs, miner_tail, miner_tail_len);
        ofs += miner_tail_len;
    }

    // 7. Suffix (outputs, witness commitment, locktime)
    if (suffix && suffix_len > 0) {
        memcpy(out_coinbase + ofs, suffix, suffix_len);
        ofs += suffix_len;
    }

    return ofs;
}

size_t assemble_witness_coinbase(const uint8_t *legacy_cb, size_t legacy_cb_len,
                                 const uint8_t witness_reserved[32],
                                 uint8_t *out_witness_cb, size_t max_out_len)
{
    // Legacy coinbase must have at least 4B version + vin + vout + 4B locktime
    if (!legacy_cb || legacy_cb_len < 12 || !out_witness_cb) {
        return 0;
    }

    // Target witness coinbase length: legacy_cb_len + 2 (marker+flag) + 2 (stack count + len) + 32 (reserved) = +36 bytes
    size_t total_len = legacy_cb_len + 36;
    if (max_out_len < total_len) {
        return 0;
    }

    size_t ofs = 0;

    // 1. Transaction Version (4 bytes)
    memcpy(out_witness_cb + ofs, legacy_cb, 4);
    ofs += 4;

    // 2. SegWit Marker (0x00) & Flag (0x01)
    out_witness_cb[ofs++] = 0x00;
    out_witness_cb[ofs++] = 0x01;

    // 3. Inputs & Outputs (from legacy_cb[4] up to before locktime)
    size_t body_len = legacy_cb_len - 8;
    memcpy(out_witness_cb + ofs, legacy_cb + 4, body_len);
    ofs += body_len;

    // 4. Witness Stack: 1 item, 32 bytes
    out_witness_cb[ofs++] = 0x01; // 1 stack item
    out_witness_cb[ofs++] = 0x20; // 32 bytes
    if (witness_reserved) {
        memcpy(out_witness_cb + ofs, witness_reserved, 32);
    } else {
        memset(out_witness_cb + ofs, 0, 32);
    }
    ofs += 32;

    // 5. Locktime (last 4 bytes of legacy_cb)
    memcpy(out_witness_cb + ofs, legacy_cb + legacy_cb_len - 4, 4);
    ofs += 4;

    return ofs;
}

void bin2hex(const uint8_t *bin, size_t len, char *hex, size_t hex_len)
{
    static const char hex_chars[] = "0123456789abcdef";
    if (!hex || hex_len < len * 2 + 1) return;

    for (size_t i = 0; i < len; i++) {
        hex[i * 2]     = hex_chars[(bin[i] >> 4) & 0x0f];
        hex[i * 2 + 1] = hex_chars[bin[i] & 0x0f];
    }
    hex[len * 2] = '\0';
}

bool hex2bin(const char *hex, uint8_t *bin, size_t bin_len)
{
    if (!hex || !bin) return false;
    size_t hex_len = strlen(hex);
    if (hex_len != bin_len * 2) return false;

    for (size_t i = 0; i < bin_len; i++) {
        char c1 = hex[i * 2];
        char c2 = hex[i * 2 + 1];
        uint8_t b1, b2;

        if (c1 >= '0' && c1 <= '9') b1 = c1 - '0';
        else if (c1 >= 'a' && c1 <= 'f') b1 = c1 - 'a' + 10;
        else if (c1 >= 'A' && c1 <= 'F') b1 = c1 - 'A' + 10;
        else return false;

        if (c2 >= '0' && c2 <= '9') b2 = c2 - '0';
        else if (c2 >= 'a' && c2 <= 'f') b2 = c2 - 'a' + 10;
        else if (c2 >= 'A' && c2 <= 'F') b2 = c2 - 'A' + 10;
        else return false;

        bin[i] = (uint8_t)((b1 << 4) | b2);
    }
    return true;
}

static double le256_to_double(const uint8_t hash[32])
{
    double val = 0.0;
    for (int i = 31; i >= 0; i--) {
        val = val * 256.0 + (double)hash[i];
    }
    return val;
}

double hash_to_difficulty(const uint8_t hash[32])
{
    if (!hash) return 0.0;
    double hval = le256_to_double(hash);
    if (hval <= 0.0 || isnan(hval) || isinf(hval)) return 0.0;

    // diff1 target = 0x00000000FFFF0000000000000000000000000000000000000000000000000000
    // In float: 0xffff * 2^(256 - 64)
    static const double diff1 = 2.695953529101131e+67;
    return diff1 / hval;
}

double nbits_to_difficulty(uint32_t nbits)
{
    uint32_t exponent = (nbits >> 24) & 0xff;
    uint32_t mantissa = nbits & 0x007fffff;
    if (mantissa == 0 || exponent == 0) return 1.0;

    double target = (double)mantissa * pow(2.0, 8.0 * ((double)exponent - 3.0));
    static const double diff1 = 2.695953529101131e+67;
    return diff1 / target;
}

bool evaluate_header_nonce(uint32_t version, const uint8_t prev_hash[32],
                           const uint8_t merkle_root[32], uint32_t ntime,
                           uint32_t nbits, uint32_t nonce,
                           double share_diff,
                           double *out_measured_diff, bool *out_block_found,
                           uint8_t out_hash[32])
{
    uint8_t header[80];
    size_t ofs = 0;

    // Version (4 bytes LE)
    memcpy(header + ofs, &version, 4);
    ofs += 4;

    // Prev Hash (32 bytes LE)
    memcpy(header + ofs, prev_hash, 32);
    ofs += 32;

    // Merkle Root (32 bytes LE)
    memcpy(header + ofs, merkle_root, 32);
    ofs += 32;

    // Ntime (4 bytes LE)
    memcpy(header + ofs, &ntime, 4);
    ofs += 4;

    // Nbits (4 bytes LE)
    memcpy(header + ofs, &nbits, 4);
    ofs += 4;

    // Nonce (4 bytes LE)
    memcpy(header + ofs, &nonce, 4);
    ofs += 4;

    uint8_t hash[32];
    sha256d(header, 80, hash);
    if (out_hash) {
        memcpy(out_hash, hash, 32);
    }

    double measured_diff = hash_to_difficulty(hash);
    if (out_measured_diff) {
        *out_measured_diff = measured_diff;
    }

    double net_diff = nbits_to_difficulty(nbits);
    bool block_found = (measured_diff >= net_diff);
    if (out_block_found) {
        *out_block_found = block_found;
    }

    return (measured_diff >= share_diff);
}

bool validate_coinbase_outputs(const uint8_t *tx, size_t tx_len, uint64_t max_reward, bool *has_script0)
{
    if (has_script0) *has_script0 = false;
    if (!tx || tx_len < 10) return false;

    size_t ofs = 0;
    // 1. Transaction Version (4 bytes)
    if (ofs + 4 > tx_len) return false;
    ofs += 4;

    // 2. vin_count (varint, must be 1 for coinbase)
    if (ofs >= tx_len) return false;
    uint8_t vin_count = tx[ofs++];
    if (vin_count != 1) return false;

    // prevout hash (32 bytes) + index (4 bytes)
    if (ofs + 36 > tx_len) return false;
    ofs += 36;

    // scriptSig_len (varint)
    if (ofs >= tx_len) return false;
    uint64_t script_sig_len = 0;
    if (tx[ofs] < 0xfd) {
        script_sig_len = tx[ofs++];
    } else if (tx[ofs] == 0xfd) {
        if (ofs + 3 > tx_len) return false;
        script_sig_len = tx[ofs + 1] | ((uint16_t)tx[ofs + 2] << 8);
        ofs += 3;
    } else {
        return false;
    }

    if (ofs + script_sig_len + 4 > tx_len) return false;
    ofs += script_sig_len;
    ofs += 4; // nSequence

    // 3. vout_count (varint)
    if (ofs >= tx_len) return false;
    uint64_t vout_count = 0;
    if (tx[ofs] < 0xfd) {
        vout_count = tx[ofs++];
    } else if (tx[ofs] == 0xfd) {
        if (ofs + 3 > tx_len) return false;
        vout_count = tx[ofs + 1] | ((uint16_t)tx[ofs + 2] << 8);
        ofs += 3;
    } else {
        return false;
    }

    if (vout_count == 0) {
        // Consensus rule: bad-txns-vout-empty
        return false;
    }

    uint64_t total_out = 0;
    uint32_t total_sigops = 0;
    for (uint64_t i = 0; i < vout_count; i++) {
        // Output value (8 bytes LE satoshis)
        if (ofs + 8 > tx_len) return false;
        uint64_t val = 0;
        memcpy(&val, tx + ofs, 8);
        ofs += 8;
        if (UINT64_MAX - total_out < val) return false;
        total_out += val;

        // scriptPubKey_len (varint)
        if (ofs >= tx_len) return false;
        uint64_t spk_len = 0;
        if (tx[ofs] < 0xfd) {
            spk_len = tx[ofs++];
        } else if (tx[ofs] == 0xfd) {
            if (ofs + 3 > tx_len) return false;
            spk_len = tx[ofs + 1] | ((uint16_t)tx[ofs + 2] << 8);
            ofs += 3;
        } else {
            return false;
        }

        if (spk_len == 0) {
            if (has_script0) *has_script0 = true;
            return false;
        }

        if (ofs + spk_len > tx_len) return false;

        // Sigops budget check (max 400 sigops reserved for coinbase)
        const uint8_t *spk = tx + ofs;
        for (size_t s = 0; s < spk_len; s++) {
            if (spk[s] == 0xac || spk[s] == 0xad) { // OP_CHECKSIG, OP_CHECKSIGVERIFY
                total_sigops++;
            } else if (spk[s] == 0xae || spk[s] == 0xaf) { // OP_CHECKMULTISIG, OP_CHECKMULTISIGVERIFY
                if (s > 0 && spk[s - 1] >= 0x51 && spk[s - 1] <= 0x60) {
                    total_sigops += (spk[s - 1] - 0x50);
                } else {
                    total_sigops += 20;
                }
            }
            if (total_sigops > 400) return false;
        }

        ofs += spk_len;
    }

    // 4. Locktime (4 bytes)
    if (ofs + 4 != tx_len) return false;

    // Subsidy validation if specified
    if (max_reward > 0 && total_out > max_reward) {
        return false;
    }

    // Max 400 sigops in coinbase
    if (total_sigops > 400) {
        return false;
    }

    return true;
}

void difficulty_to_target(double diff, uint8_t target[32])
{
    memset(target, 0, 32);
    if (diff <= 0.0) return;

    static const double truediffone = 26959535291011309493156476344723991336010898738574164086137773096960.0;
    static const double bits192 = 6277101735386680763835789423207666416102355444464034512896.0;
    static const double bits128 = 340282366920938463463374607431768211456.0;
    static const double bits64 = 18446744073709551616.0;

    double d64 = truediffone / diff;

    double dcut64 = d64 / bits192;
    uint64_t h64 = (uint64_t)dcut64;
    for (int i = 0; i < 8; i++) target[24 + i] = (uint8_t)(h64 >> (i * 8));
    d64 -= ((double)h64) * bits192;

    dcut64 = d64 / bits128;
    h64 = (uint64_t)dcut64;
    for (int i = 0; i < 8; i++) target[16 + i] = (uint8_t)(h64 >> (i * 8));
    d64 -= ((double)h64) * bits128;

    dcut64 = d64 / bits64;
    h64 = (uint64_t)dcut64;
    for (int i = 0; i < 8; i++) target[8 + i] = (uint8_t)(h64 >> (i * 8));
    d64 -= ((double)h64) * bits64;

    h64 = (uint64_t)d64;
    for (int i = 0; i < 8; i++) target[i] = (uint8_t)(h64 >> (i * 8));
}

double target_to_difficulty(const uint8_t target[32])
{
    static const uint8_t zeros[32] = {0};
    if (memcmp(target, zeros, 32) == 0) return 0.0;
    return hash_to_difficulty(target);
}

