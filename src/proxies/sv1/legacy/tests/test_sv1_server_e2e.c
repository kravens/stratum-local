#include "server_sv1.h"
#include "sv1_codec.h"
#include "session.h"
#include "template_cache.h"
#include "vardiff.h"
#include "merkle.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static void populate_dummy_template(template_cache_t *cache, uint32_t job_id, double upstream_diff)
{
    cached_template_t tmpl = {0};
    tmpl.job_id = job_id;
    tmpl.nbits = 0x1d00ffff;
    tmpl.share_diff = upstream_diff;
    tmpl.ntime = 1231006505;
    tmpl.version = 1;
    tmpl.version_mask = 0x1fffe000;
    tmpl.branch_count = 0; // Empty block
    tmpl.coinbase_version = 2;
    tmpl.bip34_len = (uint8_t)encode_bip34_height(800000, tmpl.bip34_bytes);
    tmpl.max_coinbase_len = ZMQ_MAX_COINBASE_LEN;
    tmpl.max_scriptsig_len = 100;

    uint8_t dummy_payout[22] = {0x00, 0x14};
    memset(dummy_payout + 2, 0xaa, 20);
    tmpl.coinbase_suffix_len = build_coinbase_suffix(dummy_payout, sizeof(dummy_payout),
                                                     312500000, NULL,
                                                     0xfffffffe, 800000,
                                                     tmpl.coinbase_suffix, sizeof(tmpl.coinbase_suffix));

    template_cache_insert(cache, &tmpl);
}

static void read_line(int fd, char *buf, size_t max_len)
{
    size_t idx = 0;
    while (idx < max_len - 1) {
        char c;
        ssize_t n = read(fd, &c, 1);
        if (n <= 0) break;
        buf[idx++] = c;
        if (c == '\n') break;
    }
    buf[idx] = '\0';
}

static void test_sv1_server_flow(void)
{
    printf("Running test_sv1_server_flow...\n");

    template_cache_t cache;
    template_cache_init(&cache, 8);
    populate_dummy_template(&cache, 42, 5000.0);

    session_table_t sessions;
    const uint8_t upstream_pfx[1] = {0x01};
    session_table_init(&sessions, upstream_pfx, 1);

    vardiff_config_t vcfg;
    vardiff_default_config(&vcfg);
    vcfg.min_difficulty = 1.0;

    server_sv1_config_t scfg = {0};
    strncpy(scfg.bind_addr, "127.0.0.1", sizeof(scfg.bind_addr) - 1);
    scfg.port = 13333;
    scfg.default_diff = 10.0;

    server_sv1_t *server = server_sv1_create(&scfg, &sessions, &cache, &vcfg, NULL);
    assert(server != NULL);

    usleep(50000); // 50ms for socket bind

    // 1. Connect simulated ASIC client over TCP
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    assert(sock >= 0);

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(13333);
    inet_pton(AF_INET, "127.0.0.1", &sin.sin_addr);

    int rc = connect(sock, (struct sockaddr *)&sin, sizeof(sin));
    assert(rc == 0);

    char rx[4096];

    // 2. Send mining.subscribe
    const char *sub_req = "{\"id\": 1, \"method\": \"mining.subscribe\", \"params\": [\"cgminer/4.10.0\"]}\n";
    ssize_t n = write(sock, sub_req, strlen(sub_req));
    assert(n == (ssize_t)strlen(sub_req));

    read_line(sock, rx, sizeof(rx));
    assert(strstr(rx, "\"id\":1") != NULL);
    assert(strstr(rx, "\"result\":") != NULL);
    printf("  mining.subscribe response received: %s", rx);

    // 3. Send mining.authorize
    const char *auth_req = "{\"id\": 2, \"method\": \"mining.authorize\", \"params\": [\"worker_rack1_01\", \"x\"]}\n";
    n = write(sock, auth_req, strlen(auth_req));
    assert(n == (ssize_t)strlen(auth_req));

    // Receive auth response
    read_line(sock, rx, sizeof(rx));
    assert(strstr(rx, "\"id\":2") != NULL);
    assert(strstr(rx, "\"result\":true") != NULL);
    printf("  mining.authorize response received: %s", rx);

    // Receive initial mining.set_difficulty
    read_line(sock, rx, sizeof(rx));
    assert(strstr(rx, "\"method\":\"mining.set_difficulty\"") != NULL);
    printf("  mining.set_difficulty received: %s", rx);

    // Receive initial mining.notify
    read_line(sock, rx, sizeof(rx));
    assert(strstr(rx, "\"method\":\"mining.notify\"") != NULL);
    assert(strstr(rx, "\"2a\"") != NULL); // 42 in hex
    printf("  mining.notify received: %s", rx);

    // 4. Submit a share (valid or evaluated against target)
    const char *share_req = "{\"id\": 3, \"method\": \"mining.submit\", \"params\": [\"worker_rack1_01\", \"2a\", \"00000001\", \"496683e9\", \"12345678\"]}\n";
    n = write(sock, share_req, strlen(share_req));
    assert(n == (ssize_t)strlen(share_req));

    read_line(sock, rx, sizeof(rx));
    assert(strstr(rx, "\"id\":3") != NULL);
    printf("  mining.submit response received: %s", rx);

    // 5. Test broadcasting a new template job
    cached_template_t new_tmpl = {0};
    new_tmpl.job_id = 43;
    new_tmpl.nbits = 0x1d00ffff;
    new_tmpl.share_diff = 5000.0;
    new_tmpl.ntime = 1231006600;
    new_tmpl.version = 1;
    new_tmpl.version_mask = 0x1fffe000;
    new_tmpl.coinbase_version = 2;
    new_tmpl.bip34_len = (uint8_t)encode_bip34_height(800001, new_tmpl.bip34_bytes);
    new_tmpl.max_coinbase_len = ZMQ_MAX_COINBASE_LEN;
    new_tmpl.max_scriptsig_len = 100;
    uint8_t dummy_payout2[22] = {0x00, 0x14};
    memset(dummy_payout2 + 2, 0xaa, 20);
    new_tmpl.coinbase_suffix_len = build_coinbase_suffix(dummy_payout2, sizeof(dummy_payout2),
                                                         312500000, NULL,
                                                         0xfffffffe, 800000,
                                                         new_tmpl.coinbase_suffix, sizeof(new_tmpl.coinbase_suffix));
    template_cache_insert(&cache, &new_tmpl);

    server_sv1_broadcast_job(server, &new_tmpl, true);

    read_line(sock, rx, sizeof(rx));
    assert(strstr(rx, "\"method\":\"mining.notify\"") != NULL);
    assert(strstr(rx, "\"2b\"") != NULL); // 43 in hex
    printf("  broadcast mining.notify received: %s", rx);

    // Cleanup
    close(sock);
    server_sv1_destroy(server);
    session_table_destroy(&sessions);
    template_cache_destroy(&cache);

    printf("test_sv1_server_flow PASSED!\n");
}

int main(void)
{
    printf("=== Starting Stratum V1 Server Integration Tests ===\n");
    test_sv1_server_flow();
    printf("=== All Stratum V1 Server Tests Passed! ===\n");
    return 0;
}
