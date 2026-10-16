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

namespace stratum_local {

struct PplnsShare {
    std::string address;
    std::vector<uint8_t> script_pubkey;
    double difficulty{1.0};
    uint64_t timestamp_ms{0};
};

struct PplnsPayout {
    std::string address;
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
    std::string fallback_address;            // If window empty, payouts route here
};

class PplnsLedger {
public:
    explicit PplnsLedger(PplnsConfig config = {});

    void setConfig(PplnsConfig config);
    const PplnsConfig& config() const;

    // Record an accepted share from a worker
    bool recordShare(const std::string& user_identity, double difficulty);

    // Compute current payout distributions for a candidate block reward
    std::vector<PplnsPayout> computePayouts(uint64_t total_sats) const;

    // Build contiguous consensus-serialized TxOut bytes (templateVouts)
    // Preserves existing mandatory commitment outputs (e.g. SegWit commitment)
    std::vector<uint8_t> buildTemplateVouts(
        uint64_t total_sats,
        const std::vector<uint8_t>& base_template_vouts,
        uint16_t base_vout_count,
        uint16_t& out_vout_count) const;

    // Query stats
    size_t shareCount() const;
    double totalDifficulty() const;
    size_t activeContributorCount() const;
    double contributorDifficulty(const std::string& address) const;
    void reset();

    // Helper: parses identity (e.g. "bc1q...worker1" or "bc1q...") into clean address & scriptPubKey
    static bool parseAddress(const std::string& identity, std::string& out_address, std::vector<uint8_t>& out_script);

private:
    mutable std::mutex m_mutex;
    PplnsConfig m_config;
    std::deque<PplnsShare> m_window;
    double m_cumulative_difficulty{0.0};
    std::unordered_map<std::string, double> m_address_diff_sum;
    std::unordered_map<std::string, std::vector<uint8_t>> m_address_scripts;

    void trimWindowLocked();
};

} // namespace stratum_local
