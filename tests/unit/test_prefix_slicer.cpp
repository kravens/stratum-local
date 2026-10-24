#include "stratum-local/prefix_slicer.h"
#include <cassert>
#include <iostream>

using namespace stratum_local;

static void test_byte_slicer_allocation_and_recycling() {
    PrefixSlicer slicer({}, 4, 1, 1);
    assert(slicer.base_extranonce1().empty());
    assert(slicer.base_extranonce2_len() == 4);
    assert(slicer.active_count() == 0);

    auto a0 = slicer.allocate();
    assert(a0.has_value());
    assert(a0->slot_id == 0);
    assert(a0->session_extranonce1.size() == 1);
    assert(a0->session_extranonce1[0] == 0x00);
    assert(a0->extranonce2_len == 3);

    auto a1 = slicer.allocate();
    assert(a1.has_value());
    assert(a1->slot_id == 1);
    assert(a1->session_extranonce1.size() == 1);
    assert(a1->session_extranonce1[0] == 0x01);
    assert(a1->extranonce2_len == 3);

    // Release a0 and verify slot 0 is recycled first
    slicer.release(*a0);
    assert(slicer.active_count() == 1);

    auto a_reused = slicer.allocate();
    assert(a_reused.has_value());
    assert(a_reused->slot_id == 0);
    assert(a_reused->session_extranonce1[0] == 0x00);
    assert(slicer.active_count() == 2);
}

static void test_byte_slicer_with_base_prefix() {
    std::vector<uint8_t> base = {0xAA, 0xBB};
    PrefixSlicer slicer(base, 4, 2, 1);
    assert(slicer.base_extranonce1() == base);
    assert(slicer.base_extranonce2_len() == 4);

    auto a0 = slicer.allocate();
    assert(a0.has_value());
    assert(a0->slot_id == 0);
    std::vector<uint8_t> exp0 = {0xAA, 0xBB, 0x00};
    assert(a0->session_extranonce1 == exp0);
    assert(a0->extranonce2_len == 3);

    auto a1 = slicer.allocate();
    assert(a1.has_value());
    assert(a1->slot_id == 1);
    std::vector<uint8_t> exp1 = {0xAA, 0xBB, 0x01};
    assert(a1->session_extranonce1 == exp1);
    assert(a1->extranonce2_len == 3);
}

static void test_byte_slicer_multi_byte_slots() {
    // 8-byte base extranonce2, 4-byte slot allocation, min child budget 4
    PrefixSlicer slicer({}, 8, 4, 4);
    assert(slicer.max_slots() == 65536);

    auto a0 = slicer.allocate();
    assert(a0.has_value());
    assert(a0->slot_id == 0);
    std::vector<uint8_t> exp0 = {0x00, 0x00, 0x00, 0x00};
    assert(a0->session_extranonce1 == exp0);
    assert(a0->extranonce2_len == 4);

    auto a1 = slicer.allocate();
    assert(a1.has_value());
    assert(a1->slot_id == 1);
    std::vector<uint8_t> exp1 = {0x00, 0x00, 0x00, 0x01};
    assert(a1->session_extranonce1 == exp1);
    assert(a1->extranonce2_len == 4);
}

static void test_byte_slicer_budget_exhaustion() {
    // 2-byte extranonce2, 1-byte slot, min child budget 2 -> requires 1 + 2 = 3 bytes -> fails!
    PrefixSlicer slicer({}, 2, 2, 1);
    auto a0 = slicer.allocate();
    assert(!a0.has_value());

    // min child budget 1 -> 1 + 1 = 2 bytes <= 2 -> succeeds!
    slicer.set_base({}, 2, 1, 1);
    auto a1 = slicer.allocate();
    assert(a1.has_value());
    assert(a1->extranonce2_len == 1);
}

static void test_byte_combine() {
    std::vector<uint8_t> outer = {0x01, 0x02};
    std::vector<uint8_t> inner = {0x03, 0x04};
    auto res = PrefixSlicer::combine(outer, inner);
    std::vector<uint8_t> expected = {0x01, 0x02, 0x03, 0x04};
    assert(res == expected);

    assert(PrefixSlicer::combine({}, inner) == inner);
    assert(PrefixSlicer::combine(outer, {}) == outer);
}

int main() {
    std::cout << "[TEST] Running PrefixSlicer byte-level unit tests..." << std::endl;
    test_byte_slicer_allocation_and_recycling();
    test_byte_slicer_with_base_prefix();
    test_byte_slicer_multi_byte_slots();
    test_byte_slicer_budget_exhaustion();
    test_byte_combine();
    std::cout << "[PASS] All PrefixSlicer unit tests passed successfully!" << std::endl;
    return 0;
}
