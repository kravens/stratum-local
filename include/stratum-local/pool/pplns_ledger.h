#pragma once

#include "stratum-local/compat/script_builder.h"
#include <string>
#include <string_view>
#include <vector>
#include <deque>
#include <unordered_map>
#include <mutex>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>

namespace stratum_local {

/**
 * @brief Pool reward accounting engine mode.
 */
enum class AccountingMode {
    WORK_DECAY_EMA,  // Continuous PPLNS: Auto-scaling work-decayed moving average (default)
    FIFO_WINDOW,     // Discrete PPLNS: Classic rectangular sliding window of last N difficulty
    PROPORTIONAL     // Round-based: Proportional per block hunt, resets on found block
};

inline const char* accounting_mode_to_string(AccountingMode mode) {
    switch (mode) {
        case AccountingMode::WORK_DECAY_EMA: return "ema";
        case AccountingMode::FIFO_WINDOW: return "fifo";
        case AccountingMode::PROPORTIONAL: return "prop";
    }
    return "ema";
}

inline std::optional<AccountingMode> parse_accounting_mode(std::string_view str) {
    if (str == "ema" || str == "work-decay" || str == "continuous" || str == "decay") {
        return AccountingMode::WORK_DECAY_EMA;
    }
    if (str == "fifo" || str == "pplns" || str == "discrete" || str == "window") {
        return AccountingMode::FIFO_WINDOW;
    }
    if (str == "prop" || str == "proportional" || str == "round") {
        return AccountingMode::PROPORTIONAL;
    }
    return std::nullopt;
}

struct FoundBlockRecord {
    uint32_t height{0};
    std::string hash_hex;
    std::string finder_address;
    uint64_t total_reward_sats{0};
    uint64_t pool_fee_sats{0};
    uint64_t timestamp_ms{0};
};

struct ContributorStats {
    std::string address;
    double total_difficulty{0.0};
    uint64_t shares_accepted{0};
    uint64_t first_seen_ms{0};
    uint64_t last_seen_ms{0};
};

/// Current on-disk pool state format. Version 1 carried a nested "config"
/// object and the mode under it; version 2 records mode and window settings at
/// the top level and never applies them over the config file.
inline constexpr uint32_t kPoolStateVersion = 2;

/// Header fields a state file records about the run it came from.
struct PoolStateHeader {
    uint32_t version{0};
    std::string mode;
    double window_multiplier{0.0};
    double window_total_difficulty{0.0};
};

enum class StateCheck {
    MISSING,       // no file at the path
    OK,            // readable, supported version, valid mode
    MODE_MISMATCH, // caller compares header.mode against its configured mode
    CORRUPT,       // unreadable, unparsable, unsupported version or mode
};

/// Reads only the header of a state file, before any ledger is constructed.
/// Returns MODE_MISMATCH never; the caller compares `header.mode` itself.
StateCheck inspectStateFile(const std::string& path, PoolStateHeader& header, std::string& err);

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
    AccountingMode mode{AccountingMode::WORK_DECAY_EMA}; // Default to modern EMA
    double window_multiplier{720.0};                     // For EMA: M share intervals (720 = 2 hours @ 10s target)
    double window_total_difficulty{10000.0};             // For FIFO: Max cumulative diff in sliding window
    size_t max_shares{10000};                            // For FIFO: Max entries in window
    double pool_fee_percent{0.0};                        // e.g. 1.0 for 1% fee, 0.0 for 0%
    std::string pool_fee_address;                        // Address for pool fee
    uint64_t dust_threshold_sats{546};                   // Minimum output value (dust limit)
    uint64_t finder_reward_sats{546};                    // Active-share unallocatedSats left for SubmitShare.minerVouts
    std::string fallback_address;                        // Optional fallback address if window empty
    std::string state_file_path;                         // Optional on-disk backup file path
};

class PplnsLedger {
public:
    explicit PplnsLedger(PplnsConfig config = {});

    void setConfig(PplnsConfig config);
    const PplnsConfig& config() const;

    // Accountless Stratum Local native path: record share directly from SubmitShare.minerVouts
    // (Credits difficulty proportionally across all non-OP_RETURN TxOuts in miner_vouts)
    bool validateShareVouts(
        std::span<const uint8_t> miner_vouts,
        uint16_t miner_vout_count) const;

    bool recordShareFromVouts(
        std::span<const uint8_t> miner_vouts,
        uint16_t miner_vout_count,
        double difficulty,
        double active_pool_diff = 0.0);

    // Record a share directly for a raw scriptPubKey
    bool recordShareScript(
        std::span<const uint8_t> script_pubkey,
        double difficulty,
        const std::string& label = "",
        double active_pool_diff = 0.0);

    // Convenience helper: record a share from an address string (e.g. for unit tests or SV1 bridges)
    bool recordShare(const std::string& user_identity, double difficulty, double active_pool_diff = 0.0);

    // Handle block found event (records found block, resets round if PROP mode, triggers auto-save)
    void onBlockFound(
        uint32_t height,
        const std::string& hash_hex,
        const std::string& finder_addr,
        uint64_t reward_sats,
        uint64_t pool_fee_sats);

    // Compute current payout distributions for an available (unallocated) reward in satoshis
    std::vector<PplnsPayout> computePayouts(uint64_t available_sats) const;

    // Build contiguous consensus-serialized TxOut bytes (templateVouts) with associative prefixing:
    // Prepends pool PPLNS + fee outputs in front of base_template_vouts (V_pool || T_up) and
    // reserves out_unallocated_sats >= finder_reward_sats so downstream miners always populate
    // SubmitShare.minerVouts (and (V_miner || V_pool) || T_up == V_miner || (V_pool || T_up)).
    // weight_budget_wu is the remaining coinbase weight; outputs that no longer
    // fit are omitted and their sats folded into an included output, keeping
    // headroom for the miner's own submission. out_full_vout_wu is the weight of
    // every wanted payout output; out_full_vout_count, when set, receives their
    // count so callers can size the output-count CompactSize of the unfolded set.
    std::vector<uint8_t> buildTemplateVouts(
        uint64_t available_sats,
        const std::vector<uint8_t>& base_template_vouts,
        uint16_t base_vout_count,
        uint32_t weight_budget_wu,
        uint16_t& out_vout_count,
        uint64_t& out_unallocated_sats,
        uint64_t& out_full_vout_wu,
        uint64_t* out_full_vout_count = nullptr) const;

    // 4-argument overload (unlimited budget, allocates full available_sats)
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

    uint64_t totalSharesAccepted() const;
    uint64_t totalSharesRejected() const;
    double totalDifficultyAccepted() const;
    void recordRejectedShare();

    std::vector<FoundBlockRecord> getBlocksFound() const;
    std::unordered_map<std::string, ContributorStats> getContributorStats() const;

    void reset();

    // On-disk state backup and restore (supports all 3 accounting modes)
    bool saveState(const std::string& path) const;
    bool loadState(const std::string& path);
    std::string serializeStateJson() const;
    bool deserializeStateJson(std::string_view json_str);

    // Helper: parses identity/address into clean address & scriptPubKey
    static bool parseAddress(const std::string& identity, std::string& out_address, std::vector<uint8_t>& out_script);
    static std::string scriptToHex(std::span<const uint8_t> script);

private:
    mutable std::mutex m_mutex;
    PplnsConfig m_config;

    // Cumulative telemetry
    uint64_t m_total_shares_accepted{0};
    uint64_t m_total_shares_rejected{0};
    double m_total_difficulty_accepted{0.0};
    std::vector<FoundBlockRecord> m_blocks_found;
    std::unordered_map<std::string, ContributorStats> m_contributor_stats;

    // Shared contributor mappings: key (hex) -> script bytes and label
    std::unordered_map<std::string, std::vector<uint8_t>> m_script_bytes;
    std::unordered_map<std::string, std::string> m_script_labels;

    // 1. WORK_DECAY_EMA state
    double m_ema_total_weight{0.0};
    std::unordered_map<std::string, double> m_ema_weights;

    // 2. FIFO_WINDOW state
    std::deque<PplnsShare> m_fifo_window;
    double m_fifo_cumulative_diff{0.0};
    std::unordered_map<std::string, double> m_fifo_diff_sum;

    // 3. PROPORTIONAL state
    uint64_t m_round_number{1};
    double m_round_total_diff{0.0};
    std::unordered_map<std::string, double> m_round_diff_sum;

    void trimFifoWindowLocked();
    void recordShareEmaLocked(const std::string& key, double difficulty, double active_pool_diff);
    void recordShareFifoLocked(const std::string& key, double difficulty, const std::string& label, const std::vector<uint8_t>& script_vec, uint64_t timestamp_ms);
    void recordSharePropLocked(const std::string& key, double difficulty);

    std::string serializeStateJsonLocked() const;
    bool deserializeStateJsonLocked(std::string_view json_str);
    bool saveStateLocked(const std::string& path) const;
};

} // namespace stratum_local
