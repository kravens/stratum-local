#include "stratum-local/prefix_slicer.h"
#include <algorithm>
#include <functional>

namespace stratum_local {

PrefixSlicer::PrefixSlicer(uint32_t base_prefix, uint8_t min_child_budget)
    : m_base_prefix(leb4_is_valid_path(base_prefix) ? base_prefix : 0),
      m_min_child_budget(min_child_budget > 32 ? 32 : min_child_budget) {}

void PrefixSlicer::set_base(uint32_t base_prefix, uint8_t min_child_budget) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_base_prefix = leb4_is_valid_path(base_prefix) ? base_prefix : 0;
    m_min_child_budget = min_child_budget > 32 ? 32 : min_child_budget;
    m_next_slot = 0;
    m_free_slots.clear();
    m_active_count = 0;
}

std::optional<SubAllocation> PrefixSlicer::allocate(std::optional<uint8_t> min_child_budget_override) {
    std::lock_guard<std::mutex> lock(m_mutex);

    uint8_t min_budget = min_child_budget_override.value_or(m_min_child_budget);
    uint8_t parent_budget = leb4_budget(m_base_prefix);
    if (parent_budget < min_budget) {
        return std::nullopt;
    }

    uint32_t slot = 0;
    bool from_free = false;
    if (!m_free_slots.empty()) {
        // Pop the smallest available slot ID so Tier-0 slots are prioritized
        slot = m_free_slots.front();
        std::pop_heap(m_free_slots.begin(), m_free_slots.end(), std::greater<uint32_t>{});
        m_free_slots.pop_back();
        from_free = true;
    } else {
        slot = m_next_slot;
    }

    auto hop_opt = leb4_encode_slot(slot);
    if (!hop_opt) {
        if (from_free) {
            m_free_slots.push_back(slot);
            std::push_heap(m_free_slots.begin(), m_free_slots.end(), std::greater<uint32_t>{});
        }
        return std::nullopt;
    }

    auto combined_opt = leb4_combine(m_base_prefix, *hop_opt);
    if (!combined_opt) {
        if (from_free) {
            m_free_slots.push_back(slot);
            std::push_heap(m_free_slots.begin(), m_free_slots.end(), std::greater<uint32_t>{});
        }
        return std::nullopt;
    }

    uint8_t child_budget = leb4_budget(*combined_opt);
    if (child_budget < min_budget) {
        if (from_free) {
            m_free_slots.push_back(slot);
            std::push_heap(m_free_slots.begin(), m_free_slots.end(), std::greater<uint32_t>{});
        }
        return std::nullopt;
    }

    if (!from_free) {
        m_next_slot++;
    }
    m_active_count++;
    return SubAllocation{*combined_opt, child_budget, slot};
}

void PrefixSlicer::release(const SubAllocation& alloc) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_free_slots.push_back(alloc.slot_id);
    std::push_heap(m_free_slots.begin(), m_free_slots.end(), std::greater<uint32_t>{});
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
    return leb4_budget(m_base_prefix);
}

size_t PrefixSlicer::active_count() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_active_count;
}

size_t PrefixSlicer::max_slots() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return max_slots_for_budget(leb4_budget(m_base_prefix), m_min_child_budget);
}

} // namespace stratum_local
