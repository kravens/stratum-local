#include "server_zmq.h"
#include "session.h"
#include "template_cache.h"
#include "vardiff.h"
#include "merkle.h"
#include <zmq.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>

static void populate_dummy_template(template_cache_t *cache, uint32_t job_id, double upstream_diff)
{
    cached_template_t tmpl = {0};
    tmpl.job_id = job_id;
    tmpl.nbits = 0x1d00ffff;
    tmpl.share_diff = upstream_diff; // e.g. Upstream pool diff 1000.0
    tmpl.ntime = 1231006505;
    tmpl.version = 1;
    tmpl.version_mask = 0x1fffe000;
    tmpl.branch_count = 0; // Empty block / spy mining
    tmpl.coinbase_version = 2;
    tmpl.bip34_len = (uint8_t)encode_bip34_height(800000, tmpl.bip34_bytes);
    tmpl.max_coinbase_len = ZMQ_MAX_COINBASE_LEN;
    tmpl.max_scriptsig_len = 100;

    uint8_t dummy_payout[22] = {0x00, 0x14}; // P2WPKH dummy
    memset(dummy_payout + 2, 0xaa, 20);
    tmpl.coinbase_suffix_len = build_coinbase_suffix(dummy_payout, sizeof(dummy_payout),
                                                     312500000, NULL,
                                                     0xfffffffe, 800000,
                                                     tmpl.coinbase_suffix, sizeof(tmpl.coinbase_suffix));

    template_cache_insert(cache, &tmpl);
}

static void test_proxy_e2e_flow(void)
{
    printf("Running test_proxy_e2e_flow...\n");

    void *ctx = zmq_ctx_new();
    assert(ctx != NULL);

    template_cache_t cache;
    template_cache_init(&cache, 8);
    populate_dummy_template(&cache, 101, 5000.0); // Upstream diff 5,000.0

    session_table_t sessions;
    const uint8_t upstream_pfx[1] = {0x01};
    session_table_init(&sessions, upstream_pfx, 1);

    vardiff_config_t vcfg;
    vardiff_default_config(&vcfg);
    vcfg.min_difficulty = 10.0;

    server_zmq_config_t scfg = {0};
    strncpy(scfg.bind_addr, "127.0.0.1", sizeof(scfg.bind_addr) - 1);
    scfg.port = 15555;
    scfg.pub_port = 0; // Single port mode

    server_zmq_t *server = server_zmq_create(&scfg, ctx, &sessions, &cache, &vcfg, NULL);
    assert(server != NULL);

    usleep(50000); // 50ms for socket bind

    // 1. Connect simulated miner client using DEALER socket
    void *client = zmq_socket(ctx, ZMQ_DEALER);
    assert(client != NULL);
    int linger = 0;
    zmq_setsockopt(client, ZMQ_LINGER, &linger, sizeof(linger));
    int rc = zmq_connect(client, "tcp://127.0.0.1:15555");
    assert(rc == 0);

    // 2. Send Message 0x01 (Registration) with nominal hashrate corresponding to diff 50.0 at 15s target
    zmq_register_packet_t reg = {0};
    reg.topic = ZMQ_TOPIC_REGISTER;
    reg.protocol_version = ZMQ_PROTOCOL_VERSION;
    reg.nominal_hashrate = (uint64_t)(50.0 * 4294967296.0 / 15.0);
    strncpy(reg.user_identity, "worker_farm_01", sizeof(reg.user_identity) - 1);
    rc = zmq_send(client, &reg, sizeof(reg), 0);
    assert(rc == (int)sizeof(reg));

    // 3. Receive Registration ACK (Message 0x02)
    uint8_t rx_buf[sizeof(zmq_job_packet_t)];
    int bytes = zmq_recv(client, rx_buf, sizeof(rx_buf), 0);
    assert(bytes >= (int)sizeof(zmq_register_ack_packet_t));
    const zmq_register_ack_packet_t *ack = (const zmq_register_ack_packet_t *)rx_buf;
    assert(ack->topic == ZMQ_TOPIC_REGISTER_ACK);
    assert(ack->status == ZMQ_REG_ACCEPTED);
    assert(ack->protocol_version == ZMQ_PROTOCOL_VERSION);
    assert(ack->assigned_prefix_len > 0);
    uint8_t my_prefix[ZMQ_MAX_SCRIPTSIG_LEN];
    uint8_t my_prefix_len = ack->assigned_prefix_len;
    memcpy(my_prefix, ack->assigned_prefix, my_prefix_len);
    printf("  Registration ACK received! Assigned prefix len: %u\n", my_prefix_len);

    // 4. Receive Target (Message 0x06) immediately following registration
    bytes = zmq_recv(client, rx_buf, sizeof(rx_buf), 0);
    assert(bytes == (int)sizeof(zmq_target_packet_t));
    const zmq_target_packet_t *tgt = (const zmq_target_packet_t *)rx_buf;
    assert(tgt->topic == ZMQ_TOPIC_TARGET);
    double assigned_diff = target_to_difficulty(tgt->share_target);
    assert(assigned_diff >= 49.9 && assigned_diff <= 50.1);
    printf("  Initial Target 0x06 received! Assigned diff: %.1f\n", assigned_diff);

    // 5. Verify immediate delivery of Job 0x03
    bytes = zmq_recv(client, rx_buf, sizeof(rx_buf), 0);
    assert(bytes >= (int)ZMQ_JOB_HEADER_SIZE);
    const zmq_job_packet_t *job = (const zmq_job_packet_t *)rx_buf;
    assert(job->topic == ZMQ_TOPIC_JOB);
    assert(job->job_id == 101);
    printf("  Immediate Job 0x03 received! Job ID: %u\n", job->job_id);

    // 6. Build and submit a share (Message 0x04)
    uint8_t full_cb[512];
    uint8_t miner_tail[4] = {0x00, 0x00, 0x00, 0x01};
    size_t full_cb_len = assemble_legacy_coinbase(job->coinbase_version,
                                                 job->bip34_bytes, job->bip34_len,
                                                 my_prefix, my_prefix_len,
                                                 miner_tail, sizeof(miner_tail),
                                                 job->coinbase_suffix, job->coinbase_suffix_len,
                                                 full_cb, sizeof(full_cb));
    assert(full_cb_len > 0);

    size_t submit_size = ZMQ_SUBMIT_WIRE_SIZE(full_cb_len);
    zmq_submit_packet_t *sub = calloc(1, submit_size);
    assert(sub != NULL);
    sub->topic = ZMQ_TOPIC_SUBMIT;
    sub->job_id = job->job_id;
    sub->nonce = 0x12345678;
    sub->ntime = job->ntime;
    sub->version = job->version;
    sub->coinbase_len = full_cb_len;
    memcpy(sub->coinbase_tx, full_cb, full_cb_len);

    rc = zmq_send(client, sub, submit_size, 0);
    assert(rc == (int)submit_size);
    free(sub);

    // 7. Receive Share ACK (Message 0x05)
    bytes = zmq_recv(client, rx_buf, sizeof(rx_buf), 0);
    assert(bytes == (int)sizeof(zmq_share_ack_packet_t));
    const zmq_share_ack_packet_t *sack = (const zmq_share_ack_packet_t *)rx_buf;
    assert(sack->topic == ZMQ_TOPIC_ACK);
    assert(sack->job_id == 101);
    // Nonce 0x12345678 will be evaluated against local diff 50.0 (status will be accepted or low diff depending on hash)
    printf("  Share ACK received! Job: %u, Status: %u\n", sack->job_id, sack->status);

    // Cleanup
    zmq_close(client);
    server_zmq_destroy(server);
    session_table_destroy(&sessions);
    template_cache_destroy(&cache);
    zmq_ctx_term(ctx);

    printf("test_proxy_e2e_flow PASSED!\n");
}

int main(void)
{
    printf("=== Starting Proxy End-to-End Tests ===\n");
    test_proxy_e2e_flow();
    printf("=== All Proxy End-to-End Tests Passed! ===\n");
    return 0;
}
