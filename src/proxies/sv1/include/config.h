#ifndef CONFIG_H_
#define CONFIG_H_

#include "vardiff.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define MAX_TENANTS 16
#define MAX_PATH_LEN 512

typedef struct {
    char name[64];
    uint16_t routing_port_zmq;
    uint16_t routing_port_sv1;
    char worker_prefix_match[64];
    char upstream_primary[256];
    char upstream_backup[256];
} tenant_config_t;

typedef struct {
    /* Upstream Configuration */
    char upstream_submit[256];      /* ROUTER/DEALER submission endpoint (ipc:// or tcp://) */
    char upstream_job[256];         /* PUB/SUB candidate template endpoint (ipc:// or tcp://) */
    char upstream_identity[64];     /* Worker/proxy identity for registration */
    char upstream_backup_submit[256];
    char upstream_backup_job[256];

    /* Downstream Server Endpoints */
    char listen_zmq_router[256];    /* Explicit ROUTER endpoint (e.g. ipc:// or tcp://) */
    char listen_zmq_pub[256];       /* Explicit PUB endpoint (e.g. epgm://, ipc://, or tcp://) */
    uint16_t listen_zmq_pub_port;   /* TCP PUB port override (default: router_port + 1) */
    char listen_zmq_unicast[128];   /* Backward compatibility (e.g. tcp://0.0.0.0:5555) */
    char listen_zmq_multicast[128]; /* Backward compatibility */
    char listen_stratum_v1[128];
    uint16_t metrics_port;

    vardiff_config_t vardiff;

    tenant_config_t tenants[MAX_TENANTS];
    size_t tenant_count;
} proxy_config_t;

/* Initialize configuration with production-grade defaults */
void config_set_defaults(proxy_config_t *cfg);

/* Load and parse INI configuration from file path */
bool config_load(const char *path, proxy_config_t *cfg);

/* Helper to parse "ip:port" or "tcp://ip:port" or just "port" into bind_addr and port */
bool parse_endpoint(const char *endpoint, char *out_addr, size_t addr_len, uint16_t *out_port);

/* Helper to normalize zmq:// or tcp:// upstream URLs to ZeroMQ connect format */
void normalize_upstream_url(const char *in_url, char *out_url, size_t out_len);

#endif /* CONFIG_H_ */
