#ifndef SERVER_SV1_H_
#define SERVER_SV1_H_

#include "session.h"
#include "template_cache.h"
#include "vardiff.h"
#include "driver_zmq.h"
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>

#define SV1_DEFAULT_PORT 3333
#define SV1_MAX_CLIENTS 1024

typedef struct {
    char bind_addr[64];
    uint16_t port;
    double default_diff;
} server_sv1_config_t;

typedef struct server_sv1 server_sv1_t;

server_sv1_t *server_sv1_create(const server_sv1_config_t *cfg,
                                session_table_t *sessions,
                                template_cache_t *cache,
                                const vardiff_config_t *vcfg,
                                upstream_zmq_t *upstream);

void server_sv1_destroy(server_sv1_t *server);

/* Broadcast a template job (mining.notify) to all authorized Stratum V1 clients */
void server_sv1_broadcast_job(server_sv1_t *server, const cached_template_t *tmpl, bool clean_jobs);

/* Telemetry counters */
uint64_t server_sv1_get_shares_accepted(server_sv1_t *server);
uint64_t server_sv1_get_shares_rejected(server_sv1_t *server);
uint64_t server_sv1_get_shares_stale(server_sv1_t *server);
uint64_t server_sv1_get_shares_forwarded(server_sv1_t *server);
uint64_t server_sv1_get_blocks_found(server_sv1_t *server);
size_t   server_sv1_get_client_count(server_sv1_t *server);

#endif /* SERVER_SV1_H_ */
