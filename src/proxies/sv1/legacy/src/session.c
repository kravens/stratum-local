#include "session.h"
#include "merkle.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool session_table_init(session_table_t *table, const uint8_t *upstream_prefix, uint8_t upstream_prefix_len)
{
    if (!table) return false;
    table->sessions = NULL;
    table->count = 0;
    pthread_mutex_init(&table->lock, NULL);

    pthread_mutex_init(&table->allocator.lock, NULL);
    table->allocator.upstream_prefix_len = 0;
    table->allocator.next_worker_id = 1;
    if (upstream_prefix && upstream_prefix_len <= ZMQ_MAX_SCRIPTSIG_LEN) {
        memcpy(table->allocator.upstream_prefix, upstream_prefix, upstream_prefix_len);
        table->allocator.upstream_prefix_len = upstream_prefix_len;
    }

    return true;
}

bool session_table_set_base(session_table_t *table, const uint8_t *upstream_prefix, uint8_t upstream_prefix_len)
{
    if (!table) return false;
    pthread_mutex_lock(&table->allocator.lock);
    if (upstream_prefix && upstream_prefix_len <= ZMQ_MAX_SCRIPTSIG_LEN) {
        memcpy(table->allocator.upstream_prefix, upstream_prefix, upstream_prefix_len);
        table->allocator.upstream_prefix_len = upstream_prefix_len;
    } else {
        table->allocator.upstream_prefix_len = 0;
    }
    pthread_mutex_unlock(&table->allocator.lock);
    return true;
}

void session_table_destroy(session_table_t *table)
{
    if (!table) return;

    pthread_mutex_lock(&table->lock);
    worker_session_t *s, *tmp;
    HASH_ITER(hh, table->sessions, s, tmp) {
        HASH_DEL(table->sessions, s);
        free(s);
    }
    table->count = 0;
    pthread_mutex_unlock(&table->lock);

    pthread_mutex_destroy(&table->allocator.lock);
    pthread_mutex_destroy(&table->lock);
}

worker_session_t *session_register(session_table_t *table,
                                   const uint8_t *routing_id, size_t routing_id_len,
                                   bool has_delimiter,
                                   const char *user_identity,
                                   uint32_t tenant_id,
                                   const vardiff_config_t *vcfg,
                                   double suggested_diff)
{
    if (!table || !routing_id || routing_id_len == 0 || routing_id_len > MAX_ROUTING_ID_LEN) {
        return NULL;
    }

    time_t now = time(NULL);
    pthread_mutex_lock(&table->lock);

    worker_session_t *s = NULL;
    HASH_FIND(hh, table->sessions, routing_id, routing_id_len, s);

    if (s != NULL) {
        // Existing worker reconnect / keepalive
        s->last_seen = now;
        s->has_empty_delimiter = has_delimiter;
        if (user_identity && user_identity[0] != '\0') {
            snprintf(s->user_identity, sizeof(s->user_identity), "%s", user_identity);
        }
        pthread_mutex_unlock(&table->lock);
        return s;
    }

    // Allocate new worker session
    s = calloc(1, sizeof(worker_session_t));
    if (!s) {
        pthread_mutex_unlock(&table->lock);
        return NULL;
    }

    memcpy(s->routing_id, routing_id, routing_id_len);
    s->routing_id_len = routing_id_len;
    s->has_empty_delimiter = has_delimiter;
    s->tenant_id = tenant_id;
    s->connected_at = now;
    s->last_seen = now;

    if (user_identity && user_identity[0] != '\0') {
        snprintf(s->user_identity, sizeof(s->user_identity), "%s", user_identity);
    }

    // Sub-allocate unique hierarchical prefix: upstream_prefix || encode_varint7(worker_id)
    pthread_mutex_lock(&table->allocator.lock);
    uint32_t wid = table->allocator.next_worker_id++;
    uint8_t varint_buf[10];
    size_t varint_len = encode_varint7(wid, varint_buf);

    if (table->allocator.upstream_prefix_len + varint_len > ZMQ_MAX_SCRIPTSIG_LEN) {
        pthread_mutex_unlock(&table->allocator.lock);
        pthread_mutex_unlock(&table->lock);
        free(s);
        return NULL;
    }

    if (table->allocator.upstream_prefix_len > 0) {
        memcpy(s->assigned_prefix, table->allocator.upstream_prefix, table->allocator.upstream_prefix_len);
    }
    memcpy(s->assigned_prefix + table->allocator.upstream_prefix_len, varint_buf, varint_len);
    s->assigned_prefix_len = (uint8_t)(table->allocator.upstream_prefix_len + varint_len);
    pthread_mutex_unlock(&table->allocator.lock);

    // Initialize local vardiff
    vardiff_init_state(vcfg, &s->vardiff, suggested_diff);

    HASH_ADD(hh, table->sessions, routing_id, routing_id_len, s);
    table->count++;

    pthread_mutex_unlock(&table->lock);
    return s;
}

worker_session_t *session_register_sv1(session_table_t *table,
                                       const uint8_t *routing_id, size_t routing_id_len,
                                       const char *user_identity,
                                       uint32_t tenant_id,
                                       const vardiff_config_t *vcfg,
                                       double suggested_diff)
{
    if (!table || !routing_id || routing_id_len == 0 || routing_id_len > MAX_ROUTING_ID_LEN) {
        return NULL;
    }

    time_t now = time(NULL);
    pthread_mutex_lock(&table->lock);

    worker_session_t *s = NULL;
    HASH_FIND(hh, table->sessions, routing_id, routing_id_len, s);

    if (s != NULL) {
        s->last_seen = now;
        if (user_identity && user_identity[0] != '\0') {
            snprintf(s->user_identity, sizeof(s->user_identity), "%s", user_identity);
        }
        pthread_mutex_unlock(&table->lock);
        return s;
    }

    s = calloc(1, sizeof(worker_session_t));
    if (!s) {
        pthread_mutex_unlock(&table->lock);
        return NULL;
    }

    memcpy(s->routing_id, routing_id, routing_id_len);
    s->routing_id_len = routing_id_len;
    s->has_empty_delimiter = false;
    s->tenant_id = tenant_id;
    s->connected_at = now;
    s->last_seen = now;

    if (user_identity && user_identity[0] != '\0') {
        snprintf(s->user_identity, sizeof(s->user_identity), "%s", user_identity);
    }

    // Allocate uniform prefix for SV1 (default 4 bytes)
    pthread_mutex_lock(&table->allocator.lock);
    uint32_t wid = table->allocator.next_worker_id++;
    uint8_t up_len = table->allocator.upstream_prefix_len;

    if (up_len < 4) {
        s->assigned_prefix_len = 4;
        if (up_len > 0) {
            memcpy(s->assigned_prefix, table->allocator.upstream_prefix, up_len);
        }
        size_t pad = 4 - up_len;
        for (size_t i = 0; i < pad; i++) {
            s->assigned_prefix[up_len + i] = (uint8_t)((wid >> ((pad - 1 - i) * 8)) & 0xff);
        }
    } else {
        s->assigned_prefix_len = up_len + 2;
        memcpy(s->assigned_prefix, table->allocator.upstream_prefix, up_len);
        s->assigned_prefix[up_len] = (uint8_t)((wid >> 8) & 0xff);
        s->assigned_prefix[up_len + 1] = (uint8_t)(wid & 0xff);
    }
    pthread_mutex_unlock(&table->allocator.lock);

    vardiff_init_state(vcfg, &s->vardiff, suggested_diff);

    HASH_ADD(hh, table->sessions, routing_id, routing_id_len, s);
    table->count++;

    pthread_mutex_unlock(&table->lock);
    return s;
}

worker_session_t *session_find(session_table_t *table, const uint8_t *routing_id, size_t routing_id_len)
{
    if (!table || !routing_id || routing_id_len == 0 || routing_id_len > MAX_ROUTING_ID_LEN) {
        return NULL;
    }

    pthread_mutex_lock(&table->lock);
    worker_session_t *s = NULL;
    HASH_FIND(hh, table->sessions, routing_id, routing_id_len, s);
    pthread_mutex_unlock(&table->lock);
    return s;
}

bool session_remove(session_table_t *table, const uint8_t *routing_id, size_t routing_id_len)
{
    if (!table || !routing_id || routing_id_len == 0) return false;

    pthread_mutex_lock(&table->lock);
    worker_session_t *s = NULL;
    HASH_FIND(hh, table->sessions, routing_id, routing_id_len, s);
    if (s != NULL) {
        HASH_DEL(table->sessions, s);
        free(s);
        table->count--;
        pthread_mutex_unlock(&table->lock);
        return true;
    }
    pthread_mutex_unlock(&table->lock);
    return false;
}

size_t session_cleanup_idle(session_table_t *table, time_t now, uint32_t timeout_sec)
{
    if (!table || timeout_sec == 0) return 0;

    size_t evicted = 0;
    pthread_mutex_lock(&table->lock);
    worker_session_t *s, *tmp;
    HASH_ITER(hh, table->sessions, s, tmp) {
        if (now > s->last_seen && (uint32_t)(now - s->last_seen) > timeout_sec) {
            HASH_DEL(table->sessions, s);
            free(s);
            table->count--;
            evicted++;
        }
    }
    pthread_mutex_unlock(&table->lock);
    return evicted;
}
