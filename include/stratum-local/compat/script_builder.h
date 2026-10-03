#ifndef STRATUM_LOCAL_SCRIPT_BUILDER_H
#define STRATUM_LOCAL_SCRIPT_BUILDER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_SCRIPTPUBKEY_LEN 64
#define MAX_COINBASE_OUTPUT_LEN 96
#define MAX_ADDRESS_STRING_LEN 128
#define MAX_USER_ADDRESSES 4

// Bitcoin Script Opcodes
#define OP_0            0x00
#define OP_1            0x51
#define OP_PUSHDATA1    0x4c
#define OP_PUSHDATA_20  0x14
#define OP_PUSHDATA_32  0x20
#define OP_RETURN       0x6a
#define OP_DUP          0x76
#define OP_EQUAL        0x87
#define OP_EQUALVERIFY  0x88
#define OP_HASH160      0xa9
#define OP_CHECKSIG     0xac

/**
 * @brief Convert Bitcoin address or raw hex script to canonical binary scriptPubKey.
 * Supports:
 * - Bech32 / Bech32m: P2WPKH (bc1q/tb1q/bcrt1q 20-byte), P2WSH (32-byte), P2TR (bc1p/tb1p/bcrt1p 32-byte)
 * - Base58Check: Legacy P2PKH (1/m/n), Nested SegWit P2SH (3/2)
 * - Raw hex scriptPubKey (0014..., 5120..., 76a914...)
 *
 * @param addr Null-terminated address string.
 * @param script Output buffer (min MAX_SCRIPTPUBKEY_LEN bytes).
 * @param script_len Output pointer for script length.
 * @return 0 on success, -1 on invalid address.
 */
int address_to_scriptpubkey(const char *addr, uint8_t *script, size_t *script_len);

/**
 * @brief Parse user configuration string (which may contain up to MAX_USER_ADDRESSES
 *        comma- or semicolon-separated addresses, each with optional worker suffix)
 *        into canonical binary scriptPubKeys.
 */
int parse_user_scriptpubkeys(const char *user,
                             uint8_t scripts_out[][MAX_SCRIPTPUBKEY_LEN],
                             size_t script_lens[],
                             int max_scripts);

/**
 * @brief Decode Bitcoin address string from binary scriptPubKey.
 * Supports P2PKH, P2SH, P2WPKH, P2WSH, P2TR, and OP_RETURN.
 *
 * @param script Binary scriptPubKey bytes.
 * @param script_len Length of script.
 * @param output Output buffer for null-terminated address string.
 * @param output_len Output buffer size (min MAX_ADDRESS_STRING_LEN).
 * @param bech32_hrp Bech32 HRP ("bc", "tb", or "bcrt").
 * @param is_testnet True for testnet/regtest Base58 versions.
 */
void scriptpubkey_to_address(const uint8_t *script, size_t script_len,
                             char *output, size_t output_len,
                             const char *bech32_hrp, bool is_testnet);

/**
 * @brief Build a consensus-serialized transaction output:
 * [8-byte satoshis LE] [CompactSize script_len] [scriptPubKey bytes]
 */
size_t build_coinbase_output(uint8_t *dest, size_t dest_len, uint64_t sats,
                             const uint8_t *script, size_t script_len);

/**
 * @brief Build an OP_RETURN data output:
 * [8-byte 0 sats LE] [CompactSize script_len] [OP_RETURN (0x6a)] [push opcode] [data]
 */
size_t build_op_return_output(uint8_t *dest, size_t dest_len,
                              const uint8_t *data, size_t data_len);

#ifdef __cplusplus
}
#endif

#endif // STRATUM_LOCAL_SCRIPT_BUILDER_H
