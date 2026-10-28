#include "stratum-local/pplns_ledger.h"
#include "stratum-local/common.h"
#include <cmath>
#include <chrono>
#include <cstring>
#include <algorithm>
#include <sstream>
#include <fstream>
#include <iomanip>
#include <cctype>
#include <cstdio>

namespace stratum_local {

namespace {

std::string escape_json(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\b') out += "\\b";
        else if (c == '\f') out += "\\f";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (static_cast<unsigned char>(c) < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
            out += buf;
        } else {
            out += c;
        }
    }
    return out;
}

struct JsonValue {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } type{NUL};
    bool b{false};
    double num{0.0};
    std::string str;
    std::vector<JsonValue> arr;
    std::unordered_map<std::string, JsonValue> obj;

    const JsonValue* get(const std::string& key) const {
        if (type != OBJ) return nullptr;
        auto it = obj.find(key);
        return (it != obj.end()) ? &it->second : nullptr;
    }
    bool is_obj() const { return type == OBJ; }
    bool is_arr() const { return type == ARR; }
    bool is_str() const { return type == STR; }
    bool is_num() const { return type == NUM; }
    double as_num(double def = 0.0) const { return (type == NUM) ? num : def; }
    uint64_t as_uint64(uint64_t def = 0) const { return (type == NUM) ? static_cast<uint64_t>(num) : def; }
    uint32_t as_uint32(uint32_t def = 0) const { return (type == NUM) ? static_cast<uint32_t>(num) : def; }
    std::string as_str(const std::string& def = "") const { return (type == STR) ? str : def; }
    bool as_bool(bool def = false) const { return (type == BOOL) ? b : def; }
};

class SimpleJsonParser {
public:
    explicit SimpleJsonParser(std::string_view src) : m_src(src) {}

    bool parse(JsonValue& out) {
        skip_ws();
        if (!parse_value(out)) return false;
        skip_ws();
        return m_pos >= m_src.size();
    }

private:
    std::string_view m_src;
    size_t m_pos{0};

    void skip_ws() {
        while (m_pos < m_src.size() && std::isspace(static_cast<unsigned char>(m_src[m_pos]))) {
            m_pos++;
        }
    }

    char peek() const {
        return (m_pos < m_src.size()) ? m_src[m_pos] : '\0';
    }

    char get() {
        return (m_pos < m_src.size()) ? m_src[m_pos++] : '\0';
    }

    bool parse_value(JsonValue& val) {
        skip_ws();
        char c = peek();
        if (c == '"') return parse_string(val);
        if (c == '{') return parse_object(val);
        if (c == '[') return parse_array(val);
        if (c == 't' || c == 'f') return parse_bool(val);
        if (c == 'n') return parse_null(val);
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number(val);
        return false;
    }

    bool parse_string(JsonValue& val) {
        if (get() != '"') return false;
        std::string s;
        while (m_pos < m_src.size()) {
            char c = get();
            if (c == '"') {
                val.type = JsonValue::STR;
                val.str = std::move(s);
                return true;
            }
            if (c == '\\') {
                if (m_pos >= m_src.size()) return false;
                char esc = get();
                if (esc == '"') s += '"';
                else if (esc == '\\') s += '\\';
                else if (esc == '/') s += '/';
                else if (esc == 'b') s += '\b';
                else if (esc == 'f') s += '\f';
                else if (esc == 'n') s += '\n';
                else if (esc == 'r') s += '\r';
                else if (esc == 't') s += '\t';
                else if (esc == 'u') {
                    if (m_pos + 4 > m_src.size()) return false;
                    m_pos += 4; // skip hex escape representation
                    s += '?';
                } else s += esc;
            } else {
                s += c;
            }
        }
        return false;
    }

    bool parse_number(JsonValue& val) {
        size_t start = m_pos;
        if (peek() == '-') m_pos++;
        while (m_pos < m_src.size() && (std::isdigit(static_cast<unsigned char>(m_src[m_pos])) ||
               m_src[m_pos] == '.' || m_src[m_pos] == 'e' || m_src[m_pos] == 'E' ||
               m_src[m_pos] == '+' || m_src[m_pos] == '-')) {
            m_pos++;
        }
        std::string num_str(m_src.substr(start, m_pos - start));
        try {
            val.type = JsonValue::NUM;
            val.num = std::stod(num_str);
            return true;
        } catch (...) {
            return false;
        }
    }

    bool parse_bool(JsonValue& val) {
        if (m_src.substr(m_pos, 4) == "true") {
            m_pos += 4;
            val.type = JsonValue::BOOL;
            val.b = true;
            return true;
        }
        if (m_src.substr(m_pos, 5) == "false") {
            m_pos += 5;
            val.type = JsonValue::BOOL;
            val.b = false;
            return true;
        }
        return false;
    }

    bool parse_null(JsonValue& val) {
        if (m_src.substr(m_pos, 4) == "null") {
            m_pos += 4;
            val.type = JsonValue::NUL;
            return true;
        }
        return false;
    }

    bool parse_array(JsonValue& val) {
        if (get() != '[') return false;
        val.type = JsonValue::ARR;
        val.arr.clear();
        skip_ws();
        if (peek() == ']') {
            get();
            return true;
        }
        while (true) {
            JsonValue elem;
            if (!parse_value(elem)) return false;
            val.arr.push_back(std::move(elem));
            skip_ws();
            char c = peek();
            if (c == ']') {
                get();
                return true;
            }
            if (c != ',') return false;
            get();
            skip_ws();
        }
    }

    bool parse_object(JsonValue& val) {
        if (get() != '{') return false;
        val.type = JsonValue::OBJ;
        val.obj.clear();
        skip_ws();
        if (peek() == '}') {
            get();
            return true;
        }
        while (true) {
            skip_ws();
            JsonValue k;
            if (!parse_string(k)) return false;
            skip_ws();
            if (get() != ':') return false;
            skip_ws();
            JsonValue v;
            if (!parse_value(v)) return false;
            val.obj[k.str] = std::move(v);
            skip_ws();
            char c = peek();
            if (c == '}') {
                get();
                return true;
            }
            if (c != ',') return false;
            get();
            skip_ws();
        }
    }
};

} // anonymous namespace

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

bool PplnsLedger::recordShareFromVouts(
    std::span<const uint8_t> miner_vouts,
    uint16_t miner_vout_count,
    double difficulty,
    double active_pool_diff) {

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
        return recordShareScript(fb_script, difficulty, fb_addr, active_pool_diff);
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

    std::vector<uint8_t> out_vouts;
    out_vout_count = 0;

    if (available_sats == 0 || available_sats < m_config.dust_threshold_sats) {
        return {};
    }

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

    if (!base_template_vouts.empty() && base_vout_count > 0) {
        out_vouts.insert(out_vouts.end(), base_template_vouts.begin(), base_template_vouts.end());
        out_vout_count += base_vout_count;
    }

    return out_vouts;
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
    ss << "{\n";
    ss << "  \"version\": 1,\n";
    ss << "  \"mode\": \"" << accounting_mode_to_string(m_config.mode) << "\",\n";
    ss << "  \"config\": {\n";
    ss << "    \"mode\": \"" << accounting_mode_to_string(m_config.mode) << "\",\n";
    ss << "    \"window_multiplier\": " << m_config.window_multiplier << ",\n";
    ss << "    \"window_total_difficulty\": " << m_config.window_total_difficulty << ",\n";
    ss << "    \"pool_fee_percent\": " << m_config.pool_fee_percent << ",\n";
    ss << "    \"pool_fee_address\": \"" << escape_json(m_config.pool_fee_address) << "\"\n";
    ss << "  },\n";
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

    // ema_state
    ss << "  \"ema_state\": {\n";
    ss << "    \"total_weight\": " << m_ema_total_weight << ",\n";
    ss << "    \"weights\": {\n";
    size_t e_idx = 0;
    for (const auto& [k, w] : m_ema_weights) {
        ss << "      \"" << k << "\": " << w << (++e_idx < m_ema_weights.size() ? ",\n" : "\n");
    }
    ss << "    }\n";
    ss << "  },\n";

    // fifo_state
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
    ss << "  },\n";

    // prop_state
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
    return deserializeStateJsonLocked(json_str);
}

bool PplnsLedger::deserializeStateJson(std::string_view json_str) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return deserializeStateJsonLocked(json_str);
}

bool PplnsLedger::deserializeStateJsonLocked(std::string_view json_str) {
    SimpleJsonParser parser(json_str);
    JsonValue root;
    if (!parser.parse(root) || !root.is_obj()) {
        return false;
    }

    if (auto* cfg = root.get("config"); cfg && cfg->is_obj()) {
        if (auto* m = cfg->get("mode")) {
            auto parsed = parse_accounting_mode(m->as_str());
            if (parsed) m_config.mode = *parsed;
        }
        if (auto* wm = cfg->get("window_multiplier")) m_config.window_multiplier = wm->as_num(m_config.window_multiplier);
        if (auto* wd = cfg->get("window_total_difficulty")) m_config.window_total_difficulty = wd->as_num(m_config.window_total_difficulty);
        if (auto* fee = cfg->get("pool_fee_percent")) m_config.pool_fee_percent = fee->as_num(m_config.pool_fee_percent);
        if (auto* fa = cfg->get("pool_fee_address")) m_config.pool_fee_address = fa->as_str(m_config.pool_fee_address);
    } else if (auto* v = root.get("mode")) {
        auto m = parse_accounting_mode(v->as_str());
        if (m) m_config.mode = *m;
    }

    if (auto* v = root.get("total_shares_accepted")) m_total_shares_accepted = v->as_uint64();
    if (auto* v = root.get("total_shares_rejected")) m_total_shares_rejected = v->as_uint64();
    if (auto* v = root.get("total_difficulty_accepted")) m_total_difficulty_accepted = v->as_num();

    // Parse blocks_found
    if (auto* arr = root.get("blocks_found"); arr && arr->is_arr()) {
        m_blocks_found.clear();
        for (const auto& elem : arr->arr) {
            FoundBlockRecord b;
            if (auto* h = elem.get("height")) b.height = h->as_uint32();
            if (auto* ha = elem.get("hash")) b.hash_hex = ha->as_str();
            if (auto* f = elem.get("finder")) b.finder_address = f->as_str();
            if (auto* r = elem.get("reward_sats")) b.total_reward_sats = r->as_uint64();
            if (auto* p = elem.get("pool_fee_sats")) b.pool_fee_sats = p->as_uint64();
            if (auto* t = elem.get("timestamp_ms")) b.timestamp_ms = t->as_uint64();
            m_blocks_found.push_back(std::move(b));
        }
    }

    // Parse contributors
    if (auto* contribs = root.get("contributors"); contribs && contribs->is_obj()) {
        m_contributor_stats.clear();
        for (const auto& [k, v] : contribs->obj) {
            ContributorStats cs;
            if (auto* a = v.get("address")) cs.address = a->as_str();
            if (auto* d = v.get("total_diff")) cs.total_difficulty = d->as_num();
            if (auto* s = v.get("shares_accepted")) cs.shares_accepted = s->as_uint64();
            if (auto* fs = v.get("first_seen_ms")) cs.first_seen_ms = fs->as_uint64();
            if (auto* ls = v.get("last_seen_ms")) cs.last_seen_ms = ls->as_uint64();
            m_contributor_stats[k] = cs;

            m_script_bytes[k] = from_hex(k);
            m_script_labels[k] = cs.address.empty() ? k : cs.address;
        }
    }

    // Parse ema_state
    if (auto* ema = root.get("ema_state"); ema && ema->is_obj()) {
        if (auto* tw = ema->get("total_weight")) m_ema_total_weight = tw->as_num();
        if (auto* w = ema->get("weights"); w && w->is_obj()) {
            m_ema_weights.clear();
            for (const auto& [k, wv] : w->obj) {
                m_ema_weights[k] = wv.as_num();
                if (m_script_bytes.find(k) == m_script_bytes.end()) {
                    m_script_bytes[k] = from_hex(k);
                    m_script_labels[k] = k;
                }
            }
        }
    }

    // Parse fifo_state
    if (auto* fifo = root.get("fifo_state"); fifo && fifo->is_obj()) {
        if (auto* cd = fifo->get("cumulative_diff")) m_fifo_cumulative_diff = cd->as_num();
        if (auto* s_arr = fifo->get("shares"); s_arr && s_arr->is_arr()) {
            m_fifo_window.clear();
            m_fifo_diff_sum.clear();
            for (const auto& se : s_arr->arr) {
                std::string k = se.get("key") ? se.get("key")->as_str() : "";
                double diff = se.get("diff") ? se.get("diff")->as_num() : 0.0;
                uint64_t ts = se.get("timestamp_ms") ? se.get("timestamp_ms")->as_uint64() : 0;
                std::string label = se.get("label") ? se.get("label")->as_str() : k;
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
    if (auto* prop = root.get("prop_state"); prop && prop->is_obj()) {
        if (auto* rn = prop->get("round_number")) m_round_number = rn->as_uint64(1);
        if (auto* rtd = prop->get("round_total_diff")) m_round_total_diff = rtd->as_num();
        if (auto* w = prop->get("weights"); w && w->is_obj()) {
            m_round_diff_sum.clear();
            for (const auto& [k, wv] : w->obj) {
                m_round_diff_sum[k] = wv.as_num();
                if (m_script_bytes.find(k) == m_script_bytes.end()) {
                    m_script_bytes[k] = from_hex(k);
                    m_script_labels[k] = k;
                }
            }
        }
    }

    return true;
}

} // namespace stratum_local
