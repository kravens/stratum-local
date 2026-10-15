#include "template_cache.h"
#include <stdlib.h>
#include <string.h>

bool template_cache_init(template_cache_t *cache, size_t capacity)
{
    if (!cache) return false;

    if (capacity == 0) {
        capacity = DEFAULT_TEMPLATE_CACHE_SIZE;
    }

    cache->slots = calloc(capacity, sizeof(cached_template_t));
    if (!cache->slots) return false;

    cache->capacity = capacity;
    cache->head = 0;
    cache->count = 0;
    pthread_mutex_init(&cache->lock, NULL);

    return true;
}

void template_cache_destroy(template_cache_t *cache)
{
    if (!cache) return;

    pthread_mutex_lock(&cache->lock);
    if (cache->slots) {
        free(cache->slots);
        cache->slots = NULL;
    }
    cache->count = 0;
    cache->capacity = 0;
    pthread_mutex_unlock(&cache->lock);

    pthread_mutex_destroy(&cache->lock);
}

bool template_cache_insert(template_cache_t *cache, const cached_template_t *tmpl)
{
    if (!cache || !tmpl || !cache->slots) return false;

    pthread_mutex_lock(&cache->lock);

    // Direct value copy (zero dynamic allocation)
    cache->slots[cache->head] = *tmpl;

    cache->head = (cache->head + 1) % cache->capacity;
    if (cache->count < cache->capacity) {
        cache->count++;
    }

    pthread_mutex_unlock(&cache->lock);
    return true;
}

bool template_cache_find(template_cache_t *cache, uint32_t job_id, cached_template_t *out_tmpl)
{
    if (!cache || !cache->slots || cache->count == 0) return false;

    pthread_mutex_lock(&cache->lock);

    bool found = false;
    for (size_t i = 0; i < cache->count; i++) {
        size_t idx = (cache->head + cache->capacity - 1 - i) % cache->capacity;
        if (cache->slots[idx].job_id == job_id) {
            if (out_tmpl) {
                *out_tmpl = cache->slots[idx];
            }
            found = true;
            break;
        }
    }

    pthread_mutex_unlock(&cache->lock);
    return found;
}

bool template_cache_get_latest(template_cache_t *cache, cached_template_t *out_tmpl)
{
    if (!cache || !cache->slots || cache->count == 0) return false;

    pthread_mutex_lock(&cache->lock);

    size_t latest_idx = (cache->head + cache->capacity - 1) % cache->capacity;
    if (out_tmpl) {
        *out_tmpl = cache->slots[latest_idx];
    }

    pthread_mutex_unlock(&cache->lock);
    return true;
}
