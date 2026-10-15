#ifndef SESSION_H_
#define SESSION_H_

#include "zmq_protocol.h"
#include "vardiff.h"
#include "uthash.h"
#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include <pthread.h>

#define MAX_ROUTING_ID_LEN 64

typedef struct worker_session {
    uint8_t routing_id[MAX_ROUTING_ID_LEN];   /* ZeroMQ ROUTER socket identity */
    size_t routing_id_len;
    bool has_empty_delimiter;

    char user_identity[ZMQ_MAX_USER_IDENTITY_LEN];
    uint8_t assigned_prefix[ZMQ_MAX_SCRIPTSIG_LEN];
    uint8_t assigned_prefix_len;
    uint32_t tenant_id;

    vardiff_state_t vardiff;

    uint64_t shares_accepted;
    uint64_t shares_rejected;
    uint64_t shares_stale;
    uint64_t shares_forwarded_upstream;

    time_t connected_at;
    time_t last_seen;

    UT_hash_handle hh;                        /* uthash handle for table lookup */
} worker_session_t;

typedef struct {
    uint8_t upstream_prefix[ZMQ_MAX_SCRIPTSIG_LEN];
    uint8_t upstream_prefix_len;
    uint32_t next_worker_id;
    pthread_mutex_t lock;
} prefix_allocator_t;

typedef struct {
    worker_session_t *sessions;
    pthread_mutex_t lock;
    size_t count;
    prefix_allocator_t allocator;
} session_table_t;

/* Initialize session table and prefix allocator */
bool session_table_init(session_table_t *table, const uint8_t *upstream_prefix, uint8_t upstream_prefix_len);
bool session_table_set_base(session_table_t *table, const uint8_t *upstream_prefix, uint8_t upstream_prefix_len);
void session_table_destroy(session_table_t *table);

/* Register or touch an active worker session.
 * Allocates unique prefix (upstream_prefix || encode_varint7(worker_id)) if new worker.
 * Returns pointer to worker session (or NULL on allocation failure).
 */
worker_session_t *session_register(session_table_t *table,
                                   const uint8_t *routing_id, size_t routing_id_len,
                                   bool has_delimiter,
                                   const char *user_identity,
                                   uint32_t tenant_id,
                                   const vardiff_config_t *vcfg,
                                   double suggested_diff);

/* Register an SV1 worker with uniform prefix length */
worker_session_t *session_register_sv1(session_table_t *table,
                                       const uint8_t *routing_id, size_t routing_id_len,
                                       const char *user_identity,
                                       uint32_t tenant_id,
                                       const vardiff_config_t *vcfg,
                                       double suggested_diff);

/* Find worker session by routing identity.
 * NOTE: Callers must hold table->lock if mutating returned struct outside session APIs.
 */
worker_session_t *session_find(session_table_t *table, const uint8_t *routing_id, size_t routing_id_len);

/* Remove worker session upon disconnect or eviction */
bool session_remove(session_table_t *table, const uint8_t *routing_id, size_t routing_id_len);

/* Clean up expired/idle sessions that haven't shown activity for timeout_sec */
size_t session_cleanup_idle(session_table_t *table, time_t now, uint32_t timeout_sec);

#endif /* SESSION_H_ */
