#include "sv1_codec.h"
#include "merkle.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <arpa/inet.h>

static const char hex_chars[] = "0123456789abcdef";

void sv1_bin2hex(const uint8_t *bin, size_t bin_len, char *hex)
{
    if (!bin || !hex) return;
    for (size_t i = 0; i < bin_len; i++) {
        hex[i * 2]     = hex_chars[(bin[i] >> 4) & 0x0F];
        hex[i * 2 + 1] = hex_chars[bin[i] & 0x0F];
    }
    hex[bin_len * 2] = '\0';
}

static inline int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool sv1_hex2bin(const char *hex, uint8_t *bin, size_t max_bin_len, size_t *out_bin_len)
{
    if (!hex || !bin) return false;
    size_t hex_len = strlen(hex);
    if (hex_len % 2 != 0) return false;
    size_t bin_len = hex_len / 2;
    if (bin_len > max_bin_len) return false;

    for (size_t i = 0; i < bin_len; i++) {
        int hi = hex_val(hex[i * 2]);
        int lo = hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        bin[i] = (uint8_t)((hi << 4) | lo);
    }
    if (out_bin_len) {
        *out_bin_len = bin_len;
    }
    return true;
}

size_t sv1_build_coinbase(const cached_template_t *tmpl,
                          const uint8_t *assigned_prefix, size_t assigned_prefix_len,
                          const uint8_t *extranonce2, size_t extranonce2_len,
                          uint8_t *out_coinbase, size_t max_len)
{
    if (!tmpl || !out_coinbase) return 0;
    return assemble_legacy_coinbase(tmpl->coinbase_version,
                                    tmpl->bip34_bytes, tmpl->bip34_len,
                                    assigned_prefix, (uint8_t)assigned_prefix_len,
                                    extranonce2, (uint8_t)extranonce2_len,
                                    tmpl->coinbase_suffix, tmpl->coinbase_suffix_len,
                                    out_coinbase, max_len);
}

size_t sv1_format_notify(const cached_template_t *tmpl, bool clean_jobs, char *out_buf, size_t max_len)
{
    if (!tmpl || !out_buf || max_len < 256) return 0;

    // 1. Convert prev_hash to Stratum V1 format (8 x bswap32)
    uint8_t prevhash_swap[32];
    for (int i = 0; i < 8; i++) {
        prevhash_swap[i * 4 + 0] = tmpl->prev_hash[i * 4 + 3];
        prevhash_swap[i * 4 + 1] = tmpl->prev_hash[i * 4 + 2];
        prevhash_swap[i * 4 + 2] = tmpl->prev_hash[i * 4 + 1];
        prevhash_swap[i * 4 + 3] = tmpl->prev_hash[i * 4 + 0];
    }
    char prevhash_hex[65];
    sv1_bin2hex(prevhash_swap, 32, prevhash_hex);

    // 2. Synthesize coinb1 (scaffolding 0..40 + scriptSig_len byte 41 + bip34_bytes)
    uint8_t coinb1_bin[64] = {0};
    size_t c1_ofs = 0;
    uint32_t cb_ver = tmpl->coinbase_version ? tmpl->coinbase_version : 2;
    for (int i = 0; i < 4; i++) {
        coinb1_bin[c1_ofs++] = (uint8_t)((cb_ver >> (i * 8)) & 0xff);
    }
    coinb1_bin[c1_ofs++] = 0x01; // vin_count = 1
    memset(coinb1_bin + c1_ofs, 0, 32); // prevout hash = 32 zero bytes
    c1_ofs += 32;
    coinb1_bin[c1_ofs++] = 0xff; // prevout index = 0xffffffff
    coinb1_bin[c1_ofs++] = 0xff;
    coinb1_bin[c1_ofs++] = 0xff;
    coinb1_bin[c1_ofs++] = 0xff;
    // scriptSig length: bip34_len + 4 (extranonce1) + 4 (extranonce2)
    coinb1_bin[c1_ofs++] = (uint8_t)(tmpl->bip34_len + 8);
    if (tmpl->bip34_len > 0) {
        memcpy(coinb1_bin + c1_ofs, tmpl->bip34_bytes, tmpl->bip34_len);
        c1_ofs += tmpl->bip34_len;
    }

    char coinb1_hex[128];
    sv1_bin2hex(coinb1_bin, c1_ofs, coinb1_hex);

    char coinb2_hex[2 * ZMQ_MAX_COINBASE_LEN + 1];
    sv1_bin2hex(tmpl->coinbase_suffix, tmpl->coinbase_suffix_len, coinb2_hex);

    // 3. Format Merkle branch array
    char merkle_json[ZMQ_MAX_MERKLE_BRANCHES * 68 + 16];
    size_t m_ofs = 0;
    merkle_json[m_ofs++] = '[';
    for (uint8_t i = 0; i < tmpl->branch_count; i++) {
        char branch_hex[65];
        sv1_bin2hex(tmpl->merkle_branches[i], 32, branch_hex);
        if (i > 0) merkle_json[m_ofs++] = ',';
        merkle_json[m_ofs++] = '"';
        memcpy(merkle_json + m_ofs, branch_hex, 64);
        m_ofs += 64;
        merkle_json[m_ofs++] = '"';
    }
    merkle_json[m_ofs++] = ']';
    merkle_json[m_ofs] = '\0';

    // 4. Format line
    int written = snprintf(out_buf, max_len,
        "{\"id\":null,\"method\":\"mining.notify\",\"params\":[\"%x\",\"%s\",\"%s\",\"%s\",%s,\"%08x\",\"%08x\",\"%08x\",%s]}\n",
        tmpl->job_id,
        prevhash_hex,
        coinb1_hex,
        coinb2_hex,
        merkle_json,
        tmpl->version,
        tmpl->nbits,
        tmpl->ntime,
        clean_jobs ? "true" : "false"
    );

    return (written > 0 && (size_t)written < max_len) ? (size_t)written : 0;
}

size_t sv1_format_set_difficulty(double diff, char *out_buf, size_t max_len)
{
    if (!out_buf || max_len < 64) return 0;
    int written = snprintf(out_buf, max_len,
        "{\"id\":null,\"method\":\"mining.set_difficulty\",\"params\":[%.8g]}\n",
        diff);
    return (written > 0 && (size_t)written < max_len) ? (size_t)written : 0;
}

size_t sv1_format_subscribe_response(const char *id_str, const uint8_t *extranonce1, size_t extranonce1_len, uint8_t extranonce2_size, char *out_buf, size_t max_len)
{
    if (!out_buf || max_len < 128) return 0;
    char en1_hex[ZMQ_MAX_SCRIPTSIG_LEN * 2 + 1] = {0};
    if (extranonce1 && extranonce1_len > 0) {
        sv1_bin2hex(extranonce1, extranonce1_len, en1_hex);
    } else {
        snprintf(en1_hex, sizeof(en1_hex), "00000000");
    }

    int written = snprintf(out_buf, max_len,
        "{\"id\":%s,\"result\":[[[\"mining.set_difficulty\",\"01\"],[\"mining.notify\",\"01\"]],\"%s\",%u],\"error\":null}\n",
        (id_str && id_str[0]) ? id_str : "null",
        en1_hex,
        extranonce2_size
    );
    return (written > 0 && (size_t)written < max_len) ? (size_t)written : 0;
}

size_t sv1_format_authorize_response(const char *id_str, bool success, char *out_buf, size_t max_len)
{
    if (!out_buf || max_len < 64) return 0;
    int written = snprintf(out_buf, max_len,
        "{\"id\":%s,\"result\":%s,\"error\":null}\n",
        (id_str && id_str[0]) ? id_str : "null",
        success ? "true" : "false"
    );
    return (written > 0 && (size_t)written < max_len) ? (size_t)written : 0;
}

size_t sv1_format_submit_response(const char *id_str, bool success, int err_code, const char *err_msg, char *out_buf, size_t max_len)
{
    if (!out_buf || max_len < 128) return 0;
    int written;
    if (success) {
        written = snprintf(out_buf, max_len,
            "{\"id\":%s,\"result\":true,\"error\":null}\n",
            (id_str && id_str[0]) ? id_str : "null"
        );
    } else {
        written = snprintf(out_buf, max_len,
            "{\"id\":%s,\"result\":false,\"error\":[%d,\"%s\",null]}\n",
            (id_str && id_str[0]) ? id_str : "null",
            err_code,
            err_msg ? err_msg : "Rejected"
        );
    }
    return (written > 0 && (size_t)written < max_len) ? (size_t)written : 0;
}

/* Fast helper to find a JSON string value by key */
static const char *find_json_key(const char *json, const char *key)
{
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *pos = strstr(json, needle);
    if (!pos) return NULL;
    pos += strlen(needle);
    while (*pos && (*pos == ' ' || *pos == '\t' || *pos == ':')) pos++;
    return pos;
}

bool sv1_parse_request(const char *line, sv1_request_t *req)
{
    if (!line || !req) return false;
    memset(req, 0, sizeof(*req));

    // 1. Extract "id"
    const char *id_pos = find_json_key(line, "id");
    if (id_pos) {
        req->has_id = true;
        size_t idx = 0;
        if (*id_pos == '"') {
            id_pos++;
            while (*id_pos && *id_pos != '"' && idx < sizeof(req->id_str) - 1) {
                req->id_str[idx++] = *id_pos++;
            }
        } else {
            while (*id_pos && *id_pos != ',' && *id_pos != '}' && !isspace((unsigned char)*id_pos) && idx < sizeof(req->id_str) - 1) {
                req->id_str[idx++] = *id_pos++;
            }
        }
        req->id_str[idx] = '\0';
        if (strcmp(req->id_str, "null") != 0) {
            req->id = atoll(req->id_str);
        } else {
            req->has_id = false;
        }
    }

    // 2. Extract "method"
    const char *method_pos = find_json_key(line, "method");
    if (!method_pos || *method_pos != '"') return false;
    method_pos++;
    char method_buf[64] = {0};
    size_t m_idx = 0;
    while (*method_pos && *method_pos != '"' && m_idx < sizeof(method_buf) - 1) {
        method_buf[m_idx++] = *method_pos++;
    }
    method_buf[m_idx] = '\0';

    if (strcmp(method_buf, "mining.subscribe") == 0) {
        req->method = SV1_METHOD_SUBSCRIBE;
    } else if (strcmp(method_buf, "mining.authorize") == 0) {
        req->method = SV1_METHOD_AUTHORIZE;
    } else if (strcmp(method_buf, "mining.submit") == 0) {
        req->method = SV1_METHOD_SUBMIT;
    } else if (strcmp(method_buf, "mining.suggest_difficulty") == 0) {
        req->method = SV1_METHOD_SUGGEST_DIFFICULTY;
    } else if (strcmp(method_buf, "mining.configure") == 0) {
        req->method = SV1_METHOD_CONFIGURE;
    } else {
        req->method = SV1_METHOD_UNKNOWN;
    }

    // 3. Extract "params": [...]
    const char *params_pos = find_json_key(line, "params");
    if (params_pos && *params_pos == '[') {
        params_pos++;
        while (*params_pos && *params_pos != ']' && req->param_count < SV1_MAX_PARAMS) {
            while (*params_pos && (isspace((unsigned char)*params_pos) || *params_pos == ',')) {
                params_pos++;
            }
            if (*params_pos == ']' || *params_pos == '\0') break;

            size_t p_idx = 0;
            if (*params_pos == '"') {
                params_pos++;
                while (*params_pos && *params_pos != '"' && p_idx < SV1_MAX_PARAM_LEN - 1) {
                    if (*params_pos == '\\' && *(params_pos + 1)) params_pos++;
                    req->params[req->param_count][p_idx++] = *params_pos++;
                }
                if (*params_pos == '"') params_pos++;
            } else if (*params_pos == '[') {
                // Nested array (e.g. version-rolling configuration)
                int bracket_depth = 1;
                req->params[req->param_count][p_idx++] = *params_pos++;
                while (*params_pos && bracket_depth > 0 && p_idx < SV1_MAX_PARAM_LEN - 1) {
                    if (*params_pos == '[') bracket_depth++;
                    else if (*params_pos == ']') bracket_depth--;
                    req->params[req->param_count][p_idx++] = *params_pos++;
                }
            } else if (*params_pos == '{') {
                // Nested object
                int brace_depth = 1;
                req->params[req->param_count][p_idx++] = *params_pos++;
                while (*params_pos && brace_depth > 0 && p_idx < SV1_MAX_PARAM_LEN - 1) {
                    if (*params_pos == '{') brace_depth++;
                    else if (*params_pos == '}') brace_depth--;
                    req->params[req->param_count][p_idx++] = *params_pos++;
                }
            } else {
                // Primitive (number / bool / null)
                while (*params_pos && *params_pos != ',' && *params_pos != ']' && !isspace((unsigned char)*params_pos) && p_idx < SV1_MAX_PARAM_LEN - 1) {
                    req->params[req->param_count][p_idx++] = *params_pos++;
                }
            }
            req->params[req->param_count][p_idx] = '\0';
            req->param_count++;
        }
    }

    return true;
}
