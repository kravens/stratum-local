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
 * Thread-safe hierarchical Self-Describing 1-Based Nibble-LEB4 (LEB4)
 * worker nonce / prefix partitioner (BIP Section 4.2).
 *
 * Encodes variable-length hop prefixes into the MSB nibbles of a 32-bit
 * workerNonce using:
 *   - 0x0      : Unallocated / free miner rolling nibble (4 bits)
 *   - 0x1..0x7 : Hop Terminator nibble (3-bit payload 1..7, ends current hop)
 *   - 0x8..0xF : Hop Continuation nibble (3-bit payload 0..7, hop continues)
 */
class PrefixSlicer {
public:
    explicit PrefixSlicer(uint32_t base_prefix = 0, uint8_t min_child_budget = 8);

    /**
     * Resets or updates the parent base prefix and minimum child rolling budget.
     */
    void set_base(uint32_t base_prefix, uint8_t min_child_budget = 8);

    /**
     * Allocates the smallest available LEB4 slot for a downstream child session.
     * Lowest slot IDs (0..6) automatically receive 4-bit Tier-0 prefixes (28-bit budget);
     * slots 7..62 receive 8-bit Tier-1 prefixes (24-bit budget); etc.
     * Returns std::nullopt if allocating the next slot would violate min_child_budget.
     */
    std::optional<SubAllocation> allocate(std::optional<uint8_t> min_child_budget_override = std::nullopt);

    /**
     * Releases a previously allocated slot back to the free min-pool for immediate recycling.
     */
    void release(const SubAllocation& alloc);

    uint32_t base_prefix() const;
    uint8_t base_budget() const;
    size_t active_count() const;
    size_t max_slots() const;

    // =========================================================================
    // Normative LEB4 Bit-Level Operations
    // =========================================================================

    /**
     * Returns the number of MSB bits consumed by a LEB4 prefix P (0, 4, 8, ..., 32).
     * Defined as 0 if P == 0, else 32 - 4 * trailing_zero_nibbles(P).
     */
    static constexpr uint8_t leb4_bits(uint32_t p) noexcept {
        if (p == 0) return 0;
        uint8_t tz_nibbles = 0;
        while ((p & 0xFU) == 0) {
            tz_nibbles++;
            p >>= 4;
        }
        return static_cast<uint8_t>(32 - 4 * tz_nibbles);
    }

    /**
     * Returns the remaining rollable LSB bit budget for a LEB4 prefix P:
     * budget(P) = 32 - leb4_bits(P).
     */
    static constexpr uint8_t leb4_budget(uint32_t p) noexcept {
        return static_cast<uint8_t>(32 - leb4_bits(p));
    }

    /**
     * Validates that a 32-bit value is a well-formed LEB4 path prefix (0 or more hops):
     * - No interior 0x0 nibble may appear to the left of a non-zero nibble.
     * - If non-zero, the lowest non-zero nibble MUST be a terminator in 0x1..0x7.
     */
    static constexpr bool leb4_is_valid_path(uint32_t p) noexcept {
        if (p == 0) return true;
        bool seen_zero = false;
        uint8_t last_nonzero = 0;
        for (int i = 7; i >= 0; --i) {
            uint8_t nib = static_cast<uint8_t>((p >> (i * 4)) & 0xFU);
            if (nib == 0) {
                seen_zero = true;
            } else {
                if (seen_zero) {
                    return false; // Non-zero nibble after a 0x0 gap is invalid
                }
                last_nonzero = nib;
            }
        }
        return (last_nonzero >= 0x1 && last_nonzero <= 0x7);
    }

    /**
     * Validates that a 32-bit value is a single well-formed LEB4 hop prefix
     * (either 0, or 0..7 continuation nibbles in 0x8..0xF followed by exactly one
     * terminator nibble in 0x1..0x7, followed by trailing 0x0 nibbles).
     */
    static constexpr bool leb4_is_valid_hop(uint32_t p) noexcept {
        if (p == 0) return true;
        bool seen_terminator = false;
        for (int i = 7; i >= 0; --i) {
            uint8_t nib = static_cast<uint8_t>((p >> (i * 4)) & 0xFU);
            if (!seen_terminator) {
                if (nib >= 0x1 && nib <= 0x7) {
                    seen_terminator = true;
                } else if (nib >= 0x8 && nib <= 0xF) {
                    continue;
                } else {
                    return false; // Leading 0x0 before terminator when p != 0
                }
            } else {
                if (nib != 0) {
                    return false; // Non-zero nibble after terminator in a single hop
                }
            }
        }
        return seen_terminator;
    }

    /**
     * Encodes a 0-based slot index into a single-hop LEB4 prefix:
     *   - Tier 0 (slots 0..6,     4 bits):  [0x1..0x7]0000000
     *   - Tier 1 (slots 7..62,    8 bits):  [0x8..0xF][0x1..0x7]000000
     *   - Tier 2 (slots 63..510, 12 bits):  [0x8..0xF]^2[0x1..0x7]00000
     *   ... up to Tier 7 (32 bits).
     */
    static constexpr std::optional<uint32_t> leb4_encode_slot(uint32_t slot_id) noexcept {
        uint64_t rem = slot_id;
        for (uint8_t tier = 0; tier < 8; ++tier) {
            uint64_t tier_capacity = 7ULL * (1ULL << (3 * tier));
            if (rem < tier_capacity) {
                uint8_t term = static_cast<uint8_t>(1 + (rem % 7));
                uint64_t cont_val = rem / 7;
                uint32_t prefix = 0;
                for (uint8_t c = 0; c < tier; ++c) {
                    uint8_t shift_oct = static_cast<uint8_t>(3 * (tier - 1 - c));
                    uint8_t nib = static_cast<uint8_t>(0x8U | ((cont_val >> shift_oct) & 0x7U));
                    prefix |= (static_cast<uint32_t>(nib) << (28 - 4 * c));
                }
                prefix |= (static_cast<uint32_t>(term) << (28 - 4 * tier));
                return prefix;
            }
            rem -= tier_capacity;
        }
        return std::nullopt;
    }

    /**
     * Decodes a single-hop LEB4 prefix back into its 0-based slot_id.
     */
    static constexpr std::optional<uint32_t> leb4_decode_slot(uint32_t hop_prefix) noexcept {
        if (hop_prefix == 0 || !leb4_is_valid_hop(hop_prefix)) {
            return std::nullopt;
        }
        uint8_t bits = leb4_bits(hop_prefix);
        uint8_t nibbles = bits / 4;
        uint8_t tier = nibbles - 1;

        uint64_t offset = 0;
        for (uint8_t t = 0; t < tier; ++t) {
            offset += 7ULL * (1ULL << (3 * t));
        }

        uint64_t cont_val = 0;
        for (uint8_t c = 0; c < tier; ++c) {
            uint8_t nib = static_cast<uint8_t>((hop_prefix >> (28 - 4 * c)) & 0xFU);
            cont_val = (cont_val << 3) | (nib & 0x7U);
        }
        uint8_t term_nib = static_cast<uint8_t>((hop_prefix >> (28 - 4 * tier)) & 0xFU);
        uint64_t slot = offset + cont_val * 7ULL + (term_nib - 1ULL);
        if (slot > 0xFFFFFFFFULL) return std::nullopt;
        return static_cast<uint32_t>(slot);
    }

    /**
     * Associative LEB4 prefix composition:
     *   Combine(outer, inner) = outer | (inner >> leb4_bits(outer))
     * Returns std::nullopt if either input is not a valid LEB4 path or if
     * leb4_bits(outer) + leb4_bits(inner) > 32.
     */
    static constexpr std::optional<uint32_t> leb4_combine(uint32_t outer, uint32_t inner) noexcept {
        if (!leb4_is_valid_path(outer) || !leb4_is_valid_path(inner)) {
            return std::nullopt;
        }
        uint8_t b_outer = leb4_bits(outer);
        uint8_t b_inner = leb4_bits(inner);
        if (b_outer + b_inner > 32) {
            return std::nullopt;
        }
        if (outer == 0) return inner;
        if (inner == 0) return outer;
        return outer | (inner >> b_outer);
    }

    /**
     * Constructs a 32-bit workerNonce from an effective LEB4 prefix and a rolling counter.
     */
    static constexpr uint32_t leb4_make_worker_nonce(uint32_t effective_prefix, uint32_t counter) noexcept {
        uint8_t budget = leb4_budget(effective_prefix);
        if (budget >= 32) return counter;
        if (budget == 0) return effective_prefix;
        uint32_t mask = (1U << budget) - 1U;
        return (effective_prefix & ~mask) | (counter & mask);
    }

    /**
     * Verifies whether a submitted worker_nonce conforms to the effective LEB4 prefix.
     */
    static constexpr bool is_valid_worker_nonce(uint32_t worker_nonce, uint32_t effective_prefix) noexcept {
        if (!leb4_is_valid_path(effective_prefix)) return false;
        uint8_t budget = leb4_budget(effective_prefix);
        if (budget >= 32) return true;
        if (budget == 0) return worker_nonce == effective_prefix;
        uint32_t mask = (1U << budget) - 1U;
        return (worker_nonce & ~mask) == (effective_prefix & ~mask);
    }

    /**
     * 3-argument overload kept for explicit budget checks.
     */
    static constexpr bool is_valid_worker_nonce(uint32_t worker_nonce, uint32_t effective_prefix, uint8_t nonce_budget) noexcept {
        if (nonce_budget >= 32) return true;
        if (nonce_budget == 0) return worker_nonce == effective_prefix;
        uint32_t mask = (1U << nonce_budget) - 1U;
        return (worker_nonce & ~mask) == (effective_prefix & ~mask);
    }

    /**
     * Total slots available across all LEB4 tiers that leave at least min_child_budget bits
     * given base_budget available parent bits.
     */
    static constexpr size_t max_slots_for_budget(uint8_t base_budget, uint8_t min_child_budget) noexcept {
        if (base_budget < min_child_budget) return 0;
        uint8_t max_bits_for_hop = base_budget - min_child_budget;
        uint8_t max_nibbles = max_bits_for_hop / 4;
        if (max_nibbles == 0) return 0;
        uint64_t total = 0;
        for (uint8_t tier = 0; tier < max_nibbles && tier < 8; ++tier) {
            total += 7ULL * (1ULL << (3 * tier));
        }
        if (total > 0xFFFFFFFFULL) return 0xFFFFFFFFU;
        return static_cast<size_t>(total);
    }

private:
    mutable std::mutex m_mutex;
    uint32_t m_base_prefix{0};
    uint8_t m_min_child_budget{8};
    uint32_t m_next_slot{0};
    std::vector<uint32_t> m_free_slots;
    size_t m_active_count{0};
};

} // namespace stratum_local
