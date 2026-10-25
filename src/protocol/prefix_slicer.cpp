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
      m_slot_bytes(slot_bytes) {}

void PrefixSlicer::set_base(
    std::vector<uint8_t> base_extranonce1,
    uint8_t base_extranonce2_len,
    uint8_t min_child_budget,
    uint8_t slot_bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_base_extranonce1 = std::move(base_extranonce1);
    m_base_extranonce2_len = base_extranonce2_len;
    m_min_child_budget = min_child_budget;
    m_slot_bytes = slot_bytes;
    m_next_slot = 0;
    m_free_slots.clear();
    m_active_count = 0;
}

uint8_t PrefixSlicer::slot_encoded_length(uint32_t slot) {
    if (slot < 128) return 1;
    if (slot < 16512) return 2;
    if (slot < 2113664) return 3;
    return 4;
}

uint8_t PrefixSlicer::prefix_length(uint8_t lead_byte) {
    if ((lead_byte & 0x80) == 0x00) return 1;
    if ((lead_byte & 0xC0) == 0x80) return 2;
    if ((lead_byte & 0xE0) == 0xC0) return 3;
    if ((lead_byte & 0xF0) == 0xE0) return 4;
    return 0; // reserved
}

std::vector<uint8_t> PrefixSlicer::encode_slot(uint32_t slot) {
    std::vector<uint8_t> out;
    if (slot < 128) {
        out.push_back(static_cast<uint8_t>(slot & 0x7F));
    } else if (slot < 16512) {
        uint32_t s = slot - 128;
        out.push_back(static_cast<uint8_t>(0x80 | ((s >> 8) & 0x3F)));
        out.push_back(static_cast<uint8_t>(s & 0xFF));
    } else if (slot < 2113664) {
        uint32_t s = slot - 16512;
        out.push_back(static_cast<uint8_t>(0xC0 | ((s >> 16) & 0x1F)));
        out.push_back(static_cast<uint8_t>((s >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(s & 0xFF));
    } else {
        uint32_t s = slot - 2113664;
        out.push_back(static_cast<uint8_t>(0xE0 | ((s >> 24) & 0x0F)));
        out.push_back(static_cast<uint8_t>((s >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((s >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(s & 0xFF));
    }
    return out;
}

std::optional<uint32_t> PrefixSlicer::decode_slot(std::span<const uint8_t> bytes) {
    if (bytes.empty()) return std::nullopt;
    uint8_t lead = bytes[0];
    if ((lead & 0x80) == 0x00) {
        return static_cast<uint32_t>(lead);
    } else if ((lead & 0xC0) == 0x80) {
        if (bytes.size() < 2) return std::nullopt;
        uint32_t s = (static_cast<uint32_t>(lead & 0x3F) << 8) | bytes[1];
        return 128 + s;
    } else if ((lead & 0xE0) == 0xC0) {
        if (bytes.size() < 3) return std::nullopt;
        uint32_t s = (static_cast<uint32_t>(lead & 0x1F) << 16) |
                     (static_cast<uint32_t>(bytes[1]) << 8) |
                     bytes[2];
        return 16512 + s;
    } else if ((lead & 0xF0) == 0xE0) {
        if (bytes.size() < 4) return std::nullopt;
        uint32_t s = (static_cast<uint32_t>(lead & 0x0F) << 24) |
                     (static_cast<uint32_t>(bytes[1]) << 16) |
                     (static_cast<uint32_t>(bytes[2]) << 8) |
                     bytes[3];
        return 2113664 + s;
    }
    return std::nullopt;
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

    uint8_t slot_bytes = (m_slot_bytes > 0) ? m_slot_bytes : slot_encoded_length(slot);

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
    if (m_slot_bytes == 0) {
        auto enc = encode_slot(slot);
        child_en1.insert(child_en1.end(), enc.begin(), enc.end());
    } else if (slot_bytes == 1) {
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
    if (m_base_extranonce2_len <= m_min_child_budget) return 0;
    uint8_t avail = m_base_extranonce2_len - m_min_child_budget;
    if (m_slot_bytes > 0) {
        if (avail < m_slot_bytes) return 0;
        if (m_slot_bytes == 1) return 256;
        if (m_slot_bytes == 2) return 65536;
        if (m_slot_bytes == 3) return 16777216;
        return 4294967296ULL;
    }
    if (avail >= 4) return 270549120;
    if (avail == 3) return 2113664;
    if (avail == 2) return 16512;
    if (avail == 1) return 128;
    return 0;
}

} // namespace stratum_local
