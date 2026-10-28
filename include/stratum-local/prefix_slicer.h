#pragma once

#include <cstdint>
#include <optional>
#include <vector>
#include <span>
#include <mutex>
#include <cstddef>

namespace stratum_local {

struct SubAllocation {
    std::vector<uint8_t> session_extranonce;
    uint8_t extranonce2_len{4};
    uint32_t slot_id{0};
};

/**
 * Thread-safe hierarchical extranonce byte partitioner.
 * Allocates unique session extranonce prefixes (session_extranonce)
 * to downstream sessions, tracking the remaining rolling extranonce2_len budget.
 */
class PrefixSlicer {
public:
    explicit PrefixSlicer(
        std::vector<uint8_t> base_session_extranonce = {},
        uint8_t base_extranonce2_len = 8,
        uint8_t min_child_budget = 1,
        uint8_t slot_bytes = 0);

    void set_base(
        std::vector<uint8_t> base_session_extranonce,
        uint8_t base_extranonce2_len = 8,
        uint8_t min_child_budget = 1,
        uint8_t slot_bytes = 0);

    std::optional<SubAllocation> allocate(std::optional<uint8_t> min_child_budget_override = std::nullopt);
    void release(const SubAllocation& alloc);

    const std::vector<uint8_t>& base_session_extranonce() const;
    const std::vector<uint8_t>& base_extranonce1() const { return base_session_extranonce(); }
    uint8_t base_extranonce2_len() const;
    size_t active_count() const;
    size_t max_slots() const;

    /**
     * Encodes a slot ID into self-describing High-Bit prefix bytes.
     * Tier 0: 0..127 -> 1 byte (0xxxxxxx)
     * Tier 1: 128..16511 -> 2 bytes (10xxxxxx xxxxxxxx)
     * Tier 2: 16512..2113663 -> 3 bytes (110xxxxx xxxxxxxx xxxxxxxx)
     * Tier 3: 2113664..270549119 -> 4 bytes (1110xxxx xxxxxxxx xxxxxxxx xxxxxxxx)
     */
    static std::vector<uint8_t> encode_slot(uint32_t slot);

    /**
     * Decodes a slot ID from High-Bit prefix bytes.
     */
    static std::optional<uint32_t> decode_slot(std::span<const uint8_t> bytes);

    /**
     * Returns the encoded byte length of a High-Bit prefix from its lead byte.
     * Returns 0 for invalid lead bytes (0xF0..0xFF).
     */
    static uint8_t prefix_length(uint8_t lead_byte);

    /**
     * Returns the byte length required to encode the given slot ID in High-Bit format.
     */
    static uint8_t slot_encoded_length(uint32_t slot);

    /**
     * Concatenates outer (upstream) and inner (downstream) extranonce byte prefixes.
     */
    static std::vector<uint8_t> combine(std::span<const uint8_t> outer, std::span<const uint8_t> inner) {
        std::vector<uint8_t> out;
        out.reserve(outer.size() + inner.size());
        out.insert(out.end(), outer.begin(), outer.end());
        out.insert(out.end(), inner.begin(), inner.end());
        return out;
    }

private:
    mutable std::mutex m_mutex;
    std::vector<uint8_t> m_base_session_extranonce;
    uint8_t m_base_extranonce2_len{8};
    uint8_t m_min_child_budget{1};
    uint8_t m_slot_bytes{1};
    std::vector<uint64_t> m_bitmap;
    size_t m_active_count{0};
};

} // namespace stratum_local
