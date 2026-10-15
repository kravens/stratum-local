#include "sv1_codec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

static void test_hex_conversion(void)
{
    printf("Running test_hex_conversion...\n");
    const uint8_t bin[] = {0x00, 0x12, 0xab, 0xcd, 0xef, 0xff};
    char hex[16];
    sv1_bin2hex(bin, sizeof(bin), hex);
    assert(strcmp(hex, "0012abcdefff") == 0);

    uint8_t out[16];
    size_t out_len = 0;
    bool ok = sv1_hex2bin(hex, out, sizeof(out), &out_len);
    assert(ok);
    assert(out_len == sizeof(bin));
    assert(memcmp(bin, out, sizeof(bin)) == 0);
    printf("test_hex_conversion PASSED!\n");
}

static void test_request_parsing(void)
{
    printf("Running test_request_parsing...\n");

    // 1. Subscribe
    const char *line1 = "{\"id\": 1, \"method\": \"mining.subscribe\", \"params\": [\"cgminer/4.10.0\"]}\n";
    sv1_request_t req1;
    bool ok = sv1_parse_request(line1, &req1);
    assert(ok);
    assert(req1.method == SV1_METHOD_SUBSCRIBE);
    assert(req1.has_id);
    assert(req1.id == 1);
    assert(req1.param_count == 1);
    assert(strcmp(req1.params[0], "cgminer/4.10.0") == 0);

    // 2. Authorize
    const char *line2 = "{\"id\":2,\"method\":\"mining.authorize\",\"params\":[\"antminer_1\",\"x\"]}\n";
    sv1_request_t req2;
    ok = sv1_parse_request(line2, &req2);
    assert(ok);
    assert(req2.method == SV1_METHOD_AUTHORIZE);
    assert(req2.id == 2);
    assert(req2.param_count == 2);
    assert(strcmp(req2.params[0], "antminer_1") == 0);
    assert(strcmp(req2.params[1], "x") == 0);

    // 3. Submit
    const char *line3 = "{\"id\": 4, \"method\": \"mining.submit\", \"params\": [\"antminer_1\", \"1a\", \"00000001\", \"64a1b2c3\", \"12345678\"]}\n";
    sv1_request_t req3;
    ok = sv1_parse_request(line3, &req3);
    assert(ok);
    assert(req3.method == SV1_METHOD_SUBMIT);
    assert(req3.id == 4);
    assert(req3.param_count == 5);
    assert(strcmp(req3.params[0], "antminer_1") == 0);
    assert(strcmp(req3.params[1], "1a") == 0);
    assert(strcmp(req3.params[2], "00000001") == 0);
    assert(strcmp(req3.params[3], "64a1b2c3") == 0);
    assert(strcmp(req3.params[4], "12345678") == 0);

    printf("test_request_parsing PASSED!\n");
}

static void test_notify_formatting(void)
{
    printf("Running test_notify_formatting...\n");

    cached_template_t tmpl = {0};
    tmpl.job_id = 0x42;
    memset(tmpl.prev_hash, 0x11, 32);
    tmpl.coinbase_version = 2;
    tmpl.bip34_len = 4;
    memcpy(tmpl.bip34_bytes, "\x01\x02\x03\x04", 4);
    tmpl.coinbase_suffix_len = 4;
    memcpy(tmpl.coinbase_suffix, "\x05\x06\x07\x08", 4);
    tmpl.branch_count = 1;
    memset(tmpl.merkle_branches[0], 0x22, 32);
    tmpl.version = 0x20000000;
    tmpl.nbits = 0x1d00ffff;
    tmpl.ntime = 0x65000000;

    char buf[4096];
    size_t len = sv1_format_notify(&tmpl, true, buf, sizeof(buf));
    assert(len > 0);
    assert(strstr(buf, "\"method\":\"mining.notify\"") != NULL);
    assert(strstr(buf, "\"42\"") != NULL);
    assert(strstr(buf, "\"05060708\"") != NULL);
    assert(strstr(buf, "true") != NULL);

    // Test subscribe response
    uint8_t pfx[4] = {0x01, 0x00, 0x00, 0x05};
    char sub_buf[512];
    size_t slen = sv1_format_subscribe_response("1", pfx, 4, 4, sub_buf, sizeof(sub_buf));
    assert(slen > 0);
    assert(strstr(sub_buf, "\"01000005\"") != NULL);

    printf("  Formatted notify line: %s", buf);
    printf("test_notify_formatting PASSED!\n");
}

int main(void)
{
    printf("=== Starting Stratum V1 Codec Tests ===\n");
    test_hex_conversion();
    test_request_parsing();
    test_notify_formatting();
    printf("=== All Stratum V1 Codec Tests Passed! ===\n");
    return 0;
}
