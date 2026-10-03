#include "script_builder.h"
#include "segwit_addr.h"
#include "libbase58.h"
#include "utils.h"

#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <ctype.h>

static bool b58_sha256(void *digest, const void *data, size_t datasz)
{
    sha256_bin(data, datasz, (uint8_t*)digest);
    return true;
}

static void ensure_b58_init(void)
{
    if (b58_sha256_impl == NULL) {
        b58_sha256_impl = b58_sha256;
    }
}

int address_to_scriptpubkey(const char *addr, uint8_t *script, size_t *script_len)
{
    if (!addr || !script || !script_len) {
        return -1;
    }

    // Skip leading whitespace
    while (*addr && isspace((unsigned char)*addr)) {
        addr++;
    }

    size_t addr_len = strlen(addr);
    // Trim trailing whitespace
    while (addr_len > 0 && isspace((unsigned char)addr[addr_len - 1])) {
        addr_len--;
    }

    if (addr_len < 4 || addr_len > 128) {
        return -1;
    }

    // Make local null-terminated copy of trimmed address
    char clean_addr[129];
    memcpy(clean_addr, addr, addr_len);
    clean_addr[addr_len] = '\0';

    // 1. Check for Bech32 / Bech32m addresses (bc1, tb1, bcrt1)
    const char *hrp = NULL;
    if (strncasecmp(clean_addr, "bcrt1", 5) == 0) {
        hrp = "bcrt";
    } else if (strncasecmp(clean_addr, "bc1", 3) == 0) {
        hrp = "bc";
    } else if (strncasecmp(clean_addr, "tb1", 3) == 0) {
        hrp = "tb";
    }

    if (hrp != NULL) {
        int witver = 0;
        uint8_t witprog[40];
        size_t witprog_len = 0;

        if (segwit_addr_decode(&witver, witprog, &witprog_len, hrp, clean_addr) == 1) {
            if (witver == 0 && witprog_len == 20) {
                // P2WPKH: OP_0 PUSH20 <20 bytes>
                script[0] = OP_0;
                script[1] = OP_PUSHDATA_20;
                memcpy(script + 2, witprog, 20);
                *script_len = 22;
                return 0;
            } else if (witver == 0 && witprog_len == 32) {
                // P2WSH: OP_0 PUSH32 <32 bytes>
                script[0] = OP_0;
                script[1] = OP_PUSHDATA_32;
                memcpy(script + 2, witprog, 32);
                *script_len = 34;
                return 0;
            } else if (witver == 1 && witprog_len == 32) {
                // P2TR (Taproot): OP_1 PUSH32 <32 bytes>
                script[0] = OP_1;
                script[1] = OP_PUSHDATA_32;
                memcpy(script + 2, witprog, 32);
                *script_len = 34;
                return 0;
            } else if (witver >= 2 && witver <= 16 && witprog_len >= 2 && witprog_len <= 40) {
                // Future witness versions: OP_N PUSHDATA <prog>
                script[0] = (uint8_t)(0x50 + witver);
                script[1] = (uint8_t)witprog_len;
                memcpy(script + 2, witprog, witprog_len);
                *script_len = 2 + witprog_len;
                return 0;
            }
        }
        return -1;
    }

    // 2. Base58Check addresses (Legacy P2PKH: 1/m/n, P2SH: 3/2)
    ensure_b58_init();

    uint8_t decoded[64];
    size_t decoded_len = sizeof(decoded);

    if (b58tobin(decoded, &decoded_len, clean_addr, addr_len)) {
        if (decoded_len == 25) {
            uint8_t *data = decoded + (sizeof(decoded) - decoded_len);
            int ver = b58check(data, decoded_len, clean_addr, addr_len);
            if (ver >= 0) {
                uint8_t version = data[0];
                if (version == 0x00 || version == 0x6f) {
                    // P2PKH: OP_DUP OP_HASH160 PUSH20 <20 bytes> OP_EQUALVERIFY OP_CHECKSIG
                    script[0] = OP_DUP;
                    script[1] = OP_HASH160;
                    script[2] = OP_PUSHDATA_20;
                    memcpy(script + 3, data + 1, 20);
                    script[23] = OP_EQUALVERIFY;
                    script[24] = OP_CHECKSIG;
                    *script_len = 25;
                    return 0;
                } else if (version == 0x05 || version == 0xc4) {
                    // P2SH: OP_HASH160 PUSH20 <20 bytes> OP_EQUAL
                    script[0] = OP_HASH160;
                    script[1] = OP_PUSHDATA_20;
                    memcpy(script + 2, data + 1, 20);
                    script[22] = OP_EQUAL;
                    *script_len = 23;
                    return 0;
                }
            }
        }
    }

    // 3. Direct Raw Hex scriptPubKey (e.g. 0014..., 5120..., 76a914...)
    if (addr_len >= 44 && addr_len <= 80 && (addr_len % 2 == 0)) {
        bool all_hex = true;
        for (size_t i = 0; i < addr_len; i++) {
            if (!isxdigit((unsigned char)clean_addr[i])) {
                all_hex = false;
                break;
            }
        }
        if (all_hex) {
            size_t raw_len = addr_len / 2;
            if (raw_len <= MAX_SCRIPTPUBKEY_LEN) {
                hex2bin(clean_addr, script, raw_len);
                *script_len = raw_len;
                return 0;
            }
        }
    }

    return -1;
}

int parse_user_scriptpubkeys(const char *user,
                             uint8_t scripts_out[][MAX_SCRIPTPUBKEY_LEN],
                             size_t script_lens[],
                             int max_scripts)
{
    if (!user || !scripts_out || !script_lens || max_scripts <= 0) {
        return 0;
    }

    int count = 0;
    const char *p = user;

    while (*p && count < max_scripts) {
        while (*p && !isalnum((unsigned char)*p)) {
            p++;
        }
        if (!*p) break;

        const char *start = p;
        while (*p && isalnum((unsigned char)*p)) {
            p++;
        }
        size_t seg_len = (size_t)(p - start);

        if (seg_len >= 26 && seg_len <= 90) {
            char candidate[91];
            memcpy(candidate, start, seg_len);
            candidate[seg_len] = '\0';

            uint8_t script_buf[MAX_SCRIPTPUBKEY_LEN];
            size_t slen = 0;
            if (address_to_scriptpubkey(candidate, script_buf, &slen) == 0 && slen > 0) {
                bool dup = false;
                for (int i = 0; i < count; i++) {
                    if (script_lens[i] == slen && memcmp(scripts_out[i], script_buf, slen) == 0) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    memcpy(scripts_out[count], script_buf, slen);
                    script_lens[count] = slen;
                    count++;
                }
            }
        }
    }

    return count;
}

void scriptpubkey_to_address(const uint8_t *script, size_t script_len,
                             char *output, size_t output_len,
                             const char *bech32_hrp, bool is_testnet)
{
    if (!script || script_len == 0 || !output || output_len < 65) {
        if (output && output_len > 0) {
            snprintf(output, output_len, "unknown");
        }
        return;
    }

    ensure_b58_init();

    uint8_t p2pkh_version = is_testnet ? 0x6F : 0x00;
    uint8_t p2sh_version  = is_testnet ? 0xC4 : 0x05;

    // P2PKH: OP_DUP OP_HASH160 <20 bytes> OP_EQUALVERIFY OP_CHECKSIG (25 bytes)
    if (script_len == 25 && script[0] == OP_DUP && script[1] == OP_HASH160 &&
        script[2] == OP_PUSHDATA_20 && script[23] == OP_EQUALVERIFY && script[24] == OP_CHECKSIG) {
        size_t b58sz = output_len;
        if (b58check_enc(output, &b58sz, p2pkh_version, script + 3, 20)) {
            return;
        }
        snprintf(output, output_len, "P2PKH:");
        bin2hex(script + 3, 20, output + 6, output_len - 6);
        return;
    }

    // P2SH: OP_HASH160 <20 bytes> OP_EQUAL (23 bytes)
    if (script_len == 23 && script[0] == OP_HASH160 && script[1] == OP_PUSHDATA_20 && script[22] == OP_EQUAL) {
        size_t b58sz = output_len;
        if (b58check_enc(output, &b58sz, p2sh_version, script + 2, 20)) {
            return;
        }
        snprintf(output, output_len, "P2SH:");
        bin2hex(script + 2, 20, output + 5, output_len - 5);
        return;
    }

    // P2WPKH: OP_0 <20 bytes> (22 bytes)
    if (script_len == 22 && script[0] == OP_0 && script[1] == OP_PUSHDATA_20) {
        if (segwit_addr_encode(output, bech32_hrp ? bech32_hrp : "bc", 0, script + 2, 20)) {
            return;
        }
        snprintf(output, output_len, "P2WPKH:");
        bin2hex(script + 2, 20, output + 7, output_len - 7);
        return;
    }

    // P2WSH: OP_0 <32 bytes> (34 bytes)
    if (script_len == 34 && script[0] == OP_0 && script[1] == OP_PUSHDATA_32) {
        if (segwit_addr_encode(output, bech32_hrp ? bech32_hrp : "bc", 0, script + 2, 32)) {
            return;
        }
        snprintf(output, output_len, "P2WSH:");
        bin2hex(script + 2, 32, output + 6, output_len - 6);
        return;
    }

    // P2TR: OP_1 <32 bytes> (34 bytes)
    if (script_len == 34 && script[0] == OP_1 && script[1] == OP_PUSHDATA_32) {
        if (segwit_addr_encode(output, bech32_hrp ? bech32_hrp : "bc", 1, script + 2, 32)) {
            return;
        }
        snprintf(output, output_len, "P2TR:");
        bin2hex(script + 2, 32, output + 5, output_len - 5);
        return;
    }

    // OP_RETURN: OP_RETURN <data>
    if (script_len > 0 && script[0] == OP_RETURN) {
        snprintf(output, output_len, "OP_RETURN: ");
        size_t offset = 1;
        if (script_len > 1 && script[1] > 0 && script[1] <= 0x4b && (size_t)script[1] + 2 == script_len) {
            offset = 2;
        }
        size_t out_idx = strlen(output);
        for (size_t i = offset; i < script_len && out_idx < output_len - 1; i++) {
            unsigned char c = script[i];
            output[out_idx++] = isprint(c) ? (char)c : '.';
        }
        output[out_idx] = '\0';
        return;
    }

    // Unknown scriptPubKey format
    snprintf(output, output_len, "UNKNOWN:");
    size_t hex_len = script_len < 32 ? script_len : 32;
    bin2hex(script, hex_len, output + 8, output_len - 8);
}

size_t build_coinbase_output(uint8_t *dest, size_t dest_len, uint64_t sats,
                             const uint8_t *script, size_t script_len)
{
    if (!dest || !script || script_len == 0 || script_len > MAX_SCRIPTPUBKEY_LEN) {
        return 0;
    }

    size_t total_len = 8 + 1 + script_len;
    if (dest_len < total_len) {
        return 0;
    }

    dest[0] = (uint8_t)(sats);
    dest[1] = (uint8_t)(sats >> 8);
    dest[2] = (uint8_t)(sats >> 16);
    dest[3] = (uint8_t)(sats >> 24);
    dest[4] = (uint8_t)(sats >> 32);
    dest[5] = (uint8_t)(sats >> 40);
    dest[6] = (uint8_t)(sats >> 48);
    dest[7] = (uint8_t)(sats >> 56);

    dest[8] = (uint8_t)script_len;
    memcpy(dest + 9, script, script_len);

    return total_len;
}

size_t build_op_return_output(uint8_t *dest, size_t dest_len,
                              const uint8_t *data, size_t data_len)
{
    if (!dest || (!data && data_len > 0) || data_len > 80) {
        return 0;
    }

    uint8_t script[85];
    size_t script_len = 0;

    script[0] = OP_RETURN;
    if (data_len <= 75) {
        script[1] = (uint8_t)data_len;
        if (data_len > 0) {
            memcpy(script + 2, data, data_len);
        }
        script_len = 2 + data_len;
    } else {
        script[1] = OP_PUSHDATA1;
        script[2] = (uint8_t)data_len;
        memcpy(script + 3, data, data_len);
        script_len = 3 + data_len;
    }

    return build_coinbase_output(dest, dest_len, 0, script, script_len);
}
