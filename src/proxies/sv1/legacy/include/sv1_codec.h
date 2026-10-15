#ifndef SV1_CODEC_H_
#define SV1_CODEC_H_

#include "template_cache.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define SV1_MAX_PARAMS 8
#define SV1_MAX_PARAM_LEN 1024
#define SV1_MAX_LINE_LEN 4096

typedef enum {
    SV1_METHOD_UNKNOWN = 0,
    SV1_METHOD_SUBSCRIBE,
    SV1_METHOD_AUTHORIZE,
    SV1_METHOD_SUBMIT,
    SV1_METHOD_SUGGEST_DIFFICULTY,
    SV1_METHOD_CONFIGURE
} sv1_method_t;

typedef struct {
    sv1_method_t method;
    int64_t id;
    bool has_id;
    char id_str[64];
    int param_count;
    char params[SV1_MAX_PARAMS][SV1_MAX_PARAM_LEN];
} sv1_request_t;

/* Parse a line of JSON-RPC into an sv1_request_t */
bool sv1_parse_request(const char *line, sv1_request_t *req);

/* Format mining.notify message into out_buf */
size_t sv1_format_notify(const cached_template_t *tmpl, bool clean_jobs, char *out_buf, size_t max_len);

/* Format mining.set_difficulty message into out_buf */
size_t sv1_format_set_difficulty(double diff, char *out_buf, size_t max_len);

/* Format response to mining.subscribe */
size_t sv1_format_subscribe_response(const char *id_str, const uint8_t *extranonce1, size_t extranonce1_len, uint8_t extranonce2_size, char *out_buf, size_t max_len);

/* Format response to mining.authorize */
size_t sv1_format_authorize_response(const char *id_str, bool success, char *out_buf, size_t max_len);

/* Format response to mining.submit */
size_t sv1_format_submit_response(const char *id_str, bool success, int err_code, const char *err_msg, char *out_buf, size_t max_len);

/* Helper to convert binary to hex string (lowercase) */
void sv1_bin2hex(const uint8_t *bin, size_t bin_len, char *hex);

/* Helper to convert hex string to binary */
bool sv1_hex2bin(const char *hex, uint8_t *bin, size_t max_bin_len, size_t *out_bin_len);

/* Splicing: assemble full coinbase transaction from template and miner extranonce2 */
size_t sv1_build_coinbase(const cached_template_t *tmpl,
                          const uint8_t *assigned_prefix, size_t assigned_prefix_len,
                          const uint8_t *extranonce2, size_t extranonce2_len,
                          uint8_t *out_coinbase, size_t max_len);

#endif /* SV1_CODEC_H_ */
