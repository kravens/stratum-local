#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <math.h>

static void test_defaults(void)
{
    proxy_config_t cfg;
    config_set_defaults(&cfg);

    assert(strcmp(cfg.listen_zmq_unicast, "tcp://0.0.0.0:5555") == 0);
    assert(strcmp(cfg.listen_stratum_v1, "0.0.0.0:3333") == 0);
    assert(cfg.metrics_port == 9100);
    assert(fabs(cfg.vardiff.target_share_time_sec - 15.0) < 1e-6);
    assert(fabs(cfg.vardiff.min_difficulty - 16384.0) < 1e-6);
    assert(fabs(cfg.vardiff.max_difficulty - 16777216.0) < 1e-6);
    assert(fabs(cfg.vardiff.retarget_interval_sec - 30.0) < 1e-6);
    assert(cfg.tenant_count == 0);

    printf("[PASS] test_defaults\n");
}

static void test_helpers(void)
{
    char addr[64];
    uint16_t port = 0;

    assert(parse_endpoint("0.0.0.0:3333", addr, sizeof(addr), &port));
    assert(strcmp(addr, "0.0.0.0") == 0);
    assert(port == 3333);

    assert(parse_endpoint("tcp://127.0.0.1:5555", addr, sizeof(addr), &port));
    assert(strcmp(addr, "127.0.0.1") == 0);
    assert(port == 5555);

    assert(parse_endpoint("8332", addr, sizeof(addr), &port));
    assert(strcmp(addr, "0.0.0.0") == 0);
    assert(port == 8332);

    assert(parse_endpoint(":4444", addr, sizeof(addr), &port));
    assert(strcmp(addr, "0.0.0.0") == 0);
    assert(port == 4444);

    char norm[128];
    normalize_upstream_url("zmq://127.0.0.1:28334", norm, sizeof(norm));
    assert(strcmp(norm, "tcp://127.0.0.1:28334") == 0);

    normalize_upstream_url("tcp://10.0.0.1:5555", norm, sizeof(norm));
    assert(strcmp(norm, "tcp://10.0.0.1:5555") == 0);

    normalize_upstream_url("10.0.0.2:5555", norm, sizeof(norm));
    assert(strcmp(norm, "tcp://10.0.0.2:5555") == 0);

    printf("[PASS] test_helpers\n");
}

static void test_ini_loading(void)
{
    proxy_config_t cfg;
    bool ok = config_load("config/proxy.conf.example", &cfg);
    assert(ok);

    assert(strcmp(cfg.upstream_submit, "ipc:///run/bitcoind/submitsolution.ipc") == 0);
    assert(strcmp(cfg.upstream_job, "ipc:///run/bitcoind/pubminingjob.ipc") == 0);
    assert(strcmp(cfg.upstream_identity, "stratum_zmq_proxy") == 0);

    assert(strcmp(cfg.listen_zmq_unicast, "tcp://0.0.0.0:5555") == 0);
    assert(strcmp(cfg.listen_zmq_pub, "tcp://0.0.0.0:5556") == 0);
    assert(strcmp(cfg.listen_stratum_v1, "0.0.0.0:3333") == 0);
    assert(cfg.metrics_port == 9100);

    assert(fabs(cfg.vardiff.target_share_time_sec - 15.0) < 1e-6);
    assert(fabs(cfg.vardiff.min_difficulty - 16384.0) < 1e-6);
    assert(fabs(cfg.vardiff.max_difficulty - 16777216.0) < 1e-6);
    assert(fabs(cfg.vardiff.retarget_interval_sec - 30.0) < 1e-6);

    assert(cfg.tenant_count == 2);

    // Tenant 1
    assert(strcmp(cfg.tenants[0].name, "local_node") == 0);
    assert(cfg.tenants[0].routing_port_zmq == 5555);
    assert(cfg.tenants[0].routing_port_sv1 == 3333);
    assert(strcmp(cfg.tenants[0].upstream_primary, "tcp://127.0.0.1:28334") == 0);
    assert(cfg.tenants[0].upstream_backup[0] == '\0');

    // Tenant 2
    assert(strcmp(cfg.tenants[1].name, "tenant_remote_pool") == 0);
    assert(cfg.tenants[1].routing_port_zmq == 5557);
    assert(cfg.tenants[1].routing_port_sv1 == 3334);
    assert(strcmp(cfg.tenants[1].worker_prefix_match, "clientA.*") == 0);
    assert(strcmp(cfg.tenants[1].upstream_primary, "tcp://pool-a.mining.internal:28334") == 0);
    assert(strcmp(cfg.tenants[1].upstream_backup, "tcp://pool-b.mining.internal:28334") == 0);

    printf("[PASS] test_ini_loading\n");
}

int main(void)
{
    printf("========================================\n");
    printf("Running INI Configuration Unit Tests\n");
    printf("========================================\n");

    test_defaults();
    test_helpers();
    test_ini_loading();

    printf("========================================\n");
    printf("All INI configuration tests passed!\n");
    printf("========================================\n");
    return 0;
}
