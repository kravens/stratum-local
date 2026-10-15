#include "template_cache.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <stdlib.h>

static void test_cache_basic_and_rollover(void)
{
    printf("Running test_cache_basic_and_rollover...\n");

    template_cache_t cache;
    bool ok = template_cache_init(&cache, 4);
    assert(ok);
    assert(cache.capacity == 4);

    // Insert 4 items
    for (uint32_t i = 1; i <= 4; i++) {
        cached_template_t tmpl = {0};
        tmpl.job_id = i;
        tmpl.ntime = 1000 + i;
        tmpl.bip34_len = 4;
        memset(tmpl.bip34_bytes, (int)i, 4);

        ok = template_cache_insert(&cache, &tmpl);
        assert(ok);
    }
    assert(cache.count == 4);

    // Verify lookup for all 4
    for (uint32_t i = 1; i <= 4; i++) {
        cached_template_t out = {0};
        bool found = template_cache_find(&cache, i, &out);
        assert(found);
        assert(out.job_id == i);
        assert(out.ntime == 1000 + i);
        assert(out.bip34_len == 4);
        assert(out.bip34_bytes[0] == (uint8_t)i);
    }

    // Now insert a 5th item -> should evict job_id 1
    cached_template_t tmpl5 = {0};
    tmpl5.job_id = 5;
    tmpl5.ntime = 1005;
    ok = template_cache_insert(&cache, &tmpl5);
    assert(ok);
    assert(cache.count == 4);

    cached_template_t out1 = {0};
    bool found1 = template_cache_find(&cache, 1, &out1);
    assert(!found1); // Evicted!

    cached_template_t out5 = {0};
    bool found5 = template_cache_find(&cache, 5, &out5);
    assert(found5);
    assert(out5.job_id == 5);

    // Test get latest
    cached_template_t latest = {0};
    bool found_lat = template_cache_get_latest(&cache, &latest);
    assert(found_lat);
    assert(latest.job_id == 5);

    template_cache_destroy(&cache);
    printf("test_cache_basic_and_rollover PASSED!\n");
}

int main(void)
{
    test_cache_basic_and_rollover();
    printf("All template cache tests passed successfully!\n");
    return 0;
}
