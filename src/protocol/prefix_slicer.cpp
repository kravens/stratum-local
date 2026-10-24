#include "stratum-local/prefix_slicer.h"
#include <algorithm>
#include <functional>

namespace stratum_local {

PrefixSlicer::PrefixSlicer(
    std::vector<uint8_t> base_extranonce1,
    uint8_t base_extranonce2_len,
    uint8_t min_child_budget,
    uint8_t slot_bytes)
    : m_base_extranonce1(std::move(base_extranonce1)),
      m_base_extranonce2_len(base_extranonce2_len),
      m_min_child_budget(min_child_budget),
      m_slot_bytes(slot_bytes > 0 ? slot_bytes : 1) {}

void PrefixSlicer::set_base(
    std::vector<uint8_t> base_extranonce1,
    uint8_t base_extranonce2_len,
    uint8_t min_child_budget,
    uint8_t slot_bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_base_extranonce1 = std::move(base_extranonce1);
    m_base_extranonce2_len = base_extranonce2_len;
    m_min_child_budget = min_child_budget;
    m_slot_bytes = slot_bytes > 0 ? slot_bytes : 1;
    m_next_slot = 0;
    m_free_slots.clear();
    m_active_count = 0;
}

std::optional<SubAllocation> PrefixSlicer::allocate(std::optional<uint8_t> min_child_budget_override) {
    std::lock_guard<std::mutex> lock(m_mutex);

    uint8_t min_budget = min_child_budget_override.value_or(m_min_child_budget);
    uint32_t slot = 0;
    bool from_free = false;
    if (!m_free_slots.empty()) {
        slot = m_free_slots.front();
        std::pop_heap(m_free_slots.begin(), m_free_slots.end(), std::greater<uint32_t>{});
        m_free_slots.pop_back();
        from_free = true;
    } else {
        slot = m_next_slot;
    }

    uint8_t slot_bytes = m_slot_bytes;
    if (slot >= 256 && slot_bytes == 1) {
        slot_bytes = 2;
    }

    if (m_base_extranonce2_len < slot_bytes + min_budget) {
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

    // Construct session_extranonce1
    std::vector<uint8_t> child_en1 = m_base_extranonce1;
    if (slot_bytes == 1) {
        child_en1.push_back(static_cast<uint8_t>(slot & 0xff));
    } else {
        for (int b = static_cast<int>(slot_bytes) - 1; b >= 0; --b) {
            child_en1.push_back(static_cast<uint8_t>((slot >> (8 * b)) & 0xff));
        }
    }

    uint8_t child_budget = m_base_extranonce2_len - slot_bytes;

    return SubAllocation{
        .session_extranonce1 = std::move(child_en1),
        .extranonce2_len = child_budget,
        .slot_id = slot
    };
}

void PrefixSlicer::release(const SubAllocation& alloc) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_free_slots.push_back(alloc.slot_id);
    std::push_heap(m_free_slots.begin(), m_free_slots.end(), std::greater<uint32_t>{});
    if (m_active_count > 0) {
        m_active_count--;
    }
}

const std::vector<uint8_t>& PrefixSlicer::base_extranonce1() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_base_extranonce1;
}

uint8_t PrefixSlicer::base_extranonce2_len() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_base_extranonce2_len;
}

size_t PrefixSlicer::active_count() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_active_count;
}

size_t PrefixSlicer::max_slots() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_base_extranonce2_len <= m_slot_bytes) return 0;
    return (m_slot_bytes == 1) ? 256 : 65536;
}

} // namespace stratum_local
