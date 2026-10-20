#include "stratum-local/prefix_slicer.h"
#include <cassert>
#include <iostream>

using namespace stratum_local;

static void test_leb4_tier_boundaries_and_roundtrip() {
    // Tier 0: slots 0..6 -> [0x1..0x7]0000000 (4 bits consumed, 28 bits budget)
    assert(PrefixSlicer::leb4_encode_slot(0) == 0x10000000U);
    assert(PrefixSlicer::leb4_encode_slot(1) == 0x20000000U);
    assert(PrefixSlicer::leb4_encode_slot(2) == 0x30000000U);
    assert(PrefixSlicer::leb4_encode_slot(6) == 0x70000000U);
    assert(PrefixSlicer::leb4_bits(0x10000000U) == 4);
    assert(PrefixSlicer::leb4_budget(0x10000000U) == 28);

    // Tier 1: slots 7..62 -> [0x8..0xF][0x1..0x7]000000 (8 bits consumed, 24 bits budget)
    assert(PrefixSlicer::leb4_encode_slot(7)  == 0x81000000U);
    assert(PrefixSlicer::leb4_encode_slot(8)  == 0x82000000U);
    assert(PrefixSlicer::leb4_encode_slot(13) == 0x87000000U);
    assert(PrefixSlicer::leb4_encode_slot(14) == 0x91000000U);
    assert(PrefixSlicer::leb4_encode_slot(62) == 0xF7000000U);
    assert(PrefixSlicer::leb4_bits(0x81000000U) == 8);
    assert(PrefixSlicer::leb4_budget(0x81000000U) == 24);

    // Tier 2: slots 63..510 -> [0x8..0xF]^2[0x1..0x7]00000 (12 bits consumed, 20 bits budget)
    assert(PrefixSlicer::leb4_encode_slot(63)  == 0x88100000U);
    assert(PrefixSlicer::leb4_encode_slot(510) == 0xFF700000U);
    assert(PrefixSlicer::leb4_bits(0x88100000U) == 12);
    assert(PrefixSlicer::leb4_budget(0x88100000U) == 20);

    // Verify bijective roundtrip for first 1000 slots
    for (uint32_t s = 0; s < 1000; ++s) {
        auto enc = PrefixSlicer::leb4_encode_slot(s);
        assert(enc.has_value());
        assert(PrefixSlicer::leb4_is_valid_hop(*enc));
        assert(PrefixSlicer::leb4_is_valid_path(*enc));
        auto dec = PrefixSlicer::leb4_decode_slot(*enc);
        assert(dec.has_value() && *dec == s);
    }
}

static void test_leb4_associative_combine_and_vectors() {
    // Worked 4-hop example from BIP review:
    // Hop 1 (Pool -> Proxy 1): slot 2  -> P1 = 0x30000000 (4 bits)
    // Hop 2 (Proxy 1 -> Proxy 2): slot 7 -> P2 = 0x81000000 (8 bits)
    // Hop 3 (Proxy 2 -> Proxy 3): slot 4 -> P3 = 0x50000000 (4 bits)
    // Hop 4 (Proxy 3 -> Miner): slot 1   -> P4 = 0x20000000 (4 bits)
    uint32_t p1 = *PrefixSlicer::leb4_encode_slot(2);
    uint32_t p2 = *PrefixSlicer::leb4_encode_slot(7);
    uint32_t p3 = *PrefixSlicer::leb4_encode_slot(4);
    uint32_t p4 = *PrefixSlicer::leb4_encode_slot(1);

    assert(p1 == 0x30000000U);
    assert(p2 == 0x81000000U);
    assert(p3 == 0x50000000U);
    assert(p4 == 0x20000000U);

    // Step-by-step left-to-right Combine:
    auto c12 = PrefixSlicer::leb4_combine(p1, p2);
    assert(c12.has_value() && *c12 == 0x38100000U);
    assert(PrefixSlicer::leb4_bits(*c12) == 12);

    auto c123 = PrefixSlicer::leb4_combine(*c12, p3);
    assert(c123.has_value() && *c123 == 0x38150000U);
    assert(PrefixSlicer::leb4_bits(*c123) == 16);

    auto c1234 = PrefixSlicer::leb4_combine(*c123, p4);
    assert(c1234.has_value() && *c1234 == 0x38152000U);
    assert(PrefixSlicer::leb4_bits(*c1234) == 20);
    assert(PrefixSlicer::leb4_budget(*c1234) == 12);

    // Associativity proof: Combine(Combine(p1, p2), Combine(p3, p4)) == c1234
    auto c34 = PrefixSlicer::leb4_combine(p3, p4);
    assert(c34.has_value() && *c34 == 0x52000000U);
    auto assoc = PrefixSlicer::leb4_combine(*c12, *c34);
    assert(assoc.has_value() && *assoc == 0x38152000U);

    // Identity element 0
    assert(PrefixSlicer::leb4_combine(0, p1) == p1);
    assert(PrefixSlicer::leb4_combine(p1, 0) == p1);
    assert(PrefixSlicer::leb4_combine(0, 0) == 0U);
}

static void test_leb4_adversarial_and_overflow() {
    // 1. Interior 0x0 nibble gap before non-zero nibble -> invalid path & invalid hop
    assert(!PrefixSlicer::leb4_is_valid_path(0x10200000U));
    assert(!PrefixSlicer::leb4_is_valid_hop(0x10200000U));
    assert(!PrefixSlicer::leb4_is_valid_path(0x01000000U));
    assert(!PrefixSlicer::leb4_is_valid_hop(0x01000000U));

    // 2. Dangling continuation nibble (ends in 0x8..0xF without terminator) -> invalid
    assert(!PrefixSlicer::leb4_is_valid_path(0x80000000U));
    assert(!PrefixSlicer::leb4_is_valid_hop(0x80000000U));
    assert(!PrefixSlicer::leb4_is_valid_path(0x38000000U));

    // 3. Multi-hop path is valid path, but NOT a single hop
    assert(PrefixSlicer::leb4_is_valid_path(0x38100000U));
    assert(!PrefixSlicer::leb4_is_valid_hop(0x38100000U));

    // 4. Overflow (> 32 bits total) rejected by leb4_combine
    uint32_t twenty_bits = 0x38152000U; // 20 bits
    uint32_t sixteen_bits = 0x38150000U; // 16 bits
    assert(!PrefixSlicer::leb4_combine(twenty_bits, sixteen_bits).has_value());
}

static void test_slicer_allocation_and_recycling() {
    PrefixSlicer slicer(0, 8);
    assert(slicer.base_prefix() == 0);
    assert(slicer.base_budget() == 32);
    assert(slicer.active_count() == 0);

    auto a0 = slicer.allocate();
    assert(a0.has_value());
    assert(a0->slot_id == 0);
    assert(a0->worker_prefix == 0x10000000U);
    assert(a0->nonce_budget == 28);

    auto a1 = slicer.allocate();
    assert(a1.has_value());
    assert(a1->slot_id == 1);
    assert(a1->worker_prefix == 0x20000000U);
    assert(a1->nonce_budget == 28);

    // Release a0 and verify min-heap recycles slot 0 first
    slicer.release(*a0);
    assert(slicer.active_count() == 1);

    auto a_reused = slicer.allocate();
    assert(a_reused.has_value());
    assert(a_reused->slot_id == 0);
    assert(a_reused->worker_prefix == 0x10000000U);
    assert(slicer.active_count() == 2);
}

static void test_nonce_validation() {
    // 1. Root (effective_prefix = 0, budget = 32)
    assert(PrefixSlicer::is_valid_worker_nonce(0x12345678U, 0x00000000U) == true);
    assert(PrefixSlicer::is_valid_worker_nonce(0xFFFFFFFFU, 0x00000000U) == true);

    // 2. Effective prefix = 0x38152000 (20-bit prefix, 12-bit rolling budget)
    uint32_t eff = 0x38152000U;
    uint32_t wn = PrefixSlicer::leb4_make_worker_nonce(eff, 0x00ABC);
    assert(wn == 0x38152ABCU);
    assert(PrefixSlicer::is_valid_worker_nonce(wn, eff) == true);
    assert(PrefixSlicer::is_valid_worker_nonce(0x38152FFFU, eff) == true);
    assert(PrefixSlicer::is_valid_worker_nonce(0x38153000U, eff) == false);
    assert(PrefixSlicer::is_valid_worker_nonce(0x28152ABCU, eff) == false);
}

static void test_partition_exhaustion() {
    // Base prefix consuming 24 bits (budget = 8 bits), requiring min_child_budget = 4 bits
    // Only Tier 0 (7 slots: 0..6, consuming 4 bits each) fits!
    uint32_t base_24bit = 0x38152100U; // 6 nibbles = 24 bits
    assert(PrefixSlicer::leb4_bits(base_24bit) == 24);
    PrefixSlicer slicer(base_24bit, 4);
    assert(slicer.max_slots() == 7);

    std::vector<SubAllocation> allocs;
    for (int i = 0; i < 7; ++i) {
        auto a = slicer.allocate();
        assert(a.has_value());
        assert(a->nonce_budget == 4);
        allocs.push_back(*a);
    }
    // 8th slot would require Tier 1 (8 bits), leaving 0 bits < min_child_budget (4) -> nullopt
    assert(!slicer.allocate().has_value());

    slicer.release(allocs[3]);
    auto a_re = slicer.allocate();
    assert(a_re.has_value() && a_re->slot_id == 3);
}

int main() {
    std::cout << "Running LEB4 PrefixSlicer tests..." << std::endl;
    test_leb4_tier_boundaries_and_roundtrip();
    test_leb4_associative_combine_and_vectors();
    test_leb4_adversarial_and_overflow();
    test_slicer_allocation_and_recycling();
    test_nonce_validation();
    test_partition_exhaustion();
    std::cout << "All LEB4 PrefixSlicer tests passed successfully!" << std::endl;
    return 0;
}
