#ifndef TEMPLATE_CACHE_H_
#define TEMPLATE_CACHE_H_

#include "zmq_protocol.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <time.h>
#include <pthread.h>

#define DEFAULT_TEMPLATE_CACHE_SIZE 16

typedef struct {
    uint32_t job_id;
    uint8_t  prev_hash[32];
    uint32_t nbits;
    double   share_diff;
    uint32_t ntime;
    uint32_t version;
    uint32_t version_mask;
    uint8_t  branch_count;
    uint8_t  merkle_branches[ZMQ_MAX_MERKLE_BRANCHES][32];
    uint32_t coinbase_version;
    uint16_t max_coinbase_len;
    uint16_t coinbase_suffix_len;
    uint8_t  max_scriptsig_len;
    uint8_t  bip34_len;
    uint8_t  bip34_bytes[ZMQ_MAX_BIP34_LEN];
    uint8_t  coinbase_suffix[ZMQ_MAX_COINBASE_LEN];
    time_t   created_at;
} cached_template_t;

typedef struct {
    cached_template_t *slots;
    size_t capacity;
    size_t head;
    size_t count;
    pthread_mutex_t lock;
} template_cache_t;

bool template_cache_init(template_cache_t *cache, size_t capacity);
void template_cache_destroy(template_cache_t *cache);

/* Insert a new template into the cache (replaces oldest entry if full, zero heap allocation) */
bool template_cache_insert(template_cache_t *cache, const cached_template_t *tmpl);

/* Retrieve a template by its job_id */
bool template_cache_find(template_cache_t *cache, uint32_t job_id, cached_template_t *out_tmpl);

/* Retrieve the most recently inserted template */
bool template_cache_get_latest(template_cache_t *cache, cached_template_t *out_tmpl);

#endif /* TEMPLATE_CACHE_H_ */
