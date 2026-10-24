#pragma once

#include <cstdint>
#include <optional>
#include <vector>
#include <span>
#include <mutex>
#include <cstddef>

namespace stratum_local {

struct SubAllocation {
    std::vector<uint8_t> session_extranonce1;
    uint8_t extranonce2_len{4};
    uint32_t slot_id{0};
};

/**
 * Thread-safe hierarchical extranonce byte partitioner.
 * Allocates unique session-level extranonce prefixes (session_extranonce1)
 * to downstream sessions, tracking the remaining rolling extranonce2_len budget.
 */
class PrefixSlicer {
public:
    explicit PrefixSlicer(
        std::vector<uint8_t> base_extranonce1 = {},
        uint8_t base_extranonce2_len = 8,
        uint8_t min_child_budget = 1,
        uint8_t slot_bytes = 1);

    void set_base(
        std::vector<uint8_t> base_extranonce1,
        uint8_t base_extranonce2_len = 8,
        uint8_t min_child_budget = 1,
        uint8_t slot_bytes = 1);

    std::optional<SubAllocation> allocate(std::optional<uint8_t> min_child_budget_override = std::nullopt);
    void release(const SubAllocation& alloc);

    const std::vector<uint8_t>& base_extranonce1() const;
    uint8_t base_extranonce2_len() const;
    size_t active_count() const;
    size_t max_slots() const;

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
    std::vector<uint8_t> m_base_extranonce1;
    uint8_t m_base_extranonce2_len{8};
    uint8_t m_min_child_budget{1};
    uint8_t m_slot_bytes{1};
    uint32_t m_next_slot{0};
    std::vector<uint32_t> m_free_slots;
    size_t m_active_count{0};
};

} // namespace stratum_local
