#include "config.h"
#include "zmq_protocol.h"
#include "template_cache.h"
#include "session.h"
#include "vardiff.h"
#include "server_sv1.h"
#include "server_zmq.h"
#include "driver_zmq.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <getopt.h>
#include <zmq.h>

static volatile bool g_running = true;

static void handle_signal(int sig)
{
    (void)sig;
    g_running = false;
}

typedef struct {
    template_cache_t cache;
    session_table_t sessions;
    server_sv1_t *server_sv1;
    server_zmq_t *server_zmq;
    upstream_zmq_t *upstream;
} proxy_app_t;

static void on_upstream_job(const zmq_job_packet_t *job, size_t job_size, void *user_data)
{
    proxy_app_t *app = (proxy_app_t *)user_data;
    if (!app || !job) return;
    if (job_size < ZMQ_JOB_HEADER_SIZE) return;
    if (job->coinbase_suffix_len > ZMQ_MAX_COINBASE_LEN) return;
    if (job_size < ZMQ_JOB_WIRE_SIZE(job->coinbase_suffix_len)) return;
    if (job->bip34_len > ZMQ_MAX_BIP34_LEN) return;
    if (job->branch_count > ZMQ_MAX_MERKLE_BRANCHES) return;

    cached_template_t tmpl = {0};
    tmpl.job_id = job->job_id;
    memcpy(tmpl.prev_hash, job->prev_hash, 32);
    tmpl.nbits = job->nbits;
    tmpl.share_diff = (app->upstream && app->upstream->target_diff > 0.0) ? app->upstream->target_diff : 1.0;
    tmpl.ntime = job->ntime;
    tmpl.version = job->version;
    tmpl.version_mask = job->version_mask;
    tmpl.branch_count = job->branch_count;
    memcpy(tmpl.merkle_branches, job->merkle_branches, sizeof(tmpl.merkle_branches));
    tmpl.coinbase_version = job->coinbase_version;
    tmpl.max_coinbase_len = job->max_coinbase_len;
    tmpl.coinbase_suffix_len = job->coinbase_suffix_len;
    memcpy(tmpl.coinbase_suffix, job->coinbase_suffix, job->coinbase_suffix_len);
    tmpl.max_scriptsig_len = 100;
    tmpl.bip34_len = job->bip34_len;
    memcpy(tmpl.bip34_bytes, job->bip34_bytes, job->bip34_len);
    tmpl.created_at = time(NULL);

    template_cache_insert(&app->cache, &tmpl);

    if (app->server_sv1) {
        server_sv1_broadcast_job(app->server_sv1, &tmpl, job->clean_jobs != 0);
    }
    if (app->server_zmq) {
        server_zmq_broadcast_job(app->server_zmq, job, job_size, job->clean_jobs != 0);
    }
}

static void on_upstream_ack(const zmq_share_ack_packet_t *ack, void *user_data)
{
    (void)user_data;
    if (!ack) return;

    if (ack->status == ZMQ_ACK_ACCEPTED) {
        printf("[UPSTREAM] Share/Block ACCEPTED by upstream (job %u, nonce %08x)\n", ack->job_id, ack->nonce);
    } else {
        printf("[UPSTREAM] Share REJECTED by upstream (job %u, nonce %08x, status %u)\n", ack->job_id, ack->nonce, ack->status);
    }
}

static void on_upstream_reg_ack(const zmq_register_ack_packet_t *ack, void *user_data)
{
    proxy_app_t *app = (proxy_app_t *)user_data;
    if (!app || !ack) return;

    printf("[UPSTREAM] Registered successfully with prefix len %u\n", ack->assigned_prefix_len);
    session_table_set_base(&app->sessions, ack->assigned_prefix, ack->assigned_prefix_len);
}

static void print_usage(const char *prog)
{
    printf("stratum-zmq-proxy - High-performance mining proxy & SV1 gateway\n");
    printf("Usage: %s [options]\n\n", prog);
    printf("Options:\n");
    printf("  -c, --config=<path>          Path to configuration file (default: config/proxy.conf)\n");
    printf("  --upstream-submit=<url>      Upstream ROUTER/DEALER submit endpoint (e.g. ipc:///run/bitcoind/submit.ipc)\n");
    printf("  --upstream-job=<url>         Upstream PUB/SUB job endpoint (e.g. ipc:///run/bitcoind/pub.ipc)\n");
    printf("  -u, --upstream=<url>         Upstream endpoint shortcut (e.g. tcp://127.0.0.1:16555)\n");
    printf("  -z, --zmq-port=<port>        Downstream Stratum-ZMQ ROUTER port (default: 5555)\n");
    printf("  -B, --pub-port=<port>        Downstream Stratum-ZMQ PUB broadcast port (default: zmq-port + 1)\n");
    printf("  --router-endpoint=<url>      Explicit downstream ROUTER endpoint (e.g. ipc:///run/proxy/router.ipc)\n");
    printf("  --pub-endpoint=<url>         Explicit downstream PUB/multicast endpoint (e.g. epgm://... or ipc://...)\n");
    printf("  -m, --multicast=<url>        Alias for --pub-endpoint\n");
    printf("  -s, --sv1-port=<port>        Override Stratum V1 TCP listening port (default: 3333)\n");
    printf("  -d, --diff=<diff>            Default initial difficulty for miners\n");
    printf("  -h, --help                   Display this help message\n");
}

int main(int argc, char **argv)
{
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    const char *config_path = NULL;
    uint16_t cli_sv1_port = 0;
    uint16_t cli_zmq_port = 0;
    uint16_t cli_pub_port = 0;
    char cli_upstream[256] = {0};
    char cli_upstream_submit[256] = {0};
    char cli_upstream_job[256] = {0};
    char cli_router_endpoint[256] = {0};
    char cli_pub_endpoint[256] = {0};
    double cli_diff = 0.0;

    static struct option long_options[] = {
        {"config",           required_argument, 0, 'c'},
        {"sv1-port",         required_argument, 0, 's'},
        {"zmq-port",         required_argument, 0, 'z'},
        {"pub-port",         required_argument, 0, 'B'},
        {"upstream",         required_argument, 0, 'u'},
        {"upstream-submit",  required_argument, 0, 1001},
        {"upstream-job",     required_argument, 0, 1002},
        {"router-endpoint",  required_argument, 0, 1003},
        {"pub-endpoint",     required_argument, 0, 1004},
        {"multicast",        required_argument, 0, 'm'},
        {"diff",             required_argument, 0, 'd'},
        {"help",             no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int opt;
    int opt_idx = 0;
    while ((opt = getopt_long(argc, argv, "c:s:z:B:u:m:d:h", long_options, &opt_idx)) != -1) {
        switch (opt) {
            case 'c': config_path = optarg; break;
            case 's': cli_sv1_port = (uint16_t)atoi(optarg); break;
            case 'z': cli_zmq_port = (uint16_t)atoi(optarg); break;
            case 'B': cli_pub_port = (uint16_t)atoi(optarg); break;
            case 'u': normalize_upstream_url(optarg, cli_upstream, sizeof(cli_upstream)); break;
            case 1001: normalize_upstream_url(optarg, cli_upstream_submit, sizeof(cli_upstream_submit)); break;
            case 1002: normalize_upstream_url(optarg, cli_upstream_job, sizeof(cli_upstream_job)); break;
            case 1003: snprintf(cli_router_endpoint, sizeof(cli_router_endpoint), "%s", optarg); break;
            case 1004:
            case 'm': snprintf(cli_pub_endpoint, sizeof(cli_pub_endpoint), "%s", optarg); break;
            case 'd': cli_diff = atof(optarg); break;
            case 'h':
            default:
                print_usage(argv[0]);
                return (opt == 'h') ? 0 : 1;
        }
    }

    proxy_config_t cfg;
    config_set_defaults(&cfg);

    const char *resolved_config = NULL;
    if (config_path && access(config_path, R_OK) == 0) {
        resolved_config = config_path;
    } else if (access("config/proxy.conf", R_OK) == 0) {
        resolved_config = "config/proxy.conf";
    } else if (access("config/proxy.conf.example", R_OK) == 0) {
        resolved_config = "config/proxy.conf.example";
    } else if (access("config/proxy.toml", R_OK) == 0) {
        resolved_config = "config/proxy.toml";
    } else if (access("config/proxy.toml.example", R_OK) == 0) {
        resolved_config = "config/proxy.toml.example";
    }

    if (resolved_config) {
        if (!config_load(resolved_config, &cfg)) {
            fprintf(stderr, "Warning: Failed to parse configuration file '%s'. Using defaults.\n", resolved_config);
        } else {
            printf("Loaded configuration from: %s\n", resolved_config);
        }
    } else {
        printf("No configuration file found. Running with internal defaults.\n");
    }

    if (cli_sv1_port > 0) {
        snprintf(cfg.listen_stratum_v1, sizeof(cfg.listen_stratum_v1), "0.0.0.0:%u", cli_sv1_port);
    }
    if (cli_zmq_port > 0) {
        snprintf(cfg.listen_zmq_unicast, sizeof(cfg.listen_zmq_unicast), "tcp://0.0.0.0:%u", cli_zmq_port);
    }
    if (cli_pub_port > 0) {
        cfg.listen_zmq_pub_port = cli_pub_port;
    }
    if (cli_router_endpoint[0]) {
        snprintf(cfg.listen_zmq_router, sizeof(cfg.listen_zmq_router), "%s", cli_router_endpoint);
    }
    if (cli_pub_endpoint[0]) {
        snprintf(cfg.listen_zmq_pub, sizeof(cfg.listen_zmq_pub), "%s", cli_pub_endpoint);
    }
    if (cli_upstream_submit[0]) {
        snprintf(cfg.upstream_submit, sizeof(cfg.upstream_submit), "%s", cli_upstream_submit);
    }
    if (cli_upstream_job[0]) {
        snprintf(cfg.upstream_job, sizeof(cfg.upstream_job), "%s", cli_upstream_job);
    }
    if (cli_diff > 0.0) {
        cfg.vardiff.min_difficulty = cli_diff;
    }

    char submit_url[256] = {0};
    char job_url[256] = {0};

    if (cfg.upstream_submit[0]) {
        snprintf(submit_url, sizeof(submit_url), "%s", cfg.upstream_submit);
    }
    if (cfg.upstream_job[0]) {
        snprintf(job_url, sizeof(job_url), "%s", cfg.upstream_job);
    }

    if (cli_upstream[0]) {
        if (!submit_url[0]) snprintf(submit_url, sizeof(submit_url), "%s", cli_upstream);
        if (!job_url[0]) snprintf(job_url, sizeof(job_url), "%s", cli_upstream);
    } else if (!submit_url[0] && cfg.tenant_count > 0 && cfg.tenants[0].upstream_primary[0]) {
        snprintf(submit_url, sizeof(submit_url), "%s", cfg.tenants[0].upstream_primary);
        if (!job_url[0]) snprintf(job_url, sizeof(job_url), "%s", cfg.tenants[0].upstream_primary);
    } else if (!submit_url[0]) {
        snprintf(submit_url, sizeof(submit_url), "tcp://127.0.0.1:16555");
    }

    if (!job_url[0]) {
        if (strncmp(submit_url, "tcp://", 6) == 0) {
            char host[128]; uint16_t port = 0;
            if (parse_endpoint(submit_url, host, sizeof(host), &port) && port > 0) {
                snprintf(job_url, sizeof(job_url), "tcp://%s:%u", host, port + 1);
            } else {
                snprintf(job_url, sizeof(job_url), "%s", submit_url);
            }
        } else {
            snprintf(job_url, sizeof(job_url), "%s", submit_url);
        }
    }

    server_zmq_config_t s_zmq_cfg = {0};
    char downstream_desc[256] = {0};
    if (cfg.listen_zmq_router[0]) {
        snprintf(s_zmq_cfg.router_endpoint, sizeof(s_zmq_cfg.router_endpoint), "%s", cfg.listen_zmq_router);
        snprintf(downstream_desc, sizeof(downstream_desc), "%s", cfg.listen_zmq_router);
    } else {
        char zmq_addr[64] = "0.0.0.0";
        uint16_t zmq_port = 5555;
        if (cfg.listen_zmq_unicast[0]) {
            parse_endpoint(cfg.listen_zmq_unicast, zmq_addr, sizeof(zmq_addr), &zmq_port);
        }
        snprintf(s_zmq_cfg.bind_addr, sizeof(s_zmq_cfg.bind_addr), "%s", zmq_addr);
        s_zmq_cfg.port = zmq_port;
        snprintf(downstream_desc, sizeof(downstream_desc), "%s:%u", zmq_addr, zmq_port);
    }

    char pub_desc[256] = {0};
    if (cfg.listen_zmq_pub[0]) {
        snprintf(s_zmq_cfg.pub_endpoint, sizeof(s_zmq_cfg.pub_endpoint), "%s", cfg.listen_zmq_pub);
        snprintf(pub_desc, sizeof(pub_desc), "%s", cfg.listen_zmq_pub);
    } else if (cfg.listen_zmq_multicast[0]) {
        snprintf(s_zmq_cfg.pub_endpoint, sizeof(s_zmq_cfg.pub_endpoint), "%s", cfg.listen_zmq_multicast);
        snprintf(pub_desc, sizeof(pub_desc), "%s", cfg.listen_zmq_multicast);
    } else {
        if (cfg.listen_zmq_pub_port > 0) {
            s_zmq_cfg.pub_port = cfg.listen_zmq_pub_port;
        } else if (s_zmq_cfg.port > 0) {
            s_zmq_cfg.pub_port = s_zmq_cfg.port + 1;
        }
        if (s_zmq_cfg.pub_port > 0) {
            snprintf(pub_desc, sizeof(pub_desc), "%s:%u", s_zmq_cfg.bind_addr[0] ? s_zmq_cfg.bind_addr : "0.0.0.0", s_zmq_cfg.pub_port);
        } else {
            snprintf(pub_desc, sizeof(pub_desc), "disabled (unicast only)");
        }
    }

    printf("====================================================\n");
    printf("         stratum-zmq-proxy Starting                 \n");
    printf("====================================================\n");
    printf("  Upstream Submit:  %s\n", submit_url);
    printf("  Upstream Job:     %s\n", job_url);
    printf("  Stratum V1:       %s\n", cfg.listen_stratum_v1[0] ? cfg.listen_stratum_v1 : "disabled");
    printf("  Stratum-ZMQ ROUTER:%s\n", downstream_desc);
    printf("  Stratum-ZMQ PUB:  %s\n", pub_desc);
    printf("  Base Vardiff:     min=%.1f, max=%.1f, target=%.1fs\n",
           cfg.vardiff.min_difficulty, cfg.vardiff.max_difficulty, cfg.vardiff.target_share_time_sec);
    printf("====================================================\n");

    proxy_app_t app = {0};
    template_cache_init(&app.cache, 16);
    session_table_init(&app.sessions, NULL, 0);

    void *zmq_ctx = zmq_ctx_new();
    if (!zmq_ctx) {
        fprintf(stderr, "Failed to create ZeroMQ context!\n");
        return 1;
    }

    // 1. Connect Upstream Stratum-ZMQ
    upstream_zmq_config_t up_cfg = {0};
    snprintf(up_cfg.submit_endpoint, sizeof(up_cfg.submit_endpoint), "%s", submit_url);
    snprintf(up_cfg.job_endpoint, sizeof(up_cfg.job_endpoint), "%s", job_url);
    snprintf(up_cfg.user_identity, sizeof(up_cfg.user_identity), "%s",
             cfg.upstream_identity[0] ? cfg.upstream_identity : "stratum_zmq_proxy");
    up_cfg.suggested_diff = cfg.vardiff.min_difficulty;

    app.upstream = upstream_zmq_create(&up_cfg, zmq_ctx, on_upstream_job, on_upstream_ack, on_upstream_reg_ack, &app);
    if (!app.upstream) {
        fprintf(stderr, "Warning: Could not connect to upstream '%s'. Will retry in background.\n", submit_url);
    }

    // 2. Start Downstream Stratum V1 Server (if enabled)
    if (cfg.listen_stratum_v1[0]) {
        char sv1_addr[64] = "0.0.0.0";
        uint16_t sv1_port = 3333;
        parse_endpoint(cfg.listen_stratum_v1, sv1_addr, sizeof(sv1_addr), &sv1_port);

        server_sv1_config_t sv1_cfg = {0};
        snprintf(sv1_cfg.bind_addr, sizeof(sv1_cfg.bind_addr), "%s", sv1_addr);
        sv1_cfg.port = sv1_port;
        sv1_cfg.default_diff = (cfg.vardiff.min_difficulty > 0.0) ? cfg.vardiff.min_difficulty : 1.0;

        app.server_sv1 = server_sv1_create(&sv1_cfg, &app.sessions, &app.cache, &cfg.vardiff, app.upstream);
        if (app.server_sv1) {
            printf("Stratum V1 JSON-RPC listener ready on %s:%u\n", sv1_addr, sv1_port);
        } else {
            fprintf(stderr, "Failed to initialize Stratum V1 listener on %s:%u\n", sv1_addr, sv1_port);
        }
    }

    // 3. Start Downstream Stratum-ZMQ Server
    app.server_zmq = server_zmq_create(&s_zmq_cfg, zmq_ctx, &app.sessions, &app.cache, &cfg.vardiff, app.upstream);
    if (app.server_zmq) {
        printf("Stratum-ZMQ binary listener ready on %s\n", downstream_desc);
    }

    printf("\nProxy daemon running. Press Ctrl+C to terminate.\n");

    while (g_running) {
        sleep(5);
        if (app.server_sv1) {
            size_t clients = server_sv1_get_client_count(app.server_sv1);
            uint64_t accepted = server_sv1_get_shares_accepted(app.server_sv1);
            uint64_t rejected = server_sv1_get_shares_rejected(app.server_sv1);
            uint64_t forwarded = server_sv1_get_shares_forwarded(app.server_sv1);
            uint64_t blocks = server_sv1_get_blocks_found(app.server_sv1);

            if (clients > 0 || accepted > 0) {
                printf("[STATUS] SV1 Clients: %zu | Accepted: %lu | Rejected: %lu | Forwarded: %lu | Blocks: %lu\n",
                       clients, accepted, rejected, forwarded, blocks);
            }
        }
    }

    printf("\nShutting down stratum-zmq-proxy...\n");

    if (app.server_sv1) server_sv1_destroy(app.server_sv1);
    if (app.server_zmq) server_zmq_destroy(app.server_zmq);
    if (app.upstream) upstream_zmq_destroy(app.upstream);

    session_table_destroy(&app.sessions);
    template_cache_destroy(&app.cache);
    zmq_ctx_term(zmq_ctx);

    printf("Shutdown complete.\n");
    return 0;
}
