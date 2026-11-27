#include "stratum-local/pool/pplns_ledger.h"
#include "stratum-local/common.h"
#include "stratum-local/json_utils.h"
#include "stratum-local/logging.h"
#include <cmath>
#include <chrono>
#include <cstring>
#include <algorithm>
#include <sstream>
#include <fstream>
#include <filesystem>
#include <iomanip>
#include <cctype>
#include <cstdio>

namespace stratum_local {

PplnsLedger::PplnsLedger(PplnsConfig config)
    : m_config(std::move(config)) {
    if (!m_config.state_file_path.empty()) {
        loadState(m_config.state_file_path);
    }
}

void PplnsLedger::setConfig(PplnsConfig config) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_config = std::move(config);
    if (m_config.mode == AccountingMode::FIFO_WINDOW) {
        trimFifoWindowLocked();
    }
}

const PplnsConfig& PplnsLedger::config() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_config;
}

std::string PplnsLedger::scriptToHex(std::span<const uint8_t> script) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(script.size() * 2);
    for (uint8_t b : script) {
        out.push_back(kHex[(b >> 4) & 0x0f]);
        out.push_back(kHex[b & 0x0f]);
    }
    return out;
}

bool PplnsLedger::parseAddress(
    const std::string& identity,
    std::string& out_address,
    std::vector<uint8_t>& out_script) {

    if (identity.empty()) return false;

    // Extract address before worker delimiter ('.', '_', or ':')
    auto delim_pos = identity.find_first_of("._:");
    std::string addr_candidate = (delim_pos == std::string::npos)
                               ? identity
                                : identity.substr(0, delim_pos);

    uint8_t script_buf[MAX_SCRIPTPUBKEY_LEN];
    size_t script_len = 0;
    if (address_to_scriptpubkey(addr_candidate.c_str(), script_buf, &script_len) == 0 && script_len > 0) {
        out_address = addr_candidate;
        out_script.assign(script_buf, script_buf + script_len);
        return true;
    }

    return false;
}

void PplnsLedger::recordShareEmaLocked(const std::string& key, double difficulty, double active_pool_diff) {
    double N = 0.0;
    if (active_pool_diff > 0.0) {
        N = m_config.window_multiplier * active_pool_diff;
    } else {
        N = std::max(m_config.window_total_difficulty, 1000.0);
    }

    double lambda = std::exp(-difficulty / N);

    // Decay existing contributor weights
    for (auto it = m_ema_weights.begin(); it != m_ema_weights.end(); ) {
        it->second *= lambda;
        if (it->second < 1e-9) {
            it = m_ema_weights.erase(it);
        } else {
            ++it;
        }
    }

    m_ema_weights[key] += difficulty;
    m_ema_total_weight = (m_ema_total_weight * lambda) + difficulty;
}

void PplnsLedger::recordShareFifoLocked(
    const std::string& key,
    double difficulty,
    const std::string& label,
    const std::vector<uint8_t>& script_vec,
    uint64_t timestamp_ms) {

    m_fifo_window.push_back(PplnsShare{key, label, script_vec, difficulty, timestamp_ms});
    m_fifo_cumulative_diff += difficulty;
    m_fifo_diff_sum[key] += difficulty;

    trimFifoWindowLocked();
}

void PplnsLedger::trimFifoWindowLocked() {
    while (m_fifo_window.size() > m_config.max_shares ||
          (m_fifo_cumulative_diff > m_config.window_total_difficulty && m_fifo_window.size() > 1)) {

        const auto& oldest = m_fifo_window.front();
        m_fifo_cumulative_diff -= oldest.difficulty;
        if (m_fifo_cumulative_diff < 0.0) m_fifo_cumulative_diff = 0.0;

        auto it = m_fifo_diff_sum.find(oldest.key);
        if (it != m_fifo_diff_sum.end()) {
            it->second -= oldest.difficulty;
            if (it->second <= 1e-9) {
                m_fifo_diff_sum.erase(it);
            }
        }

        m_fifo_window.pop_front();
    }
}

void PplnsLedger::recordSharePropLocked(const std::string& key, double difficulty) {
    m_round_diff_sum[key] += difficulty;
    m_round_total_diff += difficulty;
}

bool PplnsLedger::recordShareScript(
    std::span<const uint8_t> script_pubkey,
    double difficulty,
    const std::string& label,
    double active_pool_diff) {

    if (difficulty <= 0.0 || script_pubkey.size() < 2 || script_pubkey.size() > MAX_SCRIPTPUBKEY_LEN) {
        return false;
    }
    // Prohibit OP_RETURN (0x6a) as a miner payout script
    if (script_pubkey[0] == 0x6a) {
        return false;
    }

    std::string key = scriptToHex(script_pubkey);
    std::vector<uint8_t> script_vec(script_pubkey.begin(), script_pubkey.end());
    std::string resolved_label = label.empty() ? key : label;

    auto now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());

    std::lock_guard<std::mutex> lock(m_mutex);

    // 1. Cumulative telemetry update
    m_total_shares_accepted++;
    m_total_difficulty_accepted += difficulty;

    auto& stats = m_contributor_stats[key];
    stats.address = resolved_label;
    stats.total_difficulty += difficulty;
    stats.shares_accepted++;
    stats.last_seen_ms = now_ms;
    if (stats.first_seen_ms == 0) {
        stats.first_seen_ms = now_ms;
    }

    m_script_bytes[key] = script_vec;
    if (!label.empty() || m_script_labels.find(key) == m_script_labels.end()) {
        m_script_labels[key] = resolved_label;
    }

    // 2. Mode-specific share recording
    if (m_config.mode == AccountingMode::WORK_DECAY_EMA) {
        recordShareEmaLocked(key, difficulty, active_pool_diff);
    } else if (m_config.mode == AccountingMode::FIFO_WINDOW) {
        recordShareFifoLocked(key, difficulty, resolved_label, script_vec, now_ms);
    } else if (m_config.mode == AccountingMode::PROPORTIONAL) {
        recordSharePropLocked(key, difficulty);
    }

    return true;
}

namespace {

struct ParsedPayoutVout {
    uint64_t value{0};
    std::vector<uint8_t> script;
};

// Parses serialized miner_vouts into spendable payout outputs, skipping valid
// 0-sat OP_RETURN tag/commitment outputs (BIP §2.2). Returns false on malformed
// serialization, non-zero OP_RETURN, 0-sat spendable outputs, or value overflow.
bool parse_payout_vouts(
    std::span<const uint8_t> miner_vouts,
    uint16_t miner_vout_count,
    std::vector<ParsedPayoutVout>* out_parsed,
    uint64_t& out_total_val) {

    out_total_val = 0;
    if (out_parsed != nullptr) {
        out_parsed->clear();
        out_parsed->reserve(miner_vout_count);
    }

    size_t offset = 0;
    for (uint16_t i = 0; i < miner_vout_count; ++i) {
        if (offset + 9 > miner_vouts.size()) return false;

        uint64_t n_val = 0;
        for (size_t b = 0; b < 8; ++b) {
            n_val |= static_cast<uint64_t>(miner_vouts[offset + b]) << (8 * b);
        }
        offset += 8;

        uint64_t spk_len = 0;
        size_t cs_len = 0;
        if (!read_compact_size(miner_vouts.subspan(offset), spk_len, cs_len)) {
            return false;
        }
        offset += cs_len;

        if (spk_len < 2 || spk_len > MAX_SCRIPTPUBKEY_LEN || spk_len > miner_vouts.size() - offset) {
            return false;
        }

        const uint8_t* spk_ptr = miner_vouts.data() + offset;
        offset += static_cast<size_t>(spk_len);

        if (spk_ptr[0] == 0x6a) {
            if (n_val != 0) {
                return false;
            }
            continue;
        }
        if (n_val == 0 || n_val > UINT64_MAX - out_total_val) {
            return false;
        }

        out_total_val += n_val;
        if (out_parsed != nullptr) {
            out_parsed->push_back(ParsedPayoutVout{
                n_val, std::vector<uint8_t>(spk_ptr, spk_ptr + spk_len)});
        }
    }

    return offset == miner_vouts.size();
}

} // anonymous namespace

bool PplnsLedger::validateShareVouts(
    std::span<const uint8_t> miner_vouts,
    uint16_t miner_vout_count) const {

    auto has_valid_fallback = [&]() -> bool {
        std::string fb_addr;
        std::vector<uint8_t> fb_script;
        std::lock_guard<std::mutex> lock(m_mutex);
        return !m_config.fallback_address.empty() &&
               parseAddress(m_config.fallback_address, fb_addr, fb_script) &&
               fb_script.size() >= 2 &&
               fb_script.size() <= MAX_SCRIPTPUBKEY_LEN &&
               fb_script[0] != 0x6a;
    };

    if (miner_vouts.empty() || miner_vout_count == 0) {
        return has_valid_fallback();
    }

    uint64_t total_val = 0;
    if (!parse_payout_vouts(miner_vouts, miner_vout_count, nullptr, total_val)) {
        return false;
    }
    return total_val > 0 || has_valid_fallback();
}

bool PplnsLedger::recordShareFromVouts(
    std::span<const uint8_t> miner_vouts,
    uint16_t miner_vout_count,
    double difficulty,
    double active_pool_diff) {

    if (difficulty <= 0.0) return false;

    auto record_fallback = [&]() -> bool {
        std::string fb_addr;
        std::vector<uint8_t> fb_script;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_config.fallback_address.empty() || !parseAddress(m_config.fallback_address, fb_addr, fb_script)) {
                return false;
            }
        }
        return recordShareScript(fb_script, difficulty, fb_addr, active_pool_diff);
    };

    if (miner_vouts.empty() || miner_vout_count == 0) {
        return record_fallback();
    }

    std::vector<ParsedPayoutVout> parsed;
    uint64_t total_val = 0;
    if (!parse_payout_vouts(miner_vouts, miner_vout_count, &parsed, total_val)) {
        return false;
    }
    if (parsed.empty() || total_val == 0) {
        return record_fallback();
    }

    for (const auto& pv : parsed) {
        double weight = static_cast<double>(pv.value) / static_cast<double>(total_val);
        if (!recordShareScript(pv.script, difficulty * weight, "", active_pool_diff)) {
            return false;
        }
    }
    return true;
}

bool PplnsLedger::recordShare(const std::string& user_identity, double difficulty, double active_pool_diff) {
    if (difficulty <= 0.0) return false;

    std::string addr;
    std::vector<uint8_t> script;
    if (!parseAddress(user_identity, addr, script)) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_config.fallback_address.empty()) {
            if (!parseAddress(m_config.fallback_address, addr, script)) {
                return false;
            }
        } else {
            return false;
        }
    }

    return recordShareScript(script, difficulty, addr, active_pool_diff);
}

void PplnsLedger::recordRejectedShare() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_total_shares_rejected++;
}

void PplnsLedger::onBlockFound(
    uint32_t height,
    const std::string& hash_hex,
    const std::string& finder_addr,
    uint64_t reward_sats,
    uint64_t pool_fee_sats) {

    std::lock_guard<std::mutex> lock(m_mutex);
    uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());

    m_blocks_found.push_back(FoundBlockRecord{
        height, hash_hex, finder_addr, reward_sats, pool_fee_sats, now_ms
    });

    if (m_config.mode == AccountingMode::PROPORTIONAL) {
        m_round_number++;
        m_round_total_diff = 0.0;
        m_round_diff_sum.clear();
    }

    if (!m_config.state_file_path.empty()) {
        saveStateLocked(m_config.state_file_path);
    }
}

std::vector<PplnsPayout> PplnsLedger::computePayouts(uint64_t available_sats) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (available_sats == 0 || available_sats < m_config.dust_threshold_sats) {
        return {};
    }

    std::vector<PplnsPayout> payouts;

    // Validate optional pool fee address upfront
    std::string fee_addr;
    std::vector<uint8_t> fee_script;
    bool has_valid_fee_addr = (!m_config.pool_fee_address.empty() &&
                               parseAddress(m_config.pool_fee_address, fee_addr, fee_script));

    // Deduct pool fee only if a valid pool fee address is configured
    uint64_t pool_fee_sats = 0;
    if (m_config.pool_fee_percent > 0.0 && has_valid_fee_addr) {
        pool_fee_sats = static_cast<uint64_t>(
            std::floor((static_cast<double>(available_sats) * m_config.pool_fee_percent) / 100.0));
    }
    uint64_t distributable_sats = (available_sats > pool_fee_sats) ? (available_sats - pool_fee_sats) : 0;

    // Collect active contributors based on current mode
    struct ContributorEntry {
        std::string key;
        std::string label;
        double diff;
    };
    std::vector<ContributorEntry> sorted_contributors;
    double total_active_diff = 0.0;

    if (m_config.mode == AccountingMode::WORK_DECAY_EMA) {
        total_active_diff = m_ema_total_weight;
        sorted_contributors.reserve(m_ema_weights.size());
        for (const auto& [key, weight] : m_ema_weights) {
            if (weight > 1e-9) {
                auto l_it = m_script_labels.find(key);
                std::string label = (l_it != m_script_labels.end()) ? l_it->second : key;
                sorted_contributors.push_back(ContributorEntry{key, label, weight});
            }
        }
    } else if (m_config.mode == AccountingMode::FIFO_WINDOW) {
        total_active_diff = m_fifo_cumulative_diff;
        sorted_contributors.reserve(m_fifo_diff_sum.size());
        for (const auto& [key, diff] : m_fifo_diff_sum) {
            if (diff > 1e-9) {
                auto l_it = m_script_labels.find(key);
                std::string label = (l_it != m_script_labels.end()) ? l_it->second : key;
                sorted_contributors.push_back(ContributorEntry{key, label, diff});
            }
        }
    } else if (m_config.mode == AccountingMode::PROPORTIONAL) {
        total_active_diff = m_round_total_diff;
        sorted_contributors.reserve(m_round_diff_sum.size());
        for (const auto& [key, diff] : m_round_diff_sum) {
            if (diff > 1e-9) {
                auto l_it = m_script_labels.find(key);
                std::string label = (l_it != m_script_labels.end()) ? l_it->second : key;
                sorted_contributors.push_back(ContributorEntry{key, label, diff});
            }
        }
    }

    if (sorted_contributors.empty() || total_active_diff <= 0.0) {
        if (!m_config.fallback_address.empty()) {
            std::string fallback_addr;
            std::vector<uint8_t> fallback_script;
            if (parseAddress(m_config.fallback_address, fallback_addr, fallback_script) &&
                distributable_sats >= m_config.dust_threshold_sats) {
                payouts.push_back(PplnsPayout{fallback_addr, fallback_script, distributable_sats, 1.0});
            }
        }
    } else {
        std::sort(sorted_contributors.begin(), sorted_contributors.end(),
                  [](const ContributorEntry& a, const ContributorEntry& b) {
                      if (std::abs(a.diff - b.diff) > 1e-9) {
                          return a.diff > b.diff;
                      }
                      return a.label < b.label;
                  });

        uint64_t allocated_sats = 0;
        for (const auto& c : sorted_contributors) {
            double ratio = c.diff / total_active_diff;
            uint64_t share_sats = static_cast<uint64_t>(std::floor(static_cast<double>(distributable_sats) * ratio));

            if (share_sats >= m_config.dust_threshold_sats) {
                auto s_it = m_script_bytes.find(c.key);
                if (s_it != m_script_bytes.end()) {
                    payouts.push_back(PplnsPayout{c.label, s_it->second, share_sats, ratio});
                    allocated_sats += share_sats;
                }
            }
        }

        // Remainder satoshis (from floor truncation or sub-dust shares)
        uint64_t rem_sats = (distributable_sats > allocated_sats) ? (distributable_sats - allocated_sats) : 0;
        if (rem_sats > 0) {
            if (has_valid_fee_addr && (pool_fee_sats + rem_sats) >= m_config.dust_threshold_sats) {
                pool_fee_sats += rem_sats;
            } else if (!payouts.empty()) {
                payouts[0].amount_sats += rem_sats + pool_fee_sats;
                pool_fee_sats = 0;
            }
        } else if (pool_fee_sats > 0 && pool_fee_sats < m_config.dust_threshold_sats && !payouts.empty()) {
            payouts[0].amount_sats += pool_fee_sats;
            pool_fee_sats = 0;
        }
    }

    // Sort miner payouts deterministically: descending by amount_sats, then lexicographically by address/label
    std::sort(payouts.begin(), payouts.end(),
              [](const PplnsPayout& a, const PplnsPayout& b) {
                  if (a.amount_sats != b.amount_sats) {
                      return a.amount_sats > b.amount_sats;
                  }
                  return a.address < b.address;
              });

    // Append pool fee payout if above dust
    if (pool_fee_sats >= m_config.dust_threshold_sats && has_valid_fee_addr) {
        payouts.push_back(PplnsPayout{
            fee_addr,
            fee_script,
            pool_fee_sats,
            static_cast<double>(pool_fee_sats) / static_cast<double>(available_sats)
        });
    }

    return payouts;
}

std::vector<uint8_t> PplnsLedger::buildTemplateVouts(
    uint64_t available_sats,
    const std::vector<uint8_t>& base_template_vouts,
    uint16_t base_vout_count,
    uint32_t weight_budget_wu,
    uint16_t& out_vout_count,
    uint64_t& out_unallocated_sats,
    uint64_t& out_full_vout_wu,
    uint64_t* out_full_vout_count) const {

    std::vector<uint8_t> out_vouts;
    out_vout_count = 0;
    out_unallocated_sats = 0;
    out_full_vout_wu = 0;
    if (out_full_vout_count != nullptr) {
        *out_full_vout_count = 0;
    }

    uint64_t dust = 546;
    uint64_t finder_reserve = 546;
    bool cold_start_no_fallback = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dust = m_config.dust_threshold_sats;
        finder_reserve = std::max(m_config.finder_reward_sats, dust);
        
        double current_diff = 0.0;
        if (m_config.mode == AccountingMode::WORK_DECAY_EMA) current_diff = m_ema_total_weight;
        else if (m_config.mode == AccountingMode::FIFO_WINDOW) current_diff = m_fifo_cumulative_diff;
        else if (m_config.mode == AccountingMode::PROPORTIONAL) current_diff = m_round_total_diff;

        cold_start_no_fallback = (current_diff <= 0.0) && m_config.fallback_address.empty();
    }

    if (available_sats == 0 || available_sats < dust) {
        return {};
    }

    // Reserve finder_reserve in out_unallocated_sats so downstream miners always populate
    // SubmitShare.minerVouts with their payout scriptPubKey(s).
    uint64_t pool_budget_sats = 0;
    if (cold_start_no_fallback) {
        pool_budget_sats = available_sats;
    } else if (available_sats >= finder_reserve + dust) {
        pool_budget_sats = available_sats - finder_reserve;
    }

    uint64_t pool_allocated_sats = 0;
    if (pool_budget_sats >= dust) {
        auto payouts = computePayouts(pool_budget_sats);
        uint64_t candidate_sum = 0;
        for (const auto& p : payouts) candidate_sum += p.amount_sats;

        if (available_sats >= candidate_sum + finder_reserve) {
            // Every share reports an absolute coinbase weight that already
            // includes the miner's own additions, so the upstream sized this
            // budget for the full payout set and the miner. Fit payouts into
            // weight_budget_wu verbatim (0 means no pool outputs fit; callers
            // that want an unbounded build pass UINT32_MAX explicitly).
            const uint64_t budget_wu = weight_budget_wu;
            uint64_t used_sigops_cost = 0;
            {
                size_t off = 0;
                std::span<const uint8_t> base_span(base_template_vouts);
                for (uint16_t b = 0; b < base_vout_count && off + 8 < base_span.size(); ++b) {
                    off += 8;
                    uint64_t slen = 0;
                    size_t cslen = 0;
                    if (!read_compact_size(base_span.subspan(off), slen, cslen)) break;
                    off += cslen;
                    if (slen > base_span.size() - off) break;
                    used_sigops_cost += static_cast<uint64_t>(
                        count_legacy_sigops(base_span.subspan(off, static_cast<size_t>(slen)))) * 4ULL;
                    off += static_cast<size_t>(slen);
                }
            }
            // Match Bitcoin Core's scaled coinbase sigop reserve for the current
            // weight budget, leaving 4 sigop cost headroom for a downstream miner
            // P2PKH claim output.
            const uint64_t effective_reserve_wu = (budget_wu >= MAX_BLOCK_RESERVED_WEIGHT)
                ? MAX_BLOCK_RESERVED_WEIGHT
                : std::min<uint64_t>(budget_wu + kCoinbaseEnvelopeWeightWu, MAX_BLOCK_RESERVED_WEIGHT);
            const uint64_t coinbase_sigops_cap =
                derive_coinbase_sigops_reserve(static_cast<uint32_t>(effective_reserve_wu));
            const uint64_t max_pool_sigops_cost = (coinbase_sigops_cap > 4) ? (coinbase_sigops_cap - 4) : 0;

            std::vector<bool> included(payouts.size(), false);
            size_t fold_index = payouts.size();
            uint64_t dropped_sats = 0;
            size_t dropped_count = 0;
            size_t included_count = 0;
            uint64_t used_wu = 0;
            if (out_full_vout_count != nullptr) {
                *out_full_vout_count = payouts.size();
            }

            for (size_t i = 0; i < payouts.size(); ++i) {
                size_t out_bytes = 8 + compact_size_len(payouts[i].script_pubkey.size()) +
                    payouts[i].script_pubkey.size();
                uint64_t need_wu = static_cast<uint64_t>(out_bytes) * 4;
                uint64_t need_sigops_cost = static_cast<uint64_t>(
                    count_legacy_sigops(payouts[i].script_pubkey)) * 4ULL;
                out_full_vout_wu += need_wu;

                uint64_t varint_wu = static_cast<uint64_t>(
                    vout_count_varint_delta_bytes(base_vout_count, included_count + 1)) * 4ULL;
                // Keep at least one UInt16 slot free for the downstream miner's claim output.
                const bool count_overflow =
                    (static_cast<uint64_t>(base_vout_count) + included_count + 1 >= UINT16_MAX);
                const bool sigops_overflow =
                    (used_sigops_cost + need_sigops_cost > max_pool_sigops_cost);
                if (count_overflow || sigops_overflow || used_wu + need_wu + varint_wu > budget_wu) {
                    dropped_sats += payouts[i].amount_sats;
                    ++dropped_count;
                    continue;
                }
                included[i] = true;
                ++included_count;
                used_wu += need_wu;
                used_sigops_cost += need_sigops_cost;
                // Payouts are sorted largest-first, so the first included entry
                // (the largest contributor, or the fee if nothing else fits)
                // absorbs the shares that did not fit.
                if (fold_index == payouts.size()) fold_index = i;
            }

            if (dropped_sats > 0) {
                if (fold_index < payouts.size()) {
                    payouts[fold_index].amount_sats += dropped_sats;
                    SL_LOG_WARN("[JOB] Coinbase budget exhausted: omitted "
                                << dropped_count << " payout output(s), folded "
                                << dropped_sats << " sats into an included output");
                } else {
                    SL_LOG_WARN("[JOB] Coinbase budget exhausted: omitted "
                                << dropped_count << " payout output(s), "
                                << dropped_sats << " sats left unallocated");
                }
            }

            out_vouts.reserve(static_cast<size_t>(used_wu / 4) + base_template_vouts.size());
            for (size_t i = 0; i < payouts.size(); ++i) {
                if (!included[i]) continue;
                const auto& p = payouts[i];
                uint8_t out_buf[MAX_COINBASE_OUTPUT_LEN];
                size_t written = build_coinbase_output(
                    out_buf, sizeof(out_buf), p.amount_sats, p.script_pubkey.data(), p.script_pubkey.size());
                if (written > 0) {
                    out_vouts.insert(out_vouts.end(), out_buf, out_buf + written);
                    out_vout_count++;
                    pool_allocated_sats += p.amount_sats;
                }
            }
        }
    }

    out_unallocated_sats = (available_sats > pool_allocated_sats)
                         ? (available_sats - pool_allocated_sats)
                         : 0;

    // Append upstream base_template_vouts verbatim
    if (!base_template_vouts.empty() && base_vout_count > 0) {
        out_vouts.insert(out_vouts.end(), base_template_vouts.begin(), base_template_vouts.end());
        out_vout_count += base_vout_count;
    }

    return out_vouts;
}

std::vector<uint8_t> PplnsLedger::buildTemplateVouts(
    uint64_t available_sats,
    const std::vector<uint8_t>& base_template_vouts,
    uint16_t base_vout_count,
    uint16_t& out_vout_count) const {

    uint64_t unused_unallocated = 0;
    uint64_t unused_full_wu = 0;
    return buildTemplateVouts(available_sats, base_template_vouts, base_vout_count,
                              UINT32_MAX, out_vout_count, unused_unallocated, unused_full_wu);
}

size_t PplnsLedger::shareCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_config.mode == AccountingMode::FIFO_WINDOW) {
        return m_fifo_window.size();
    }
    return m_total_shares_accepted;
}

double PplnsLedger::totalDifficulty() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_config.mode == AccountingMode::WORK_DECAY_EMA) {
        return m_ema_total_weight;
    } else if (m_config.mode == AccountingMode::FIFO_WINDOW) {
        return m_fifo_cumulative_diff;
    } else if (m_config.mode == AccountingMode::PROPORTIONAL) {
        return m_round_total_diff;
    }
    return 0.0;
}

size_t PplnsLedger::activeContributorCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_config.mode == AccountingMode::WORK_DECAY_EMA) {
        return m_ema_weights.size();
    } else if (m_config.mode == AccountingMode::FIFO_WINDOW) {
        return m_fifo_diff_sum.size();
    } else if (m_config.mode == AccountingMode::PROPORTIONAL) {
        return m_round_diff_sum.size();
    }
    return 0;
}

double PplnsLedger::contributorDifficulty(std::span<const uint8_t> script_pubkey) const {
    std::string key = scriptToHex(script_pubkey);
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_config.mode == AccountingMode::WORK_DECAY_EMA) {
        auto it = m_ema_weights.find(key);
        return (it != m_ema_weights.end()) ? it->second : 0.0;
    } else if (m_config.mode == AccountingMode::FIFO_WINDOW) {
        auto it = m_fifo_diff_sum.find(key);
        return (it != m_fifo_diff_sum.end()) ? it->second : 0.0;
    } else if (m_config.mode == AccountingMode::PROPORTIONAL) {
        auto it = m_round_diff_sum.find(key);
        return (it != m_round_diff_sum.end()) ? it->second : 0.0;
    }
    return 0.0;
}

double PplnsLedger::contributorDifficulty(const std::string& address_or_script_hex) const {
    std::string addr;
    std::vector<uint8_t> script;
    std::string key = address_or_script_hex;
    if (parseAddress(address_or_script_hex, addr, script)) {
        key = scriptToHex(script);
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_config.mode == AccountingMode::WORK_DECAY_EMA) {
        auto it = m_ema_weights.find(key);
        return (it != m_ema_weights.end()) ? it->second : 0.0;
    } else if (m_config.mode == AccountingMode::FIFO_WINDOW) {
        auto it = m_fifo_diff_sum.find(key);
        return (it != m_fifo_diff_sum.end()) ? it->second : 0.0;
    } else if (m_config.mode == AccountingMode::PROPORTIONAL) {
        auto it = m_round_diff_sum.find(key);
        return (it != m_round_diff_sum.end()) ? it->second : 0.0;
    }
    return 0.0;
}

uint64_t PplnsLedger::totalSharesAccepted() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_total_shares_accepted;
}

uint64_t PplnsLedger::totalSharesRejected() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_total_shares_rejected;
}

double PplnsLedger::totalDifficultyAccepted() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_total_difficulty_accepted;
}

std::vector<FoundBlockRecord> PplnsLedger::getBlocksFound() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_blocks_found;
}

std::unordered_map<std::string, ContributorStats> PplnsLedger::getContributorStats() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_contributor_stats;
}

void PplnsLedger::reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_total_shares_accepted = 0;
    m_total_shares_rejected = 0;
    m_total_difficulty_accepted = 0.0;
    m_blocks_found.clear();
    m_contributor_stats.clear();
    m_script_bytes.clear();
    m_script_labels.clear();

    m_ema_total_weight = 0.0;
    m_ema_weights.clear();

    m_fifo_window.clear();
    m_fifo_cumulative_diff = 0.0;
    m_fifo_diff_sum.clear();

    m_round_number = 1;
    m_round_total_diff = 0.0;
    m_round_diff_sum.clear();
}

std::string PplnsLedger::serializeStateJson() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return serializeStateJsonLocked();
}

std::string PplnsLedger::serializeStateJsonLocked() const {
    std::ostringstream ss;
    // The accounting mode and its window settings are recorded, but the values
    // in the config file always win on load. They are here so a mode change can
    // be refused and a window change can be reported.
    ss << "{\n";
    ss << "  \"version\": 2,\n";
    ss << "  \"mode\": \"" << accounting_mode_to_string(m_config.mode) << "\",\n";
    ss << "  \"window_multiplier\": " << m_config.window_multiplier << ",\n";
    ss << "  \"window_total_difficulty\": " << m_config.window_total_difficulty << ",\n";
    ss << "  \"total_shares_accepted\": " << m_total_shares_accepted << ",\n";
    ss << "  \"total_shares_rejected\": " << m_total_shares_rejected << ",\n";
    ss << "  \"total_difficulty_accepted\": " << std::setprecision(12) << m_total_difficulty_accepted << ",\n";

    // blocks_found
    ss << "  \"blocks_found\": [\n";
    for (size_t i = 0; i < m_blocks_found.size(); ++i) {
        const auto& b = m_blocks_found[i];
        ss << "    {\"height\": " << b.height
           << ", \"hash\": \"" << escape_json(b.hash_hex) << "\""
           << ", \"finder\": \"" << escape_json(b.finder_address) << "\""
           << ", \"reward_sats\": " << b.total_reward_sats
           << ", \"pool_fee_sats\": " << b.pool_fee_sats
           << ", \"timestamp_ms\": " << b.timestamp_ms
           << "}" << (i + 1 < m_blocks_found.size() ? ",\n" : "\n");
    }
    ss << "  ],\n";

    // contributors
    ss << "  \"contributors\": {\n";
    size_t c_idx = 0;
    for (const auto& [k, c] : m_contributor_stats) {
        ss << "    \"" << k << "\": {"
           << "\"address\": \"" << escape_json(c.address) << "\", "
           << "\"total_diff\": " << c.total_difficulty << ", "
           << "\"shares_accepted\": " << c.shares_accepted << ", "
           << "\"first_seen_ms\": " << c.first_seen_ms << ", "
           << "\"last_seen_ms\": " << c.last_seen_ms << "}"
           << (++c_idx < m_contributor_stats.size() ? ",\n" : "\n");
    }
    ss << "  },\n";

    // Only the active mode's block is written; the others would be empty anyway.
    if (m_config.mode == AccountingMode::WORK_DECAY_EMA) {
        ss << "  \"ema_state\": {\n";
        ss << "    \"total_weight\": " << m_ema_total_weight << ",\n";
        ss << "    \"weights\": {\n";
        size_t e_idx = 0;
        for (const auto& [k, w] : m_ema_weights) {
            ss << "      \"" << k << "\": " << w << (++e_idx < m_ema_weights.size() ? ",\n" : "\n");
        }
        ss << "    }\n";
        ss << "  }\n";
    } else if (m_config.mode == AccountingMode::FIFO_WINDOW) {
        ss << "  \"fifo_state\": {\n";
        ss << "    \"cumulative_diff\": " << m_fifo_cumulative_diff << ",\n";
        ss << "    \"shares\": [\n";
        for (size_t i = 0; i < m_fifo_window.size(); ++i) {
            const auto& s = m_fifo_window[i];
            ss << "      {\"key\": \"" << s.key << "\", "
               << "\"diff\": " << s.difficulty << ", "
               << "\"timestamp_ms\": " << s.timestamp_ms << ", "
               << "\"label\": \"" << escape_json(s.address) << "\"}"
               << (i + 1 < m_fifo_window.size() ? ",\n" : "\n");
        }
        ss << "    ]\n";
        ss << "  }\n";
    } else {
        ss << "  \"prop_state\": {\n";
        ss << "    \"round_number\": " << m_round_number << ",\n";
        ss << "    \"round_total_diff\": " << m_round_total_diff << ",\n";
        ss << "    \"weights\": {\n";
        size_t p_idx = 0;
        for (const auto& [k, w] : m_round_diff_sum) {
            ss << "      \"" << k << "\": " << w << (++p_idx < m_round_diff_sum.size() ? ",\n" : "\n");
        }
        ss << "    }\n";
        ss << "  }\n";
    }
    ss << "}\n";
    return ss.str();
}

bool PplnsLedger::saveState(const std::string& path) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return saveStateLocked(path);
}

bool PplnsLedger::saveStateLocked(const std::string& path) const {
    if (path.empty()) return false;
    std::string tmp_path = path + ".tmp";
    std::ofstream out(tmp_path, std::ios::trunc);
    if (!out.is_open()) return false;

    out << serializeStateJsonLocked();
    out.flush();
    if (!out.good()) {
        out.close();
        std::remove(tmp_path.c_str());
        return false;
    }
    out.close();

    return (std::rename(tmp_path.c_str(), path.c_str()) == 0);
}

bool PplnsLedger::loadState(const std::string& path) {
    if (path.empty()) return false;
    std::ifstream in(path);
    if (!in.is_open()) return false;

    std::string json_str((std::istreambuf_iterator<char>(in)),
                          std::istreambuf_iterator<char>());
    in.close();

    std::lock_guard<std::mutex> lock(m_mutex);
    bool ok = deserializeStateJsonLocked(json_str);
    if (ok) trimFifoWindowLocked();
    return ok;
}

StateCheck inspectStateFile(const std::string& path, PoolStateHeader& header, std::string& err) {
    header = {};
    if (!std::filesystem::exists(path)) {
        err = "no state file at " + path;
        return StateCheck::MISSING;
    }

    std::ifstream in(path);
    if (!in.is_open()) {
        err = "cannot read " + path;
        return StateCheck::CORRUPT;
    }
    std::string json_str((std::istreambuf_iterator<char>(in)),
                          std::istreambuf_iterator<char>());
    in.close();
    std::string_view json = trim_whitespace(json_str);
    if (json.empty() || json.front() != '{' || json.back() != '}') {
        err = path + " is not a JSON object";
        return StateCheck::CORRUPT;
    }

    std::string_view val;
    if (find_json_value(json, "version", val) != std::string_view::npos) {
        header.version = static_cast<uint32_t>(std::strtoul(std::string(val).c_str(), nullptr, 10));
    }
    if (header.version == 0 || header.version > kPoolStateVersion) {
        err = path + " has unsupported version " + std::to_string(header.version);
        return StateCheck::CORRUPT;
    }

    std::string_view mode_val;
    if (find_json_value(json, "mode", mode_val) == std::string_view::npos) {
        std::string_view cfg_val;
        if (find_json_value(json, "config", cfg_val) != std::string_view::npos) {
            (void)find_json_value(cfg_val, "mode", mode_val);
        }
        if (mode_val.empty()) {
            err = path + " records no accounting mode";
            return StateCheck::CORRUPT;
        }
    }
    header.mode = unescape_json(mode_val);
    if (!parse_accounting_mode(header.mode)) {
        err = path + " records unknown accounting mode \"" + header.mode + "\"";
        return StateCheck::CORRUPT;
    }

    std::string_view window_val;
    if (find_json_value(json, "window_multiplier", window_val) != std::string_view::npos) {
        header.window_multiplier = std::strtod(std::string(window_val).c_str(), nullptr);
    }
    if (find_json_value(json, "window_total_difficulty", window_val) != std::string_view::npos) {
        header.window_total_difficulty = std::strtod(std::string(window_val).c_str(), nullptr);
    }

    return StateCheck::OK;
}

bool PplnsLedger::deserializeStateJson(std::string_view json_str) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return deserializeStateJsonLocked(json_str);
}

bool PplnsLedger::deserializeStateJsonLocked(std::string_view json_str) {
    json_str = trim_whitespace(json_str);
    if (json_str.empty() || json_str.front() != '{' || json_str.back() != '}') {
        return false;
    }

    std::string_view val;
    if (find_json_value(json_str, "total_shares_accepted", val) != std::string_view::npos) {
        m_total_shares_accepted = std::strtoull(std::string(val).c_str(), nullptr, 10);
    }
    if (find_json_value(json_str, "total_shares_rejected", val) != std::string_view::npos) {
        m_total_shares_rejected = std::strtoull(std::string(val).c_str(), nullptr, 10);
    }
    if (find_json_value(json_str, "total_difficulty_accepted", val) != std::string_view::npos) {
        m_total_difficulty_accepted = std::strtod(std::string(val).c_str(), nullptr);
    }

    // The recorded mode is adopted. Window and fee settings are not: the config
    // file always wins, so those keys only serve the mode gate and the drift
    // warning. Version 1 files may carry the mode only under "config".
    if (find_json_value(json_str, "mode", val) == std::string_view::npos) {
        std::string_view cfg_val;
        if (find_json_value(json_str, "config", cfg_val) != std::string_view::npos &&
            find_json_value(cfg_val, "mode", val) != std::string_view::npos) {
            auto m = parse_accounting_mode(val);
            if (m) m_config.mode = *m;
        }
    } else {
        auto m = parse_accounting_mode(val);
        if (m) m_config.mode = *m;
    }

    // Parse blocks_found
    std::string_view blocks_val;
    if (find_json_value(json_str, "blocks_found", blocks_val) != std::string_view::npos) {
        m_blocks_found.clear();
        for (auto elem : split_json_array(blocks_val)) {
            FoundBlockRecord b;
            std::string_view field;
            if (find_json_value(elem, "height", field) != std::string_view::npos) b.height = static_cast<uint32_t>(std::strtoul(std::string(field).c_str(), nullptr, 10));
            if (find_json_value(elem, "hash", field) != std::string_view::npos) b.hash_hex = unescape_json(field);
            if (find_json_value(elem, "finder", field) != std::string_view::npos) b.finder_address = unescape_json(field);
            if (find_json_value(elem, "reward_sats", field) != std::string_view::npos) b.total_reward_sats = std::strtoull(std::string(field).c_str(), nullptr, 10);
            if (find_json_value(elem, "pool_fee_sats", field) != std::string_view::npos) b.pool_fee_sats = std::strtoull(std::string(field).c_str(), nullptr, 10);
            if (find_json_value(elem, "timestamp_ms", field) != std::string_view::npos) b.timestamp_ms = std::strtoull(std::string(field).c_str(), nullptr, 10);
            m_blocks_found.push_back(std::move(b));
        }
    }

    // Parse contributors
    std::string_view contribs_val;
    if (find_json_value(json_str, "contributors", contribs_val) != std::string_view::npos) {
        m_contributor_stats.clear();
        for (const auto& [k, v] : split_json_object(contribs_val)) {
            std::string key_str(k);
            ContributorStats cs;
            std::string_view field;
            if (find_json_value(v, "address", field) != std::string_view::npos) cs.address = unescape_json(field);
            if (find_json_value(v, "total_diff", field) != std::string_view::npos) cs.total_difficulty = std::strtod(std::string(field).c_str(), nullptr);
            if (find_json_value(v, "shares_accepted", field) != std::string_view::npos) cs.shares_accepted = std::strtoull(std::string(field).c_str(), nullptr, 10);
            if (find_json_value(v, "first_seen_ms", field) != std::string_view::npos) cs.first_seen_ms = std::strtoull(std::string(field).c_str(), nullptr, 10);
            if (find_json_value(v, "last_seen_ms", field) != std::string_view::npos) cs.last_seen_ms = std::strtoull(std::string(field).c_str(), nullptr, 10);
            m_contributor_stats[key_str] = cs;

            m_script_bytes[key_str] = from_hex(key_str);
            m_script_labels[key_str] = cs.address.empty() ? key_str : cs.address;
        }
    }

    // Parse ema_state
    std::string_view ema_val;
    if (find_json_value(json_str, "ema_state", ema_val) != std::string_view::npos) {
        if (find_json_value(ema_val, "total_weight", val) != std::string_view::npos) m_ema_total_weight = std::strtod(std::string(val).c_str(), nullptr);
        std::string_view weights_val;
        if (find_json_value(ema_val, "weights", weights_val) != std::string_view::npos) {
            m_ema_weights.clear();
            for (const auto& [k, wv] : split_json_object(weights_val)) {
                std::string key_str(k);
                m_ema_weights[key_str] = std::strtod(std::string(wv).c_str(), nullptr);
                if (m_script_bytes.find(key_str) == m_script_bytes.end()) {
                    m_script_bytes[key_str] = from_hex(key_str);
                    m_script_labels[key_str] = key_str;
                }
            }
        }
    }

    // Parse fifo_state
    std::string_view fifo_val;
    if (find_json_value(json_str, "fifo_state", fifo_val) != std::string_view::npos) {
        if (find_json_value(fifo_val, "cumulative_diff", val) != std::string_view::npos) m_fifo_cumulative_diff = std::strtod(std::string(val).c_str(), nullptr);
        std::string_view shares_val;
        if (find_json_value(fifo_val, "shares", shares_val) != std::string_view::npos) {
            m_fifo_window.clear();
            m_fifo_diff_sum.clear();
            for (auto elem : split_json_array(shares_val)) {
                std::string_view k_sv, diff_sv, ts_sv, label_sv;
                std::string k = (find_json_value(elem, "key", k_sv) != std::string_view::npos) ? std::string(k_sv) : "";
                double diff = (find_json_value(elem, "diff", diff_sv) != std::string_view::npos) ? std::strtod(std::string(diff_sv).c_str(), nullptr) : 0.0;
                uint64_t ts = (find_json_value(elem, "timestamp_ms", ts_sv) != std::string_view::npos) ? std::strtoull(std::string(ts_sv).c_str(), nullptr, 10) : 0;
                std::string label = (find_json_value(elem, "label", label_sv) != std::string_view::npos) ? unescape_json(label_sv) : k;
                if (!k.empty() && diff > 0.0) {
                    auto script_bytes = from_hex(k);
                    m_fifo_window.push_back(PplnsShare{k, label, script_bytes, diff, ts});
                    m_fifo_diff_sum[k] += diff;
                    m_script_bytes[k] = std::move(script_bytes);
                    m_script_labels[k] = label;
                }
            }
        }
    }

    // Parse prop_state
    std::string_view prop_val;
    if (find_json_value(json_str, "prop_state", prop_val) != std::string_view::npos) {
        if (find_json_value(prop_val, "round_number", val) != std::string_view::npos) m_round_number = std::strtoull(std::string(val).c_str(), nullptr, 10);
        if (find_json_value(prop_val, "round_total_diff", val) != std::string_view::npos) m_round_total_diff = std::strtod(std::string(val).c_str(), nullptr);
        std::string_view weights_val;
        if (find_json_value(prop_val, "weights", weights_val) != std::string_view::npos) {
            m_round_diff_sum.clear();
            for (const auto& [k, wv] : split_json_object(weights_val)) {
                std::string key_str(k);
                m_round_diff_sum[key_str] = std::strtod(std::string(wv).c_str(), nullptr);
                if (m_script_bytes.find(key_str) == m_script_bytes.end()) {
                    m_script_bytes[key_str] = from_hex(key_str);
                    m_script_labels[key_str] = key_str;
                }
            }
        }
    }

    return true;
}

} // namespace stratum_local
