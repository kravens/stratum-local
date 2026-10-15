#include "session.h"
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>

static void test_prefix_allocation_and_lookup(void)
{
    printf("Running test_prefix_allocation_and_lookup (10,000 workers)...\n");

    session_table_t table;
    const uint8_t upstream_pfx[2] = {0x12, 0x34};

    bool ok = session_table_init(&table, upstream_pfx, 2);
    assert(ok);

    vardiff_config_t vcfg;
    vardiff_default_config(&vcfg);

    const size_t NUM_WORKERS = 10000;

    for (size_t i = 0; i < NUM_WORKERS; i++) {
        uint8_t routing_id[8];
        memcpy(routing_id, &i, sizeof(i));

        char worker_name[64];
        snprintf(worker_name, sizeof(worker_name), "miner_tenantA_%zu", i);

        worker_session_t *s = session_register(&table, routing_id, sizeof(routing_id),
                                               false, worker_name, 1, &vcfg, 1000.0);
        assert(s != NULL);
        assert(s->assigned_prefix_len >= 3);
        assert(memcmp(s->assigned_prefix, upstream_pfx, 2) == 0);
    }

    assert(table.count == NUM_WORKERS);

    // Verify lookup by routing ID
    for (size_t i = 0; i < 50; i++) {
        uint8_t routing_id[8];
        memcpy(routing_id, &i, sizeof(i));
        worker_session_t *found = session_find(&table, routing_id, sizeof(routing_id));
        assert(found != NULL);
        assert(memcmp(found->assigned_prefix, upstream_pfx, 2) == 0);
    }

    // Test idle cleanup
    time_t future = time(NULL) + 300; // 5 minutes in future
    size_t evicted = session_cleanup_idle(&table, future, 120);
    assert(evicted == NUM_WORKERS);
    assert(table.count == 0);

    session_table_destroy(&table);
    printf("test_prefix_allocation_and_lookup PASSED!\n");
}

static void test_sv1_prefix_allocation(void)
{
    printf("Running test_sv1_prefix_allocation...\n");

    session_table_t table;
    const uint8_t upstream_pfx[1] = {0x01};

    bool ok = session_table_init(&table, upstream_pfx, 1);
    assert(ok);

    vardiff_config_t vcfg;
    vardiff_default_config(&vcfg);

    uint8_t id1[4] = {1, 0, 0, 0};
    worker_session_t *s1 = session_register_sv1(&table, id1, sizeof(id1), "worker1", 1, &vcfg, 100.0);
    assert(s1 != NULL);
    assert(s1->assigned_prefix_len == 4);
    assert(s1->assigned_prefix[0] == 0x01);

    uint8_t id2[4] = {2, 0, 0, 0};
    worker_session_t *s2 = session_register_sv1(&table, id2, sizeof(id2), "worker2", 1, &vcfg, 100.0);
    assert(s2 != NULL);
    assert(s2->assigned_prefix_len == 4);
    assert(s2->assigned_prefix[0] == 0x01);
    assert(memcmp(s1->assigned_prefix, s2->assigned_prefix, 4) != 0);

    session_table_destroy(&table);
    printf("test_sv1_prefix_allocation PASSED!\n");
}

int main(void)
{
    printf("=== Starting Session & Prefix Tests ===\n");
    test_prefix_allocation_and_lookup();
    test_sv1_prefix_allocation();
    printf("=== All Session & Prefix Tests Passed! ===\n");
    return 0;
}
