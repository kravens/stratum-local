#pragma once

#include <cstdint>
#include <cstddef>
#include <vector>
#include <array>
#include <string>
#include <chrono>

namespace stratum_local {

struct MiningJobData {
    uint32_t job_id{0};
    uint32_t version_rolling_mask{0x1fffffe0};
    std::chrono::steady_clock::time_point created_at{std::chrono::steady_clock::now()};
    uint32_t coinbase_version{2};
    uint32_t coinbase_sequence{0xFFFFFFFF};
    uint32_t coinbase_lock_time{0};
    uint32_t version{0};
    std::array<uint8_t, 32> prev_hash{};
    uint32_t nbits{0};
    uint32_t ntime{0};
    uint32_t height{0};
    uint16_t tx_count{1};
    uint64_t fees_sats{0};
    int64_t block_reward_remaining{0};
    uint64_t total_reward_sats{0};
    uint64_t total_sats{0};
    uint64_t unallocated_sats{0};
    std::vector<uint8_t> script_sig_head;
    std::vector<uint8_t> script_sig_tail;
    std::vector<uint8_t> template_graffiti;
    std::vector<uint8_t> witness_reserved;
    std::vector<uint8_t> template_vouts;
    uint16_t template_vout_count{0};
    std::vector<std::array<uint8_t, 32>> merkle_path;
    uint8_t graffiti_budget{32};
    uint8_t script_sig_len{0}; // 0 = dynamic open mode 2..100; >0 = exact closed mode

    // Consensus pre-validation template block data
    std::vector<uint8_t> raw_template_block;
    size_t vtx1_offset{0};
    uint64_t total_tx_count{1};
    uint32_t max_coinbase_weight{8000};
    uint32_t max_coinbase_sigops_cost{400};
    uint32_t coinbase_weight_budget{0};
};

struct CheckBlockResult {
    bool valid{false};
    std::string reason;
    std::string debug;
};

} // namespace stratum_local
