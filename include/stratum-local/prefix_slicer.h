#pragma once

#include <cstdint>
#include <optional>
#include <vector>
#include <mutex>
#include <cstddef>

namespace stratum_local {

struct SubAllocation {
    uint32_t worker_prefix{0};
    uint8_t nonce_budget{0};
    uint32_t slot_id{0};
};

/**
 * Thread-safe hierarchical bit-sliced worker nonce / prefix partitioner (BIP Section 4.2).
 * Subdivides a parent (workerPrefix, nonceBudget) partition space among downstream
 * worker sessions without proof-of-work collisions.
 */
class PrefixSlicer {
public:
    explicit PrefixSlicer(uint32_t base_prefix = 0, uint8_t base_budget = 32, uint8_t default_child_budget = 16);

    /**
     * Resets or updates the parent base allocation (e.g. on upstream reconnect / register response).
     */
    void set_base(uint32_t base_prefix, uint8_t base_budget);

    /**
     * Allocates a sub-partition for a downstream child session.
     * Returns std::nullopt if all available slots at the requested child budget are exhausted.
     */
    std::optional<SubAllocation> allocate(std::optional<uint8_t> requested_child_budget = std::nullopt);

    /**
     * Releases a previously allocated slot back to the free pool for immediate recycling.
     */
    void release(const SubAllocation& alloc);

    uint32_t base_prefix() const;
    uint8_t base_budget() const;
    size_t active_count() const;
    size_t max_slots() const;

    /**
     * Static verification helper: verifies whether a submitted worker_nonce
     * conforms to the assigned worker_prefix and nonce_budget.
     *
     * mask = (nonce_budget >= 32) ? 0xFFFFFFFFU : ((1U << nonce_budget) - 1U);
     * return (worker_nonce & ~mask) == (worker_prefix & ~mask);
     */
    static inline bool is_valid_worker_nonce(uint32_t worker_nonce, uint32_t worker_prefix, uint8_t nonce_budget) {
        if (nonce_budget >= 32) return true;
        if (nonce_budget == 0) return worker_nonce == worker_prefix;
        uint32_t mask = (1U << nonce_budget) - 1U;
        return (worker_nonce & ~mask) == (worker_prefix & ~mask);
    }

    /**
     * Static calculation helper: computes the child worker_prefix given a parent prefix,
     * parent budget, child slot index, and child budget:
     * child_prefix = parent_prefix | (slot_id << child_budget)
     */
    static inline uint32_t compute_child_prefix(uint32_t parent_prefix, uint8_t parent_budget, uint32_t slot_id, uint8_t child_budget) {
        if (parent_budget <= child_budget) return parent_prefix;
        return parent_prefix | (slot_id << child_budget);
    }

private:
    mutable std::mutex m_mutex;
    uint32_t m_base_prefix{0};
    uint8_t m_base_budget{32};
    uint8_t m_default_child_budget{16};
    uint32_t m_next_slot{0};
    std::vector<uint32_t> m_free_slots;
    size_t m_active_count{0};
};

} // namespace stratum_local
