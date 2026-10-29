#include "stratum-local/config.h"
#include "stratum-local/config_parser.h"
#include "stratum-local/common.h"
#include "stratum-local/job.h"
#include "stratum-local/compat/script_builder.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <cstdlib>
#include <thread>
#include <limits>
#include <vector>
#include <string>

namespace stratum_local {

// ==============================================================================
// 1. Bitcoin Address & Payout Math Helpers
// ==============================================================================

bool decode_bitcoin_address(const std::string& addr, std::vector<uint8_t>& script_pubkey, std::string& err_msg) {
    size_t start = addr.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) {
        err_msg = "empty address";
        return false;
    }
    size_t end = addr.find_last_not_of(" \t\r\n");
    std::string clean = addr.substr(start, end - start + 1);

    uint8_t script_buf[MAX_SCRIPTPUBKEY_LEN];
    size_t script_len = 0;
    if (address_to_scriptpubkey(clean.c_str(), script_buf, &script_len) == 0 && script_len > 0) {
        script_pubkey.assign(script_buf, script_buf + script_len);
        return true;
    }

    err_msg = "unrecognized address format or bad checksum: " + clean;
    return false;
}

std::string encode_bitcoin_address(const std::vector<uint8_t>& script_pubkey, const std::string& hrp, bool is_testnet) {
    if (script_pubkey.empty()) return "";
    char out[MAX_ADDRESS_STRING_LEN] = {0};
    scriptpubkey_to_address(script_pubkey.data(), script_pubkey.size(), out, sizeof(out), hrp.c_str(), is_testnet);
    return std::string(out);
}

bool parse_payout_rule(const std::string& spec_str, PayoutRule& rule, std::string& err_msg) {
    size_t start = spec_str.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) {
        err_msg = "empty payout rule";
        return false;
    }
    size_t end = spec_str.find_last_not_of(" \t\r\n");
    std::string trimmed = spec_str.substr(start, end - start + 1);

    size_t colon_pos = trimmed.find(':');
    std::string addr_part;
    std::string spec_part;

    if (colon_pos == std::string::npos) {
        addr_part = trimmed;
        spec_part = ""; // default 100%
    } else {
        addr_part = trimmed.substr(0, colon_pos);
        spec_part = trimmed.substr(colon_pos + 1);
        size_t as = addr_part.find_first_not_of(" \t\r\n");
        size_t ae = addr_part.find_last_not_of(" \t\r\n");
        addr_part = (as == std::string::npos) ? "" : addr_part.substr(as, ae - as + 1);

        size_t ss = spec_part.find_first_not_of(" \t\r\n");
        size_t se = spec_part.find_last_not_of(" \t\r\n");
        spec_part = (ss == std::string::npos) ? "" : spec_part.substr(ss, se - ss + 1);
    }

    rule.address = addr_part;
    if (!decode_bitcoin_address(addr_part, rule.script_pubkey, err_msg)) {
        return false;
    }

    if (spec_part.empty() || spec_part == "100%" || spec_part == "10000bps" || spec_part == "1000000ppm") {
        rule.type = PayoutType::BASIS_POINTS;
        rule.value = 10000; // 100%
        return true;
    }

    std::string lower_spec = spec_part;
    for (char& c : lower_spec) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    if (lower_spec.ends_with("bps")) {
        std::string num = lower_spec.substr(0, lower_spec.size() - 3);
        rule.type = PayoutType::BASIS_POINTS;
        rule.value = std::stoull(num);
        if (rule.value > 10000) {
            err_msg = "basis points cannot exceed 10000 (100%): " + spec_part;
            return false;
        }
        return true;
    }

    if (lower_spec.ends_with("ppm")) {
        std::string num = lower_spec.substr(0, lower_spec.size() - 3);
        rule.type = PayoutType::PPM;
        rule.value = std::stoull(num);
        if (rule.value > 1000000) {
            err_msg = "ppm cannot exceed 1000000 (100%): " + spec_part;
            return false;
        }
        return true;
    }

    if (lower_spec.ends_with("%")) {
        std::string num = lower_spec.substr(0, lower_spec.size() - 1);
        double pct = std::stod(num);
        if (pct < 0.0 || pct > 100.0) {
            err_msg = "percentage out of range [0, 100]: " + spec_part;
            return false;
        }
        rule.type = PayoutType::PPM;
        rule.value = static_cast<uint64_t>(std::round(pct * 10000.0));
        return true;
    }

    if (lower_spec.ends_with("sat") || lower_spec.ends_with("sats")) {
        size_t sat_pos = lower_spec.find("sat");
        std::string num = lower_spec.substr(0, sat_pos);
        rule.type = PayoutType::FIXED_SATS;
        rule.value = std::stoull(num);
        return true;
    }

    try {
        uint64_t val = std::stoull(lower_spec);
        if (val <= 10000) {
            rule.type = PayoutType::BASIS_POINTS;
            rule.value = val;
        } else {
            rule.type = PayoutType::FIXED_SATS;
            rule.value = val;
        }
        return true;
    } catch (...) {
        err_msg = "unrecognized payout spec: " + spec_part;
        return false;
    }
}

bool calculate_server_payouts(
    uint64_t total_block_reward,
    const std::vector<PayoutRule>& rules,
    ServerPayoutPlan& plan,
    std::string& err_msg
) {
    plan.server_txouts.clear();
    plan.total_server_sats = 0;
    plan.miner_remaining_sats = total_block_reward;

    if (rules.empty()) {
        return true;
    }

    // 1. First pass: fixed satoshis
    uint64_t fixed_sats_total = 0;
    for (const auto& r : rules) {
        if (r.type == PayoutType::FIXED_SATS) {
            fixed_sats_total += r.value;
        }
    }

    if (fixed_sats_total > total_block_reward) {
        err_msg = "fixed server payouts (" + std::to_string(fixed_sats_total) + " sats) exceed total block reward (" + std::to_string(total_block_reward) + " sats)";
        return false;
    }

    uint64_t remaining_for_pct = total_block_reward - fixed_sats_total;

    // 2. Sum up percentage rules normalized to PPM (100 bps = 10,000 ppm)
    uint64_t total_ppm = 0;
    int pct_rule_count = 0;
    int last_pct_idx = -1;

    for (size_t i = 0; i < rules.size(); ++i) {
        if (rules[i].type == PayoutType::BASIS_POINTS) {
            total_ppm += rules[i].value * 100;
            pct_rule_count++;
            last_pct_idx = static_cast<int>(i);
        } else if (rules[i].type == PayoutType::PPM) {
            total_ppm += rules[i].value;
            pct_rule_count++;
            last_pct_idx = static_cast<int>(i);
        }
    }

    if (total_ppm > 1000000) {
        err_msg = "total percentage payouts (" + std::to_string(total_ppm) + " ppm) exceed 100%";
        return false;
    }

    bool is_full_solo_payout = (total_ppm == 1000000);
    uint64_t allocated_pct_sats = 0;

    // 3. Compute satoshis for each output and construct standard TxOuts
    for (size_t i = 0; i < rules.size(); ++i) {
        const auto& r = rules[i];
        uint64_t sats = 0;

        if (r.type == PayoutType::FIXED_SATS) {
            sats = r.value;
        } else {
            uint64_t rule_ppm = (r.type == PayoutType::BASIS_POINTS) ? (r.value * 100) : r.value;
            if (is_full_solo_payout && static_cast<int>(i) == last_pct_idx) {
                // Last percentage rule absorbs any integer truncation remainder
                sats = remaining_for_pct - allocated_pct_sats;
            } else {
                // Use 128-bit integer to prevent overflow
                __extension__ typedef unsigned __int128 uint128_t;
                uint128_t product = static_cast<uint128_t>(remaining_for_pct) * rule_ppm;
                sats = static_cast<uint64_t>(product / 1000000);
                allocated_pct_sats += sats;
            }
        }

        // Dust threshold check (546 for P2PKH/P2WPKH, 330 for P2TR)
        uint64_t dust_limit = (r.script_pubkey.size() == 34 && r.script_pubkey[0] == 0x51) ? 330 : 546;
        if (sats < dust_limit) {
            err_msg = "payout for address " + r.address + " (" + std::to_string(sats) + " sats) is below dust limit (" + std::to_string(dust_limit) + " sats)";
            return false;
        }

        // Serialize Bitcoin TxOut: [8 bytes amount LE] || [CompactSize spk_len] || [spk]
        std::vector<uint8_t> txout;
        txout.reserve(8 + 9 + r.script_pubkey.size());
        for (int b = 0; b < 8; ++b) {
            txout.push_back(static_cast<uint8_t>((sats >> (8 * b)) & 0xff));
        }
        write_compact_size(r.script_pubkey.size(), txout);
        txout.insert(txout.end(), r.script_pubkey.begin(), r.script_pubkey.end());

        plan.server_txouts.push_back(std::move(txout));
        plan.total_server_sats += sats;
    }

    if (plan.total_server_sats > total_block_reward) {
        err_msg = "total server payouts exceed block reward";
        return false;
    }

    plan.miner_remaining_sats = total_block_reward - plan.total_server_sats;
    return true;
}

void apply_server_policy(const ServerConfig& config, MiningJobData& job) {
    job.version_rolling_mask = config.version_rolling_mask;

    if (!config.graffiti.empty()) {
        job.script_sig_head.insert(
            job.script_sig_head.end(),
            config.graffiti.begin(),
            config.graffiti.end()
        );
    }
    if (!config.payouts.empty()) {
        ServerPayoutPlan plan;
        std::string err;
        uint64_t total_sats = job.total_reward_sats > 0
            ? job.total_reward_sats
            : static_cast<uint64_t>(job.block_reward_remaining > 0 ? job.block_reward_remaining : 0);
        if (calculate_server_payouts(total_sats, config.payouts, plan, err)) {
            std::vector<uint8_t> combined_vouts;
            for (const auto& txout : plan.server_txouts) {
                combined_vouts.insert(combined_vouts.end(), txout.begin(), txout.end());
            }
            combined_vouts.insert(combined_vouts.end(), job.template_vouts.begin(), job.template_vouts.end());
            job.template_vouts = std::move(combined_vouts);
            job.template_vout_count += static_cast<uint16_t>(plan.server_txouts.size());
            job.block_reward_remaining = static_cast<int64_t>(plan.miner_remaining_sats);
            job.unallocated_sats = plan.miner_remaining_sats;
        } else {
            SL_LOG_ERROR("[PAYOUT] " << err);
        }
    }

    // Graffiti budget is a global bound for the broadcast-identical job. Reserve
    // the worst-case minerExtranonce width rather than the prefix of one session.
    if (job.script_sig_len > 0) {
        job.graffiti_budget = 0;
    } else {
        size_t fixed_sig_len = job.script_sig_head.size()
                             + MAX_MINER_EXTRANONCE_LEN
                             + job.template_graffiti.size()
                             + job.script_sig_tail.size();
        size_t max_headroom = (fixed_sig_len < 100) ? (100 - fixed_sig_len) : 0;
        if (max_headroom < job.graffiti_budget) {
            job.graffiti_budget = static_cast<uint8_t>(max_headroom);
        }
    }

    if (!config.graffiti.empty() || !config.payouts.empty()) {
        auto base_cb = assemble_legacy_coinbase(
            job.coinbase_version,
            job.script_sig_head,
            job.script_sig_tail,
            {},
            job.template_graffiti,
            {},
            {},
            0,
            job.template_vouts,
            job.template_vout_count,
            job.coinbase_sequence,
            job.coinbase_lock_time
        );
        size_t base_weight = compute_coinbase_weight(base_cb.size() + 16, job.witness_reserved);
        uint32_t total_max_weight = (job.max_coinbase_weight > 0) ? job.max_coinbase_weight : 8000;
        job.coinbase_weight_budget = (total_max_weight > base_weight) ? static_cast<uint32_t>(total_max_weight - base_weight) : 0;
    }
}

namespace {

bool parse_router_upstream_spec(const std::string& spec, RouterUpstreamConfig& upstream,
                                bool& weight_specified, std::string& err_msg) {
    upstream = RouterUpstreamConfig{};
    weight_specified = false;

    std::istringstream stream(spec);
    std::vector<std::string> tokens;
    for (std::string token; stream >> token;) {
        tokens.push_back(std::move(token));
    }
    if (tokens.empty()) {
        err_msg = "empty upstream spec";
        return false;
    }

    // Catch the retired `<prefix>=<endpoint>` route syntax with a useful message.
    // An '=' after '://' belongs to the URI (for example ?ca=/path/to/ca.crt).
    const auto& endpoint_token = tokens.front();
    auto eq_pos = endpoint_token.find('=');
    auto scheme_pos = endpoint_token.find("://");
    if (eq_pos != std::string::npos &&
        (scheme_pos == std::string::npos || eq_pos < scheme_pos)) {
        err_msg = "route prefix syntax was removed; use `upstream=<endpoint> weight=<n>`: " + spec;
        return false;
    }
    if (endpoint_token.rfind("tag:", 0) == 0) {
        err_msg = "tag routing was removed; use `upstream=<endpoint> weight=<n>`: " + spec;
        return false;
    }
    upstream.endpoint = Endpoint::parse(endpoint_token);

    for (size_t i = 1; i < tokens.size(); ++i) {
        const auto& token = tokens[i];
        if (token.rfind("weight=", 0) == 0) {
            if (weight_specified) {
                err_msg = "duplicate weight in upstream spec: " + spec;
                return false;
            }
            std::string weight_text = token.substr(7);
            size_t consumed = 0;
            try {
                upstream.weight = std::stod(weight_text, &consumed);
            } catch (...) {
                err_msg = "invalid weight in upstream spec: " + spec;
                return false;
            }
            if (consumed != weight_text.size() || !std::isfinite(upstream.weight) || upstream.weight <= 0.0) {
                err_msg = "invalid weight in upstream spec: " + spec + " (must be > 0)";
                return false;
            }
            weight_specified = true;
        } else {
            err_msg = "unknown upstream attribute: " + token + " (expected weight=<n>)";
            return false;
        }
    }
    return true;
}

struct RouterParseState {
    bool cli_routes_set{false};
    bool select_reward{false};
    bool has_weight{false};
    bool last_upstream_from_cli{false};
};

// ==============================================================================
// 3. Parameter Handling Engine (Domain Semantics)
// ==============================================================================

bool handle_common_param(
    VardiffConfig& vardiff,
    uint32_t& timeout_sec,
    uint64_t& nominal_hashrate,
    std::string& user_agent,
    uint32_t& magic,
    LogLevel& log_level,
    const ConfigEntry& entry,
    std::string* identity = nullptr,
    std::string* server_agent = nullptr,
    std::string* graffiti = nullptr) {

    const auto& key = entry.key;
    const auto& val = entry.val;

    if (key == "magic") {
        parse_magic(val, magic);
        return true;
    } else if (key == "serveridentity" || key == "identity") {
        if (identity) {
            *identity = val;
            return true;
        }
    } else if (key == "serveragent") {
        if (server_agent) {
            *server_agent = val;
            return true;
        }
    } else if (key == "graffiti") {
        if (graffiti) {
            *graffiti = val;
            return true;
        }
    } else if (key == "targetinterval") {
        try { vardiff.target_share_interval_s = std::stod(val); } catch (...) {}
        return true;
    } else if (key == "retargetinterval") {
        try { vardiff.retarget_interval_s = std::stod(val); } catch (...) {}
        return true;
    } else if (key == "vardifftrigger") {
        try { vardiff.vardiff_trigger_interval_s = std::stod(val); } catch (...) {}
        return true;
    } else if (key == "mindiff") {
        try { vardiff.min_difficulty = std::stod(val); } catch (...) {}
        return true;
    } else if (key == "maxdiff") {
        try { vardiff.max_difficulty = std::stod(val); } catch (...) {}
        return true;
    } else if (key == "initialdiff") {
        try { vardiff.initial_difficulty = std::stod(val); } catch (...) {}
        return true;
    } else if (key == "dampening") {
        try { vardiff.dampening_factor = std::stod(val); } catch (...) {}
        return true;
    } else if (key == "timeout") {
        try { timeout_sec = static_cast<uint32_t>(std::stoul(val)); } catch (...) {}
        return true;
    } else if (key == "hashrate") {
        uint64_t rate = 0;
        std::string err;
        if (parse_hashrate(val, rate, err)) {
            nominal_hashrate = rate;
        } else {
            try { nominal_hashrate = std::stoull(val); } catch (...) {}
        }
        return true;
    } else if (key == "useragent") {
        user_agent = val;
        return true;
    } else if (key == "loglevel") {
        log_level = parse_log_level(val);
        return true;
    } else if (key == "debug" || key == "v" || key == "verbose") {
        bool b = false;
        if (parse_bool_val(val, b)) {
            if (b) log_level = LogLevel::DEBUG;
        } else {
            log_level = LogLevel::DEBUG;
        }
        return true;
    } else if (key == "q" || key == "quiet") {
        log_level = LogLevel::WARN;
        return true;
    } else if (key == "trace") {
        log_level = LogLevel::TRACE;
        return true;
    }
    return false;
}

namespace {

bool parse_version_mask(const std::string& val, uint32_t& out_mask, std::string& err_msg) {
    if (trim(val).empty()) {
        err_msg = "empty version mask";
        return false;
    }

    auto parsed = parse_uint32(val, true);
    if (!parsed) {
        err_msg = "invalid version mask: " + val;
        return false;
    }

    uint32_t mask = *parsed;
    if (mask == 0) {
        err_msg = "version mask must be non-zero (BIP 323 default: 0x1fffffe0)";
        return false;
    }
    if ((mask & 0xE0000000u) != 0) {
        err_msg = "version mask must not include BIP 9 top bits 29-31 (0xE0000000)";
        return false;
    }
    out_mask = mask;
    return true;
}

} // anonymous namespace

bool handle_server_param(
    ServerConfig& config,
    const ConfigEntry& entry,
    std::string& err_msg) {

    const auto& sec = entry.section;
    const auto& key = entry.key;
    const auto& val = entry.val;
    const int lineno = entry.lineno;

    // Filter non-server sections in multi-section configs
    if (!sec.empty() && sec != "server" && sec != "common" &&
        sec != "http" && sec != "multicast" && sec != "ipc" &&
        sec != "payouts" && sec != "mining") {
        return true;
    }

    if (key == "magic") {
        parse_magic(val, config.magic);
    } else if (key == "bind") {
        auto c = val.rfind(':');
        if (c != std::string::npos && val.find(':') == c) {
            config.bind_address = val.substr(0, c);
            config.tcp_port = static_cast<uint16_t>(std::stoi(val.substr(c + 1)));
        } else {
            config.bind_address = val;
        }
    } else if (key == "port") {
        if (sec == "multicast" || sec == "mcast") {
            config.mcast_port = static_cast<uint16_t>(std::stoi(val));
        } else if (sec == "http") {
            config.http_port = static_cast<uint16_t>(std::stoi(val));
        } else {
            config.tcp_port = static_cast<uint16_t>(std::stoi(val));
        }
    } else if (key == "ipcsocket") {
        config.socket_path = val;
    } else if (key == "listensocket" || key == "socket") {
        config.listen_socket = (val == "none" || val == "off" || val == "0" || val == "disabled") ? "" : val;
    } else if (key == "payout") {
        PayoutRule rule;
        if (!parse_payout_rule(val, rule, err_msg)) {
            if (lineno > 0) err_msg = "config file line " + std::to_string(lineno) + ": " + err_msg;
            return false;
        }
        config.payouts.push_back(std::move(rule));
    } else if (key == "graffiti") {
        config.graffiti = val;
    } else if (key == "valcachesize") {
        config.val_cache_size = static_cast<size_t>(std::stoul(val));
    } else if (key == "templateinterval") {
        try {
            double ti = std::stod(val);
            if (ti >= 5.0 && ti <= 300.0) {
                config.template_interval_s = ti;
            } else {
                err_msg = "template-interval must be between 5.0 and 300.0 seconds: " + val;
                return false;
            }
        } catch (...) {
            err_msg = "invalid template-interval: " + val;
            return false;
        }
    } else if (key == "feethreshold") {
        try {
            int64_t ft = std::stoll(val);
            config.fee_threshold = (ft <= 0) ? std::numeric_limits<int64_t>::max() : ft;
        } catch (...) {
            err_msg = "invalid fee-threshold: " + val;
            return false;
        }
    } else if (key == "workers") {
        std::string v = trim(val);
        if (v == "auto" || v == "0") {
            config.workers = std::max(1u, std::thread::hardware_concurrency());
        } else {
            uint32_t w = static_cast<uint32_t>(std::stoul(v));
            if (w >= 1 && w <= 256) config.workers = w;
        }
    } else if (key == "blockreservedweight") {
        try {
            uint64_t rw = std::stoull(val);
            if (rw < 2000 || rw > 4000000) {
                if (lineno > 0) {
                    err_msg = "config file line " + std::to_string(lineno) + ": block-reserved-weight (" + std::to_string(rw) + ") must be between 2000 and 4000000 weight units";
                } else {
                    err_msg = "block-reserved-weight (" + std::to_string(rw) + ") must be between 2000 and 4000000 weight units";
                }
                return false;
            }
            config.block_reserved_weight = static_cast<uint32_t>(rw);
        } catch (...) {
            if (lineno > 0) {
                err_msg = "config file line " + std::to_string(lineno) + ": invalid block-reserved-weight: " + val;
            } else {
                err_msg = "invalid block-reserved-weight: " + val;
            }
            return false;
        }
    } else if (key == "versionmask" || key == "versionrollingmask") {
        uint32_t mask = 0;
        if (!parse_version_mask(val, mask, err_msg)) {
            if (lineno > 0) err_msg = "config file line " + std::to_string(lineno) + ": " + err_msg;
            return false;
        }
        config.version_rolling_mask = mask;
    } else if (key == "allowunallocated") {
        parse_bool_val(val, config.allow_unallocated);
    } else if (key == "allownonstandardpayouts" || key == "allownonstandard" || key == "allowcustompayouts") {
        parse_bool_val(val, config.allow_non_standard_payouts);
    } else if (key == "serveridentity" || key == "identity") {
        config.identity = val;
    } else if (key == "serveragent") {
        config.server_agent = val;
    } else if (key == "targetinterval") {
        config.target_share_interval_s = std::stod(val);
    } else if (key == "retargetinterval") {
        config.retarget_interval_s = std::stod(val);
    } else if (key == "vardifftrigger") {
        config.vardiff_trigger_interval_s = std::stod(val);
    } else if (key == "mindiff") {
        config.min_difficulty = std::stod(val);
    } else if (key == "maxdiff") {
        config.max_difficulty = std::stod(val);
    } else if (key == "initialdiff") {
        config.initial_difficulty = std::stod(val);
    } else if (key == "maxhashrate") {
        uint64_t rate = 0;
        std::string parse_err;
        if (parse_hashrate(val, rate, parse_err)) {
            config.max_hashrate = rate;
        } else {
            try { config.max_hashrate = std::stoull(val); } catch (...) {}
        }
    } else if (key == "timeout") {
        config.inactivity_timeout_seconds = static_cast<uint32_t>(std::stoul(val));
    } else if (key == "mcast" || (sec == "multicast" && key == "enable")) {
        parse_bool_val(val, config.enable_multicast);
    } else if (key == "mcastgroup" || (sec == "multicast" && key == "group")) {
        auto c = val.rfind(':');
        if (c != std::string::npos) {
            config.mcast_group = val.substr(0, c);
            config.mcast_port = static_cast<uint16_t>(std::stoi(val.substr(c + 1)));
        } else {
            config.mcast_group = val;
        }
        config.enable_multicast = true;
    } else if (key == "mcastport") {
        config.mcast_port = static_cast<uint16_t>(std::stoi(val));
    } else if (key == "mcastttl" || (sec == "multicast" && key == "ttl")) {
        config.mcast_ttl = static_cast<uint8_t>(std::stoi(val));
    } else if (key == "httpport") {
        config.http_port = static_cast<uint16_t>(std::stoi(val));
    } else if (key == "acceptshares") {
        parse_bool_val(val, config.accept_shares);
    } else if (key == "allowedorigins") {
        std::stringstream ss(val);
        std::string item;
        while (std::getline(ss, item, ',')) {
            std::string it = trim(item);
            if (!it.empty()) config.allowed_origins.push_back(it);
        }
    } else if (key == "loglevel") {
        config.log_level = parse_log_level(val);
    } else if (key == "debug" || key == "v" || key == "verbose") {
        bool b = false;
        if (parse_bool_val(val, b)) {
            if (b) config.log_level = LogLevel::DEBUG;
        } else {
            config.log_level = LogLevel::DEBUG;
        }
    } else if (key == "q" || key == "quiet") {
        config.log_level = LogLevel::WARN;
    } else if (key == "trace") {
        config.log_level = LogLevel::TRACE;
    }
    return true;
}

bool handle_router_param(
    RouterConfig& config,
    const ConfigEntry& entry,
    bool is_dedicated,
    RouterParseState& state,
    std::string& err_msg) {

    if (!section_matches(entry.section, {"router"}, is_dedicated)) return true;

    if (handle_common_param(config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent, config.magic, config.log_level, entry, &config.identity, &config.server_agent, &config.graffiti)) {
        return true;
    }

    const auto& key = entry.key;
    const auto& val = entry.val;

    if (key == "upstream" || key == "u") {
        if (!state.cli_routes_set && entry.lineno == 0) {
            config.upstreams.clear();
            state.has_weight = false;
            state.cli_routes_set = true;
        }
        RouterUpstreamConfig upstream;
        bool weight_specified = false;
        if (!parse_router_upstream_spec(val, upstream, weight_specified, err_msg)) {
            return false;
        }
        if (weight_specified) {
            state.has_weight = true;
        }
        config.upstreams.push_back(std::move(upstream));
        state.last_upstream_from_cli = (entry.lineno == 0);
    } else if (key == "weight" || key == "w") {
        if (entry.lineno != 0) {
            err_msg = "weight must be inline on the upstream line: upstream=<endpoint> weight=<n>";
            return false;
        }
        if (config.upstreams.empty() || !state.last_upstream_from_cli) {
            err_msg = "--weight must follow a CLI --upstream";
            return false;
        }
        size_t consumed = 0;
        double weight = 0.0;
        try {
            weight = std::stod(val, &consumed);
        } catch (...) {
            err_msg = "invalid weight: " + val;
            return false;
        }
        if (consumed != val.size() || !std::isfinite(weight) || weight <= 0.0) {
            err_msg = "invalid weight: " + val + " (must be > 0)";
            return false;
        }
        config.upstreams.back().weight = weight;
        state.has_weight = true;
    } else if (key == "select" || key == "s") {
        std::string selection = normalize_key(val);
        if (selection == "priority") {
            state.select_reward = false;
        } else if (selection == "reward" || selection == "highestreward") {
            state.select_reward = true;
        } else {
            err_msg = "unknown selection: " + val + " (expected: priority, reward)";
            return false;
        }
    } else if (key == "listen" || key == "l") {
        config.listen_endpoint = Endpoint::parse(val);
    } else if (key == "rotationinterval") {
        try {
            config.rotation_interval_s = std::stod(val);
        } catch (...) {
            err_msg = "invalid rotation interval: " + val;
            return false;
        }
        if (!std::isfinite(config.rotation_interval_s) || config.rotation_interval_s <= 0.0) {
            err_msg = "rotation interval must be > 0: " + val;
            return false;
        }
    } else if (key == "policy" || key == "p") {
        err_msg = "policy was removed; use select=priority|reward and weight= on upstreams";
        return false;
    } else if (key == "route" || key == "r") {
        err_msg = "route was removed; use upstream=<endpoint> weight=<n>";
        return false;
    } else if (key == "fallback") {
        err_msg = "fallback was removed with tag routing";
        return false;
    } else if (key == "tag") {
        err_msg = "tag routing was removed";
        return false;
    } else if (key == "allownonstandardpayouts" || key == "allownonstandard" || key == "allowcustompayouts") {
        parse_bool_val(val, config.allow_non_standard_payouts);
    }
    return true;
}

bool handle_pool_param(
    PoolConfig& config,
    const ConfigEntry& entry,
    bool is_dedicated,
    std::string& err_msg) {

    (void)err_msg;
    if (!section_matches(entry.section, {"pool"}, is_dedicated)) return true;

    if (handle_common_param(config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent, config.magic, config.log_level, entry, &config.identity, &config.server_agent, &config.graffiti)) {
        config.vardiff_min_diff = config.vardiff.min_difficulty;
        return true;
    }

    const auto& key = entry.key;
    const auto& val = entry.val;

    if (key == "upstream" || key == "u") {
        config.upstream_endpoint = Endpoint::parse(val);
    } else if (key == "listen" || key == "l") {
        config.listen_endpoint = Endpoint::parse(val);
    } else if (key == "accounting" || key == "mode" || key == "pplnsmode") {
        auto parsed = parse_accounting_mode(normalize_key(val));
        if (!parsed) {
            err_msg = "unknown accounting mode: " + val + " (expected: ema, fifo, prop)";
            return false;
        }
        config.pplns.mode = *parsed;
    } else if (key == "windowmultiplier" || key == "multiplier") {
        try {
            config.pplns.window_multiplier = std::stod(val);
        } catch (...) {
            err_msg = "invalid window-multiplier: " + val;
            return false;
        }
    } else if (key == "windowdiff") {
        try { config.pplns.window_total_difficulty = std::stod(val); } catch (...) {
            err_msg = "invalid window-diff: " + val;
            return false;
        }
    } else if (key == "statefile" || key == "state" || key == "statefilepath") {
        config.state_file_path = val;
        config.pplns.state_file_path = val;
    } else if (key == "fee") {
        try { config.pplns.pool_fee_percent = std::stod(val); } catch (...) {}
    } else if (key == "feeaddress") {
        config.pplns.pool_fee_address = val;
    } else if (key == "fallbackaddress") {
        config.pplns.fallback_address = val;
    } else if (key == "allownonstandardpayouts" || key == "allownonstandard" || key == "allowcustompayouts") {
        parse_bool_val(val, config.allow_non_standard_payouts);
    }
    return true;
}

bool handle_sv1_miner_gateway_param(
    Sv1MinerGatewayConfig& config,
    const ConfigEntry& entry,
    bool is_dedicated,
    std::string& err_msg) {

    if (!section_matches(entry.section, {"sv1minergateway", "sv1-miner-gateway"}, is_dedicated)) return true;

    if (handle_common_param(config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent, config.magic, config.log_level, entry, &config.identity, nullptr, &config.graffiti)) {
        config.initial_difficulty = config.vardiff.initial_difficulty;
        return true;
    }

    const auto& key = entry.key;
    const auto& val = entry.val;

    if (key == "upstream" || key == "u") {
        config.upstream = val;
        config.upstream_endpoint = Endpoint::parse(val, 3332, "127.0.0.1");
    } else if (key == "listen" || key == "l") {
        config.listen = val;
        config.listen_endpoint = Endpoint::parse(val, 3333, "0.0.0.0");
    } else if (key == "extranonce2size" || key == "extranonce2-size") {
        config.extranonce2_size = static_cast<uint8_t>(std::stoi(val));
    } else if (key == "payout" || key == "payout-address" || key == "payoutaddress") {
        uint8_t script_buf[MAX_SCRIPTPUBKEY_LEN];
        size_t script_len = 0;
        if (address_to_scriptpubkey(val.c_str(), script_buf, &script_len) != 0 || script_len == 0) {
            err_msg = "invalid payout address: " + val;
            return false;
        }
        config.payout = val;
    } else if (key == "versionmask" || key == "versionrollingmask") {
        uint32_t mask = 0;
        if (!parse_version_mask(val, mask, err_msg)) {
            if (entry.lineno > 0) err_msg = "config file line " + std::to_string(entry.lineno) + ": " + err_msg;
            return false;
        }
        config.version_rolling_mask = mask;
    }
    return true;
}

bool handle_sv1_pool_proxy_param(
    Sv1PoolProxyConfig& config,
    const ConfigEntry& entry,
    bool is_dedicated,
    std::string& err_msg) {

    if (!section_matches(entry.section, {"sv1poolproxy", "sv1-pool-proxy"}, is_dedicated)) return true;

    uint32_t dummy_inactivity = 0;
    uint64_t dummy_hashrate = 0;
    uint32_t dummy_magic = 0;
    VardiffConfig dummy_vardiff;
    if (handle_common_param(dummy_vardiff, dummy_inactivity, dummy_hashrate, config.user, dummy_magic, config.log_level, entry, &config.identity, &config.server_agent)) {
        return true;
    }

    const auto& key = entry.key;
    const auto& val = entry.val;

    if (key == "pool" || key == "upstream" || key == "u") {
        config.pool = val;
        config.pool_endpoint = Endpoint::parse(val, 3333, "127.0.0.1");
    } else if (key == "listen" || key == "l") {
        config.listen = val;
        config.listen_endpoint = Endpoint::parse(val, 3332, "0.0.0.0");
    } else if (key == "user") {
        config.user = val;
    } else if (key == "pass") {
        config.pass = val;
    } else if (key == "versionmask" || key == "versionrollingmask") {
        uint32_t mask = 0;
        if (!parse_version_mask(val, mask, err_msg)) {
            if (entry.lineno > 0) err_msg = "config file line " + std::to_string(entry.lineno) + ": " + err_msg;
            return false;
        }
        config.version_rolling_mask = mask;
    }
    return true;
}

bool handle_observer_param(
    ObserverConfig& config,
    const ConfigEntry& entry,
    bool is_dedicated,
    std::string& err_msg) {

    (void)err_msg;
    if (!section_matches(entry.section, {"observer"}, is_dedicated)) return true;

    const auto& key = entry.key;
    const auto& val = entry.val;

    if (key == "magic") {
        parse_magic(val, config.magic);
    } else if (key == "serveridentity" || key == "identity") {
        config.identity = val;
    } else if (key == "upstream" || key == "u") {
        config.upstream_endpoint = Endpoint::parse(val, 3332, "127.0.0.1");
        config.upstream_host = config.upstream_endpoint.host_or_path;
        config.upstream_port = config.upstream_endpoint.port;
    } else if (key == "bind") {
        size_t c = val.rfind(':');
        if (c != std::string::npos) {
            config.bind_address = val.substr(0, c);
            config.http_port = static_cast<uint16_t>(std::stoi(val.substr(c + 1)));
        } else {
            config.bind_address = val;
        }
    } else if (key == "listen" || key == "l") {
        size_t c = val.rfind(':');
        if (c != std::string::npos) {
            config.bind_address = val.substr(0, c);
            config.http_port = static_cast<uint16_t>(std::stoi(val.substr(c + 1)));
        } else {
            if (val.find('.') != std::string::npos) {
                config.bind_address = val;
            } else {
                try {
                    config.http_port = static_cast<uint16_t>(std::stoi(val));
                } catch (...) {
                    config.bind_address = val;
                }
            }
        }
    } else if (key == "port") {
        config.http_port = static_cast<uint16_t>(std::stoi(val));
    } else if (key == "acceptshares") {
        parse_bool_val(val, config.accept_shares);
    } else if (key == "allowedorigins") {
        std::stringstream ss(val);
        std::string item;
        while (std::getline(ss, item, ',')) {
            std::string it = trim(item);
            if (!it.empty()) config.allowed_origins.push_back(it);
        }
    } else if (key == "loglevel") {
        config.log_level = parse_log_level(val);
    } else if (key == "debug" || key == "v" || key == "verbose") {
        bool b = false;
        if (parse_bool_val(val, b)) {
            if (b) config.log_level = LogLevel::DEBUG;
        } else {
            config.log_level = LogLevel::DEBUG;
        }
    } else if (key == "q" || key == "quiet") {
        config.log_level = LogLevel::WARN;
    } else if (key == "trace") {
        config.log_level = LogLevel::TRACE;
    }
    return true;
}

} // anonymous namespace

// ==============================================================================
// 4. Public Configuration Loaders
// ==============================================================================

bool load_server_config(int argc, char* argv[], ServerConfig& config, std::string& err_msg) {
    std::vector<ConfigEntry> cli_entries;
    std::string conf_path;
    bool conf_explicit = false;
    bool help_requested = false;

    parse_cli_args(argc, argv, cli_entries, conf_path, conf_explicit, help_requested);

    if (help_requested) {
        std::cout << "Usage: stratum-locald [options]\n\n"
                  << "Stratum Local Mining Reactor & Multiprocess Bitcoin Core Companion Daemon\n\n"
                  << "Configuration File (Bitcoin Core INI style):\n"
                  << "  -c, -conf, --config <path>   Path to configuration file\n"
                  << "                               (default search: ./stratum-local.conf,\n"
                  << "                                ~/.stratum-local/stratum-local.conf,\n"
                  << "                                /etc/stratum-local/stratum-local.conf,\n"
                  << "                                /etc/stratum-local.conf)\n\n"
                  << "Network Selection:\n"
                  << "  --magic <hex|dec>            4-byte Bitcoin P2P network magic (default: 0xD9B4BEF9 mainnet)\n\n"
                  << "Server Options:\n"
                  << "  --bind <address>             IP address to bind all listeners (default: 0.0.0.0)\n"
                  << "  --port <port>                Direct Framed TCP listener port (default: 3332)\n"
                  << "  --listensocket <path>        Path to local UNIX domain socket listener (default: /run/stratum-local/stratum.sock)\n"
                  << "  --ipcsocket <path>           Path to bitcoind mining:ipc socket (default: /run/bitcoind/mining.sock)\n"
                  << "  --payout <address[:spec]>    Server payout rule (repeatable, e.g. bc1q...:100bps, bc1q...:50000sat)\n"
                  << "  --allow-unallocated          Allow shares leaving unallocated block rewards (default: false)\n"
                  << "  --allow-non-standard-payouts Allow non-standard miner payout scripts (default: false, standard scripts only)\n"
                  << "  --identity, --server-identity <name> Server/node logical identity for registration and logging\n"
                  << "  --server-agent <string>      Server software banner string (default: stratum-locald/0.1.0)\n"
                  << "  --val-cache-size <count>     Maximum number of validated payout scripts to cache (default: 1000)\n"
                  << "  --graffiti <text>            Server graffiti text appended to scriptSig prefix\n"
                  << "  --workers <count>            Number of reactor worker threads (default: 1, 0 for auto)\n"
                  << "  --block-reserved-weight <wu> Coinbase weight reservation in WU (default: 8000, min: 2000)\n"
                  << "  --version-mask <mask>        Allowed nVersion rolling bits, hex or dec (default: 0x1fffffe0)\n"
                  << "  --template-interval <sec>    Cadence in seconds to refresh templates and reset miner watchdogs (default: 25.0s, expiry is 3x)\n"
                  << "  --fee-threshold <sats>       Mempool fee increase in sats to trigger template update (default: 50000, 0 to disable)\n\n"
                  << "Mining Difficulty & Policy:\n"
                  << "  --target-interval <sec>      Target share submission cadence for vardiff (default: 10.0s)\n"
                  << "  --retarget-interval <sec>    Minimum interval between retargets and grace window for prior targets (default: 30.0s)\n"
                  << "  --vardiff-trigger <sec>      Silence interval before triggering vardiff step-down (default: 60.0s)\n"
                  << "  --min-diff <d>               Minimum allowed difficulty & valid PoW cutoff (default: 1.0)\n"
                  << "  --initial-diff <d>           Initial difficulty for miners without declared nominal hashrate (default: 1.0)\n"
                  << "  --max-hashrate <rate>        Maximum allowed worker hashrate cap (e.g. 5TH, 500GH, default: 0=unlimited)\n"
                  << "  --max-diff <d>               Maximum allowed difficulty ceiling in vardiff (default: 1e15)\n"
                  << "  --timeout <sec>              Worker inactivity timeout in seconds (default: 180s)\n\n"
                  << "UDP Multicast (BIP Section A.2):\n"
                  << "  --mcast                      Enable UDP multicast job distribution (default: disabled)\n"
                  << "  --no-mcast                   Disable UDP multicast job distribution\n"
                  << "  --mcast-group <ip[:port]>    Multicast group IP and optional port (default: 239.255.33.32:3332)\n"
                  << "  --mcast-ttl <ttl>            Multicast TTL (default: 1)\n\n"
                  << "HTTP & WebSocket (Appendix C):\n"
                  << "  --http-port <port>           HTTP / WebSocket observability port (default: 8080, 0 to disable)\n"
                  << "  --accept-shares              Accept share submissions via WebSocket (default: false)\n"
                  << "  --no-accept-shares           Disable share submissions via WebSocket\n"
                  << "  --allowed-origins <origins>  Allowed origins for CSWSH protection (comma-separated)\n\n"
                  << "Logging & Diagnostics:\n"
                  << "  --loglevel <level>           Log level: trace, debug, info, warn, error, off (default: info)\n"
                  << "  -v, --verbose                Verbose logging (alias for --loglevel debug)\n"
                  << "  -q, --quiet                  Quiet logging (alias for --loglevel warn)\n"
                  << "  -h, --help                   Display this help message\n";
        err_msg = "help";
        return false;
    }

    bool is_explicit = conf_explicit;
    std::string final_conf = find_config_path("stratum-local.conf", conf_path, is_explicit);
    if (!final_conf.empty()) {
        std::vector<ConfigEntry> ini_entries;
        if (!parse_ini_file(final_conf, ini_entries, err_msg)) {
            if (is_explicit) return false;
        } else {
            config.config_file_path = final_conf;
            for (const auto& entry : ini_entries) {
                if (entry.section == "common") {
                    if (!handle_server_param(config, entry, err_msg)) return false;
                }
            }
            for (const auto& entry : ini_entries) {
                if (entry.section != "common") {
                    if (!handle_server_param(config, entry, err_msg)) return false;
                }
            }
        }
    }

    bool cli_payouts_set = false;
    for (const auto& entry : cli_entries) {
        if (entry.key == "payout" && !cli_payouts_set) {
            config.payouts.clear();
            cli_payouts_set = true;
        }
        if (!handle_server_param(config, entry, err_msg)) {
            return false;
        }
    }
    return true;
}

template <typename ParamHandler>
static bool load_component_config_impl(
    int argc,
    char* argv[],
    const char* default_conf_filename,
    const char* help_message,
    std::string& out_config_file_path,
    std::string& err_msg,
    ParamHandler&& param_handler) {

    std::vector<ConfigEntry> cli_entries;
    std::string conf_path;
    bool conf_explicit = false;
    bool help_requested = false;

    parse_cli_args(argc, argv, cli_entries, conf_path, conf_explicit, help_requested);

    if (help_requested) {
        std::cout << help_message;
        err_msg = "help";
        return false;
    }

    bool is_explicit = conf_explicit;
    std::string final_conf = find_config_path(default_conf_filename, conf_path, is_explicit);
    bool is_dedicated = !is_shared_file(final_conf);

    if (!final_conf.empty()) {
        std::vector<ConfigEntry> ini_entries;
        if (!parse_ini_file(final_conf, ini_entries, err_msg)) {
            if (is_explicit) return false;
        } else {
            out_config_file_path = final_conf;
            for (const auto& entry : ini_entries) {
                if (entry.section == "common") {
                    if (!param_handler(entry, is_dedicated, err_msg)) return false;
                }
            }
            for (const auto& entry : ini_entries) {
                if (entry.section != "common") {
                    if (!param_handler(entry, is_dedicated, err_msg)) return false;
                }
            }
        }
    }

    for (const auto& entry : cli_entries) {
        if (!param_handler(entry, is_dedicated, err_msg)) {
            return false;
        }
    }
    return true;
}

const char* router_mode_name(RouterMode mode) {
    switch (mode) {
        case RouterMode::PRIORITY: return "priority";
        case RouterMode::HIGHEST_REWARD: return "highest-reward";
        case RouterMode::WEIGHTED: return "weighted";
    }
    return "priority";
}

static constexpr const char* ROUTER_HELP_TEXT =
    "Usage: stratum-router [options]\n\n"
    "Stratum Local Multi-Upstream Router (priority, reward, and weighted modes)\n\n"
    "Configuration File (Bitcoin Core INI style):\n"
    "  -c, -conf, --config <path>   Path to configuration file\n"
    "                               (default search: ./stratum-router.conf,\n"
    "                                ~/.stratum-local/stratum-router.conf,\n"
    "                                /etc/stratum-local/stratum-router.conf,\n"
    "                                /etc/stratum-router.conf)\n\n"
    "Options:\n"
    "  -l, --listen <endpoint>      Downstream listener endpoint (default: tcp://0.0.0.0:3332)\n"
    "  -u, --upstream <spec>        Upstream endpoint, optionally followed by weight=<n>\n"
    "                               (repeatable; priority order; weights select weighted mode)\n"
    "  --weight <n>                 Weight for the preceding CLI --upstream (must be > 0)\n"
    "  --select <mode>              Selection: priority (default) or reward (highest reward)\n"
    "  --rotation-interval <sec>    Weighted-mode work quantum in seconds of fleet work (default: 30s)\n"
    "  --magic <hex|dec>            4-byte Bitcoin network magic (default: 0xD9B4BEF9)\n"
    "  --identity, --server-identity <name> Router logical identity for registration and logging\n"
    "  --server-agent <string>      Server software banner string (default: stratum-router/0.1.0)\n"
    "  --user-agent <string>        Upstream client user agent\n"
    "  --timeout <sec>              Client inactivity timeout in seconds (default: 180s)\n"
    "  --allow-non-standard-payouts Allow non-standard miner payout scripts (default: false, standard scripts only)\n"
    "  --graffiti <text>            Coinbase graffiti tag for open block templates\n"
    "  --loglevel <level>           Log level: trace, debug, info, warn, error (default: info)\n"
    "  -v, --verbose                Verbose logging (alias for --loglevel debug)\n"
    "  -q, --quiet                  Quiet logging (alias for --loglevel warn)\n"
    "  -h, --help                   Display this help message\n";

bool load_router_config(int argc, char* argv[], RouterConfig& config, std::string& err_msg) {
    RouterParseState state;
    bool loaded = load_component_config_impl(
        argc, argv, "stratum-router.conf", ROUTER_HELP_TEXT,
        config.config_file_path, err_msg,
        [&](const ConfigEntry& entry, bool is_dedicated, std::string& err) {
            return handle_router_param(config, entry, is_dedicated, state, err);
        });
    if (!loaded) {
        return false;
    }
    if (state.has_weight && state.select_reward) {
        err_msg = "select=reward cannot be combined with upstream weights";
        return false;
    }
    if (state.has_weight) {
        config.mode = RouterMode::WEIGHTED;
    } else if (state.select_reward) {
        config.mode = RouterMode::HIGHEST_REWARD;
    } else {
        config.mode = RouterMode::PRIORITY;
    }
    return true;
}

static constexpr const char* POOL_HELP_TEXT =
    "Usage: stratum-pool [options]\n\n"
    "Stratum Local Micro-Pool PPLNS Reward Coordinator\n\n"
    "Configuration File (Bitcoin Core INI style):\n"
    "  -c, -conf, --config <path>   Path to configuration file\n"
    "                               (default search: ./stratum-pool.conf,\n"
    "                                ~/.stratum-local/stratum-pool.conf,\n"
    "                                /etc/stratum-local/stratum-pool.conf,\n"
    "                                /etc/stratum-pool.conf)\n\n"
    "Options:\n"
    "  --listen <endpoint>          Downstream miner listener endpoint (default: tcp://0.0.0.0:3333)\n"
    "  --upstream <endpoint>        Upstream template provider endpoint (default: tcp://127.0.0.1:3332)\n"
    "  --accounting <mode>          Reward accounting mode: ema, fifo, prop (default: ema)\n"
    "  --window-multiplier <m>      Auto-scaling EMA window depth in share intervals (default: 720.0)\n"
    "  --window-diff <d>            PPLNS FIFO cumulative difficulty capacity (default: 10000.0)\n"
    "  --state-file <path>          On-disk JSON state persistence file path (saved on block/shutdown)\n"
    "  --fee <pct>                  Pool fee percentage (default: 0.0)\n"
    "  --fee-address <addr>         Bitcoin address for pool fee rewards\n"
    "  --fallback-address <addr>    Fallback address for 100% coinbase when window empty\n"
    "  --magic <hex|dec>            4-byte Bitcoin network magic (default: 0xD9B4BEF9)\n"
    "  --identity, --server-identity <name> Pool coordinator logical identity for registration and logging\n"
    "  --server-agent <string>      Server software banner string (default: stratum-pool/0.1.0)\n"
    "  --user-agent <string>        Upstream client user agent (default: stratum-pool/0.1.0)\n"
    "  --graffiti <text>            Coinbase graffiti tag for open block templates\n"
    "  --loglevel <level>           Log level: trace, debug, info, warn, error (default: info)\n"
    "  -v, --verbose                Verbose logging (alias for --loglevel debug)\n"
    "  -q, --quiet                  Quiet logging (alias for --loglevel warn)\n"
    "  -h, --help                   Display this help message\n";

bool load_pool_config(int argc, char* argv[], PoolConfig& config, std::string& err_msg) {
    return load_component_config_impl(
        argc, argv, "stratum-pool.conf", POOL_HELP_TEXT,
        config.config_file_path, err_msg,
        [&](const ConfigEntry& entry, bool is_dedicated, std::string& err) {
            return handle_pool_param(config, entry, is_dedicated, err);
        });
}

static constexpr const char* SV1_MINER_GATEWAY_HELP_TEXT =
    "Usage: stratum-sv1-miner-gateway [options]\n\n"
    "Stratum V1 Downstream Miner Gateway (Legacy Miners -> Stratum Local)\n\n"
    "Configuration File (Bitcoin Core INI style):\n"
    "  -c, -conf, --config <path>   Path to configuration file\n"
    "                               (default search: ./stratum-sv1-miner-gateway.conf,\n"
    "                                ~/.stratum-local/stratum-sv1-miner-gateway.conf,\n"
    "                                /etc/stratum-local/stratum-sv1-miner-gateway.conf,\n"
    "                                /etc/stratum-sv1-miner-gateway.conf)\n\n"
    "Options:\n"
    "  --upstream <endpoint>        stratum-locald upstream address or UNIX socket (default: 127.0.0.1:3332)\n"
    "  --listen <endpoint>          SV1 miner listening address/port or UNIX socket (default: 0.0.0.0:3333)\n"
    "  --identity, --server-identity <name> Miner gateway logical identity for registration and logging\n"
    "  --payout <address>           Lock all SV1 payouts to this address (closed mode; default: open/derived from worker)\n"
    "  --extranonce2-size <bytes>   Extranonce2 byte size allocated to SV1 miners: 2 or 4 (default: 2)\n"
    "  --version-mask <mask>        Fallback nVersion rolling mask before the first job (default: 0x1fffffe0)\n"
    "  --initial-diff <d>           Initial difficulty for downstream miners (default: 1024.0)\n"
    "  --magic <hex|dec>            4-byte Bitcoin network magic (default: 0xD9B4BEF9)\n"
    "  --graffiti <text>            Coinbase graffiti tag for open block templates\n"
    "  --loglevel <level>           Log level: trace, debug, info, warn, error (default: info)\n"
    "  -v, --verbose                Verbose logging (alias for --loglevel debug)\n"
    "  -q, --quiet                  Quiet logging (alias for --loglevel warn)\n"
    "  -h, --help                   Display this help message\n";

bool load_sv1_miner_gateway_config(int argc, char* argv[], Sv1MinerGatewayConfig& config, std::string& err_msg) {
    return load_component_config_impl(
        argc, argv, "stratum-sv1-miner-gateway.conf", SV1_MINER_GATEWAY_HELP_TEXT,
        config.config_file_path, err_msg,
        [&](const ConfigEntry& entry, bool is_dedicated, std::string& err) {
            return handle_sv1_miner_gateway_param(config, entry, is_dedicated, err);
        });
}

static constexpr const char* SV1_POOL_PROXY_HELP_TEXT =
    "Usage: stratum-sv1-pool-proxy [options]\n\n"
    "Stratum V1 Upstream Pool Proxy (Stratum Local Miners -> Legacy SV1 Pool)\n\n"
    "Configuration File (Bitcoin Core INI style):\n"
    "  -c, -conf, --config <path>   Path to configuration file\n"
    "                               (default search: ./stratum-sv1-pool-proxy.conf,\n"
    "                                ~/.stratum-local/stratum-sv1-pool-proxy.conf,\n"
    "                                /etc/stratum-local/stratum-sv1-pool-proxy.conf,\n"
    "                                /etc/stratum-sv1-pool-proxy.conf)\n\n"
    "Options:\n"
    "  --pool, --upstream <endpoint> Remote legacy SV1 pool host:port (default: 127.0.0.1:3333)\n"
    "  --listen <endpoint>           Stratum Local listening address/port or UNIX socket (default: 0.0.0.0:3332)\n"
    "  --identity, --server-identity <name> Pool proxy logical identity for registration and logging\n"
    "  --user <username>             Upstream pool worker username (default: proxy_worker)\n"
    "  --pass <password>             Upstream pool worker password (default: x)\n"
    "  --version-mask <mask>         Requested nVersion rolling mask; the pool may narrow it (default: 0x1fffffe0)\n"
    "  --loglevel <level>            Log level: trace, debug, info, warn, error (default: info)\n"
    "  -v, --verbose                 Verbose logging (alias for --loglevel debug)\n"
    "  -q, --quiet                   Quiet logging (alias for --loglevel warn)\n"
    "  -h, --help                    Display this help message\n";

bool load_sv1_pool_proxy_config(int argc, char* argv[], Sv1PoolProxyConfig& config, std::string& err_msg) {
    return load_component_config_impl(
        argc, argv, "stratum-sv1-pool-proxy.conf", SV1_POOL_PROXY_HELP_TEXT,
        config.config_file_path, err_msg,
        [&](const ConfigEntry& entry, bool is_dedicated, std::string& err) {
            return handle_sv1_pool_proxy_param(config, entry, is_dedicated, err);
        });
}

static constexpr const char* OBSERVER_HELP_TEXT =
    "Usage: stratum-observer [options]\n\n"
    "Stratum Local Observability & Telemetry Gateway\n\n"
    "Configuration File (Bitcoin Core INI style):\n"
    "  -c, -conf, --config <path>   Path to configuration file\n"
    "                               (default search: ./stratum-observer.conf,\n"
    "                                ~/.stratum-local/stratum-observer.conf,\n"
    "                                /etc/stratum-local/stratum-observer.conf,\n"
    "                                /etc/stratum-observer.conf)\n\n"
    "Options:\n"
    "  --upstream <endpoint>        stratum-locald host[:port] or UNIX socket (default: 127.0.0.1:3332)\n"
    "  --bind <ip>                  HTTP/WebSocket bind IP (default: 0.0.0.0)\n"
    "  --port <port>                HTTP/WebSocket listener port (default: 8080)\n"
    "  --identity, --server-identity <name> Observer gateway logical identity for logging\n"
    "  --accept-shares              Accept share submissions via WebSocket (default: false)\n"
    "  --no-accept-shares           Disable share submissions via WebSocket\n"
    "  --origin <origin>            Allowed WebSocket/HTTP origin (repeatable)\n"
    "  --magic <hex|dec>            4-byte Bitcoin network magic (default: 0xD9B4BEF9)\n"
    "  --loglevel <level>           Log level: trace, debug, info, warn, error (default: info)\n"
    "  -v, --verbose                Verbose logging (alias for --loglevel debug)\n"
    "  -q, --quiet                  Quiet logging (alias for --loglevel warn)\n"
    "  -h, --help                   Display this help message\n";

bool load_observer_config(int argc, char* argv[], ObserverConfig& config, std::string& err_msg) {
    return load_component_config_impl(
        argc, argv, "stratum-observer.conf", OBSERVER_HELP_TEXT,
        config.config_file_path, err_msg,
        [&](const ConfigEntry& entry, bool is_dedicated, std::string& err) {
            return handle_observer_param(config, entry, is_dedicated, err);
        });
}

} // namespace stratum_local
