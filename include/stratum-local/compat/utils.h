#ifndef STRATUM_LOCAL_COMPAT_UTILS_H
#define STRATUM_LOCAL_COMPAT_UTILS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <ctype.h>
#include <openssl/sha.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void sha256_bin(const uint8_t *data, size_t data_len, uint8_t dest[32]) {
    SHA256(data, data_len, dest);
}

static inline int hex_decode_byte(const char *hex) {
    if (!hex[0] || !hex[1]) return -1;
    char h0 = hex[0], h1 = hex[1];
    int v0 = -1, v1 = -1;
    if (h0 >= '0' && h0 <= '9') v0 = h0 - '0';
    else if (h0 >= 'a' && h0 <= 'f') v0 = h0 - 'a' + 10;
    else if (h0 >= 'A' && h0 <= 'F') v0 = h0 - 'A' + 10;

    if (h1 >= '0' && h1 <= '9') v1 = h1 - '0';
    else if (h1 >= 'a' && h1 <= 'f') v1 = h1 - 'a' + 10;
    else if (h1 >= 'A' && h1 <= 'F') v1 = h1 - 'A' + 10;

    if (v0 < 0 || v1 < 0) return -1;
    return (v0 << 4) | v1;
}

static inline size_t hex2bin(const char *hex, uint8_t *bin, size_t bin_len) {
    if (hex == NULL || bin == NULL) return 0;
    size_t len = 0;
    while (len < bin_len && *hex != '\0') {
        int byte = hex_decode_byte(hex);
        if (byte < 0) return 0;
        bin[len++] = (uint8_t)byte;
        hex += 2;
    }
    return len;
}

static inline size_t bin2hex(const uint8_t *buf, size_t buflen, char *hex, size_t hexlen) {
    static const char hex_table[] = "0123456789abcdef";
    if (hexlen <= buflen * 2) return 0;
    for (size_t i = 0; i < buflen; i++) {
        hex[2 * i] = hex_table[buf[i] >> 4];
        hex[2 * i + 1] = hex_table[buf[i] & 0x0F];
    }
    hex[2 * buflen] = '\0';
    return 2 * buflen;
}

#ifdef __cplusplus
}
#endif

#endif // STRATUM_LOCAL_COMPAT_UTILS_H
