#pragma once

#include "stratum-local/compat/script_builder.h"
#include <string>
#include <vector>
#include <deque>
#include <unordered_map>
#include <mutex>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>

namespace stratum_local {

struct PplnsShare {
    std::string key;                         // Canonical lowercase hex of script_pubkey
    std::string address;                     // Optional human-readable label/address (if known)
    std::vector<uint8_t> script_pubkey;
    double difficulty{1.0};
    uint64_t timestamp_ms{0};
};

struct PplnsPayout {
    std::string address;                     // Address if known, otherwise hex(script_pubkey)
    std::vector<uint8_t> script_pubkey;
    uint64_t amount_sats{0};
    double share_ratio{0.0};
};

struct PplnsConfig {
    double window_total_difficulty{10000.0}; // Max cumulative diff in sliding window
    size_t max_shares{10000};                // Max entries in window
    double pool_fee_percent{0.0};            // e.g. 1.0 for 1% fee, 0.0 for 0%
    std::string pool_fee_address;            // Address for pool fee
    uint64_t dust_threshold_sats{546};       // Minimum output value (dust limit)
    uint64_t finder_reward_sats{546};        // Active-share unallocatedSats left for SubmitShare.minerVouts
    std::string fallback_address;            // Optional fallback address if window empty
};

class PplnsLedger {
public:
    explicit PplnsLedger(PplnsConfig config = {});

    void setConfig(PplnsConfig config);
    const PplnsConfig& config() const;

    // Accountless Stratum Local native path: record share directly from SubmitShare.minerVouts
    // (Credits difficulty proportionally across all non-OP_RETURN TxOuts in miner_vouts)
    bool recordShareFromVouts(
        std::span<const uint8_t> miner_vouts,
        uint16_t miner_vout_count,
        double difficulty);

    // Record a share directly for a raw scriptPubKey
    bool recordShareScript(
        std::span<const uint8_t> script_pubkey,
        double difficulty,
        const std::string& label = "");

    // Convenience helper: record a share from an address string (e.g. for unit tests or SV1 bridges)
    bool recordShare(const std::string& user_identity, double difficulty);

    // Compute current payout distributions for an available (unallocated) reward in satoshis
    std::vector<PplnsPayout> computePayouts(uint64_t available_sats) const;

    // Build contiguous consensus-serialized TxOut bytes (templateVouts) with associative prefixing:
    // Prepends pool PPLNS + fee outputs in front of base_template_vouts (V_pool || T_up) and
    // reserves out_unallocated_sats >= finder_reward_sats so downstream miners always populate
    // SubmitShare.minerVouts (and (V_miner || V_pool) || T_up == V_miner || (V_pool || T_up)).
    std::vector<uint8_t> buildTemplateVouts(
        uint64_t available_sats,
        const std::vector<uint8_t>& base_template_vouts,
        uint16_t base_vout_count,
        uint16_t& out_vout_count,
        uint64_t& out_unallocated_sats) const;

    // 4-argument overload (allocates full available_sats into templateVouts)
    std::vector<uint8_t> buildTemplateVouts(
        uint64_t available_sats,
        const std::vector<uint8_t>& base_template_vouts,
        uint16_t base_vout_count,
        uint16_t& out_vout_count) const;

    // Query stats
    size_t shareCount() const;
    double totalDifficulty() const;
    size_t activeContributorCount() const;
    double contributorDifficulty(const std::string& address_or_script_hex) const;
    double contributorDifficulty(std::span<const uint8_t> script_pubkey) const;
    void reset();

    // Helper: parses identity/address into clean address & scriptPubKey
    static bool parseAddress(const std::string& identity, std::string& out_address, std::vector<uint8_t>& out_script);
    static std::string scriptToHex(std::span<const uint8_t> script);

private:
    mutable std::mutex m_mutex;
    PplnsConfig m_config;
    std::deque<PplnsShare> m_window;
    double m_cumulative_difficulty{0.0};
    std::unordered_map<std::string, double> m_script_diff_sum;
    std::unordered_map<std::string, std::vector<uint8_t>> m_script_bytes;
    std::unordered_map<std::string, std::string> m_script_labels;

    void trimWindowLocked();
};

} // namespace stratum_local
