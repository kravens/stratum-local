#include "stratum-local/pplns_ledger.h"
#include "stratum-local/common.h"
#include <cmath>
#include <chrono>
#include <cstring>
#include <algorithm>

namespace stratum_local {

PplnsLedger::PplnsLedger(PplnsConfig config)
    : m_config(std::move(config)) {}

void PplnsLedger::setConfig(PplnsConfig config) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_config = std::move(config);
    trimWindowLocked();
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

bool PplnsLedger::recordShareScript(
    std::span<const uint8_t> script_pubkey,
    double difficulty,
    const std::string& label) {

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
    m_window.push_back(PplnsShare{key, resolved_label, script_vec, difficulty, now_ms});
    m_cumulative_difficulty += difficulty;
    m_script_diff_sum[key] += difficulty;
    m_script_bytes[key] = std::move(script_vec);
    if (!label.empty() || m_script_labels.find(key) == m_script_labels.end()) {
        m_script_labels[key] = resolved_label;
    }

    trimWindowLocked();
    return true;
}

bool PplnsLedger::recordShareFromVouts(
    std::span<const uint8_t> miner_vouts,
    uint16_t miner_vout_count,
    double difficulty) {

    if (difficulty <= 0.0) return false;

    if (miner_vouts.empty() || miner_vout_count == 0) {
        std::string fb_addr;
        std::vector<uint8_t> fb_script;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_config.fallback_address.empty() || !parseAddress(m_config.fallback_address, fb_addr, fb_script)) {
                return false;
            }
        }
        return recordShareScript(fb_script, difficulty, fb_addr);
    }

    struct ParsedVout {
        uint64_t value;
        std::vector<uint8_t> script;
    };
    std::vector<ParsedVout> parsed;
    parsed.reserve(miner_vout_count);

    uint64_t total_val = 0;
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

        if (spk_len < 2 || spk_len > MAX_SCRIPTPUBKEY_LEN || offset + spk_len > miner_vouts.size()) {
            return false;
        }

        const uint8_t* spk_ptr = miner_vouts.data() + offset;
        offset += spk_len;

        // Ignore 0-value or OP_RETURN outputs; require positive value on payout outputs
        if (n_val == 0 || spk_ptr[0] == 0x6a) {
            return false;
        }

        total_val += n_val;
        parsed.push_back(ParsedVout{n_val, std::vector<uint8_t>(spk_ptr, spk_ptr + spk_len)});
    }

    if (offset != miner_vouts.size() || total_val == 0 || parsed.empty()) {
        return false;
    }

    for (const auto& pv : parsed) {
        double weight = static_cast<double>(pv.value) / static_cast<double>(total_val);
        if (!recordShareScript(pv.script, difficulty * weight)) {
            return false;
        }
    }
    return true;
}

bool PplnsLedger::recordShare(const std::string& user_identity, double difficulty) {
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

    return recordShareScript(script, difficulty, addr);
}

void PplnsLedger::trimWindowLocked() {
    while (m_window.size() > m_config.max_shares ||
          (m_cumulative_difficulty > m_config.window_total_difficulty && m_window.size() > 1)) {

        const auto& oldest = m_window.front();
        m_cumulative_difficulty -= oldest.difficulty;
        if (m_cumulative_difficulty < 0.0) m_cumulative_difficulty = 0.0;

        auto it = m_script_diff_sum.find(oldest.key);
        if (it != m_script_diff_sum.end()) {
            it->second -= oldest.difficulty;
            if (it->second <= 1e-9) {
                m_script_diff_sum.erase(it);
                m_script_bytes.erase(oldest.key);
                m_script_labels.erase(oldest.key);
            }
        }

        m_window.pop_front();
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

    // If no shares recorded, route all distributable sats to fallback address (if configured)
    if (m_script_diff_sum.empty() || m_cumulative_difficulty <= 0.0) {
        if (!m_config.fallback_address.empty()) {
            std::string fallback_addr;
            std::vector<uint8_t> fallback_script;
            if (parseAddress(m_config.fallback_address, fallback_addr, fallback_script) &&
                distributable_sats >= m_config.dust_threshold_sats) {
                payouts.push_back(PplnsPayout{fallback_addr, fallback_script, distributable_sats, 1.0});
            }
        }
    } else {
        // Sort contributors deterministically: descending by difficulty, then lexicographically by label/key
        struct ContributorEntry {
            std::string key;
            std::string label;
            double diff;
        };
        std::vector<ContributorEntry> sorted_contributors;
        sorted_contributors.reserve(m_script_diff_sum.size());
        for (const auto& [key, diff] : m_script_diff_sum) {
            auto l_it = m_script_labels.find(key);
            std::string label = (l_it != m_script_labels.end()) ? l_it->second : key;
            sorted_contributors.push_back(ContributorEntry{key, label, diff});
        }
        std::sort(sorted_contributors.begin(), sorted_contributors.end(),
                  [](const ContributorEntry& a, const ContributorEntry& b) {
                      if (std::abs(a.diff - b.diff) > 1e-9) {
                          return a.diff > b.diff;
                      }
                      return a.label < b.label;
                  });

        uint64_t allocated_sats = 0;
        for (const auto& c : sorted_contributors) {
            double ratio = c.diff / m_cumulative_difficulty;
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
                // No valid fee output (or fee + rem is sub-dust): award remainder + any sub-dust fee to top contributor
                payouts[0].amount_sats += rem_sats + pool_fee_sats;
                pool_fee_sats = 0;
            }
        } else if (pool_fee_sats > 0 && pool_fee_sats < m_config.dust_threshold_sats && !payouts.empty()) {
            // Pool fee itself is sub-dust: fold into top contributor so 100% of available_sats is claimed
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
    uint16_t& out_vout_count,
    uint64_t& out_unallocated_sats) const {

    std::vector<uint8_t> out_vouts;
    out_vout_count = 0;
    out_unallocated_sats = 0;

    uint64_t dust = 546;
    uint64_t finder_reserve = 546;
    bool cold_start_no_fallback = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dust = m_config.dust_threshold_sats;
        finder_reserve = std::max(m_config.finder_reward_sats, dust);
        cold_start_no_fallback = (m_script_diff_sum.empty() || m_cumulative_difficulty <= 0.0) &&
                                 m_config.fallback_address.empty();
    }

    if (available_sats == 0 || available_sats < dust) {
        return {};
    }

    // Reserve finder_reserve in out_unallocated_sats so downstream miners always populate
    // SubmitShare.minerVouts with their payout scriptPubKey(s).
    // On cold start without fallback_address, only the pool fee is emitted in V_pool and the
    // entire remaining reward is left in out_unallocated_sats.
    uint64_t pool_budget_sats = 0;
    if (cold_start_no_fallback) {
        pool_budget_sats = available_sats;
    } else if (available_sats >= finder_reserve + dust) {
        pool_budget_sats = available_sats - finder_reserve;
    }

    // 1. Prepend pool PPLNS + fee outputs (V_pool) in front of base_template_vouts (T_up)
    //    so coinbase output assembly (V_miner || V_pool || T_up) is 100% associative!
    uint64_t pool_allocated_sats = 0;
    if (pool_budget_sats >= dust) {
        auto payouts = computePayouts(pool_budget_sats);
        uint64_t candidate_sum = 0;
        for (const auto& p : payouts) candidate_sum += p.amount_sats;

        if (available_sats >= candidate_sum + finder_reserve) {
            for (const auto& p : payouts) {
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

    // 2. Append upstream base_template_vouts (upstream fee outputs + SegWit commitment) verbatim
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

    std::vector<uint8_t> out_vouts;
    out_vout_count = 0;

    if (available_sats == 0 || available_sats < m_config.dust_threshold_sats) {
        return {};
    }

    // 1. Prepend PPLNS + pool fee outputs for available_sats
    auto payouts = computePayouts(available_sats);
    for (const auto& p : payouts) {
        uint8_t out_buf[MAX_COINBASE_OUTPUT_LEN];
        size_t written = build_coinbase_output(
            out_buf, sizeof(out_buf), p.amount_sats, p.script_pubkey.data(), p.script_pubkey.size());
        if (written > 0) {
            out_vouts.insert(out_vouts.end(), out_buf, out_buf + written);
            out_vout_count++;
        }
    }

    // 2. Append upstream base_template_vouts (upstream fee outputs + SegWit commitment) verbatim
    if (!base_template_vouts.empty() && base_vout_count > 0) {
        out_vouts.insert(out_vouts.end(), base_template_vouts.begin(), base_template_vouts.end());
        out_vout_count += base_vout_count;
    }

    return out_vouts;
}

size_t PplnsLedger::shareCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_window.size();
}

double PplnsLedger::totalDifficulty() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_cumulative_difficulty;
}

size_t PplnsLedger::activeContributorCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_script_diff_sum.size();
}

double PplnsLedger::contributorDifficulty(std::span<const uint8_t> script_pubkey) const {
    std::string key = scriptToHex(script_pubkey);
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_script_diff_sum.find(key);
    if (it != m_script_diff_sum.end()) {
        return it->second;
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
    auto it = m_script_diff_sum.find(key);
    if (it != m_script_diff_sum.end()) {
        return it->second;
    }
    return 0.0;
}

void PplnsLedger::reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_window.clear();
    m_cumulative_difficulty = 0.0;
    m_script_diff_sum.clear();
    m_script_bytes.clear();
    m_script_labels.clear();
}

} // namespace stratum_local
