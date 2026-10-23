#include "stratum-local/config.h"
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

namespace stratum_local {

namespace {

std::string trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

std::string normalize_key(const std::string& s) {
    std::string out;
    size_t start = 0;
    while (start < s.size() && s[start] == '-') {
        start++;
    }
    for (size_t i = start; i < s.size(); ++i) {
        char c = s[i];
        if (c == '_' || c == '-') continue;
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool parse_bool_val(const std::string& val, bool& out) {
    std::string v = trim(val);
    for (auto& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (v == "1" || v == "true" || v == "yes" || v == "t" || v == "y") {
        out = true;
        return true;
    }
    if (v == "0" || v == "false" || v == "no" || v == "f" || v == "n") {
        out = false;
        return true;
    }
    return false;
}

} // anonymous namespace

// ==============================================================================
// Public API Implementations
// ==============================================================================

bool decode_bitcoin_address(const std::string& addr, std::vector<uint8_t>& script_pubkey, std::string& err_msg) {
    std::string clean = trim(addr);
    if (clean.empty()) {
        err_msg = "empty address";
        return false;
    }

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
    std::string trimmed = trim(spec_str);
    if (trimmed.empty()) {
        err_msg = "empty payout rule";
        return false;
    }

    size_t colon_pos = trimmed.find(':');
    std::string addr_part;
    std::string spec_part;

    if (colon_pos == std::string::npos) {
        addr_part = trimmed;
        spec_part = ""; // default 100%
    } else {
        addr_part = trim(trimmed.substr(0, colon_pos));
        spec_part = trim(trimmed.substr(colon_pos + 1));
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
    std::transform(lower_spec.begin(), lower_spec.end(), lower_spec.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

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
        rule.value = static_cast<uint64_t>(std::round(pct * 10000.0)); // 1% = 10,000 ppm
        return true;
    }

    if (lower_spec.ends_with("sat") || lower_spec.ends_with("sats")) {
        size_t sat_pos = lower_spec.find("sat");
        std::string num = lower_spec.substr(0, sat_pos);
        rule.type = PayoutType::FIXED_SATS;
        rule.value = std::stoull(num);
        return true;
    }

    // Bare number: if <= 10000, treat as bps; otherwise treat as fixed satoshis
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
    if (!config.graffiti.empty()) {
        job.script_sig_head.insert(
            job.script_sig_head.end(),
            config.graffiti.begin(),
            config.graffiti.end()
        );
        size_t fixed_sig_len = job.script_sig_head.size() + 4 + job.script_sig_tail.size();
        size_t max_headroom = (fixed_sig_len < 100) ? (100 - fixed_sig_len) : 0;
        if (max_headroom < job.graffiti_budget) {
            job.graffiti_budget = static_cast<uint8_t>(max_headroom);
        }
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
            SL_LOG_ERROR("[PAYOUT ERROR] " << err);
        }
    }
    if (!config.graffiti.empty() || !config.payouts.empty()) {
        auto base_cb = assemble_legacy_coinbase(
            job.coinbase_version,
            job.script_sig_head,
            0,
            {},
            job.script_sig_tail,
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

bool load_server_config(int argc, char* argv[], ServerConfig& config, std::string& err_msg) {
    // 1. Scan CLI arguments for explicit config file and active chain (Bitcoin Core style)
    std::string conf_path;
    bool conf_explicit = false;
    std::string cli_chain;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "--conf" || arg == "-conf" || arg == "--config" || arg == "-config" || arg == "-c") && i + 1 < argc) {
            conf_path = argv[++i];
            conf_explicit = true;
        } else if (arg.rfind("--conf=", 0) == 0) {
            conf_path = arg.substr(7);
            conf_explicit = true;
        } else if (arg.rfind("-conf=", 0) == 0) {
            conf_path = arg.substr(6);
            conf_explicit = true;
        } else if (arg.rfind("--config=", 0) == 0) {
            conf_path = arg.substr(9);
            conf_explicit = true;
        } else if (arg.rfind("-config=", 0) == 0) {
            conf_path = arg.substr(8);
            conf_explicit = true;
        } else if (arg == "--regtest" || arg == "-regtest") {
            cli_chain = "regtest";
        } else if (arg == "--testnet" || arg == "-testnet" || arg == "--testnet4" || arg == "-testnet4" || arg == "-test" || arg == "--test") {
            cli_chain = "test";
        } else if (arg == "--signet" || arg == "-signet") {
            cli_chain = "signet";
        } else if (arg.rfind("--chain=", 0) == 0) {
            cli_chain = arg.substr(8);
        } else if (arg.rfind("-chain=", 0) == 0) {
            cli_chain = arg.substr(7);
        } else if ((arg == "--chain" || arg == "-chain") && i + 1 < argc) {
            cli_chain = argv[++i];
        }
    }

    if (!cli_chain.empty()) {
        config.chain = cli_chain;
    }

    if (!conf_explicit) {
        // Search default hierarchy:
        // 1. Current working directory ./stratum-local.conf
        // 2. ~/.stratum-local/stratum-local.conf
        // 3. /etc/stratum-local/stratum-local.conf
        // 4. /etc/stratum-local.conf
        std::vector<std::string> candidates = {"stratum-local.conf"};
        const char* home = std::getenv("HOME");
        if (home) {
            candidates.push_back(std::string(home) + "/.stratum-local/stratum-local.conf");
        }
        candidates.push_back("/etc/stratum-local/stratum-local.conf");
        candidates.push_back("/etc/stratum-local.conf");

        for (const auto& candidate : candidates) {
            std::ifstream test(candidate);
            if (test.good()) {
                conf_path = candidate;
                break;
            }
        }
    }

    // 2. Parse config file if present (Bitcoin Core INI style)
    if (!conf_path.empty()) {
        std::ifstream file(conf_path);
        if (!file.is_open()) {
            if (conf_explicit) {
                err_msg = "unable to open specified config file: " + conf_path;
                return false;
            }
        } else {
            config.config_file_path = conf_path;

            // If chain wasn't set explicitly via CLI, check top-level of config file
            if (cli_chain.empty()) {
                std::string line;
                while (std::getline(file, line)) {
                    std::string t = trim(line);
                    if (t.empty() || t[0] == '#' || t[0] == ';') continue;
                    if (t.front() == '[' && t.back() == ']') break; // reached first section
                    while (!t.empty() && t[0] == '-') t = t.substr(1);
                    size_t eq_pos = t.find('=');
                    std::string k, v;
                    if (eq_pos != std::string::npos) {
                        k = normalize_key(t.substr(0, eq_pos));
                        v = trim(t.substr(eq_pos + 1));
                    } else {
                        k = normalize_key(t);
                        v = "1";
                    }
                    if (k == "chain") {
                        config.chain = v;
                    } else if (k == "regtest") {
                        bool b = false;
                        if (parse_bool_val(v, b) && b) config.chain = "regtest";
                    } else if (k == "testnet" || k == "testnet4" || k == "test") {
                        bool b = false;
                        if (parse_bool_val(v, b) && b) config.chain = "test";
                    } else if (k == "signet") {
                        bool b = false;
                        if (parse_bool_val(v, b) && b) config.chain = "signet";
                    }
                }
                file.clear();
                file.seekg(0, std::ios::beg);
            }

            std::string line;
            std::string current_section;
            bool current_section_active = true;
            bool current_section_is_subsystem = false;
            int lineno = 0;

            while (std::getline(file, line)) {
                lineno++;
                std::string t = trim(line);
                if (t.empty() || t[0] == '#' || t[0] == ';') continue;

                // Section header: [section]
                if (t.front() == '[' && t.back() == ']') {
                    current_section = trim(t.substr(1, t.size() - 2));
                    for (auto& c : current_section) {
                        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    }

                    // Check if network section (Bitcoin Core idiom)
                    bool is_net_sec = (current_section == "main" ||
                                       current_section == "test" ||
                                       current_section == "testnet" ||
                                       current_section == "testnet4" ||
                                       current_section == "signet" ||
                                       current_section == "regtest");
                    if (is_net_sec) {
                        if (config.chain == "test") {
                            current_section_active = (current_section == "test" || current_section == "testnet" || current_section == "testnet4");
                        } else {
                            current_section_active = (current_section == config.chain);
                        }
                        current_section_is_subsystem = false;
                    } else {
                        // Subsystem section (server, http, multicast, ipc, payouts)
                        current_section_active = true;
                        current_section_is_subsystem = true;
                    }
                    continue;
                }

                if (!current_section_active) {
                    continue; // Skip lines in other network sections
                }

                // Strip optional leading '-' in conf file (Bitcoin Core compatibility)
                while (!t.empty() && t[0] == '-') {
                    t = t.substr(1);
                }
                t = trim(t);
                if (t.empty()) continue;

                size_t eq_pos = t.find('=');
                std::string raw_key;
                std::string raw_val;

                if (eq_pos != std::string::npos) {
                    raw_key = trim(t.substr(0, eq_pos));
                    raw_val = trim(t.substr(eq_pos + 1));
                } else {
                    // Bare flag without value
                    std::string lk = t;
                    for (auto& c : lk) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    if (lk.rfind("no-", 0) == 0 || lk.rfind("no_", 0) == 0) {
                        raw_key = t.substr(3);
                        raw_val = "0";
                    } else if (lk.rfind("no", 0) == 0 && lk.size() > 2) {
                        raw_key = t.substr(2);
                        raw_val = "0";
                    } else {
                        raw_key = t;
                        raw_val = "1";
                    }
                }

                // Strip optional surrounding quotes
                if (raw_val.size() >= 2 && ((raw_val.front() == '"' && raw_val.back() == '"') || (raw_val.front() == '\'' && raw_val.back() == '\''))) {
                    raw_val = raw_val.substr(1, raw_val.size() - 2);
                }

                std::string norm = normalize_key(raw_key);

                // Section-specific mappings for subsystem sections
                if (current_section_is_subsystem) {
                    if (current_section == "server") {
                        if (norm == "port" || norm == "tcpport" || norm == "listenport") {
                            config.tcp_port = static_cast<uint16_t>(std::stoi(raw_val));
                            continue;
                        } else if (norm == "bind" || norm == "bindaddress" || norm == "listenaddress") {
                            config.bind_address = raw_val;
                            continue;
                        }
                    } else if (current_section == "http" || current_section == "companion" || current_section == "ws") {
                        if (norm == "port" || norm == "httpport") {
                            config.http_port = static_cast<uint16_t>(std::stoi(raw_val));
                            continue;
                        } else if (norm == "enablejsonmining" || norm == "jsonmining") {
                            bool b = false;
                            parse_bool_val(raw_val, b);
                            config.enable_json_mining = b;
                            continue;
                        } else if (norm == "allowedorigins" || norm == "allowedorigin") {
                            std::stringstream ss(raw_val);
                            std::string item;
                            while (std::getline(ss, item, ',')) {
                                std::string trimmed_item = trim(item);
                                if (!trimmed_item.empty()) config.allowed_origins.push_back(trimmed_item);
                            }
                            continue;
                        }
                    } else if (current_section == "multicast" || current_section == "mcast") {
                        if (norm == "port" || norm == "mcastport") {
                            config.mcast_port = static_cast<uint16_t>(std::stoi(raw_val));
                            continue;
                        } else if (norm == "group" || norm == "mcastgroup") {
                            auto c_pos = raw_val.rfind(':');
                            if (c_pos != std::string::npos) {
                                config.mcast_group = raw_val.substr(0, c_pos);
                                config.mcast_port = static_cast<uint16_t>(std::stoi(raw_val.substr(c_pos + 1)));
                            } else {
                                config.mcast_group = raw_val;
                            }
                            config.enable_multicast = true;
                            continue;
                        } else if (norm == "ttl" || norm == "mcastttl") {
                            config.mcast_ttl = static_cast<uint8_t>(std::stoi(raw_val));
                            continue;
                        } else if (norm == "enable" || norm == "enablemulticast" || norm == "mcast") {
                            bool b = false;
                            parse_bool_val(raw_val, b);
                            config.enable_multicast = b;
                            continue;
                        }
                    } else if (current_section == "ipc" || current_section == "bitcoin") {
                        if (norm == "socketpath" || norm == "ipcsock" || norm == "ipcsocket" || norm == "path" || norm == "ipcconnect") {
                            config.socket_path = raw_val;
                            continue;
                        }
                    } else if (current_section == "payouts" || current_section == "mining") {
                        if (norm == "payout" || norm == "payoutaddress" || norm == "address") {
                            PayoutRule rule;
                            if (!parse_payout_rule(raw_val, rule, err_msg)) {
                                err_msg = "config file line " + std::to_string(lineno) + ": " + err_msg;
                                return false;
                            }
                            config.payouts.push_back(std::move(rule));
                            continue;
                        }
                    }
                }

                // Global / flat key fallbacks (standard Bitcoin Core format)
                if (norm == "ipcsock" || norm == "ipcsocket" || norm == "socketpath" || norm == "ipcconnect" || norm == "ipc") {
                    config.socket_path = raw_val;
                } else if (norm == "bind" || norm == "bindaddress" || norm == "listen" || norm == "listenaddress") {
                    auto c_pos = raw_val.rfind(':');
                    if (c_pos != std::string::npos && raw_val.find(':') == c_pos) {
                        config.bind_address = raw_val.substr(0, c_pos);
                        config.tcp_port = static_cast<uint16_t>(std::stoi(raw_val.substr(c_pos + 1)));
                    } else {
                        config.bind_address = raw_val;
                    }
                } else if (norm == "port" || norm == "tcpport" || norm == "listenport") {
                    config.tcp_port = static_cast<uint16_t>(std::stoi(raw_val));
                } else if (norm == "valcachesize") {
                    config.val_cache_size = static_cast<size_t>(std::stoul(raw_val));
                } else if (norm == "templateexpiry" || norm == "templateexpiryseconds" || norm == "template_expiry") {
                    uint32_t val = static_cast<uint32_t>(std::stoul(raw_val));
                    if (val >= 10 && val <= 3600) {
                        config.template_expiry_seconds = val;
                    }
                } else if (norm == "feethreshold" || norm == "fee_threshold") {
                    try {
                        int64_t ft = std::stoll(raw_val);
                        config.fee_threshold = (ft <= 0) ? std::numeric_limits<int64_t>::max() : ft;
                    } catch (...) {}
                } else if (norm == "workers" || norm == "workerthreads" || norm == "threads") {
                    std::string v = trim(raw_val);
                    if (v == "auto" || v == "0") {
                        config.workers = std::max(1u, std::thread::hardware_concurrency());
                    } else {
                        try {
                            int w = std::stoi(v);
                            config.workers = (w <= 0) ? std::max(1u, std::thread::hardware_concurrency()) : static_cast<uint32_t>(w);
                        } catch (...) {}
                    }
                } else if (norm == "blockreservedweight") {
                    try {
                        uint64_t w = std::stoull(raw_val);
                        if (w < 2000 || w > 4000000) {
                            err_msg = "config file line " + std::to_string(lineno) + ": block-reserved-weight (" + std::to_string(w) + ") must be between 2000 and 4000000 weight units";
                            return false;
                        }
                        config.block_reserved_weight = static_cast<uint32_t>(w);
                    } catch (...) {
                        err_msg = "config file line " + std::to_string(lineno) + ": invalid block-reserved-weight: " + raw_val;
                        return false;
                    }
                } else if (norm == "targetinterval" || norm == "shareinterval" || norm == "target_interval") {
                    try {
                        double ti = std::stod(raw_val);
                        if (ti > 0.0) config.target_share_interval_s = ti;
                    } catch (...) {}
                } else if (norm == "mindiff" || norm == "mindifficulty" || norm == "min_diff" || norm == "min_difficulty") {
                    try {
                        double d = std::stod(raw_val);
                        if (d > 0.0) config.min_difficulty = d;
                    } catch (...) {}
                } else if (norm == "initialdiff" || norm == "initialdifficulty" || norm == "initial_diff" || norm == "initial_difficulty" || norm == "diff") {
                    try {
                        double d = std::stod(raw_val);
                        if (d > 0.0) config.initial_difficulty = d;
                    } catch (...) {}
                } else if (norm == "maxhashrate" || norm == "max_hashrate" || norm == "hashratecap") {
                    uint64_t rate = 0;
                    std::string err;
                    if (parse_hashrate(raw_val, rate, err)) {
                        config.max_hashrate = rate;
                    }
                } else if (norm == "maxdiff" || norm == "maxdifficulty" || norm == "max_diff" || norm == "max_difficulty") {
                    try {
                        double d = std::stod(raw_val);
                        if (d > 0.0) config.max_difficulty = d;
                    } catch (...) {}
                } else if (norm == "inactivitytimeout" || norm == "inactivity_timeout" || norm == "timeout") {
                    try {
                        uint32_t to = static_cast<uint32_t>(std::stoul(raw_val));
                        if (to >= 10 && to <= 86400) config.inactivity_timeout_seconds = to;
                    } catch (...) {}
                } else if (norm == "allowunallocated" || norm == "allowunallocatedfunds") {
                    bool b = true;
                    parse_bool_val(raw_val, b);
                    config.disallow_unallocated_funds = !b;
                } else if (norm == "disallowunallocated" || norm == "disallowunallocatedfunds") {
                    bool b = true;
                    parse_bool_val(raw_val, b);
                    config.disallow_unallocated_funds = b;
                } else if (norm == "graffiti") {
                    config.graffiti = raw_val;
                } else if (norm == "mcast" || norm == "multicast" || norm == "enablemulticast" || norm == "enablemcast") {
                    bool b = false;
                    parse_bool_val(raw_val, b);
                    config.enable_multicast = b;
                } else if (norm == "mcastgroup") {
                    auto c_pos = raw_val.rfind(':');
                    if (c_pos != std::string::npos) {
                        config.mcast_group = raw_val.substr(0, c_pos);
                        config.mcast_port = static_cast<uint16_t>(std::stoi(raw_val.substr(c_pos + 1)));
                    } else {
                        config.mcast_group = raw_val;
                    }
                    config.enable_multicast = true;
                } else if (norm == "mcastport") {
                    config.mcast_port = static_cast<uint16_t>(std::stoi(raw_val));
                } else if (norm == "mcastttl") {
                    config.mcast_ttl = static_cast<uint8_t>(std::stoi(raw_val));
                } else if (norm == "httpport") {
                    config.http_port = static_cast<uint16_t>(std::stoi(raw_val));
                } else if (norm == "jsonmining" || norm == "enablejsonmining") {
                    bool b = false;
                    parse_bool_val(raw_val, b);
                    config.enable_json_mining = b;
                } else if (norm == "allowedorigins" || norm == "allowedorigin") {
                    std::stringstream ss(raw_val);
                    std::string item;
                    while (std::getline(ss, item, ',')) {
                        std::string trimmed_item = trim(item);
                        if (!trimmed_item.empty()) {
                            config.allowed_origins.push_back(trimmed_item);
                        }
                    }
                } else if (norm == "payout" || norm == "payoutaddress") {
                    PayoutRule rule;
                    if (!parse_payout_rule(raw_val, rule, err_msg)) {
                        err_msg = "config file line " + std::to_string(lineno) + ": " + err_msg;
                        return false;
                    }
                    config.payouts.push_back(std::move(rule));
                } else if (norm == "loglevel" || norm == "log_level" || norm == "log") {
                    config.log_level = parse_log_level(raw_val);
                } else if (norm == "debug") {
                    bool b = false;
                    if (parse_bool_val(raw_val, b) && b) {
                        config.log_level = LogLevel::DEBUG;
                    } else {
                        config.log_level = parse_log_level(raw_val);
                    }
                }
            }
        }
    }

    // 3. Parse and apply CLI argument overrides (support -option and --option, = and space)
    bool payout_cli_specified = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg.empty() || arg[0] != '-') continue;

        // Skip config path and help flags
        if (arg == "--help" || arg == "-help" || arg == "-h" || arg == "--conf" || arg == "-conf" ||
            arg == "--config" || arg == "-config" || arg == "-c") {
            if ((arg == "--conf" || arg == "-conf" || arg == "--config" || arg == "-config" || arg == "-c") && i + 1 < argc) {
                i++;
            }
            continue;
        }
        if (arg.rfind("--conf=", 0) == 0 || arg.rfind("-conf=", 0) == 0 ||
            arg.rfind("--config=", 0) == 0 || arg.rfind("-config=", 0) == 0) {
            continue;
        }

        std::string opt = arg;
        while (!opt.empty() && opt[0] == '-') {
            opt = opt.substr(1);
        }

        size_t eq_pos = opt.find('=');
        std::string raw_key, raw_val;
        bool has_eq = (eq_pos != std::string::npos);

        if (has_eq) {
            raw_key = opt.substr(0, eq_pos);
            raw_val = opt.substr(eq_pos + 1);
        } else {
            raw_key = opt;
        }

        std::string norm = normalize_key(raw_key);

        // Helper to get value from '=' or next argv token
        auto get_val = [&](std::string& out_val) -> bool {
            if (has_eq) {
                out_val = raw_val;
                return true;
            }
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                out_val = argv[++i];
                return true;
            }
            return false;
        };

        if (norm == "chain") {
            std::string val;
            if (get_val(val)) config.chain = val;
        } else if (norm == "regtest") {
            config.chain = "regtest";
        } else if (norm == "testnet" || norm == "testnet4" || norm == "test") {
            config.chain = "test";
        } else if (norm == "signet") {
            config.chain = "signet";
        } else if (norm == "ipcsock" || norm == "ipcsocket" || norm == "socketpath" || norm == "ipcconnect") {
            std::string val;
            if (get_val(val)) config.socket_path = val;
        } else if (norm == "bind" || norm == "bindaddress") {
            std::string val;
            if (get_val(val)) config.bind_address = val;
        } else if (norm == "port" || norm == "tcpport" || norm == "wsport") {
            std::string val;
            if (get_val(val)) config.tcp_port = static_cast<uint16_t>(std::stoi(val));
        } else if (norm == "valcachesize") {
            std::string val;
            if (get_val(val)) config.val_cache_size = static_cast<size_t>(std::stoul(val));
        } else if (norm == "templateexpiry" || norm == "templateexpiryseconds" || norm == "template_expiry") {
            std::string val;
            if (get_val(val)) {
                uint32_t v = static_cast<uint32_t>(std::stoul(val));
                if (v >= 10 && v <= 3600) {
                    config.template_expiry_seconds = v;
                }
            }
        } else if (norm == "feethreshold" || norm == "fee_threshold") {
            std::string val;
            if (get_val(val)) {
                try {
                    int64_t ft = std::stoll(val);
                    config.fee_threshold = (ft <= 0) ? std::numeric_limits<int64_t>::max() : ft;
                } catch (...) {
                    err_msg = "invalid fee-threshold: " + val;
                    return false;
                }
            }
        } else if (norm == "workers" || norm == "workerthreads" || norm == "threads") {
            std::string val;
            if (get_val(val)) {
                std::string v = trim(val);
                if (v == "auto" || v == "0") {
                    config.workers = std::max(1u, std::thread::hardware_concurrency());
                } else {
                    try {
                        int w = std::stoi(v);
                        config.workers = (w <= 0) ? std::max(1u, std::thread::hardware_concurrency()) : static_cast<uint32_t>(w);
                    } catch (...) {}
                }
            }
        } else if (norm == "blockreservedweight") {
            std::string val;
            if (get_val(val)) {
                try {
                    uint64_t w = std::stoull(val);
                    if (w < 2000 || w > 4000000) {
                        err_msg = "block-reserved-weight (" + std::to_string(w) + ") must be between 2000 and 4000000 weight units";
                        return false;
                    }
                    config.block_reserved_weight = static_cast<uint32_t>(w);
                } catch (...) {
                    err_msg = "invalid block-reserved-weight: " + val;
                    return false;
                }
            }
        } else if (norm == "targetinterval" || norm == "shareinterval" || norm == "target_interval") {
            std::string val;
            if (get_val(val)) {
                try {
                    double ti = std::stod(val);
                    if (ti > 0.0) config.target_share_interval_s = ti;
                } catch (...) {}
            }
        } else if (norm == "mindiff" || norm == "mindifficulty" || norm == "min_diff" || norm == "min_difficulty") {
            std::string val;
            if (get_val(val)) {
                try {
                    double d = std::stod(val);
                    if (d > 0.0) config.min_difficulty = d;
                } catch (...) {}
            }
        } else if (norm == "initialdiff" || norm == "initialdifficulty" || norm == "initial_diff" || norm == "initial_difficulty" || norm == "diff") {
            std::string val;
            if (get_val(val)) {
                try {
                    double d = std::stod(val);
                    if (d > 0.0) config.initial_difficulty = d;
                } catch (...) {}
            }
        } else if (norm == "maxhashrate" || norm == "max_hashrate" || norm == "hashratecap") {
            std::string val;
            if (get_val(val)) {
                uint64_t rate = 0;
                std::string err;
                if (parse_hashrate(val, rate, err)) {
                    config.max_hashrate = rate;
                } else {
                    err_msg = "invalid -max-hashrate: " + err;
                    return false;
                }
            }
        } else if (norm == "maxdiff" || norm == "maxdifficulty" || norm == "max_diff" || norm == "max_difficulty") {
            std::string val;
            if (get_val(val)) {
                try {
                    double d = std::stod(val);
                    if (d > 0.0) config.max_difficulty = d;
                } catch (...) {}
            }
        } else if (norm == "inactivitytimeout" || norm == "inactivity_timeout" || norm == "timeout") {
            std::string val;
            if (get_val(val)) {
                try {
                    uint32_t to = static_cast<uint32_t>(std::stoul(val));
                    if (to >= 10 && to <= 86400) config.inactivity_timeout_seconds = to;
                } catch (...) {}
            }
        } else if (norm == "allowunallocatedfunds" || norm == "allowunallocated") {
            config.disallow_unallocated_funds = false;
        } else if (norm == "disallowunallocatedfunds" || norm == "disallowunallocated") {
            config.disallow_unallocated_funds = true;
        } else if (norm == "graffiti") {
            std::string val;
            if (get_val(val)) config.graffiti = val;
        } else if (norm == "mcast" || norm == "enablemcast" || norm == "multicast" || norm == "enablemulticast") {
            config.enable_multicast = true;
        } else if (norm == "nomcast" || norm == "disablemcast") {
            config.enable_multicast = false;
        } else if (norm == "mcastgroup") {
            std::string mg;
            if (get_val(mg)) {
                auto c_pos = mg.rfind(':');
                if (c_pos != std::string::npos) {
                    config.mcast_group = mg.substr(0, c_pos);
                    config.mcast_port = static_cast<uint16_t>(std::stoi(mg.substr(c_pos + 1)));
                } else {
                    config.mcast_group = mg;
                }
                config.enable_multicast = true;
            }
        } else if (norm == "mcastttl") {
            std::string val;
            if (get_val(val)) config.mcast_ttl = static_cast<uint8_t>(std::stoi(val));
        } else if (norm == "httpport") {
            std::string val;
            if (get_val(val)) config.http_port = static_cast<uint16_t>(std::stoi(val));
        } else if (norm == "enablejsonmining" || norm == "jsonmining") {
            config.enable_json_mining = true;
        } else if (norm == "nojsonmining" || norm == "disablejsonmining") {
            config.enable_json_mining = false;
        } else if (norm == "allowedorigins" || norm == "allowedorigin") {
            std::string list;
            if (get_val(list)) {
                std::stringstream ss(list);
                std::string item;
                while (std::getline(ss, item, ',')) {
                    std::string trimmed_item = trim(item);
                    if (!trimmed_item.empty()) config.allowed_origins.push_back(trimmed_item);
                }
            }
        } else if (norm == "payout" || norm == "payoutaddress") {
            std::string pstr;
            if (get_val(pstr)) {
                if (!payout_cli_specified) {
                    config.payouts.clear(); // CLI overrides config file payouts
                    payout_cli_specified = true;
                }
                PayoutRule rule;
                if (!parse_payout_rule(pstr, rule, err_msg)) {
                    return false;
                }
                config.payouts.push_back(std::move(rule));
            }
        } else if (norm == "loglevel" || norm == "log_level") {
            std::string val;
            if (get_val(val)) config.log_level = parse_log_level(val);
        } else if (norm == "v" || norm == "verbose" || norm == "debug") {
            config.log_level = LogLevel::DEBUG;
        } else if (norm == "trace") {
            config.log_level = LogLevel::TRACE;
        } else if (norm == "q" || norm == "quiet") {
            config.log_level = LogLevel::WARN;
        }
    }

    set_log_level(config.log_level);

    return true;
}

} // namespace stratum_local
