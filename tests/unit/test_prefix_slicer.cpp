#include "stratum-local/prefix_slicer.h"
#include <cassert>
#include <iostream>

using namespace stratum_local;

static void test_basic_allocation() {
    PrefixSlicer slicer(0x00000000, 32, 16);
    assert(slicer.base_prefix() == 0);
    assert(slicer.base_budget() == 32);
    assert(slicer.active_count() == 0);

    auto a0 = slicer.allocate();
    assert(a0.has_value());
    assert(a0->slot_id == 0);
    assert(a0->nonce_budget == 16);
    assert(a0->worker_prefix == 0x00000000);
    assert(slicer.active_count() == 1);

    auto a1 = slicer.allocate();
    assert(a1.has_value());
    assert(a1->slot_id == 1);
    assert(a1->nonce_budget == 16);
    assert(a1->worker_prefix == 0x00010000);
    assert(slicer.active_count() == 2);

    auto a2 = slicer.allocate();
    assert(a2.has_value());
    assert(a2->slot_id == 2);
    assert(a2->nonce_budget == 16);
    assert(a2->worker_prefix == 0x00020000);
    assert(slicer.active_count() == 3);
}

static void test_slot_recycling() {
    PrefixSlicer slicer(0x00000000, 32, 16);
    auto a0 = slicer.allocate();
    auto a1 = slicer.allocate();
    assert(a0 && a1);
    assert(slicer.active_count() == 2);

    // Release a0
    slicer.release(*a0);
    assert(slicer.active_count() == 1);

    // Next allocation should reuse slot 0
    auto a_reused = slicer.allocate();
    assert(a_reused.has_value());
    assert(a_reused->slot_id == 0);
    assert(a_reused->worker_prefix == 0x00000000);
    assert(slicer.active_count() == 2);
}

static void test_nonce_validation() {
    // 1. Full 32-bit budget
    assert(PrefixSlicer::is_valid_worker_nonce(0x12345678, 0x00000000, 32) == true);
    assert(PrefixSlicer::is_valid_worker_nonce(0xFFFFFFFF, 0x00000000, 32) == true);

    // 2. Budget = 16 bits, prefix = 0x00050000
    uint32_t prefix = 0x00050000;
    uint8_t budget = 16;
    assert(PrefixSlicer::is_valid_worker_nonce(0x00050000, prefix, budget) == true);
    assert(PrefixSlicer::is_valid_worker_nonce(0x00051234, prefix, budget) == true);
    assert(PrefixSlicer::is_valid_worker_nonce(0x0005FFFF, prefix, budget) == true);
    assert(PrefixSlicer::is_valid_worker_nonce(0x00060000, prefix, budget) == false);
    assert(PrefixSlicer::is_valid_worker_nonce(0x0004FFFF, prefix, budget) == false);
    assert(PrefixSlicer::is_valid_worker_nonce(0x10050000, prefix, budget) == false);

    // 3. Budget = 0 (constrained tier)
    assert(PrefixSlicer::is_valid_worker_nonce(0x12345678, 0x12345678, 0) == true);
    assert(PrefixSlicer::is_valid_worker_nonce(0x12345679, 0x12345678, 0) == false);
}

static void test_partition_exhaustion() {
    // 2-bit base budget with 1-bit child budget -> exactly 2 slots
    PrefixSlicer slicer(0x10000000, 2, 1);
    auto a0 = slicer.allocate();
    auto a1 = slicer.allocate();
    assert(a0.has_value());
    assert(a1.has_value());

    // 3rd attempt should fail
    auto a2 = slicer.allocate();
    assert(!a2.has_value());

    // Release and reallocate
    slicer.release(*a1);
    auto a3 = slicer.allocate();
    assert(a3.has_value());
    assert(a3->slot_id == a1->slot_id);
}

static void test_hierarchical_subdivision() {
    // Upstream proxy gave base_prefix = 0x00400000, base_budget = 22
    PrefixSlicer slicer(0x00400000, 22, 16);
    auto a0 = slicer.allocate();
    assert(a0.has_value());
    assert(a0->worker_prefix == 0x00400000);
    assert(a0->nonce_budget == 16);

    auto a1 = slicer.allocate();
    assert(a1.has_value());
    // slot 1 << 16 = 0x00010000 | 0x00400000 = 0x00410000
    assert(a1->worker_prefix == 0x00410000);
    assert(a1->nonce_budget == 16);

    // Verify worker nonces rolled by child 1
    assert(PrefixSlicer::is_valid_worker_nonce(0x00410000, a1->worker_prefix, a1->nonce_budget));
    assert(PrefixSlicer::is_valid_worker_nonce(0x0041ABCD, a1->worker_prefix, a1->nonce_budget));
    // Must also satisfy parent's 22-bit budget:
    assert(PrefixSlicer::is_valid_worker_nonce(0x0041ABCD, 0x00400000, 22));
}

int main() {
    std::cout << "Running PrefixSlicer tests..." << std::endl;
    test_basic_allocation();
    test_slot_recycling();
    test_nonce_validation();
    test_partition_exhaustion();
    test_hierarchical_subdivision();
    std::cout << "All PrefixSlicer tests passed successfully!" << std::endl;
    return 0;
}
