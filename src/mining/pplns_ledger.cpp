#include "stratum-local/pplns_ledger.h"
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

    auto now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());

    std::lock_guard<std::mutex> lock(m_mutex);
    m_window.push_back(PplnsShare{addr, script, difficulty, now_ms});
    m_cumulative_difficulty += difficulty;
    m_address_diff_sum[addr] += difficulty;
    m_address_scripts[addr] = script;

    trimWindowLocked();
    return true;
}

void PplnsLedger::trimWindowLocked() {
    while (m_window.size() > m_config.max_shares ||
          (m_cumulative_difficulty > m_config.window_total_difficulty && m_window.size() > 1)) {

        const auto& oldest = m_window.front();
        m_cumulative_difficulty -= oldest.difficulty;
        if (m_cumulative_difficulty < 0.0) m_cumulative_difficulty = 0.0;

        auto it = m_address_diff_sum.find(oldest.address);
        if (it != m_address_diff_sum.end()) {
            it->second -= oldest.difficulty;
            if (it->second <= 1e-9) {
                m_address_diff_sum.erase(it);
                m_address_scripts.erase(oldest.address);
            }
        }

        m_window.pop_front();
    }
}

std::vector<PplnsPayout> PplnsLedger::computePayouts(uint64_t total_sats) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (total_sats == 0) return {};

    std::vector<PplnsPayout> payouts;

    // Deduct pool fee
    uint64_t pool_fee_sats = 0;
    if (m_config.pool_fee_percent > 0.0 && !m_config.pool_fee_address.empty()) {
        pool_fee_sats = static_cast<uint64_t>((static_cast<double>(total_sats) * m_config.pool_fee_percent) / 100.0);
    }
    uint64_t distributable_sats = (total_sats > pool_fee_sats) ? (total_sats - pool_fee_sats) : 0;

    // If no shares recorded, route all distributable sats to fallback address
    if (m_address_diff_sum.empty() || m_cumulative_difficulty <= 0.0) {
        if (!m_config.fallback_address.empty()) {
            std::string fallback_addr;
            std::vector<uint8_t> fallback_script;
            if (parseAddress(m_config.fallback_address, fallback_addr, fallback_script)) {
                payouts.push_back(PplnsPayout{fallback_addr, fallback_script, distributable_sats, 1.0});
            }
        }
    } else {
        // Proportional distribution across active contributors
        uint64_t allocated_sats = 0;
        for (const auto& [addr, diff] : m_address_diff_sum) {
            double ratio = diff / m_cumulative_difficulty;
            uint64_t share_sats = static_cast<uint64_t>(std::floor(static_cast<double>(distributable_sats) * ratio));

            if (share_sats >= m_config.dust_threshold_sats) {
                auto s_it = m_address_scripts.find(addr);
                if (s_it != m_address_scripts.end()) {
                    payouts.push_back(PplnsPayout{addr, s_it->second, share_sats, ratio});
                    allocated_sats += share_sats;
                }
            }
        }

        // Remainder satoshis (dust or truncation) added to pool fee
        if (distributable_sats > allocated_sats) {
            pool_fee_sats += (distributable_sats - allocated_sats);
        }
    }

    // Append pool fee payout if above dust
    if (pool_fee_sats >= m_config.dust_threshold_sats && !m_config.pool_fee_address.empty()) {
        std::string fee_addr;
        std::vector<uint8_t> fee_script;
        if (parseAddress(m_config.pool_fee_address, fee_addr, fee_script)) {
            payouts.push_back(PplnsPayout{
                fee_addr,
                fee_script,
                pool_fee_sats,
                static_cast<double>(pool_fee_sats) / static_cast<double>(total_sats)
            });
        }
    }

    return payouts;
}

std::vector<uint8_t> PplnsLedger::buildTemplateVouts(
    uint64_t total_sats,
    const std::vector<uint8_t>& base_template_vouts,
    uint16_t base_vout_count,
    uint16_t& out_vout_count) const {

    std::vector<uint8_t> out_vouts;
    out_vout_count = 0;

    // 1. Compute PPLNS payouts for the total block reward (placed first)
    auto payouts = computePayouts(total_sats);
    for (const auto& p : payouts) {
        uint8_t out_buf[MAX_COINBASE_OUTPUT_LEN];
        size_t written = build_coinbase_output(
            out_buf, sizeof(out_buf), p.amount_sats, p.script_pubkey.data(), p.script_pubkey.size());
        if (written > 0) {
            out_vouts.insert(out_vouts.end(), out_buf, out_buf + written);
            out_vout_count++;
        }
    }

    // 2. Scan and preserve mandatory consensus outputs from base_template_vouts last (e.g. SegWit OP_RETURN commitment)
    size_t offset = 0;
    for (uint16_t i = 0; i < base_vout_count && offset + 9 <= base_template_vouts.size(); ++i) {
        uint64_t n_val = 0;
        std::memcpy(&n_val, base_template_vouts.data() + offset, 8);
        offset += 8;

        // CompactSize script length
        uint64_t script_len = 0;
        uint8_t first = base_template_vouts[offset++];
        if (first < 253) {
            script_len = first;
        } else if (first == 253 && offset + 2 <= base_template_vouts.size()) {
            uint16_t v = 0;
            std::memcpy(&v, base_template_vouts.data() + offset, 2);
            script_len = v;
            offset += 2;
        } else {
            break; // Malformed / excessive
        }

        if (offset + script_len > base_template_vouts.size()) break;

        const uint8_t* script_ptr = base_template_vouts.data() + offset;
        // Check if this is a SegWit commitment: OP_RETURN 0x24 0xaa 0x21 0xa9 0xed
        bool is_segwit_commitment = (n_val == 0 && script_len >= 38 &&
                                    script_ptr[0] == 0x6a && script_ptr[1] == 0x24 &&
                                    script_ptr[2] == 0xaa && script_ptr[3] == 0x21 &&
                                    script_ptr[4] == 0xa9 && script_ptr[5] == 0xed);

        if (is_segwit_commitment) {
            // Re-encode verbatim at the end
            uint8_t out_buf[MAX_COINBASE_OUTPUT_LEN];
            size_t written = build_coinbase_output(out_buf, sizeof(out_buf), n_val, script_ptr, script_len);
            if (written > 0) {
                out_vouts.insert(out_vouts.end(), out_buf, out_buf + written);
                out_vout_count++;
            }
        }

        offset += script_len;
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
    return m_address_diff_sum.size();
}

double PplnsLedger::contributorDifficulty(const std::string& address) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_address_diff_sum.find(address);
    if (it != m_address_diff_sum.end()) {
        return it->second;
    }
    return 0.0;
}

void PplnsLedger::reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_window.clear();
    m_cumulative_difficulty = 0.0;
    m_address_diff_sum.clear();
    m_address_scripts.clear();
}

} // namespace stratum_local
