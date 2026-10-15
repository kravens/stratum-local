#include "stratum-local/prefix_slicer.h"
#include <algorithm>

namespace stratum_local {

PrefixSlicer::PrefixSlicer(uint32_t base_prefix, uint8_t base_budget, uint8_t default_child_budget)
    : m_base_prefix(base_prefix),
      m_base_budget(base_budget > 32 ? 32 : base_budget),
      m_default_child_budget(default_child_budget > m_base_budget ? m_base_budget : default_child_budget) {}

void PrefixSlicer::set_base(uint32_t base_prefix, uint8_t base_budget) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_base_prefix = base_prefix;
    m_base_budget = base_budget > 32 ? 32 : base_budget;
    if (m_default_child_budget > m_base_budget) {
        m_default_child_budget = m_base_budget;
    }
    m_next_slot = 0;
    m_free_slots.clear();
    m_active_count = 0;
}

std::optional<SubAllocation> PrefixSlicer::allocate(std::optional<uint8_t> requested_child_budget) {
    std::lock_guard<std::mutex> lock(m_mutex);

    uint8_t child_budget = requested_child_budget.value_or(m_default_child_budget);
    if (child_budget > m_base_budget) {
        child_budget = m_base_budget;
    }

    uint8_t bits_consumed = m_base_budget - child_budget;
    uint64_t total_possible_slots = (bits_consumed >= 32) ? 0x100000000ULL : (1ULL << bits_consumed);

    uint32_t slot = 0;
    if (!m_free_slots.empty()) {
        slot = m_free_slots.back();
        m_free_slots.pop_back();
    } else {
        if (static_cast<uint64_t>(m_next_slot) >= total_possible_slots) {
            return std::nullopt; // Partition space exhausted
        }
        slot = m_next_slot++;
    }

    m_active_count++;
    uint32_t child_prefix = compute_child_prefix(m_base_prefix, m_base_budget, slot, child_budget);
    return SubAllocation{child_prefix, child_budget, slot};
}

void PrefixSlicer::release(const SubAllocation& alloc) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_free_slots.push_back(alloc.slot_id);
    if (m_active_count > 0) {
        m_active_count--;
    }
}

uint32_t PrefixSlicer::base_prefix() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_base_prefix;
}

uint8_t PrefixSlicer::base_budget() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_base_budget;
}

size_t PrefixSlicer::active_count() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_active_count;
}

size_t PrefixSlicer::max_slots() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    uint8_t bits_consumed = m_base_budget - m_default_child_budget;
    if (bits_consumed >= 32) return 0xFFFFFFFFU;
    return static_cast<size_t>(1ULL << bits_consumed);
}

} // namespace stratum_local
